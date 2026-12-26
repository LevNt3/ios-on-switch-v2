// SPDX-License-Identifier: GPL-2.0-only
#ifndef SWITCH_A64LIFT_JIT_H
#define SWITCH_A64LIFT_JIT_H

#include <libkern/OSCacheControl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sys/mman.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

extern "C" {
#include "translate/arm64e/a64x/a64x.h"
#include "translate/arm64e/lift/lift_spec.h"
#include "translate/arm64e/macho/splice.h"
#include "translate/arm64e/opt/a64opt.h"
}

namespace a64lift_test {

inline uint32_t readU32(const uint8_t *p)
{
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

inline void writeU32(uint8_t *p, uint32_t v)
{
    memcpy(p, &v, sizeof(v));
}

inline float f16ToF32(uint16_t h)
{
    _Float16 v;
    memcpy(&v, &h, sizeof(v));
    return static_cast<float>(v);
}

inline int64_t ulpDiffF16(uint16_t a, uint16_t b)
{
    float fa = f16ToF32(a), fb = f16ToF32(b);
    if (std::isnan(fa) && std::isnan(fb)) {
        return 0;
    }
    if (std::isinf(fa) && std::isinf(fb) && ((a >> 15) == (b >> 15))) {
        return 0;
    }
    if (!std::isfinite(fa) || !std::isfinite(fb)) {
        return INT64_MAX;
    }
    if ((a & 0x7FFFu) == 0 && (b & 0x7FFFu) == 0) {
        return 0;
    }
    int64_t ia = (a & 0x8000u) ? -static_cast<int64_t>(a & 0x7FFFu) : static_cast<int64_t>(a);
    int64_t ib = (b & 0x8000u) ? -static_cast<int64_t>(b & 0x7FFFu) : static_cast<int64_t>(b);
    return ia > ib ? ia - ib : ib - ia;
}

inline uint16_t randHalf(uint64_t &rng, bool allow_special)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    uint32_t sel = static_cast<uint32_t>(rng & 0xFFu);
    if (allow_special && sel < 16u) {
        static constexpr uint16_t kSpec[16] = {
            0x0000, 0x8000, 0x3C00, 0xBC00, 0x3800, 0xB800, 0x4000, 0xC000,
            0x0001, 0x8001, 0x03FF, 0x7BFF, 0xFBFF, 0x7C00, 0xFC00, 0x7E00,
        };
        return kSpec[sel];
    }
    if (allow_special && sel < 40u) {
        return static_cast<uint16_t>((rng >> 8) & 0xFFFFu);
    }
    int exp = 10 + static_cast<int>((rng >> 8) % 9u);
    uint16_t frac = static_cast<uint16_t>((rng >> 16) & 0x3FFu);
    uint16_t sign = static_cast<uint16_t>(((rng >> 26) & 1u) << 15);
    return static_cast<uint16_t>(sign | (exp << 10) | frac);
}

inline float randFloat(uint64_t &rng, float lo, float hi)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    double u = static_cast<double>(rng & 0xFFFFFFu) / static_cast<double>(0x1000000u);
    return static_cast<float>(lo + u * (hi - lo));
}

inline uint32_t encodeAdrp(uint32_t orig_w, uint64_t pc, uint64_t target_page)
{
    int64_t pages = (static_cast<int64_t>(target_page & ~0xFFFull) - static_cast<int64_t>(pc & ~0xFFFull)) >> 12;
    uint32_t imm = static_cast<uint32_t>(pages) & 0x1FFFFFu;
    return (orig_w & ~0x60FFFFE0u) | ((imm & 3u) << 29) | ((imm >> 2) << 5);
}

inline bool alwaysCode(void *ctx, uint64_t va)
{
    (void)ctx;
    (void)va;
    return true;
}

struct LoadedBundle {
    std::vector<uint8_t> raw;
    a64x_splice_bundle b{};

    struct UnitMem {
        uint8_t *mem = nullptr;
        size_t size = 0;
    };

    std::vector<UnitMem> units;

    ~LoadedBundle()
    {
        for (auto &u : units) {
            if (u.mem) {
                munmap(u.mem, u.size);
            }
        }
    }

    bool open(const char *path)
    {
        std::ifstream f(path, std::ios::binary);
        raw.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (raw.size() <= sizeof(a64x_splice_hdr)) {
            return false;
        }
        char err[256] = {};
        if (a64x_splice_open(raw.data(), raw.size(), &b, err, sizeof(err)) != 0) {
            fprintf(stderr, "a64x_splice_open: %s\n", err);
            return false;
        }
        units.resize(b.nunits);
        for (uint32_t ui = 0; ui < b.nunits; ui++) {
            const a64x_splice_unit &u = b.units[ui];
            if (u.nimports != 0) {
                return false;
            }
            size_t map_sz = (u.total_size + 16383u) & ~16383u;
            void *p =
                mmap(nullptr, map_sz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
            if (p == MAP_FAILED) {
                return false;
            }
            uint8_t *mem = static_cast<uint8_t *>(p);
            units[ui] = {mem, map_sz};
            pthread_jit_write_protect_np(0);
            memcpy(mem, b.code + u.code_off, u.total_size);
            const uint64_t base = reinterpret_cast<uint64_t>(mem);
            for (uint32_t ri = 0; ri < u.nrelocs; ri++) {
                const a64x_splice_reloc &r = b.relocs[u.first_reloc + ri];
                uint32_t orig = readU32(mem + r.insn_off), out = 0;
                bool ok = false;
                if (r.kind == A64X_SPLICE_RELOC_PAGE21) {
                    ok = a64x_splice_patch_adrp(orig, base + r.insn_off, base + r.target_off, &out);
                } else if (r.kind == A64X_SPLICE_RELOC_PAGEOFF12) {
                    ok = a64x_splice_patch_pageoff12(orig, base + r.target_off, &out);
                } else if (r.kind == A64X_SPLICE_RELOC_ADR21) {
                    ok = a64x_splice_patch_adr(orig, base + r.insn_off, base + r.target_off, &out);
                }
                if (!ok) {
                    pthread_jit_write_protect_np(1);
                    return false;
                }
                writeU32(mem + r.insn_off, out);
            }
            sys_icache_invalidate(mem, map_sz);
            pthread_jit_write_protect_np(1);
        }
        return true;
    }

    bool findEntry(uint64_t target_va, void **fn_out, uint32_t *words_out) const
    {
        for (uint32_t ui = 0; ui < b.nunits; ui++) {
            const a64x_splice_unit &u = b.units[ui];
            for (uint32_t ei = 0; ei < u.nentries; ei++) {
                const a64x_splice_entry &e = b.entries[u.first_entry + ei];
                if (e.target_va == target_va) {
                    uint32_t next_off = u.text_size;
                    for (uint32_t ej = 0; ej < u.nentries; ej++) {
                        uint32_t co = b.entries[u.first_entry + ej].code_off;
                        if (co > e.code_off && co < next_off) {
                            next_off = co;
                        }
                    }
                    while (next_off > e.code_off + 4) {
                        uint32_t w = readU32(b.code + u.code_off + next_off - 4);
                        if (w == 0 || w == 0xD503201Fu) {
                            next_off -= 4;
                        } else {
                            break;
                        }
                    }
                    *fn_out = units[ui].mem + e.code_off;
                    *words_out = (next_off - e.code_off) / 4;
                    return true;
                }
            }
        }
        return false;
    }
};

struct VariantSet {
    uint8_t *arena = nullptr;
    size_t arena_size = 0;
    void *native_fn = nullptr;
    void *a64x_fn = nullptr;
    void *opt_fn = nullptr;
    void *lifted_fn = nullptr;
    uint32_t orig_words = 0;
    uint32_t fp16_ops = 0;
    uint32_t a64x_stubs = 0;
    uint32_t a64x_words = 0;
    uint32_t opt_words = 0;
    uint32_t lift_words = 0;
    bool opt_ok = false;

    ~VariantSet()
    {
        if (arena) {
            munmap(arena, arena_size);
        }
    }

    bool build(const a64lift_spec &sp, const LoadedBundle &bundle)
    {
        if (!bundle.findEntry(sp.va, &lifted_fn, &lift_words)) {
            return false;
        }
        orig_words = sp.nwords;

        // Arena layout (4 KiB pages; 16 KiB-aligned total):
        //   0x00000: native ARM64e reference (PAC rewritten to ARMv8.0, FP16 kept native)
        //   0x04000: baseline a64x translated code
        //   0x08000: baseline a64x stubs
        //   0x14000: Phase 2 a64opt code
        //   0x20000+: rodata pages (1 page per unique DSC 4 KiB page)
        std::map<uint64_t, uint32_t> page_to_slot;
        for (uint32_t i = 0; i < sp.nrodata; i++) {
            uint64_t pg = sp.rodata[i].va & ~0xFFFull;
            if (!page_to_slot.count(pg)) {
                uint32_t slot = static_cast<uint32_t>(page_to_slot.size());
                page_to_slot[pg] = slot;
            }
        }
        arena_size = ((0x20000u + 0x1000u * (page_to_slot.size() + 1u)) + 16383u) & ~16383u;
        void *p =
            mmap(nullptr, arena_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
        if (p == MAP_FAILED) {
            return false;
        }
        arena = static_cast<uint8_t *>(p);
        const uint64_t base = reinterpret_cast<uint64_t>(arena);

        auto patchAdrps = [&](uint32_t *words, uint32_t nw, uint64_t orig_va, uint64_t run_va) {
            for (uint32_t i = 0; i < nw; i++) {
                uint32_t w = words[i];
                if ((w & 0x9F000000u) == 0x90000000u) {
                    int64_t pages = (static_cast<int32_t>(((w >> 5) & 0x7FFFFu) << 13) >> 13) * 4 +
                                    static_cast<int64_t>((w >> 29) & 3u);
                    uint64_t orig_pc = orig_va + 4ull * i;
                    uint64_t orig_pg = (orig_pc & ~0xFFFull) + static_cast<uint64_t>(pages << 12);
                    auto it = page_to_slot.find(orig_pg);
                    if (it != page_to_slot.end()) {
                        uint64_t new_pg = base + 0x20000ull + 0x1000ull * it->second;
                        words[i] = encodeAdrp(w, run_va + 4ull * i, new_pg);
                    }
                }
            }
        };

        std::vector<uint32_t> nat(sp.words, sp.words + sp.nwords);
        for (uint32_t i = 0; i < sp.nwords; i++) {
            enum a64x_class cl = a64x_classify(nat[i]);
            if (cl == A64X_FP16) {
                fp16_ops++;
            }
            if (a64x_class_is_pac(cl)) {
                uint32_t rw = 0;
                if (a64x_rewrite1(nat[i], &rw)) {
                    nat[i] = rw;
                }
            }
        }
        patchAdrps(nat.data(), sp.nwords, sp.va, base + 0x00000ull);

        std::vector<uint32_t> a64x_code(sp.nwords);
        std::vector<uint32_t> a64x_stub_buf(12288, 0);
        std::vector<uint8_t> walk_mem(A64X_WALK_BYTES(sp.nwords), 0);
        a64x_walk walk = a64x_walk_in(walk_mem.data(), sp.nwords);
        a64x_code_map cm = {nullptr, alwaysCode, 0, nullptr};
        a64x_stub_region sr = {base + 0x08000ull, a64x_stub_buf.data(), static_cast<uint32_t>(a64x_stub_buf.size()), 0,
                               &walk};
        a64x_stats st{};
        uint32_t stub_w =
            a64x_translate_page(sp.words, a64x_code.data(), sp.nwords, base + 0x04000ull, &cm, &sr, 0, &st);
        patchAdrps(a64x_code.data(), sp.nwords, sp.va, base + 0x04000ull);
        a64x_words = sp.nwords + stub_w;
        for (int cl = 0; cl < A64X_NCLASSES; cl++) {
            a64x_stubs += static_cast<uint32_t>(st.stubs[cl]);
        }

        // For a64opt, pre-relocate ADRP into local base+0x00000 space so a64opt's own ADRP relocator targets arena rodata!
        std::vector<uint32_t> opt_in_words(sp.words, sp.words + sp.nwords);
        patchAdrps(opt_in_words.data(), sp.nwords, sp.va, base + 0x00000ull);
        a64opt_fn_in opt_in = {
            .words = opt_in_words.data(),
            .nwords = sp.nwords,
            .orig_va = base + 0x00000ull,
            .clone_va = base + 0x14000ull,
            .allow_calls = false,
            .enable_fp16_loop = true,
            .enable_cold_split = true,
            .enable_tiny_inline = false,
            .allow_layout_only = false,
            .lookup_callee = nullptr,
            .lookup_ctx = nullptr,
        };
        a64opt_fn_out opt_out{};
        opt_ok = (a64opt_optimize_fn(&opt_in, &opt_out) == A64OPT_OK);
        opt_words = opt_ok ? opt_out.nwords : a64x_words;

        pthread_jit_write_protect_np(0);
        memcpy(arena + 0x00000u, nat.data(), nat.size() * 4);
        memcpy(arena + 0x04000u, a64x_code.data(), a64x_code.size() * 4);
        memcpy(arena + 0x08000u, a64x_stub_buf.data(), stub_w * 4);
        if (opt_ok) {
            memcpy(arena + 0x14000u, opt_out.words, opt_out.nwords * 4);
        }
        for (uint32_t i = 0; i < sp.nrodata; i++) {
            uint64_t pg = sp.rodata[i].va & ~0xFFFull;
            uint32_t off = static_cast<uint32_t>(sp.rodata[i].va & 0xFFFu);
            memcpy(arena + 0x20000u + 0x1000u * page_to_slot[pg] + off, sp.rodata[i].bytes, sp.rodata[i].size);
        }
        sys_icache_invalidate(arena, arena_size);
        pthread_jit_write_protect_np(1);

        if (opt_ok) {
            a64opt_fn_out_free(&opt_out);
        }

        native_fn = arena + 0x00000u;
        a64x_fn = arena + 0x04000u;
        opt_fn = opt_ok ? (arena + 0x14000u) : a64x_fn;
        return true;
    }
};

template <typename Call> double benchNsPerCall(Call &&fn, int iters, int trials = 7)
{
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    fn();
    std::vector<double> samples;
    samples.reserve(static_cast<size_t>(trials));
    for (int t = 0; t < trials; t++) {
        uint64_t t0 = mach_absolute_time();
        for (int i = 0; i < iters; i++) {
            fn();
            asm volatile("" : : : "memory");
        }
        uint64_t t1 = mach_absolute_time();
        double ns = static_cast<double>(t1 - t0) * static_cast<double>(tb.numer) / static_cast<double>(tb.denom);
        samples.push_back(ns / static_cast<double>(iters));
    }
    std::sort(samples.begin(), samples.end());
    return samples[samples.size() / 2];
}

struct BenchTriple {
    double a64x_ns;
    double opt_ns;
    double lift_ns;
};

template <typename CallA, typename CallB, typename CallC>
BenchTriple bench3NsPerCall(CallA &&fn_a, CallB &&fn_b, CallC &&fn_c, int iters, int trials = 9)
{
    mach_timebase_info_data_t tb{};
    mach_timebase_info(&tb);
    fn_a();
    fn_b();
    fn_c();
    std::vector<double> sa, sb, sc;
    sa.reserve(static_cast<size_t>(trials));
    sb.reserve(static_cast<size_t>(trials));
    sc.reserve(static_cast<size_t>(trials));
    auto measure = [&](auto &&fn) {
        uint64_t t0 = mach_absolute_time();
        for (int i = 0; i < iters; i++) {
            fn();
            asm volatile("" : : : "memory");
        }
        uint64_t t1 = mach_absolute_time();
        double ns = static_cast<double>(t1 - t0) * static_cast<double>(tb.numer) / static_cast<double>(tb.denom);
        return ns / static_cast<double>(iters);
    };
    for (int t = 0; t < trials; t++) {
        sa.push_back(measure(fn_a));
        sb.push_back(measure(fn_b));
        sc.push_back(measure(fn_c));
    }
    std::sort(sa.begin(), sa.end());
    std::sort(sb.begin(), sb.end());
    std::sort(sc.begin(), sc.end());
    return {sa[sa.size() / 2], sb[sb.size() / 2], sc[sc.size() / 2]};
}

}  // namespace a64lift_test

#endif /* SWITCH_A64LIFT_JIT_H */
