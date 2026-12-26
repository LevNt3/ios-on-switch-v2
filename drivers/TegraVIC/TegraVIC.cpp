// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tegra210 VIC (Video Image Compositor 4.0, a falcon behind host1x): bring-up, its SMMU domain, the job engine and
// sleep. tegra_vic_probe() runs the whole bring-up by default on its own thread:
//   V0  host1x is up, and VIC's kernel buffers are allocated: the firmware image, an arena for the configuration slot
//       and the filter structure, and the SMMU page directory with its page tables
//   V1  VIC's SMMU domain (ASID 127 for the "vic" swgroup: the kernel buffers 1:1, two empty surface windows), power
//       partition 23, clock (c2bus: PLLC2 at L4T's 637 mV point, else PLLP 408 MHz), reset, the VIC MBIST
//       workaround, falcon firmware loaded and started
//   V2  proof of life through host1x channel 0 in VIC's class: an IMMEDIATE syncpoint increment (the engine's host
//       interface), then the firmware's FCE microcode size and offset and an OP_DONE increment (the falcon), each
//       completed by interrupt
//   V3  the AppleM2ScalerCSCDriver service and its IOSurfaceAcceleratorClient published (TegraVICUserClient.cpp)
// One line per stage ("TegraVIC: V1 ok ..."), or the failing stage's FAIL line and nothing after it. Until V3
// publishes, every failure is that one line: the swgroup goes back to bypass, the engine back to reset with its clock
// off, and nothing is published (Core Animation has no IOSurfaceAccelerator, as before this driver). No job runs
// before V3. From then a job past its bound is cancelled with one line and fails (a display frame it converts is not
// shown), the engine reset and its falcon rebooted, and the next job runs (TegraVICCancel.cpp); a lost syncpoint
// interrupt panics in TegraHost1x. What the engine does with each configuration is kTegraVICTraits
// (TegraVICConfig.h), measured on the unit by a boot self-test that came out the same on every logged boot.
//
// Why the SMMU: the scaler's operands are other processes' IOSurfaces (scattered pages, half of the Switch's RAM above
// the 32-bit boundary), and VIC has no scatter-gather. Each job maps its two surfaces page by page into two windows of
// VIC's address space; everything else in the windows is unmapped, so the SMMU itself keeps the engine inside the job's
// surfaces, behind the checker (TegraVICConfig.h) that keeps every programmed access inside them. switchroot's bl31
// (tegra_memctrl_setup) turns the SMMU on with every client's translation bit set and every swgroup in bypass; the
// global enable is secure-only and reads back as garbage from here; on every logged boot (31) a fill whose page table
// entry sent it to another page landed in that page, not at the bus address.
//
// Firmware: linux-firmware's nvidia/tegra210/vic04_ucode.bin (firmware/SOURCE), booted non-securely as Linux drm/tegra
// vic.c does; its FCE microcode is handed over with two methods (VIC_SET_FCE_UCODE_SIZE/OFFSET), as vic_boot does for
// this firmware generation.
//
// Sources (Linux's drivers are GPL-2.0-only and hekate's GPL-2.0, so this follows them without copying):
//   tegra210.dtsi vic@54340000 (0x40000; clock and reset TEGRA210_CLK_VIC03 178 = CAR X bank bit 18, power domain VIC),
//   include/soc/tegra/pmc.h TEGRA_POWERGATE_VIC 23 (hekate POWER_RAIL_VIC 23), L4T r32.7.4 powergate-t21x.c
//   (partition 23, its MC client flush and release, the MBIST workaround on T210 before B01 only) through
//   SwitchEnginePower.h, clk-tegra-periph.c "vic03"
//   (CLK_SOURCE_VIC03 0x678, mux pllc/pllp/...: PLLP is code 2; hekate _clock_vic: PLLP, divider 0, 408 MHz),
//   clk-tegra210.c tegra210_vic_mbist_war (LVL2_CLK_GATE_OVRE bit 5, THI SLCG_OVERRIDE_LOW 0x8c bits 0, 7:2, 24),
//   drm/tegra/vic.c vic_boot (NV_PVIC_MISC_PRI_VIC_CG 0x16d0, FCE header/data at firmware words 6/7, size at +8),
//   drm/tegra/falcon.c falcon_boot (shared with TegraNVDEC/TegraNVENC), memory/tegra/tegra210.c (swgroup "vic" ASID
//   register 0x284, clients vicsrd/vicswr translation bits 0x234 bits 12/13, MC hot reset VIC 0x200 bit 18),
//   iommu/tegra-smmu.c (PTB_ASID 0x1c, PTB_DATA 0x20, TLB_FLUSH 0x30, PTC_FLUSH 0x34, PDE/PTE: PFN | R 31 | W 30 |
//   NS 29, NEXT 28 in a PDE; 1024 x 4 MiB directory entries, 1024 x 4 KiB table entries), switch-atf memctrl_v1.c.
// Waits on hardware sequencing with no interrupt of its own (partition status, IMEM/DMEM scrub, the falcon's DMA
// queue) are bounded reads, as in TegraNVDEC/TegraNVENC; every completion of work is a host1x syncpoint interrupt.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <string.h>
#include "../TegraHost1x/TegraHost1x.h"
#include "../TegraSMMU/TegraSMMU.h"
#include "../TegraSMMU/TegraSMMUDomain.h"
#include "../TegraSMMU/TegraSMMUPublish.h"
#include "../TegraSMMU/TegraSMMUSpace.h"
#include "TegraVIC.h"
#include "TegraVICEngine.h"
#include "SwitchVICJobs.h"
#include "SwitchVICKernelTest.h"
#include "SwitchVICMapping.h"
#include "../../kits/SwitchCAR/SwitchCAR.h"
#include "../../kits/SwitchCAR/SwitchEngineClock.h"
#include "../../kits/SwitchCAR/SwitchPMC.h"
#include "../../kits/SwitchDMA/SwitchDMABuffer.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchDMA/SwitchHwPage.h"
#include "../../kits/SwitchEngineGate/SwitchEngineGateKernel.h"
#include "../../kits/SwitchEngineGate/SwitchEnginePower.h"
#include "../../kits/SwitchFalcon/SwitchFalcon.h"
#include "../../kits/SwitchFalcon/SwitchFalconInterrupt.h"
#include "../../kits/SwitchMath/SwitchMath.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchTime/SwitchTime.h"

extern "C" {
extern const uint8_t tegra_vic_fw_start[] __asm__("_tegra_vic_fw_start");
extern const uint8_t tegra_vic_fw_end[] __asm__("_tegra_vic_fw_end");
}

namespace {
constexpr uint64_t kVicPA = 0x54340000, kVicSize = 0x40000;
constexpr uint32_t kClass = TEGRA_HOST1X_CLASS_VIC;
constexpr uint32_t kThiMethod0 = 0x40;  // THI METHOD0 (offset) then METHOD1 (data)
constexpr uint64_t kMcPA = 0x70019000;
constexpr uint32_t kPartition = 23;  // TEGRA_POWERGATE_VIC
constexpr unsigned kClock = 178;     // TEGRA210_CLK_VIC03: CAR bank X bit 18, also its reset
constexpr uint64_t kArenaBytes = kSwitchVICConfigBytes + 0x3000 + SWITCH_HW_PAGE_SIZE;
constexpr uint32_t kAsid = TEGRA_SMMU_ASID_VIC;

enum : uint32_t {  // clock and reset controller
    CLK_OUT_ENB_X = 0x280,
    RST_DEVICES_X = 0x28c,
    LVL2_CLK_GATE_OVRE = 0x554,
    CLK_SOURCE_VIC = 0x678,
    OVRE_VIC_MBIST = 1u << 5,
    VIC_DIV_1 = 0,
};

enum : uint32_t {
    PWRGATE_TOGGLE = 0x30,
    PWRGATE_STATUS = 0x38,
};

enum : uint32_t {  // the SMMU's own registers are TegraSMMU.h's
    MC_HOTRESET_CTRL = 0x200,
    MC_HOTRESET_STATUS = 0x204,
    MC_HOTRESET_VIC = 1u << 18,
    TRANSLATION_VIC = (1u << 12) | (1u << 13),  // vicsrd, vicswr in TRANSLATION_ENABLE_3
};

enum : uint32_t {  // VIC private registers
    THI_SLCG_OVERRIDE_LOW = 0x8c,
    SLCG_MBIST = (1u << 0) | (0x3fu << 2) | (1u << 24),
    MISC_PRI_VIC_CG = 0x16d0,
    VIC_CG_BOOT = 4u | (1u << 6) | (4u << 16),  // CG_IDLE_CG_DLY_CNT(4) | CG_IDLE_CG_EN | CG_WAKEUP_DLY_CNT(4)
};

// The firmware image (kits/SwitchFalcon) and VIC's FCE microcode inside it (drm/tegra/vic.h).
switch_falcon_image gImage;
uint32_t gFceSize;

volatile uint8_t *gVic, *gMc;
switch_dma_buffer gFirmwareDma, gArenaDma, gTablesDma;
TegraVICBuffer gFirmware, gArena, gTables;
uint64_t gArenaUsed;
char gLine[256];

// SMMU domain: one page directory, the identity tables of the kernel buffers and the windows' tables.
constexpr uint32_t kWindowTables = static_cast<uint32_t>(kTegraVICWindowBytes >> 22);  // 4 MiB per table
constexpr uint32_t kIdentityTables = 4;  // the arena and the firmware: at most two 4 MiB sections each
constexpr uint64_t kMappingBase = 0x40000000, kMappingBytes = 1ULL << 30;
constexpr uint32_t kTables = 1 + TEGRA_VIC_WINDOWS * kWindowTables + kIdentityTables + (kMappingBytes >> 22);
TegraSMMUDomain gDomain;  // directory = page 0, the windows' tables pages 1.., then the identity tables
TegraSMMUSpace gMappingSpace;
uint32_t gMappingBitmap[TegraSMMUSpace::bitmapWords(kMappingBytes)];
IOLock *gMappingLock;
// VIC's surface cache fetches a pitch-linear surface in 64-byte x 4-row units and its 2-tap filter reads a row below a
// scaled source's last, so a job can read up to four rows past a surface's last byte (probe-v1: MC SMMU fault type 6,
// client 0x6c vicsrd, at 0x4001d400 and 0x4005d400, 0xd400 into mappings of at most 13 pages). Every mapping ends in
// read-only views of one zero page covering four rows of VIC's widest row (16384 elements of 4 bytes).
constexpr uint32_t kTailPages = 4 * 16384 * 4 / SWITCH_HW_PAGE_SIZE;
TegraVICBuffer gTailPage;
uint64_t gTailPages[kTailPages];

SwitchEngineGate<SwitchEngineGateKernel> gGate;
IOLock *gPowerLock;             // the gate's, which the cancellation of a stalled job holds too
SwitchFalconInterrupt gErrors;  // VIC General Interrupt: global 72 (TRM ch.3, p.35)
constexpr uint32_t kErrorIntid = 32 + 72;
uint32_t gSyncpt;
uint32_t gClockKHz = SWITCH_ENGINE_PLLP_KHZ;
bool gUp, gAttached = true;
TegraVICBuffer gConfig, gFilter;

const char *falconState(char *text, size_t size)
{
    if (__atomic_load_n(&gUp, __ATOMIC_ACQUIRE) && !gGate.powered()) {
        snprintf(text, size, "falcon powered off (idle)");
        return text;
    }
    return switch_falcon_state(gVic, text, size);
}

// One physically contiguous buffer below 4 GiB, zeroed and clean in the caches.
bool contiguous(uint64_t bytes, switch_dma_buffer *dma, TegraVICBuffer *out)
{
    if (!switch_dma_alloc(dma, bytes))
        return false;
    *out = {dma->pa, dma->size, dma->va};
    return true;
}

// falcon_parse_firmware_image (kits/SwitchFalcon), plus vic_boot's FCE header: the FCE microcode inside the file.
bool parse(const uint8_t *fw, size_t length)
{
    if (!switch_falcon_parse(fw, length, &gImage))
        return false;
    // This firmware generation needs its FCE microcode handed over (vic_boot: data offset neither 0 nor 0xa5a5a5a5).
    if (!gImage.fce_header || gImage.fce_header > gImage.size - 12 || !gImage.fce_data ||
        gImage.fce_data == 0xa5a5a5a5u)
        return false;
    gFceSize = switch_falcon_le32(fw + gImage.fce_header + 8);
    return (gImage.fce_data & 0xff) == 0 && (gFceSize != 0u) && gImage.fce_data <= gImage.size &&
           gFceSize <= gImage.size - gImage.fce_data;
}

// --- SMMU domain (TegraSMMUDomain.h; the registers under TegraSMMU.h's lock) ---------------------------------------
bool identity(const TegraVICBuffer &b, bool writable)
{
    return gDomain.identity(b.pa, b.size, writable);
}

// The directory, the windows' tables (fixed, empty; installed first, so they are the consecutive pages 1..) and the
// identity maps; then the ASID's directory and the swgroup.
bool smmuSetUp()
{
    if (!gDomain.init(gTables.va, gTables.pa, kTables)) {
        snprintf(gLine, sizeof(gLine), "V1 FAIL the SMMU table buffer at %#llx cannot hold a directory",
                 static_cast<unsigned long long>(gTables.pa));
        return false;
    }
    for (uint32_t w = 0; w < TEGRA_VIC_WINDOWS; w++) {
        if (!gDomain.reserve(kTegraVICWindowBase + w * kTegraVICWindowBytes, kTegraVICWindowBytes)) {
            snprintf(gLine, sizeof(gLine), "V1 FAIL no SMMU tables for window %u", w);
            return false;
        }
    }
    if (!gDomain.reserve(kMappingBase, kMappingBytes) ||
        !gMappingSpace.init(kMappingBase, kMappingBytes, gMappingBitmap, TegraSMMUSpace::bitmapWords(kMappingBytes)))
        return false;
    const bool identities = identity(gFirmware, false) && identity(gArena, true);
    switch_dcache_clean(gTables.va, gTables.size);
    uintptr_t low = 0;
    uintptr_t high = 0;
    gDomain.takeDirty(&low, &high);  // all of it was just cleaned
    if (!identities) {
        snprintf(gLine, sizeof(gLine), "V1 FAIL kernel buffers need more than %u identity tables", kIdentityTables);
        return false;
    }
    return true;
}

// Programs the ASID's directory and points the swgroup at it (also after SC7, which resets the MC).
bool smmuAttach(char *line, size_t size)
{
    char why[160];
    if (tegra_smmu_attach(kAsid, gDomain.ptb(), TEGRA_SMMU_VIC_ASID, TEGRA_SMMU_TRANSLATION_ENABLE_3, TRANSLATION_VIC,
                          why, sizeof(why))) {
        snprintf(line, size, "V1 FAIL vic swgroup: %s", why);
        return false;
    }
    return true;
}

void smmuDetach()
{
    if (!gMc)
        return;
    tegra_smmu_detach(kAsid, TEGRA_SMMU_VIC_ASID);
}

// --- Power, clock, falcon ----------------------------------------------------------------------------------------
// VIC's partition and memory client in L4T's order (SwitchEnginePower.h). VIC needs no clock-gating prod registers
// (L4T's first VIC power-on loads none). On T210 before B01 only, tegra210_vic_mbist_war in place of the kit's LVL2
// pulse: VIC's override bit set with THI SLCG overridden for the pulse (it needs host1x's clock, which the boot chain
// left on); the kit's module reset follows it. A partition the boot chain left on keeps its state; the engine is still
// reset so the falcon starts from scratch.
void mbistWorkaround();

const SwitchEnginePower kPower = {
    .name = "TegraVIC",
    .partition = kPartition,
    .clock = kClock,
    .hotResetCtrl = MC_HOTRESET_CTRL,
    .hotResetStatus = MC_HOTRESET_STATUS,
    .hotResetBit = MC_HOTRESET_VIC,
    .lvl2Mask = 0,
    .slcgClocks = nullptr,
    .slcgCount = 0,
    .hotReset = tegra_mc_hot_reset,
    .mcRead = tegra_smmu_read,
    .mbist = mbistWorkaround,
    .host1xModule = TEGRA_HOST1X_MODULE_VIC,
    .moduleTeardown = tegra_host1x_module_teardown,
};

void mbistWorkaround()
{
    const bool overridden = (switch_car_read(LVL2_CLK_GATE_OVRE) & OVRE_VIC_MBIST) != 0u;
    switch_car_rmw(LVL2_CLK_GATE_OVRE, 0, OVRE_VIC_MBIST);
    IODelay(1);
    const uint32_t slcg = switch_mmio_read32(gVic, THI_SLCG_OVERRIDE_LOW);
    switch_mmio_write32(gVic, THI_SLCG_OVERRIDE_LOW, slcg | SLCG_MBIST);
    IODelay(1);
    switch_mmio_write32(gVic, THI_SLCG_OVERRIDE_LOW, slcg);
    (void)switch_mmio_read32(gVic, THI_SLCG_OVERRIDE_LOW);
    if (!overridden)
        switch_car_rmw(LVL2_CLK_GATE_OVRE, OVRE_VIC_MBIST, 0);
    IODelay(1);
}

bool powerUp(bool *wasOn, char *line, size_t size)
{
    const uint32_t source = switch_engine_clock_source(SWITCH_ENGINE_BUS_C2, &gClockKHz);
    return switch_engine_power_up_stage(kPower, wasOn, CLK_SOURCE_VIC, switch_engine_vic_source(source) | VIC_DIV_1,
                                        gVic, nullptr, 0, "V1", CLK_OUT_ENB_X, RST_DEVICES_X, "X", line, size);
}

// vic_boot's clock gating, then falcon_boot minus its final idle poll: that the firmware runs is shown by V2's OP_DONE
// increment instead. The falcon fetches through VIC's SMMU domain, where the firmware sits 1:1.
bool bootFalcon(char *line, size_t size)
{
    switch_mmio_write32(gVic, MISC_PRI_VIC_CG, VIC_CG_BOOT);
    switch (switch_falcon_load(gVic, gFirmware.pa, &gImage)) {
    case SWITCH_FALCON_SCRUBBING:
        snprintf(line, size, "V1 FAIL IMEM/DMEM scrubbing did not end (DMACTL %#x)",
                 switch_mmio_read32(gVic, SWITCH_FALCON_DMACTL));
        return false;
    case SWITCH_FALCON_DMA:
        snprintf(line, size, "V1 FAIL firmware DMA did not finish (DMATRFCMD %#x)",
                 switch_mmio_read32(gVic, SWITCH_FALCON_DMATRFCMD));
        return false;
    case SWITCH_FALCON_OK:
        break;
    }
    switch_falcon_start(gVic);
    return true;
}

// Channel 0 in VIC's class: an IMMEDIATE increment is done by the engine's host interface on arrival; then the FCE
// microcode's size and address (vic_boot), and an OP_DONE increment the falcon reports once it has taken them.
int answer(uint32_t id, uint32_t from, const char **stage)
{
    const uint32_t stream[] = {
        tegra_host1x_op_setclass(kClass, 0, 0),
        tegra_host1x_op_incr_syncpt(TEGRA_HOST1X_COND_IMMEDIATE, id),
        tegra_host1x_op_incr(kThiMethod0 / 4, 2),
        TEGRA_VIC_M_SET_FCE_UCODE_SIZE / 4,
        gFceSize,
        tegra_host1x_op_incr(kThiMethod0 / 4, 2),
        TEGRA_VIC_M_SET_FCE_UCODE_OFFSET / 4,
        static_cast<uint32_t>((gFirmware.pa + gImage.fce_data) >> 8),
        tegra_host1x_op_incr_syncpt(TEGRA_HOST1X_COND_OP_DONE, id),
    };
    int ret =
        switch_host1x_job_copy(TEGRA_HOST1X_CHANNEL_VIC, stream, sizeof(stream) / sizeof(stream[0]), id, from + 2);
    *stage = "submit";
    if (!ret) {
        *stage = "host interface (IMMEDIATE)";
        ret = tegra_host1x_syncpt_wait(id, from + 1, 100000);
    }
    if (!ret) {
        *stage = "falcon (FCE methods, OP_DONE)";
        ret = tegra_host1x_syncpt_wait(id, from + 2, 500000);
    }
    return ret;
}

// V2 again on the job syncpoint, after a power-on or a reset: one line in `line` when the falcon does not answer.
bool proven(char *line, size_t size)
{
    const uint32_t from = tegra_host1x_syncpt_read(gSyncpt);
    const char *stage = nullptr;
    const int ret = answer(gSyncpt, from, &stage);
    if (!ret)
        return true;
    char state[160];
    snprintf(line, size, "%s did not answer (%d, syncpoint %u %u->%u); %s", stage, ret, gSyncpt, from,
             tegra_host1x_syncpt_read(gSyncpt), switch_falcon_state(gVic, state, sizeof(state)));
    return false;
}

// Back to bypass, reset and clock off after a failed bring-up: nothing will use the engine this boot.
void park()
{
    gErrors.off();
    smmuDetach();
    switch_car_reset_assert(kClock);
    IODelay(2);
    switch_car_clock_disable(kClock);
}

void engineSuspend();
void engineResume();
int gateOn(void *);
int gateOff(void *, bool drain);

// The falcon's error interrupt: the cancellation runs at once (TegraVICCancel.cpp) and its line carries the reason;
// one already under way clears and resets the engine anyway, so this error is only named.
void falconFailed(const switch_falcon_error &error)
{
    if (switch_vic_jobs_falcon_failed())
        return;
    char why[256];
    IOLog("TegraVIC: %s, during a cancellation already under way\n",
          switch_falcon_error_describe(&error, why, sizeof(why)));
}

bool allocate()
{
    const size_t length =
        reinterpret_cast<uintptr_t>(tegra_vic_fw_end) - reinterpret_cast<uintptr_t>(tegra_vic_fw_start);
    if (!parse(tegra_vic_fw_start, length)) {
        snprintf(gLine, sizeof(gLine), "V0 FAIL embedded firmware is not a VIC falcon v1 image with FCE (%lu bytes)",
                 static_cast<unsigned long>(length));
        return false;
    }
    if (!contiguous(switch_align_up(gImage.size, SWITCH_HW_PAGE_SIZE), &gFirmwareDma, &gFirmware) ||
        !contiguous(kArenaBytes, &gArenaDma, &gArena) ||
        !contiguous(static_cast<uint64_t>(kTables) * SWITCH_HW_PAGE_SIZE, &gTablesDma, &gTables)) {
        snprintf(gLine, sizeof(gLine), "V0 FAIL no contiguous firmware, arena or page-table memory below 4 GiB");
        return false;
    }
    memcpy(gFirmware.va, tegra_vic_fw_start, gImage.size);
    switch_dcache_clean(gFirmware.va, gImage.size);
    if (tegra_vic_buffer(kSwitchVICConfigBytes, &gConfig) || tegra_vic_buffer(0x3000, &gFilter) ||
        tegra_vic_buffer(SWITCH_HW_PAGE_SIZE, &gTailPage))
        return false;
    memset(gTailPage.va, 0, SWITCH_HW_PAGE_SIZE);
    switch_dcache_clean(gTailPage.va, SWITCH_HW_PAGE_SIZE);
    for (auto &page : gTailPages)
        page = gTailPage.pa;
    return true;
}

void giveBack()
{
    switch_dma_free(&gFirmwareDma);
    switch_dma_free(&gArenaDma);
    switch_dma_free(&gTablesDma);
    gFirmware = {};
    gArena = {};
    gTables = {};
    gConfig = {};
    gFilter = {};
    gTailPage = {};
    gArenaUsed = 0;
}

void cleanupBringUp(bool parked, uint32_t syncpt, bool errorsStarted, bool jobsStarted, bool cancelStarted,
                    bool gateStarted)
{
    if (gateStarted)
        gGate.stop();
    if (cancelStarted)
        switch_vic_cancel_stop();
    if (jobsStarted)
        switch_vic_jobs_stop();
    if (gPowerLock) {
        IOLockFree(gPowerLock);
        gPowerLock = nullptr;
    }
    if (errorsStarted)
        gErrors.stop();
    if (syncpt) {
        tegra_host1x_syncpt_free(syncpt);
        gSyncpt = 0;
    }
    if (parked)
        park();
    giveBack();
    if (gMappingLock) {
        IOLockFree(gMappingLock);
        gMappingLock = nullptr;
    }
    gVic = nullptr;
    gMc = nullptr;
}

void bringUp(void *, wait_result_t)
{
    if (tegra_host1x_start()) {
        IOLog("TegraVIC: V0 FAIL host1x is not up (see the TegraHost1x line)\n");
        return;
    }
    gVic = switch_mmio_map(kVicPA, kVicSize);
    gMc = switch_mmio_map(kMcPA, 0x1000);
    gMappingLock = IOLockAlloc();
    if (!gVic || !gMc || !gMappingLock || !switch_vic_mapping_start()) {
        IOLog("TegraVIC: V0 FAIL no mapping\n");
        cleanupBringUp(false, 0, false, false, false, false);
        return;
    }
    gLine[0] = 0;
    const uint64_t began = switch_now_us();
    if (!allocate()) {
        IOLog("TegraVIC: %s\n", gLine[0] ? gLine : "V0 FAIL no configuration slot in the arena");
        cleanupBringUp(false, 0, false, false, false, false);
        return;
    }
    IOLog("TegraVIC: V0 ok firmware %u bytes at %#llx (FCE %#x+%#x), arena %llu KiB at %#llx, %u page tables, in %llu "
          "us\n",
          gImage.size, gFirmware.pa, gImage.fce_data, gFceSize, kArenaBytes >> 10, gArena.pa, kTables,
          switch_now_us() - began);
    bool wasOn = false;
    if (!smmuSetUp() || !smmuAttach(gLine, sizeof(gLine)) || !powerUp(&wasOn, gLine, sizeof(gLine)) ||
        !bootFalcon(gLine, sizeof(gLine))) {
        IOLog("TegraVIC: %s\n", gLine[0] ? gLine : "V1 FAIL");
        cleanupBringUp(true, 0, false, false, false, false);
        return;
    }
    IOLog("TegraVIC: V1 ok ASID %u (directory %#llx), partition %u %s, %u kHz, falcon started (OS code %#x+%#x data "
          "%#x+%#x)\n",
          kAsid, gTables.pa, kPartition, wasOn ? "already on" : "powered here", gClockKHz, gImage.code,
          gImage.code_size, gImage.data, gImage.data_size);
    uint32_t id = 0;
    if (tegra_host1x_syncpt_alloc(&id)) {
        IOLog("TegraVIC: V2 FAIL no syncpoint left\n");
        cleanupBringUp(true, 0, false, false, false, false);
        return;
    }
    const uint32_t from = tegra_host1x_syncpt_read(id);
    const char *stage = nullptr;
    const uint64_t start = switch_now_us();
    const int ret = answer(id, from, &stage);
    if (ret) {
        const bool submitted = stage && strcmp(stage, "submit") != 0;
        char host[200], state[160];
        tegra_host1x_describe_channel(TEGRA_HOST1X_CHANNEL_VIC, host, sizeof(host));
        IOLog("TegraVIC: V2 FAIL %s %s syncpoint %u (%u->%u, %d); %s; %s\n", stage,
              ret == TEGRA_HOST1X_ELOST ? "incremented, but no interrupt came for" : "did not increment", id, from,
              tegra_host1x_syncpt_read(id), ret, falconState(state, sizeof(state)), host);
        cleanupBringUp(true, submitted ? 0 : id, false, false, false, false);
        return;
    }
    char state[160];
    IOLog(
        "TegraVIC: V2 ok host interface and falcon (FCE %u bytes) incremented syncpoint %u %u->%u by interrupt in %llu "
        "us; %s\n",
        gFceSize, id, from, tegra_host1x_syncpt_read(id), switch_now_us() - start, falconState(state, sizeof(state)));
    gSyncpt = id;
    if (!gErrors.start("TegraVIC", kErrorIntid, gVic, falconFailed)) {
        IOLog("TegraVIC: V2 FAIL no falcon error interrupt (INTID %u)\n", kErrorIntid);
        cleanupBringUp(true, id, false, false, false, false);
        return;
    }
    gErrors.on();
    gPowerLock = IOLockAlloc();
    bool jobsStarted = false, cancelStarted = false, gateStarted = false;
    if (!gPowerLock || !(jobsStarted = switch_vic_jobs_start(gConfig, id, tegra_host1x_syncpt_read(id))) ||
        !(cancelStarted = switch_vic_cancel_start(id)) ||
        !(gateStarted = gGate.start({"TegraVIC", nullptr, gateOn, gateOff}))) {
        IOLog("TegraVIC: V2 FAIL no completion worker or idle timer\n");
        cleanupBringUp(true, id, true, jobsStarted, cancelStarted, gateStarted);
        return;
    }
    __atomic_store_n(&gUp, true, __ATOMIC_RELEASE);
    tegra_host1x_set_sleep_client(TEGRA_HOST1X_SLEEP_VIC, engineSuspend, engineResume);
    tegra_host1x_set_strict();
    tegra_vic_publish();  // a FAIL line is its own; the engine stays up, unused
}
}  // namespace

extern "C" void tegra_vic_describe(char *buffer, size_t size)
{
    char state[160];
#if TEGRA_VIC_PROBES
    const char *probe = switch_vic_probe_running();
    snprintf(buffer, size, "%s%s%s", probe, probe[0] ? "; " : "",
             gVic ? falconState(state, sizeof(state)) : "VIC not mapped");
#else
    snprintf(buffer, size, "%s", gVic ? falconState(state, sizeof(state)) : "VIC not mapped");
#endif
}

extern "C" bool tegra_vic_ready(void)
{
    return gUp;
}

extern "C" const TegraVICTraits *tegra_vic_traits(void)
{
    return &kTegraVICTraits;
}

extern "C" int tegra_vic_buffer(uint64_t size, TegraVICBuffer *out)
{
    size = switch_align_up(size, SWITCH_HW_PAGE_SIZE);
    if (!gArena.va || gArenaUsed + size > gArena.size)
        return -12;
    out->pa = gArena.pa + gArenaUsed;
    out->va = gArena.va + gArenaUsed;
    out->size = size;
    gArenaUsed += size;
    return 0;
}

extern "C" uint64_t tegra_vic_config_address(void)
{
    return gConfig.pa;
}

extern "C" uint64_t tegra_vic_filter_address(void)
{
    return gFilter.pa;
}

extern "C" uint64_t switch_vic_mapping_create(const uint64_t *pages, uint32_t count, bool writable)
{
    if (!gUp || !pages || !count || count > kMappingBytes / SWITCH_HW_PAGE_SIZE - kTailPages)
        return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if ((pages[i] & (SWITCH_HW_PAGE_SIZE - 1)) || pages[i] >= (1ULL << 34))
            return 0;
    }
    const uint64_t bytes = static_cast<uint64_t>(count + kTailPages) * SWITCH_HW_PAGE_SIZE;
    IOLockLock(gMappingLock);
    uint64_t address = gMappingSpace.alloc(bytes);
    if (address &&
        (!gDomain.map(address, pages, count, writable) ||
         !gDomain.map(address + static_cast<uint64_t>(count) * SWITCH_HW_PAGE_SIZE, gTailPages, kTailPages, false))) {
        gDomain.unmap(address, count + kTailPages);
        gMappingSpace.release(address, bytes);
        address = 0;
    }
    switch_smmu_publish_fresh(gDomain, kAsid, SWITCH_DCACHE_CLEAN);
    IOLockUnlock(gMappingLock);
    return address;
}

extern "C" void switch_vic_mapping_destroy(uint64_t address, uint32_t count)
{
    IOLockLock(gMappingLock);
    if (gMappingSpace.release(address, static_cast<uint64_t>(count + kTailPages) * SWITCH_HW_PAGE_SIZE)) {
        gDomain.unmap(address, count + kTailPages);
        switch_smmu_publish_granules(gDomain, kAsid, SWITCH_DCACHE_CLEAN);
    }
    IOLockUnlock(gMappingLock);
}

extern "C" uint32_t tegra_vic_syncpt(void)
{
    return gSyncpt;
}

// Idle power gating (SwitchEngineGate.h), as mainline's runtime PM: off 500 ms after the last job, on at the next. On
// is SC7's resume minus the SMMU domain, which an idle power-off keeps (the MC is not reset): partition, clock, reset,
// the falcon reloaded from the kept image and proven with V2's stream, the queue rebased on the syncpoint that stream
// moved. It also powers on an engine a cancellation's reset or a resume left off (a resume that could not attach the
// SMMU domain attaches it here). A failure there is one line, parks the engine and fails that job; the next job runs
// the power-on again. Off parks the queue and powers the partition down; the host1x channel is left as it is, idle at
// the end of its last job's stream.
namespace {
int gateOn(void *)
{
    bool wasOn = false;
    char line[sizeof(gLine)] = {};
    IOLockLock(gPowerLock);
    gLine[0] = 0;
    if (!gAttached)
        gAttached = smmuAttach(line, sizeof(line));
    const bool powered = gAttached && powerUp(&wasOn, line, sizeof(line));
    IOLockUnlock(gPowerLock);
    const bool answered = powered && switch_vic_engine_boot();
    if (!answered) {
        IOLockLock(gPowerLock);
        if (!line[0] && gLine[0])
            memcpy(line, gLine, sizeof(line));
        gErrors.off();
        switch_car_reset_assert(kClock);
        IODelay(2);
        switch_car_clock_disable(kClock);
        IOLockUnlock(gPowerLock);
        IOLog("TegraVIC: power-on FAIL %s; this job fails, the next one powers VIC on again\n", line[0] ? line : "V1");
    }
    switch_vic_jobs_resume(answered, tegra_host1x_syncpt_read(gSyncpt));
    return answered ? 0 : -19;
}

int gateOff(void *, bool drain)
{
    if (!switch_vic_jobs_park(drain))
        return SWITCH_ENGINE_GATE_BUSY;
    IOLockLock(gPowerLock);
    gErrors.off();
    IOLockUnlock(gPowerLock);
    return switch_engine_power_down(kPower) ? SWITCH_ENGINE_GATE_OFF : -5;
}

// Sleep (SC7), through TegraHost1x's sleep clients. Park and drain the job queue and completion worker BEFORE taking
// the idle gate's lock so an active cancellation cannot deadlock against suspend.
void engineSuspend()
{
    switch_vic_jobs_park(true);
    switch_vic_jobs_settle();
    switch_vic_jobs_drain_completions();
    gGate.drainAndSuspend();
    IOLockLock(gPowerLock);
    smmuDetach();
    gAttached = false;
    IOLockUnlock(gPowerLock);
}

void engineResume()
{
    char line[sizeof(gLine)] = {};
    IOLockLock(gPowerLock);
    const bool attached = smmuAttach(line, sizeof(line));
    gAttached = attached;
    IOLockUnlock(gPowerLock);
    if (!attached) {
        IOLog("TegraVIC: resume FAIL %s; the next job tries again\n", line);
        switch_vic_jobs_resume(false, tegra_host1x_syncpt_read(gSyncpt));
    }
    gGate.resume();
    switch_vic_jobs_unsuspend();
}
}  // namespace

IOLock *switch_vic_power_lock()
{
    return gPowerLock;
}

bool switch_vic_power_hold()
{
    return gGate.holdIfPowered();
}

void switch_vic_power_release()
{
    gGate.release();
}

bool switch_vic_engine_powered()
{
    return gGate.powered();
}

void switch_vic_engine_describe(char *text, size_t size)
{
    char falcon[400];
    uint32_t status = 0, error = 0, address = 0;
    const uint32_t errors = tegra_mc_error_latest(&status, &error, &address);
    snprintf(text, size, "%s; MC errors %u, latest INTSTATUS %#x ERR_STATUS %#x ERR_ADR %#x",
             switch_falcon_stall(gVic, falcon, sizeof(falcon)), errors, status, error, address);
}

// The memory controller stops taking VIC's requests and drains those in flight (tegra_mc_flush), so the reset cannot
// cut a transfer in half; powerUp releases the flush once the engine is out of reset again.
bool switch_vic_engine_falcon_failed(char *text, size_t size)
{
    return gErrors.failed(text, size);
}

bool switch_vic_engine_reset(bool *drained)
{
    gErrors.lostCheckStart();
    *drained = switch_engine_power::flush(kPower);
    gErrors.lostCheckEnd();
    char line[sizeof(gLine)] = {};
    IOLockLock(gPowerLock);
    gErrors.off();
    switch_falcon_error_clear(gVic);
    switch_car_reset_assert(kClock);
    IODelay(10);
    bool wasOn = false;
    const bool up = powerUp(&wasOn, line, sizeof(line));
    if (up)
        gLine[0] = 0;
    else
        memcpy(gLine, line, sizeof(gLine));
    IOLockUnlock(gPowerLock);
    return up;
}

bool switch_vic_engine_boot()
{
    char line[sizeof(gLine)] = {};
    const bool booted = bootFalcon(line, sizeof(line)) && proven(line, sizeof(line));
    if (booted) {
        gErrors.on();
    } else if (line[0]) {
        IOLockLock(gPowerLock);
        memcpy(gLine, line, sizeof(gLine));
        IOLockUnlock(gPowerLock);
    }
    return booted;
}

const char *switch_vic_engine_wedge()
{
    gErrors.off();
    switch_car_reset_assert(kClock);
    IODelay(2);
    switch_car_clock_disable(kClock);
    return gLine[0] ? gLine : "falcon";
}

extern "C" int switch_vic_power_use(void)
{
    return gGate.use();
}

extern "C" void switch_vic_power_done(void)
{
    gGate.done();
}

extern "C" void switch_vic_power_idle(void)
{
    gGate.idle();
}

extern "C" void switch_vic_power_lost(void)
{
    gGate.lost();
}

// On by default (no boot-arg): VIC is the scaler Core Animation needs to clone the display (Screen Recording).
extern "C" int tegra_vic_probe(void)
{
    static volatile int started;
    return switch_engine_probe_start(&started, bringUp, "TegraVIC");
}
