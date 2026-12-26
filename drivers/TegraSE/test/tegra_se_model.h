// SPDX-License-Identifier: BSD-2-Clause-Patent
// TegraSE.cpp against a register model of both engines, for host tests. The model completes an operation inside the
// OPERATION write by calling the driver's filter, unless that engine is set to hang: then the operation never ends,
// and the memory its lists named is recorded, since a dead engine may still write it. Buffers from switch_dma_alloc
// get physical addresses below 4 GiB (ml_vtophys finds them); other memory is high, so it goes through a bounce buffer.
#pragma once
#include <gtest/gtest.h>

#include <future>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "tegra_se_crypto_ref.h"
#include "../TegraSE.cpp"
#include "../TegraSERsa.cpp"

namespace se_model {
constexpr uintptr_t kBase[kEngines] = {0x70012000, 0x70412000};
constexpr uint32_t kRsaConfigReg = 0x400;
constexpr uint32_t kRsaKeySizeReg = 0x404;
constexpr uint32_t kRsaExpSizeReg = 0x408;
constexpr uint32_t kRsaPerkeyReg = 0x40c;
constexpr uint32_t kRsaKeyAccessReg = 0x410;
constexpr uint32_t kRsaKeytableAddrReg = 0x420;
constexpr uint32_t kRsaKeytableDataReg = 0x424;
constexpr uint32_t kRsaOutputReg = 0x428;

struct Engine {
    std::map<uint32_t, uint32_t> regs;
    uint32_t security = kSoftNonsecure;
    unsigned started = 0;
    unsigned hangAt = 0;         // the operation (counted from 1) that never ends; 0: none by count
    uint32_t hangFromBytes = 0;  // the first operation whose input list is at least this long never ends; 0: none
    unsigned hung = 0;           // the operation that never ended
    unsigned startedAtHang[kEngines] = {};  // every engine's count when it did
    std::vector<uint32_t> crypto;
    unsigned errorAt = 0;         // the operation (counted from 1) that ends with an error interrupt
    unsigned busyAfterError = 0;  // STATUS reads that still show it busy after that error: writes still queued
    unsigned busyLeft = 0;
    bool listsDoNotTake = false;   // IN_LL reads back 0
    uint8_t fillOut = 0;           // if non-zero, overwrite output DMA buffers with this byte on completion
    bool fireLateInBlock = false;  // fire the interrupt inside thread_block right as THREAD_TIMED_OUT returns
    bool simulateSha512 = false;   // simulate FIPS 180-4 SHA-384/SHA-512 in HASH_RESULT
    unsigned sha512Ops = 0;
    uint32_t rsaPerkey = 0x3u;
    uint32_t rsaAccess[2] = {0x7u, 0x7u};
    uint32_t rsaKeyAddr = 0;
    uint32_t rsaKeyMod[2][64] = {};
    uint32_t rsaKeyExp[2][64] = {};
    uint32_t rsaOutput[64] = {};
    unsigned rsaModWrites = 0;
    unsigned rsaExpWrites = 0;
    unsigned rsaOps = 0;
    bool corruptRsaOut = false;
};

struct Mapping {
    uint8_t *va;
    uint32_t pa;
    size_t size;
};

struct Alias {
    uintptr_t va;
    uint32_t pa;
    size_t size;
};

struct Range {
    uint32_t pa, size;
};

Engine engines[kEngines];
std::vector<std::string> logged;
std::vector<std::string> carEvents;
std::vector<Mapping> mappings;
std::vector<Alias> aliases;
std::vector<Range> given;  // what a hung engine's lists named
unsigned reused;           // later lists or frees that touched `given`
uint32_t nextPa = 0x80000000;
IOService nubs[kEngines];
void (*longSleep)(unsigned ms);  // a debug seThread's 90 s and 300 s sleeps; null: they return at once
int lateBlockEngine = -1;

int engineAt(uintptr_t address)
{
    for (unsigned i = 0; i < kEngines; ++i) {
        if (address >= kBase[i] && address < kBase[i] + 0x2000)
            return static_cast<int>(i);
    }
    return -1;
}

uint8_t *bytesAt(uint32_t pa, uint32_t size)
{
    for (const Mapping &m : mappings) {
        if (pa >= m.pa && pa + size <= m.pa + m.size)
            return m.va + (pa - m.pa);
    }
    return nullptr;
}

const uint32_t *listAt(uint32_t pa)
{
    for (const Mapping &m : mappings) {
        if (pa >= m.pa && pa < m.pa + m.size)
            return reinterpret_cast<const uint32_t *>(m.va + (pa - m.pa));
    }
    return nullptr;
}

bool touchesGiven(uint32_t pa, uint32_t size)
{
    for (const Range &r : given) {
        if (pa < r.pa + r.size && r.pa < pa + size)
            return true;
    }
    return false;
}

// The {address, size} entries of the list at `pa` (none for 0).
std::vector<Range> entries(uint32_t pa)
{
    std::vector<Range> out;
    const uint32_t *list = pa ? listAt(pa) : nullptr;
    if (!list)
        return out;
    for (uint32_t i = 0; i <= list[0]; ++i)
        out.push_back({list[1 + 2 * i], list[2 + 2 * i]});
    return out;
}

uint32_t read(Engine &engine, uint32_t offset)
{
    switch (offset) {
    case SECURITY:
        return engine.security;
    case IN_LL:
        return engine.listsDoNotTake ? 0 : engine.regs[offset];
    case PERKEY:
        return 0x3ffe;
    case kRsaPerkeyReg:
        return engine.rsaPerkey;
    case kRsaKeyAccessReg:
        return engine.rsaAccess[0];
    case kRsaKeyAccessReg + 4:
        return engine.rsaAccess[1];
    case STATUS:
        if (engine.busyLeft) {
            --engine.busyLeft;
            return kStatusBusy;
        }
        return 0;
    case ERR_STATUS:
        return 0;
    default:
        break;
    }
    if (offset >= kRsaOutputReg && offset < kRsaOutputReg + 64u * 4u && ((offset - kRsaOutputReg) & 3u) == 0u)
        return engine.rsaOutput[(offset - kRsaOutputReg) / 4u];
    if (offset > KEY_ACCESS && offset <= KEY_ACCESS + 4 * kLastSlot)
        return 0xff;
    return engine.regs[offset];
}

bool runRsa(Engine &engine, const std::vector<Range> &inRanges, uint64_t inBytes)
{
    const uint32_t cfg = engine.regs[CONFIG];
    const uint32_t decAlg = (cfg >> 8) & 0xfu;
    const uint32_t dst = (cfg >> 2) & 0x7u;
    const uint32_t slot = (engine.regs[kRsaConfigReg] >> 24) & 1u;
    const uint32_t keySize = engine.regs[kRsaKeySizeReg];
    const uint32_t expWords = engine.regs[kRsaExpSizeReg];
    if (decAlg != 0u || dst != 4u || keySize > 3u || expWords == 0u || expWords > 64u)
        return false;
    if ((engine.rsaPerkey & (1u << slot)) == 0u || (engine.rsaAccess[slot] & 0x4u) == 0u)
        return false;
    const uint32_t modBytes = (keySize + 1u) * 64u;
    const uint32_t modWords = modBytes / 4u;
    if (inBytes != modBytes)
        return false;
    uint8_t inBuf[256] = {};
    size_t pos = 0;
    for (const Range &r : inRanges) {
        const uint8_t *src = bytesAt(r.pa, r.size);
        if (!src || pos + r.size > modBytes)
            return false;
        memcpy(inBuf + pos, src, r.size);
        pos += r.size;
    }
    uint32_t base[64] = {};
    for (unsigned i = 0; i < modWords; ++i) {
        base[i] = static_cast<uint32_t>(inBuf[4u * i + 0u]) | (static_cast<uint32_t>(inBuf[4u * i + 1u]) << 8) |
                  (static_cast<uint32_t>(inBuf[4u * i + 2u]) << 16) | (static_cast<uint32_t>(inBuf[4u * i + 3u]) << 24);
    }
    uint32_t result[64] = {};
    if (!se_ref::rsaModExpWords(result, base, engine.rsaKeyExp[slot], expWords, engine.rsaKeyMod[slot], modWords))
        return false;
    if (engine.corruptRsaOut)
        result[0] ^= 1u;
    memset(engine.rsaOutput, 0, sizeof engine.rsaOutput);
    memcpy(engine.rsaOutput, result, static_cast<size_t>(modWords) * sizeof(uint32_t));
    ++engine.rsaOps;
    return true;
}

void runSha512(Engine &engine, const std::vector<Range> &inRanges, uint64_t inBytes)
{
    const uint32_t encMode = (engine.regs[CONFIG] >> 24) & 0xffu;
    if (encMode != 6u && encMode != 7u)
        return;
    std::vector<uint8_t> inBuf(static_cast<size_t>(inBytes));
    size_t pos = 0;
    for (const Range &r : inRanges) {
        const uint8_t *src = bytesAt(r.pa, r.size);
        if (!src)
            return;
        memcpy(inBuf.data() + pos, src, r.size);
        pos += r.size;
    }
    uint64_t st[8] = {};
    if (engine.regs[SHA_CONFIG] & 1u) {
        se_ref::sha512OneShot(encMode == 6u, inBuf.data(), inBuf.size(), st);
    } else {
        for (unsigned i = 0; i < 8; ++i) {
            const uint32_t lo = engine.regs[HASH_RESULT + 8u * i];
            const uint32_t hi = engine.regs[HASH_RESULT + 8u * i + 4u];
            st[i] = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
        }
        se_ref::sha512Compress(st, inBuf.size() / 128u, inBuf.data());
    }
    for (unsigned i = 0; i < 8; ++i) {
        engine.regs[HASH_RESULT + 8u * i] = static_cast<uint32_t>(st[i]);
        engine.regs[HASH_RESULT + 8u * i + 4u] = static_cast<uint32_t>(st[i] >> 32);
    }
    ++engine.sha512Ops;
}

void start(unsigned index)
{
    Engine &engine = engines[index];
    ++engine.started;
    const std::vector<Range> inRanges = entries(engine.regs[IN_LL]);
    std::vector<Range> lists = inRanges;
    const std::vector<Range> out = entries(engine.regs[OUT_LL]);
    uint64_t inBytes = 0;
    for (const Range &r : lists)
        inBytes += r.size;
    lists.insert(lists.end(), out.begin(), out.end());
    for (const Range &r : lists)
        reused += touchesGiven(r.pa, r.size) ? 1u : 0u;
    const bool hang = engine.started == engine.hangAt || (engine.hangFromBytes && inBytes >= engine.hangFromBytes);
    if (hang && !engine.hung) {
        engine.hung = engine.started;
        for (unsigned i = 0; i < kEngines; ++i)
            engine.startedAtHang[i] = engines[i].started;
        given.insert(given.end(), lists.begin(), lists.end());
        return;
    }
    if (engine.fireLateInBlock) {
        engine.fireLateInBlock = false;
        engine.regs[INT_STATUS] |= kIntDone;
        lateBlockEngine = static_cast<int>(index);
        return;
    }
    if (engine.started == engine.errorAt) {
        engine.regs[INT_STATUS] |= kIntError;
        engine.busyLeft = engine.busyAfterError;
    } else {
        const uint32_t encAlg = (engine.regs[CONFIG] >> 12) & 0xfu;
        bool ok = true;
        if (encAlg == 4u) {
            ok = runRsa(engine, inRanges, inBytes);
        } else if (encAlg == 3u && engine.simulateSha512) {
            runSha512(engine, inRanges, inBytes);
        } else if (engine.fillOut) {
            for (const Range &r : out) {
                if (uint8_t *dst = bytesAt(r.pa, r.size))
                    memset(dst, engine.fillOut, r.size);
            }
        }
        engine.regs[INT_STATUS] |= ok ? kIntDone : kIntError;
    }
    gEngines[index].nub->fire();
}

void write(unsigned index, uint32_t offset, uint32_t value)
{
    Engine &engine = engines[index];
    if (offset == INT_STATUS) {
        engine.regs[INT_STATUS] &= ~value;
        return;
    }
    if (offset == kRsaKeytableAddrReg) {
        engine.rsaKeyAddr = value;
        engine.regs[offset] = value;
        return;
    }
    if (offset == kRsaKeytableDataReg) {
        const uint32_t word = engine.rsaKeyAddr & 0x3fu;
        const bool isMod = ((engine.rsaKeyAddr >> 6) & 1u) != 0u;
        const uint32_t slot = (engine.rsaKeyAddr >> 7) & 1u;
        const uint32_t inputMode = (engine.rsaKeyAddr >> 8) & 1u;
        if (inputMode == 0u && (engine.rsaPerkey & (1u << slot)) != 0u && (engine.rsaAccess[slot] & 0x2u) != 0u) {
            if (isMod) {
                engine.rsaKeyMod[slot][word] = value;
                ++engine.rsaModWrites;
            } else {
                engine.rsaKeyExp[slot][word] = value;
                ++engine.rsaExpWrites;
            }
        }
        engine.regs[offset] = value;
        return;
    }
    if (offset == CRYPTO_CONFIG)
        engine.crypto.push_back(value);
    if (offset == OPERATION && (value & 1u)) {
        start(index);
        return;
    }
    engine.regs[offset] = value;
}

// Runs `body` on a thread of its own, as seThread runs; false if it was still running after 5 s.
template <class Body> bool finishes(Body body)
{
    std::promise<void> done;
    auto finished = done.get_future();
    std::thread worker([&] {
        body();
        done.set_value();
    });
    const bool ended = finished.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!ended) {
        gSleeping = true;
        if (IOLock *q = __atomic_load_n(&gQueue, __ATOMIC_ACQUIRE)) {
            IOLockLock(q);
            IOLockWakeup(q, &gQueueEvent, false);
            IOLockUnlock(q);
        }
    }
    worker.join();
    return ended;
}

std::string log()
{
    std::string all;
    for (const auto &line : logged)
        all += line;
    return all;
}

size_t count(const std::string &text)
{
    size_t n = 0;
    for (const auto &line : logged)
        n += line.find(text) != std::string::npos ? 1 : 0;
    return n;
}
}  // namespace se_model

// TegraSESmmu.cpp's, which the model does not build: the engines' memory clients untranslated, as at reset.
unsigned gSmmuAttached[kEngines];  // attaches asked for, per engine
unsigned gSmmuOwnedAdded[kEngines];

tegra_se_smmu_attach_result tegra_se_smmu_attach(unsigned engine, const switch_dma_buffer *const *, unsigned,
                                                 char *line, size_t size)
{
    ++gSmmuAttached[engine];
    snprintf(line, size, "no SMMU in the register model");
    return TEGRA_SE_SMMU_UNTRANSLATED;
}

bool tegra_se_smmu_add_owned(unsigned engine, const switch_dma_buffer *)
{
    if (engine < kEngines)
        ++gSmmuOwnedAdded[engine];
    return true;
}

// Holds taken less holds released, per engine (an operation's lists are counted once each way), and releases made
// while the engine still showed busy.
int gSmmuHolds[kEngines];
unsigned gReleasedBusy;

bool tegra_se_smmu_hold_lists(unsigned engine, const uint32_t *a, const uint32_t *b)
{
    if (a)
        ++gSmmuHolds[engine];
    if (b)
        ++gSmmuHolds[engine];
    return true;
}

void tegra_se_smmu_release_lists(unsigned engine, const uint32_t *a, const uint32_t *b)
{
    if (b) {
        --gSmmuHolds[engine];
        gReleasedBusy += se_model::engines[engine].busyLeft != 0 ? 1u : 0u;
    }
    if (a) {
        --gSmmuHolds[engine];
        gReleasedBusy += se_model::engines[engine].busyLeft != 0 ? 1u : 0u;
    }
}

bool tegra_se_smmu_hold(unsigned engine, const uint32_t *list)
{
    return tegra_se_smmu_hold_lists(engine, list, nullptr);
}

void tegra_se_smmu_release(unsigned engine, const uint32_t *list)
{
    tegra_se_smmu_release_lists(engine, list, nullptr);
}

extern "C" {
uint32_t switch_mmio_model_read32(uintptr_t address)
{
    const int index = se_model::engineAt(address);
    return index < 0 ? 0 : se_model::read(se_model::engines[index], static_cast<uint32_t>(address & 0x1fff));
}

void switch_mmio_model_write32(uintptr_t address, uint32_t value)
{
    const int index = se_model::engineAt(address);
    if (index >= 0)
        se_model::write(static_cast<unsigned>(index), static_cast<uint32_t>(address & 0x1fff), value);
}

uintptr_t ml_io_map(uintptr_t pa, uintptr_t)
{
    return pa;
}

boolean_t ml_at_interrupt_context(void)
{
    return 0;
}

boolean_t ml_get_interrupts_enabled(void)
{
    return 1;
}

vm_offset_t ml_vtophys(vm_offset_t va)
{
    for (const se_model::Alias &a : se_model::aliases) {
        if (va >= a.va && va < a.va + a.size)
            return a.pa + (va - a.va);
    }
    for (const se_model::Mapping &m : se_model::mappings) {
        const auto base = reinterpret_cast<vm_offset_t>(m.va);
        if (va >= base && va < base + m.size)
            return m.pa + (va - base);
    }
    return va;
}

int get_preemption_level(void)
{
    return 0;
}

int write_random(void *, u_int)
{
    return 0;
}

kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *)
{
    return KERN_FAILURE;
}

void thread_deallocate(thread_t)
{}

int (*volatile switch_digest_compress_hook)(const struct ccdigest_info *, ccdigest_state_t, size_t, const void *);
const struct ccdigest_info *switch_digest_originals[4];

bool switch_car_clock_enabled(unsigned)
{
    return true;
}

void switch_car_clock_enable(unsigned clk)
{
    se_model::carEvents.push_back("enable:" + std::to_string(clk));
}

bool switch_car_reset_asserted(unsigned)
{
    return false;
}

void switch_car_reset_deassert(unsigned clk)
{
    se_model::carEvents.push_back("deassert:" + std::to_string(clk));
}

uint32_t switch_car_read(uint32_t)
{
    return 0x100;
}

void switch_car_write(uint32_t reg, uint32_t)
{
    se_model::carEvents.push_back("write:" + std::to_string(reg));
}

void switch_refusal(const char *, const char *, const char *, ...)
{}
}

namespace {
thread_local int tSelf;
thread_local event_t tWaitingOn;
thread_local bool tWoken;
}  // namespace

thread_t current_thread()
{
    return reinterpret_cast<thread_t>(&tSelf);
}

void thread_terminate(thread_t)
{}

wait_result_t assert_wait_deadline(event_t event, wait_interrupt_t, uint64_t)
{
    tWaitingOn = event;
    tWoken = false;
    return THREAD_AWAKENED;
}

void thread_wakeup(event_t event)
{
    tWoken = tWoken || event == tWaitingOn;
}

wait_result_t thread_block(thread_continue_t)
{
    if (se_model::lateBlockEngine >= 0) {
        const int idx = se_model::lateBlockEngine;
        se_model::lateBlockEngine = -1;
        gEngines[idx].nub->fire();
        tWaitingOn = nullptr;
        tWoken = false;
        return THREAD_TIMED_OUT;
    }
    const bool woken = tWoken;
    tWaitingOn = nullptr;
    tWoken = false;
    return woken ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}

// Exits 3 after the panic line, which a fresh-process test can expect.
void panic(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("panic: ", stderr);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    fflush(stderr);
    std::_Exit(3);
}

void IOLog(const char *format, ...)
{
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    se_model::logged.emplace_back(line);
}

void IOSleep(unsigned ms)
{
    if (ms >= 90000) {
        if (se_model::longSleep)
            se_model::longSleep(ms);
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

IOService *switch_interrupt_nub(uint32_t intid, bool)
{
    return &se_model::nubs[intid == gEngines[1].intid ? 1 : 0];
}

uint32_t switch_interrupt_count(uint32_t)
{
    return 0;
}

void switch_interrupt_describe(uint32_t intid, char *buffer, size_t size)
{
    snprintf(buffer, size, "INTID %u", intid);
}

bool switch_dma_alloc(switch_dma_buffer *out, size_t size, uint64_t, IOOptionBits)
{
    const size_t rounded = (size + 4095) & ~static_cast<size_t>(4095);
    *out = {};
    out->va = static_cast<uint8_t *>(aligned_alloc(4096, rounded));
    if (!out->va)
        return false;
    memset(out->va, 0, rounded);
    out->pa = se_model::nextPa;
    out->size = size;
    se_model::mappings.push_back({out->va, se_model::nextPa, rounded});
    se_model::nextPa += static_cast<uint32_t>(rounded);
    return true;
}

void switch_dma_free(switch_dma_buffer *buffer)
{
    for (auto m = se_model::mappings.begin(); m != se_model::mappings.end(); ++m) {
        if (m->va != buffer->va)
            continue;
        se_model::reused += se_model::touchesGiven(m->pa, static_cast<uint32_t>(m->size)) ? 1u : 0u;
        se_model::mappings.erase(m);
        break;
    }
    free(buffer->va);
    *buffer = {};
}
