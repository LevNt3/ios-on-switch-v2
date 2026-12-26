// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TRANSLATE_ARM64E_NATIVE_SPLICE_TEST_HARNESS_H
#define SWITCH_TRANSLATE_ARM64E_NATIVE_SPLICE_TEST_HARNESS_H

#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sys/mman.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "translate/arm64e/a64x/a64x.h"
#include "translate/arm64e/macho/splice.h"
}

namespace switch_test {

inline std::vector<uint8_t> slurp(const char *path)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f)
        return {};
    const std::streamsize sz = f.tellg();
    if (sz <= 0)
        return {};
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char *>(buf.data()), sz))
        return {};
    return buf;
}

inline int openBundle(const std::vector<uint8_t> &raw, a64x_splice_bundle *b, char *err = nullptr, size_t err_cap = 0)
{
    char local_err[256]{};
    return a64x_splice_open(raw.data(), raw.size(), b, err ? err : local_err, err ? err_cap : sizeof(local_err));
}

inline uint32_t readU32(const uint8_t *p)
{
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void writeU32(uint8_t *p, uint32_t v)
{
    std::memcpy(p, &v, sizeof(v));
}

inline uint64_t readU64(const uint8_t *p)
{
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void writeU64(uint8_t *p, uint64_t v)
{
    std::memcpy(p, &v, sizeof(v));
}

inline uint64_t absDiff(uint64_t a, uint64_t b)
{
    return a >= b ? a - b : b - a;
}

struct MockImport {
    const void *ptr = nullptr;
    bool is_code = true;
    bool explicit_mode = false;

    MockImport() = default;

    MockImport(const void *p) : ptr(p), is_code(true), explicit_mode(false)
    {}

    MockImport(const void *p, bool code) : ptr(p), is_code(code), explicit_mode(true)
    {}
};

using MockMap = std::map<std::string, MockImport>;

struct LoadedUnit {
    uint8_t *mem = nullptr;
    size_t map_size = 0;
    uint8_t *data_mem = nullptr;
    size_t data_size = 0;
    size_t data_used = 0;
    size_t tail_off = 0;
    const a64x_splice_bundle *bundle = nullptr;
    uint32_t unit_idx = UINT32_MAX;
    std::map<std::string, uint64_t> tramp_vas;

    LoadedUnit() = default;
    LoadedUnit(const LoadedUnit &) = delete;
    LoadedUnit &operator=(const LoadedUnit &) = delete;

    ~LoadedUnit()
    {
        if (data_mem)
            munmap(data_mem, data_size);
        if (mem)
            munmap(mem, map_size);
    }

    bool allocDataArena(size_t bytes)
    {
        if (data_mem) {
            munmap(data_mem, data_size);
            data_mem = nullptr;
            data_size = 0;
            data_used = 0;
        }
        data_size = (bytes + 16383u) & ~16383u;
        void *hint = mem ? static_cast<void *>(mem + map_size) : nullptr;
        void *p = mmap(hint, data_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED)
            return false;
        data_mem = static_cast<uint8_t *>(p);
        std::memset(data_mem, 0, data_size);
        data_used = 0;
        return true;
    }

    // Allocate mock data within +-4 GiB of the JIT mapping so ADRP relocations always fit.
    template <typename T> T *allocNear(size_t count = 1)
    {
        if (!data_mem && !allocDataArena(256u * 1024u))
            return nullptr;
        const size_t align = alignof(T) < 16 ? 16 : alignof(T);
        const size_t off = (data_used + align - 1u) & ~(align - 1u);
        const size_t bytes = sizeof(T) * count;
        if (off + bytes > data_size)
            return nullptr;
        data_used = off + bytes;
        std::memset(data_mem + off, 0, bytes);
        return reinterpret_cast<T *>(data_mem + off);
    }

    bool isDataAddr(uint64_t addr) const
    {
        if (!data_mem)
            return false;
        const uint64_t lo = reinterpret_cast<uint64_t>(data_mem);
        return addr >= lo && addr < lo + data_size;
    }

    bool reserve(const a64x_splice_bundle &b, const char *unit_name, size_t extra_tail_bytes = 0)
    {
        bundle = &b;
        unit_idx = UINT32_MAX;
        if (!unit_name) {
            if (b.nunits == 1)
                unit_idx = 0;
        } else {
            for (uint32_t i = 0; i < b.nunits; i++) {
                if (std::strcmp(a64x_splice_str(&b, b.units[i].name_off), unit_name) == 0) {
                    unit_idx = i;
                    break;
                }
            }
        }
        if (unit_idx == UINT32_MAX)
            return false;
        const a64x_splice_unit &u = b.units[unit_idx];
        const size_t tramp_bytes = static_cast<size_t>(u.nimports) * 20u + 64u;
        tail_off = ((u.total_size + 15u) & ~15u) + ((tramp_bytes + 15u) & ~15u);
        map_size = (tail_off + extra_tail_bytes + 16383u) & ~16383u;
        void *hint = data_mem ? static_cast<void *>(data_mem + data_size) : nullptr;
        void *p = mmap(hint, map_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED)
            return false;
        mem = static_cast<uint8_t *>(p);
        return true;
    }

    bool load(const a64x_splice_bundle &b, const char *unit_name, const MockMap &import_mocks = {},
              size_t extra_tail_bytes = 0)
    {
        return loadImpl(
            b, unit_name, extra_tail_bytes,
            [&](const a64x_splice_import &im, uint64_t *raw_target, bool *use_tramp, std::string *tramp_key) -> bool {
                const char *sym = a64x_splice_str(&b, im.sym_off);
                char key[160];
                MockMap::const_iterator it = import_mocks.end();
                if (sym[0]) {
                    std::snprintf(key, sizeof(key), "%s+%lld", sym, static_cast<long long>(im.addend));
                    it = import_mocks.find(key);
                } else {
                    std::snprintf(key, sizeof(key), "0x%llx+%lld", static_cast<unsigned long long>(im.target_va),
                                  static_cast<long long>(im.addend));
                    it = import_mocks.find(key);
                    if (it == import_mocks.end()) {
                        std::snprintf(key, sizeof(key), "0x%llx",
                                      static_cast<unsigned long long>(static_cast<int64_t>(im.target_va) + im.addend));
                        it = import_mocks.find(key);
                    }
                    if (it == import_mocks.end() && im.addend != 0) {
                        std::snprintf(key, sizeof(key), "0x%llx", static_cast<unsigned long long>(im.target_va));
                        it = import_mocks.find(key);
                    }
                }
                if (it == import_mocks.end()) {
                    std::fprintf(stderr, "LoadedUnit(%s): missing mock for import '%s'\n", unit_name ? unit_name : "",
                                 key);
                    return false;
                }
                const uint64_t target = reinterpret_cast<uint64_t>(it->second.ptr);
                *raw_target = target;
                if (it->second.explicit_mode) {
                    *use_tramp = it->second.is_code;
                } else if (im.is_call <= A64X_SPLICE_IMP_BL) {
                    *use_tramp = true;
                } else {
                    *use_tramp = !isDataAddr(target);
                }
                *tramp_key = key;
                return true;
            });
    }

    bool load(const a64x_splice_bundle &b, const char *unit_name,
              const std::map<uint64_t, const void *> &va_import_mocks, size_t extra_tail_bytes = 0)
    {
        return loadImpl(
            b, unit_name, extra_tail_bytes,
            [&](const a64x_splice_import &im, uint64_t *raw_target, bool *use_tramp, std::string *tramp_key) -> bool {
                auto it = va_import_mocks.find(im.target_va);
                if (it == va_import_mocks.end()) {
                    std::fprintf(stderr, "LoadedUnit(%s): missing mock for import va=0x%llx\n",
                                 unit_name ? unit_name : "", static_cast<unsigned long long>(im.target_va));
                    return false;
                }
                const uint64_t target = reinterpret_cast<uint64_t>(it->second);
                *raw_target = target;
                *use_tramp = (im.is_call <= A64X_SPLICE_IMP_BL) || !isDataAddr(target);
                char key[32];
                std::snprintf(key, sizeof(key), "0x%llx", static_cast<unsigned long long>(im.target_va));
                *tramp_key = key;
                return true;
            });
    }

    template <typename Fn = void *> Fn entry(const char *sym) const
    {
        const a64x_splice_unit &u = bundle->units[unit_idx];
        for (uint32_t i = 0; i < u.nentries; i++) {
            const a64x_splice_entry &e = bundle->entries[u.first_entry + i];
            if (std::strcmp(a64x_splice_str(bundle, e.sym_off), sym) == 0)
                return reinterpret_cast<Fn>(mem + e.code_off);
        }
        return nullptr;
    }

    template <typename Fn = void *> Fn entryByVa(uint64_t va) const
    {
        const a64x_splice_unit &u = bundle->units[unit_idx];
        for (uint32_t i = 0; i < u.nentries; i++) {
            const a64x_splice_entry &e = bundle->entries[u.first_entry + i];
            if (e.target_va == va)
                return reinterpret_cast<Fn>(mem + e.code_off);
        }
        return nullptr;
    }

    template <typename Fn = void *> Fn entryVa(uint64_t va) const
    {
        return entryByVa<Fn>(va);
    }

private:
    template <typename LookupFn>
    bool loadImpl(const a64x_splice_bundle &b, const char *unit_name, size_t extra_tail_bytes, LookupFn &&lookup)
    {
        if (!mem && !reserve(b, unit_name, extra_tail_bytes))
            return false;
        const a64x_splice_unit &u = b.units[unit_idx];
        tramp_vas.clear();
        pthread_jit_write_protect_np(0);
        if (extra_tail_bytes > 0)
            std::memset(mem + u.total_size, 0, map_size - u.total_size);
        std::memcpy(mem, b.code + u.code_off, u.total_size);
        const uint64_t base = reinterpret_cast<uint64_t>(mem);
        for (uint32_t i = 0; i < u.nrelocs; i++) {
            const a64x_splice_reloc &r = b.relocs[u.first_reloc + i];
            const uint32_t orig = readU32(mem + r.insn_off);
            uint32_t out = 0;
            bool ok = false;
            if (r.kind == A64X_SPLICE_RELOC_PAGE21)
                ok = a64x_splice_patch_adrp(orig, base + r.insn_off, base + r.target_off, &out);
            else if (r.kind == A64X_SPLICE_RELOC_PAGEOFF12)
                ok = a64x_splice_patch_pageoff12(orig, base + r.target_off, &out);
            else if (r.kind == A64X_SPLICE_RELOC_ADR21)
                ok = a64x_splice_patch_adr(orig, base + r.insn_off, base + r.target_off, &out);
            if (!ok) {
                pthread_jit_write_protect_np(1);
                return false;
            }
            writeU32(mem + r.insn_off, out);
        }
        size_t tramp_off = (u.total_size + 15u) & ~15u;
        for (uint32_t i = 0; i < u.nimports; i++) {
            const a64x_splice_import &im = b.imports[u.first_import + i];
            uint64_t raw_target = 0;
            bool use_tramp = true;
            std::string tramp_key;
            if (!lookup(im, &raw_target, &use_tramp, &tramp_key)) {
                pthread_jit_write_protect_np(1);
                return false;
            }
            uint64_t resolved = raw_target;
            if (use_tramp) {
                auto tit = tramp_vas.find(tramp_key);
                if (tit != tramp_vas.end()) {
                    resolved = tit->second;
                } else {
                    const uint64_t tramp_va = base + tramp_off;
                    writeU32(mem + tramp_off + 0,
                             0xD2800010u | (static_cast<uint32_t>((raw_target >> 0) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 4,
                             0xF2A00010u | (static_cast<uint32_t>((raw_target >> 16) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 8,
                             0xF2C00010u | (static_cast<uint32_t>((raw_target >> 32) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 12,
                             0xF2E00010u | (static_cast<uint32_t>((raw_target >> 48) & 0xFFFFu) << 5));
                    writeU32(mem + tramp_off + 16, 0xD61F0200u);
                    tramp_off += 20;
                    tramp_vas[tramp_key] = tramp_va;
                    resolved = tramp_va;
                }
            }
            const uint32_t orig = readU32(mem + im.insn_off);
            uint32_t out = 0;
            bool ok = false;
            if (im.is_call <= A64X_SPLICE_IMP_BL)
                ok = a64x_splice_patch_branch26(base + im.insn_off, resolved, im.is_call == A64X_SPLICE_IMP_BL, &out);
            else if (im.is_call == A64X_SPLICE_IMP_PAGE21)
                ok = a64x_splice_patch_adrp(orig, base + im.insn_off, resolved, &out);
            else if (im.is_call == A64X_SPLICE_IMP_PAGEOFF12)
                ok = a64x_splice_patch_pageoff12(orig, resolved, &out);
            if (!ok) {
                std::fprintf(stderr, "LoadedUnit(%s): failed to patch import '%s' kind=%u pc=0x%llx tgt=0x%llx\n",
                             unit_name ? unit_name : "", tramp_key.c_str(), im.is_call,
                             static_cast<unsigned long long>(base + im.insn_off),
                             static_cast<unsigned long long>(resolved));
                pthread_jit_write_protect_np(1);
                return false;
            }
            writeU32(mem + im.insn_off, out);
        }
        sys_icache_invalidate(mem, map_size);
        pthread_jit_write_protect_np(1);
        return true;
    }
};

struct JitSnippet {
    uint8_t *mem = nullptr;
    size_t map_size = 16384;

    JitSnippet() = default;
    JitSnippet(const JitSnippet &) = delete;
    JitSnippet &operator=(const JitSnippet &) = delete;

    ~JitSnippet()
    {
        if (mem)
            munmap(mem, map_size);
    }

    bool emit(const std::vector<uint32_t> &words)
    {
        void *p = mmap(nullptr, map_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED)
            return false;
        mem = static_cast<uint8_t *>(p);
        pthread_jit_write_protect_np(0);
        for (size_t i = 0; i < words.size(); i++)
            writeU32(mem + i * 4, words[i]);
        sys_icache_invalidate(mem, map_size);
        pthread_jit_write_protect_np(1);
        return true;
    }

    template <typename Fn> Fn fn(size_t word_off = 0) const
    {
        return reinterpret_cast<Fn>(mem + word_off * 4);
    }
};

inline const a64x_splice_inplace *findInplace(const a64x_splice_bundle &b, const char *dylib, const char *sym,
                                              uint64_t va, uint32_t off)
{
    for (uint32_t i = 0; i < b.ninplace; i++) {
        const a64x_splice_inplace &ip = b.inplace[i];
        if (std::strcmp(a64x_splice_str(&b, ip.dylib_off), dylib) != 0)
            continue;
        if (std::strcmp(a64x_splice_str(&b, ip.sym_off), sym) != 0)
            continue;
        if (ip.target_va == va && ip.offset == off)
            return &ip;
    }
    return nullptr;
}

inline std::vector<uint32_t> inplacePatchWords(const a64x_splice_bundle &b, const a64x_splice_inplace *ip)
{
    std::vector<uint32_t> out(ip->nwords);
    for (uint32_t i = 0; i < ip->nwords; i++)
        out[i] = readU32(b.code + ip->patch_off + i * 4);
    return out;
}

struct BundleData {
    std::vector<uint8_t> raw;
    a64x_splice_bundle b{};

    bool open(const char *path, std::string *err_out = nullptr)
    {
        raw = slurp(path);
        if (raw.size() <= sizeof(a64x_splice_hdr)) {
            if (err_out)
                *err_out = std::string("failed to read splice bundle: ") + path;
            return false;
        }
        char err[256] = {};
        if (a64x_splice_open(raw.data(), raw.size(), &b, err, sizeof(err)) != 0) {
            if (err_out)
                *err_out = err;
            return false;
        }
        return true;
    }
};

inline std::string verifyStrictArmv80(const a64x_splice_bundle &b, bool check_inplace = true)
{
    char buf[256];
    for (uint32_t ui = 0; ui < b.nunits; ui++) {
        const a64x_splice_unit &u = b.units[ui];
        for (uint32_t off = 0; off < u.text_size; off += 4) {
            const uint32_t w = readU32(b.code + u.code_off + off);
            if (a64x_classify(w) != A64X_OK) {
                std::snprintf(buf, sizeof(buf), "%s+0x%x word=0x%08x", a64x_splice_str(&b, u.name_off), off, w);
                return buf;
            }
        }
    }
    if (check_inplace) {
        for (uint32_t i = 0; i < b.ninplace; i++) {
            const a64x_splice_inplace &ip = b.inplace[i];
            for (uint32_t k = 0; k < ip.nwords; k++) {
                const uint32_t w = readU32(b.code + ip.patch_off + 4u * k);
                if (a64x_classify(w) != A64X_OK) {
                    std::snprintf(buf, sizeof(buf), "%s inplace #%u w%u=0x%08x", a64x_splice_str(&b, ip.dylib_off), i,
                                  k, w);
                    return buf;
                }
            }
        }
    }
    return {};
}

template <typename FloatT, typename UintT> inline int64_t ulpDiff(FloatT a, FloatT b)
{
    if (std::isnan(a) && std::isnan(b))
        return 0;
    if (std::isinf(a) && std::isinf(b) && std::signbit(a) == std::signbit(b))
        return 0;
    if (!std::isfinite(a) || !std::isfinite(b))
        return INT64_MAX;
    UintT ua, ub;
    std::memcpy(&ua, &a, sizeof(ua));
    std::memcpy(&ub, &b, sizeof(ub));
    constexpr UintT kSignBit = UintT{1} << (sizeof(UintT) * 8 - 1);
    constexpr UintT kMagMask = kSignBit - 1;
    const int64_t ia = (ua & kSignBit) ? -static_cast<int64_t>(ua & kMagMask) : static_cast<int64_t>(ua);
    const int64_t ib = (ub & kSignBit) ? -static_cast<int64_t>(ub & kMagMask) : static_cast<int64_t>(ub);
    return ia > ib ? ia - ib : ib - ia;
}

inline int64_t ulpDiffF(float a, float b)
{
    return ulpDiff<float, uint32_t>(a, b);
}

inline int64_t ulpDiffD(double a, double b)
{
    return ulpDiff<double, uint64_t>(a, b);
}

#ifdef GTEST_TEST
struct SpliceBundleFixture : ::testing::Test {
    BundleData bundle;
    a64x_splice_bundle &b = bundle.b;

    void openBundleFile(const char *path)
    {
        std::string err;
        ASSERT_TRUE(bundle.open(path, &err)) << err;
    }
};
#endif

}  // namespace switch_test

#endif
