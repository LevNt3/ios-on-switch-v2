// Host test of drivers/NativeSwitchBlock/SwitchSdCard.h: the SD card register decoders, CMD23 framing, and cache-off
// sequence used by NativeSwitchBlock.cpp. What the driver does with them is guarded by sd_card_source_test.cpp.
#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "../SwitchSdCard.h"
#include "bazel/testing/require.h"

// Sets bits [hi:lo] of a big-endian register of `bits` bits.
static void put(uint8_t *reg, unsigned bits, unsigned hi, unsigned lo, uint64_t value)
{
    for (unsigned bit = lo; bit <= hi; ++bit) {
        const unsigned index = (bits - 1 - bit) / 8, shift = bit % 8;
        reg[index] = static_cast<uint8_t>((reg[index] & ~(1u << shift)) | (((value >> (bit - lo)) & 1) << shift));
    }
}

static void fields()
{
    std::mt19937_64 random(7);
    for (unsigned round = 0; round < 2000; ++round) {
        uint8_t reg[64] = {};
        const unsigned bits = (round % 3 == 0) ? 128 : (round % 3 == 1) ? 64 : 512;
        const unsigned lo = static_cast<unsigned>(random() % bits);
        const unsigned width = 1 + static_cast<unsigned>(random() % 32);
        const unsigned hi = lo + width - 1 < bits ? lo + width - 1 : bits - 1;
        const uint64_t value = random() & ((hi - lo == 31) ? 0xffffffffull : ((1ull << (hi - lo + 1)) - 1));
        put(reg, bits, hi, lo, value);
        REQUIRE(switchSdBits(reg, bits, hi, lo) == value);
        // Nothing outside the field.
        if (lo)
            REQUIRE(switchSdBits(reg, bits, lo - 1, 0) == 0 || lo > 32);
    }
    // MSB first: bit 127 of a 16-byte register is byte 0's top bit.
    uint8_t cid[16] = {0x80};
    REQUIRE(switchSdBits(cid, 128, 127, 127) == 1 && switchSdBits(cid, 128, 126, 0) == 0);
}

// What the controller holds after an R2: REP[119:0] = register bits [127:8], REP[127:120] = 0.
static void toRep(const uint8_t reg[16], uint32_t rep[4])
{
    uint8_t bytes[16] = {};
    for (unsigned k = 0; k < 15; ++k)
        bytes[14 - k] = reg[k];
    for (unsigned w = 0; w < 4; ++w)
        rep[w] = bytes[4 * w] | uint32_t(bytes[4 * w + 1]) << 8 | uint32_t(bytes[4 * w + 2]) << 16 |
                 uint32_t(bytes[4 * w + 3]) << 24;
}

static void identity()
{
    // A SanDisk card as its CID would read: MID 03, OID "SD", PNM "SN01T", PRV 8.6, PSN, made 2023-06.
    uint8_t cid[16] = {};
    put(cid, 128, 127, 120, 0x03);
    put(cid, 128, 119, 104, 'S' << 8 | 'D');
    const char *name = "SN01T";
    for (unsigned i = 0; i < 5; ++i)
        put(cid, 128, 103 - 8 * i, 96 - 8 * i, uint8_t(name[i]));
    put(cid, 128, 63, 56, 0x86);
    put(cid, 128, 55, 24, 0x1234abcd);
    put(cid, 128, 19, 8, (23 << 4) | 6);
    put(cid, 128, 7, 0, 0x55);  // CRC7 and end bit: the controller drops them
    uint32_t rep[4];
    toRep(cid, rep);
    REQUIRE(rep[3] >> 24 == 0);
    uint8_t back[16];
    switchSdR2(rep, back);
    REQUIRE(!memcmp(back, cid, 15) && back[15] == 0);
    const SwitchSdCid c = switchSdParseCid(back);
    REQUIRE(c.mid == 3 && !strcmp(c.oid, "SD") && !strcmp(c.pnm, "SN01T") && c.prv == 0x86 && c.psn == 0x1234abcd &&
            c.year == 2023 && c.month == 6);
    REQUIRE(!strcmp(switchSdMaker(3), "SanDisk") && !strcmp(switchSdMaker(0x1b), "Samsung") && !switchSdMaker(0x5a));
    // Unprintable name bytes print as '?'.
    put(back, 128, 103, 96, 0x07);
    REQUIRE(switchSdParseCid(back).pnm[0] == '?');

    // CSD 2.0 of an "1 TB" card: C_SIZE 1815551 -> (C_SIZE + 1) * 512 KiB = 886.5 GiB.
    uint8_t csd[16] = {};
    put(csd, 128, 127, 126, 1);
    put(csd, 128, 103, 96, 0x32);
    put(csd, 128, 95, 84, 0x5b5);
    put(csd, 128, 69, 48, 1815551);
    SwitchSdCsd s = switchSdParseCsd(csd);
    REQUIRE(s.structure == 1 && s.tranSpeed == 0x32 && s.ccc == 0x5b5 && s.bytes == 1815552ull * 512 * 1024 &&
            (s.bytes >> 30) == 886);
    // CSD 1.0 (SDSC): (C_SIZE + 1) * 2^(C_SIZE_MULT + 2) * 2^READ_BL_LEN.
    uint8_t old[16] = {};
    put(old, 128, 83, 80, 9);
    put(old, 128, 73, 62, 3999);
    put(old, 128, 49, 47, 7);
    s = switchSdParseCsd(old);
    REQUIRE(s.structure == 0 && s.bytes == 4000ull * 512 * 512);
    // CSD 3.0 (SDUC): 28-bit C_SIZE.
    uint8_t uc[16] = {};
    put(uc, 128, 127, 126, 2);
    put(uc, 128, 75, 48, 0x4000000);
    REQUIRE(switchSdParseCsd(uc).bytes == (0x4000000ull + 1) * 512 * 1024);

    // SCR of a 6.x card with CMD20/23/48 support, 1- and 4-bit bus.
    uint8_t scr[8] = {};
    put(scr, 64, 59, 56, 2);
    put(scr, 64, 51, 48, 5);
    put(scr, 64, 47, 47, 1);
    put(scr, 64, 42, 42, 1);
    put(scr, 64, 41, 38, 2);
    put(scr, 64, 35, 32, kSdCmd20 | kSdCmd23 | kSdCmd48);
    SwitchSdScr r = switchSdParseScr(scr);
    REQUIRE(r.spec == 2 && r.spec3 == 1 && r.spec4 == 1 && r.specX == 2 && r.major == 6 && r.busWidths == 5 &&
            (r.cmdSupport & kSdCmd23) && (r.cmdSupport & kSdCmd48) && !(r.cmdSupport & kSdCmd58));
    // Versions by Table 5-19: 3.0x (SPEC3 only), 4.xx (SPEC4), 2.00, 1.x.
    put(scr, 64, 41, 38, 0);
    REQUIRE(switchSdParseScr(scr).major == 4);
    put(scr, 64, 42, 42, 0);
    REQUIRE(switchSdParseScr(scr).major == 3);
    put(scr, 64, 47, 47, 0);
    REQUIRE(switchSdParseScr(scr).major == 2);
    put(scr, 64, 59, 56, 1);
    REQUIRE(switchSdParseScr(scr).major == 1);
    // The byte the CMD_SUPPORT bits live in: SCR bits [39:32] are byte 3.
    uint8_t only23[8] = {0, 0, 0, kSdCmd23, 0, 0, 0, 0};
    REQUIRE(switchSdParseScr(only23).cmdSupport == kSdCmd23);

    // SD Status of an A2 card: 4-bit, class 10, U3, V30, A2, CQ field 1Fh (depth 32), cache, both maintenances, discard.
    uint8_t ssr[64] = {};
    put(ssr, 512, 511, 510, 2);
    put(ssr, 512, 447, 440, 4);
    put(ssr, 512, 399, 396, 3);
    put(ssr, 512, 391, 384, 30);
    put(ssr, 512, 339, 336, 2);
    put(ssr, 512, 335, 331, 0x1f);
    put(ssr, 512, 330, 328, 7);
    put(ssr, 512, 313, 313, 1);
    SwitchSdStatus st = switchSdParseStatus(ssr);
    REQUIRE(st.busWidth == 2 && st.speedClass == 10 && st.uhsGrade == 3 && st.videoClass == 30 && st.appClass == 2 &&
            st.cqDepth == 32 && st.cache && st.hostMaintenance && st.cardMaintenance && st.discard && !st.fule);
    put(ssr, 512, 335, 331, 0);
    put(ssr, 512, 339, 336, 1);
    st = switchSdParseStatus(ssr);
    REQUIRE(st.cqDepth == 0 && st.appClass == 1);
    put(ssr, 512, 335, 331, 1);
    REQUIRE(switchSdParseStatus(ssr).cqDepth == 2);
}

// The erase fields of the 1 TB card the console boots from (SSR as SwitchSD logged it, 11-06): no DISCARD_SUPPORT, 4 MiB
// AUs, 1 s per 15 AUs plus 1 s. Its erases go 15 AUs a command within a 2 s budget.
TEST(SdCard, EraseTiming)
{
    uint8_t ssr[64] = {0x80, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00, 0x04, 0x00, 0x90, 0x00, 0x0f,
                       0x05, 0x39, 0x1e, 0x00, 0x08, 0x00, 0x00, 0x00, 0x02, 0xfc, 0x00, 0x01};
    const SwitchSdStatus st = switchSdParseStatus(ssr);
    REQUIRE(!st.discard && st.fule);
    REQUIRE(st.auSectors == 8192 && st.eraseSize == 15 && st.eraseTimeout == 1 && st.eraseOffset == 1);
    REQUIRE(switchSdEraseTimeoutMs(st, 15) == 2000);
    REQUIRE(switchSdEraseAus(st, 2000) == 15);
    SwitchSdStatus unspecified = {};
    REQUIRE(switchSdEraseTimeoutMs(unspecified, 1) == 1000 && switchSdEraseTimeoutMs(unspecified, 8) == 2000);
    REQUIRE(switchSdEraseAus(unspecified, 2000) == 8);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = uint8_t(v);
    p[1] = uint8_t(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; ++i)
        p[i] = uint8_t(v >> (8 * i));
}

// General Information with a power function (FNO 1) and a performance function (FNO 2), as Table 5-31's example lays
// them out: header 16 bytes, extensions 48 bytes each (one register set).
static std::vector<uint8_t> generalInfo(uint16_t revision = 0)
{
    std::vector<uint8_t> info(1024, 0);
    put16(&info[0], revision);
    put16(&info[2], 112);
    info[4] = 2;
    put16(&info[16], 1);  // SFC: power management
    put16(&info[16 + 40], 64);
    info[16 + 42] = 1;
    put32(&info[16 + 44], 1u << 18);
    put16(&info[64], 2);  // SFC: performance enhancement
    put16(&info[64 + 40], 0);
    info[64 + 42] = 1;
    put32(&info[64 + 44], 2u << 18 | 3u << 9 | 0);  // FNO 2, page 3, offset 0
    return info;
}

static void extension()
{
    // CMD48/CMD49 arguments: Linux's sd_read_ext_reg formula, fno << 27 | page << 18 | offset << 9 | (len - 1).
    std::mt19937 random(11);
    for (unsigned round = 0; round < 5000; ++round) {
        const uint8_t fno = uint8_t(random() % 16), page = uint8_t(random() % 256);
        const uint16_t offset = uint16_t(random() % 512), length = uint16_t(1 + random() % (512 - offset));
        const uint32_t linux = uint32_t(fno) << 27 | uint32_t(page) << 18 | uint32_t(offset) << 9 | (length - 1u);
        REQUIRE(switchSdExtArgument(fno, uint32_t(page) * 512 + offset, length) == linux);
        REQUIRE(switchSdExtRange(uint32_t(page) * 512 + offset, length));
        // MIO (bit 31) and MW (bit 26) stay 0.
        REQUIRE(!(linux & (1u << 31)) &&
                !(switchSdExtArgument(fno, uint32_t(page) * 512 + offset, length) & (1u << 26)));
    }
    REQUIRE(!switchSdExtRange(0, 0) && !switchSdExtRange(0, 513) && !switchSdExtRange(300, 263) &&
            switchSdExtRange(249, 263) && !switchSdExtRange(0x20000, 1));

    std::vector<uint8_t> info = generalInfo();
    SwitchSdGeneralInfo g = switchSdParseGeneralInfo(info.data(), 512);
    REQUIRE(!g.why && g.extensions == 2 && g.power.found && g.power.fno == 1 && g.power.address == 0 && g.perf.found &&
            g.perf.fno == 2 && g.perf.address == 3 * 512);
    REQUIRE(switchSdPerfFits(g.perf));
    // A performance set not at the top of its page: byte 262 would be on the next page, so it does not fit.
    SwitchSdExtFunction shifted = g.perf;
    shifted.address = 3 * 512 + 250;
    REQUIRE(!switchSdPerfFits(shifted));
    REQUIRE(!switchSdPerfWriteAddress(shifted, kSdPerfCacheControl, 0));
    shifted.address = 3 * 512 + 249;
    REQUIRE(switchSdPerfFits(shifted));
    REQUIRE(switchSdPerfWriteAddress(shifted, kSdPerfCacheControl, 0) == 3 * 512 + 509);
    REQUIRE(!switchSdPerfFits(SwitchSdExtFunction{}));
    // FX_EVENT enable (257), Maintenance enables (258), Start Host Maintenance (259), Cache Enable (260), and Flush
    // Cache (261) are permitted within their defined bits; CQ control and reserved bytes/bits stay rejected.
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfFxEnable, 0) == 3 * 512 + 257);
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfFxEnable, kSdFxEventEnable) == 3 * 512 + 257);
    REQUIRE(!switchSdPerfWriteAddress(g.perf, kSdPerfFxEnable, 2));
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfMaintControl, 0) == 3 * 512 + 258);
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfMaintControl, kSdCardMaintEnable) == 3 * 512 + 258);
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfMaintControl, kSdHostMaintEnable) == 3 * 512 + 258);
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfMaintControl, kSdMaintEnableMask) == 3 * 512 + 258);
    REQUIRE(!switchSdPerfWriteAddress(g.perf, kSdPerfMaintControl, 4));
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfHostMaintStart, 0) == 3 * 512 + 259);
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfHostMaintStart, kSdHostMaintStart) == 3 * 512 + 259);
    REQUIRE(!switchSdPerfWriteAddress(g.perf, kSdPerfHostMaintStart, 2));
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfCacheControl, 0) == 3 * 512 + 260);
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfCacheControl, kSdCacheEnable) == 3 * 512 + 260);
    REQUIRE(switchSdPerfWriteAddress(g.perf, kSdPerfFlushControl, kSdFlushCache) == 3 * 512 + 261);
    REQUIRE(!switchSdPerfWriteAddress(g.perf, kSdPerfFlushControl, 0));  // the card clears it, never host
    REQUIRE(!switchSdPerfWriteAddress(g.perf, kSdPerfCqControl, 0));     // command queue is absent
    REQUIRE(!switchSdPerfWriteAddress(g.perf, kSdPerfCqControl, 3));
    REQUIRE(!switchSdPerfWriteAddress(g.perf, kSdPerfCacheControl, 2));
    REQUIRE(!switchSdPerfWriteAddress(g.perf, 256, 0) && !switchSdPerfWriteAddress(g.perf, kSdPerfMaintUrgency, 1));
    REQUIRE(!switchSdPerfWriteAddress(SwitchSdExtFunction{}, kSdPerfCacheControl, 0));
    REQUIRE(switchSdExtArgument(2, 3 * 512 + 261, 1) == (2u << 27 | (3u * 512 + 261) << 9));
    REQUIRE(!(switchSdExtArgument(2, 3 * 512 + 260, 2) & (1u << 31 | 1u << 26)));  // MIO 0 (memory), MW 0
    // Layouts it does not trust.
    REQUIRE(switchSdParseGeneralInfo(generalInfo(1).data(), 512).why);
    info = generalInfo();
    put16(&info[16 + 40], 16);  // points back at itself
    REQUIRE(switchSdParseGeneralInfo(info.data(), 512).why);
    info = generalInfo();
    put16(&info[2], 600);  // continues on page 1
    g = switchSdParseGeneralInfo(info.data(), 512);
    REQUIRE(g.why && !g.perf.found);
    REQUIRE(!switchSdParseGeneralInfo(info.data(), 1024).why);
    info = generalInfo();
    put16(&info[2], 100);  // the second extension does not fit
    REQUIRE(switchSdParseGeneralInfo(info.data(), 512).why);
    info = generalInfo();
    info[64 + 42] = 2;  // two register sets: skipped, as Linux does
    g = switchSdParseGeneralInfo(info.data(), 512);
    REQUIRE(!g.why && g.power.found && !g.perf.found);
    info = generalInfo();
    info[4] = 0;
    g = switchSdParseGeneralInfo(info.data(), 512);
    REQUIRE(!g.why && !g.power.found && !g.perf.found);

    // Power: off notification at byte 1 bit 4; only Power Off Notification (byte 2 = 01h) may be written.
    uint8_t power[2] = {0x10, 0x30};
    const SwitchSdPower p = switchSdParsePower(power);
    REQUIRE(p.revision == 0 && p.offNotification && p.sustenance && !p.powerDown);
    const SwitchSdExtFunction powerFunc{true, 1, 0};
    REQUIRE(switchSdPowerFits(powerFunc));
    REQUIRE(switchSdPowerWriteAddress(powerFunc, kSdPowerSetting, kSdPowerOffNotify) == kSdPowerSetting);
    REQUIRE(!switchSdPowerWriteAddress(powerFunc, kSdPowerSetting, 0));
    REQUIRE(!switchSdPowerWriteAddress(powerFunc, kSdPowerSetting, 2));
    REQUIRE(!switchSdPowerWriteAddress(powerFunc, kSdPowerSetting, 4));
    REQUIRE(!switchSdPowerWriteAddress(powerFunc, kSdPowerStatus, kSdPowerOffNotify));
    REQUIRE(!switchSdPowerWriteAddress(powerFunc, kSdPowerRevision, kSdPowerOffNotify));
    SwitchSdExtFunction powerShifted = powerFunc;
    powerShifted.address = 510;
    REQUIRE(!switchSdPowerFits(powerShifted));
    REQUIRE(!switchSdPowerWriteAddress(powerShifted, kSdPowerSetting, kSdPowerOffNotify));
    powerShifted.address = 509;
    REQUIRE(switchSdPowerFits(powerShifted));
    REQUIRE(switchSdPowerWriteAddress(powerShifted, kSdPowerSetting, kSdPowerOffNotify) == 511);
    REQUIRE(!switchSdPowerFits(SwitchSdExtFunction{}));

    // Performance register set (Table 5-30).
    std::vector<uint8_t> perf(512, 0);
    perf[1] = 1;
    perf[2] = 3;
    perf[kSdPerfMaintUrgency] = 0xfe;
    perf[4] = 1;
    perf[6] = 0x1f;
    perf[kSdPerfFxEnable] = kSdFxEventEnable;
    perf[kSdPerfMaintControl] = kSdMaintEnableMask;
    perf[kSdPerfHostMaintStart] = kSdHostMaintStart;
    perf[260] = 1;
    perf[262] = 0x03;
    SwitchSdPerf f = switchSdParsePerf(perf.data());
    REQUIRE(f.fxEvent && f.cardMaintenance && f.hostMaintenance && f.maintUrgency == 2 && f.cache && f.cqDepth == 32 &&
            f.fxEnable == 1 && f.maintenanceEnable == 3 && f.hostMaintStart == 1 && f.cacheEnable == 1 &&
            f.cqControl == 3 && !f.taskErrors);
    perf[6] = 0x20;  // reserved: no queue
    REQUIRE(switchSdParsePerf(perf.data()).cqDepth == 0);
    perf[6] = 0;
    REQUIRE(switchSdParsePerf(perf.data()).cqDepth == 0);
    perf[6] = 1;
    perf[9] = 0x40;
    f = switchSdParsePerf(perf.data());
    REQUIRE(f.cqDepth == 2 && f.taskErrors == 0x40);
}

// The data command framing issue() programs: without CMD23 exactly what every command used before r14-sdcq; with CMD23,
// Auto CMD23 (TRANSFER bits 3:2 = 10b) and the block count in Argument 2, no stop command.
static void framing()
{
    for (uint32_t sectors = 1; sectors <= 2048; ++sectors) {
        for (int write = 0; write < 2; ++write) {
            const bool multi = sectors > 1;
            const SwitchSdFrame old = switchSdBlockFrame(sectors, write, false);
            REQUIRE(old.transfer == (1 | (multi ? 0x26 : 0) | (write ? 0 : 0x10)));
            REQUIRE(old.command == (((write ? (multi ? 25 : 24) : (multi ? 18 : 17)) << 8) | 0x3a));
            REQUIRE(old.argument2 == 0 && old.autoStop == multi);
            const SwitchSdFrame with = switchSdBlockFrame(sectors, write, true);
            REQUIRE(with.command == old.command);
            if (!multi) {
                // A single block never has an auto command either way.
                REQUIRE(with.transfer == old.transfer && with.argument2 == 0 && !with.autoStop);
                continue;
            }
            REQUIRE(with.transfer == ((old.transfer & ~kSdTransferAutoCmd12) | kSdTransferAutoCmd23));
            REQUIRE(!(with.transfer & kSdTransferAutoCmd12) && with.argument2 == sectors && !with.autoStop);
        }
    }
    // The register values a 4 KiB read and a 1 MiB write program.
    SwitchSdFrame f = switchSdBlockFrame(8, false, true);
    REQUIRE(f.transfer == 0x3b && f.command == 0x123a && f.argument2 == 8);
    f = switchSdBlockFrame(8, false, false);
    REQUIRE(f.transfer == 0x37 && f.command == 0x123a && f.argument2 == 0 && f.autoStop);
    f = switchSdBlockFrame(2048, true, true);
    REQUIRE(f.transfer == 0x2b && f.command == 0x193a && f.argument2 == 2048);
    f = switchSdBlockFrame(1, true, true);
    REQUIRE(f.transfer == 0x01 && f.command == 0x183a && f.argument2 == 0);
}

TEST(SdCard, RegisterFields)
{
    fields();
}

TEST(SdCard, Identity)
{
    identity();
}

TEST(SdCard, ExtensionRegisters)
{
    extension();
}

TEST(SdCard, BlockFraming)
{
    framing();
}

// The data path from the registers boot 2 of image d13 logged: caps 0x376cd08c, HOST_CONTROL2 after the switch to SDR104
// (v4 64-bit addressing, tuned, 1.8 V, SDR104), SCR 0245848700000000 (CMD20, CMD23, CMD48). The emulator lists the same
// capabilities and has no SCR.
TEST(SdCard, DataPathFromRegisters)
{
    const uint8_t scrBytes[8] = {0x02, 0x45, 0x84, 0x87, 0, 0, 0, 0};
    const SwitchSdScr scr = switchSdParseScr(scrBytes);
    const SwitchSdPath device = switchSdPath(0x376cd08cu, 0x308b, &scr);
    EXPECT_TRUE(device.adma);
    EXPECT_TRUE(device.autoCmd23);
    const SwitchSdPath emulator = switchSdPath(0x376cd08cu, 0x3000, nullptr);
    EXPECT_TRUE(emulator.adma);
    EXPECT_FALSE(emulator.autoCmd23);
    // No ADMA2 listed, or v4 64-bit addressing not kept: SDMA through the bounce buffer, and no CMD23 framing either.
    EXPECT_FALSE(switchSdPath(0x376cd08cu & ~(1u << 19), 0x308b, &scr).adma);
    const SwitchSdPath noV4 = switchSdPath(0x376cd08cu, 0x008b, &scr);
    EXPECT_FALSE(noV4.adma);
    EXPECT_FALSE(noV4.autoCmd23);
    EXPECT_FALSE(switchSdPath(0x376cd08cu, 0x108b, &scr).adma);
    // A card whose SCR lists no CMD23.
    const uint8_t plain[8] = {0x02, 0x45, 0x84, 0x80, 0, 0, 0, 0};
    const SwitchSdScr old = switchSdParseScr(plain);
    EXPECT_FALSE(switchSdPath(0x376cd08cu, 0x308b, &old).autoCmd23);
}

TEST(SdCard, DisableFoundCache)
{
    struct Op {
        bool write;
        uint8_t fno;
        uint32_t address;
        uint32_t length;
        uint8_t value;
    };

    struct FakeBus {
        uint32_t base = 3 * 512;
        uint8_t cacheByte = kSdCacheEnable;
        uint8_t flushByte = 0;
        bool flushedWhileEnabled = false;
        bool stickyCache = false;
        bool stickyFlush = false;
        int failAt = 0;
        int failError = 0;
        uint32_t failR1 = 0;
        std::vector<Op> ops;

        int writeByte(uint8_t fno, uint32_t address, uint8_t value, uint32_t *r1)
        {
            ops.push_back({true, fno, address, 1, value});
            *r1 = 0;
            if (static_cast<int>(ops.size()) == failAt) {
                *r1 = failR1;
                return failError;
            }
            if (address == base + kSdPerfFlushControl) {
                if ((value & kSdFlushCache) && (cacheByte & kSdCacheEnable))
                    flushedWhileEnabled = true;
                flushByte = stickyFlush ? kSdFlushCache : 0;
            } else if (address == base + kSdPerfCacheControl) {
                cacheByte = stickyCache ? kSdCacheEnable : value;
            }
            return 0;
        }

        int readBytes(uint8_t fno, uint32_t address, uint32_t length, uint8_t *out, uint32_t *r1)
        {
            ops.push_back({false, fno, address, length, 0});
            *r1 = 0;
            if (static_cast<int>(ops.size()) == failAt) {
                *r1 = failR1;
                return failError;
            }
            if (address == base + kSdPerfCacheControl && length == 2) {
                out[0] = cacheByte;
                out[1] = flushByte;
            }
            return 0;
        }
    };

    const SwitchSdExtFunction perfFunc{true, 2, 3 * 512};
    SwitchSdPerf perf = {};

    // Zero commands when the performance set was not read or Cache Enable already reads 0.
    {
        FakeBus bus;
        perf.cacheEnable = kSdCacheEnable;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(false, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
    }
    {
        FakeBus bus;
        perf.cacheEnable = 0;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
    }
    {
        FakeBus bus;
        perf.cacheEnable = 0x02;  // bit 0 is clear
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
    }

    // Cache found on: flush (261 = 01h) while cache is still enabled, disable (260 = 00h), single read-back of 260-261.
    perf.cacheEnable = kSdCacheEnable;
    {
        FakeBus bus;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kDone);
        EXPECT_TRUE(bus.flushedWhileEnabled);
        ASSERT_EQ(bus.ops.size(), 3u);
        EXPECT_TRUE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].fno, 2u);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfFlushControl);
        EXPECT_EQ(bus.ops[0].value, kSdFlushCache);
        EXPECT_TRUE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].fno, 2u);
        EXPECT_EQ(bus.ops[1].address, 3u * 512 + kSdPerfCacheControl);
        EXPECT_EQ(bus.ops[1].value, 0u);
        EXPECT_FALSE(bus.ops[2].write);
        EXPECT_EQ(bus.ops[2].fno, 2u);
        EXPECT_EQ(bus.ops[2].address, 3u * 512 + kSdPerfCacheControl);
        EXPECT_EQ(bus.ops[2].length, 2u);
    }

    // Invalid or page-crossing performance register set: zero commands, fails.
    {
        FakeBus bus;
        SwitchSdExtFunction crosses = perfFunc;
        crosses.address = 3 * 512 + 250;
        EXPECT_EQ(switchSdDisableFoundCache(true, crosses, perf, bus).step, SwitchSdCacheOffStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
        EXPECT_EQ(switchSdDisableFoundCache(true, SwitchSdExtFunction{}, perf, bus).step,
                  SwitchSdCacheOffStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
    }

    // Flush failure stops immediately (bus error or R1 error bit); no disable and no retry.
    {
        FakeBus bus;
        bus.failAt = 1;
        bus.failError = 6;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kFlushFailed);
        EXPECT_EQ(r.error, 6);
        EXPECT_EQ(bus.ops.size(), 1u);
    }
    {
        FakeBus bus;
        bus.failAt = 1;
        bus.failR1 = 1u << 22;  // ILLEGAL_COMMAND
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kFlushFailed);
        EXPECT_EQ(r.r1, 1u << 22);
        EXPECT_EQ(bus.ops.size(), 1u);
    }

    // Disable failure stops after two commands; no read-back and no retry.
    {
        FakeBus bus;
        bus.failAt = 2;
        bus.failError = 3;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kDisableFailed);
        EXPECT_EQ(r.error, 3);
        EXPECT_EQ(bus.ops.size(), 2u);
    }
    {
        FakeBus bus;
        bus.failAt = 2;
        bus.failR1 = 1u << 19;  // ERROR
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kDisableFailed);
        EXPECT_EQ(r.r1, 1u << 19);
        EXPECT_EQ(bus.ops.size(), 2u);
    }

    // Read-back failure stops after one CMD48 (bus error or R1 error bit).
    {
        FakeBus bus;
        bus.failAt = 3;
        bus.failError = 2;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kReadBackFailed);
        EXPECT_EQ(r.error, 2);
        EXPECT_EQ(bus.ops.size(), 3u);
    }
    {
        FakeBus bus;
        bus.failAt = 3;
        bus.failR1 = 1u << 19;  // ERROR
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kReadBackFailed);
        EXPECT_EQ(r.r1, 1u << 19);
        EXPECT_EQ(bus.ops.size(), 3u);
    }

    // Read-back still shows Cache Enable bit 0 or Flush Cache bit 0 set: fails after one read-back, no retry loop.
    {
        FakeBus bus;
        bus.stickyCache = true;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kStillOn);
        EXPECT_EQ(r.cacheEnable, kSdCacheEnable);
        EXPECT_EQ(r.flushCache, 0u);
        EXPECT_EQ(bus.ops.size(), 3u);
    }
    {
        FakeBus bus;
        bus.stickyFlush = true;
        const SwitchSdCacheOff r = switchSdDisableFoundCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOffStep::kStillOn);
        EXPECT_EQ(r.cacheEnable, 0u);
        EXPECT_EQ(r.flushCache, kSdFlushCache);
        EXPECT_EQ(bus.ops.size(), 3u);
    }
}

TEST(SdCard, PowerOffNotification)
{
    struct Op {
        bool write;
        uint8_t fno;
        uint32_t address;
        uint32_t length;
        uint8_t value;
    };

    struct FakePowerBus {
        uint32_t base = 0;
        uint8_t statusByte = kSdPowerOffSupport;
        uint32_t readyAfterSleeps = 0;
        uint32_t sleeps = 0;
        uint64_t clockNs = 1000000000ULL;
        int failAt = 0;
        int failError = 0;
        uint32_t failR1 = 0;
        std::vector<Op> ops;

        int writeByte(uint8_t fno, uint32_t address, uint8_t value, uint32_t *r1)
        {
            ops.push_back({true, fno, address, 1, value});
            *r1 = 0;
            if (static_cast<int>(ops.size()) == failAt) {
                *r1 = failR1;
                return failError;
            }
            if (address == base + kSdPowerSetting && (value & kSdPowerOffNotify) && readyAfterSleeps == 0)
                statusByte |= kSdPowerOffReady;
            return 0;
        }

        int readBytes(uint8_t fno, uint32_t address, uint32_t length, uint8_t *out, uint32_t *r1)
        {
            ops.push_back({false, fno, address, length, 0});
            *r1 = 0;
            if (static_cast<int>(ops.size()) == failAt) {
                *r1 = failR1;
                return failError;
            }
            if (address == base + kSdPowerStatus && length == 1)
                out[0] = statusByte;
            return 0;
        }

        uint64_t nowNs() const
        {
            return clockNs;
        }

        void sleepMs(uint32_t ms)
        {
            ++sleeps;
            clockNs += static_cast<uint64_t>(ms) * 1000000ULL;
            if (sleeps >= readyAfterSleeps)
                statusByte |= kSdPowerOffReady;
        }
    };

    const SwitchSdExtFunction powerFunc{true, 1, 0};
    SwitchSdPower power = {};

    // Zero commands when the Power Management extension was not read or POFS=0.
    {
        FakePowerBus bus;
        power.offNotification = true;
        EXPECT_EQ(switchSdPowerOffNotify(false, powerFunc, power, bus).step, SwitchSdPowerOffStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
        EXPECT_EQ(bus.sleeps, 0u);
    }
    {
        FakePowerBus bus;
        power.offNotification = false;
        EXPECT_EQ(switchSdPowerOffNotify(true, powerFunc, power, bus).step, SwitchSdPowerOffStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
        EXPECT_EQ(bus.sleeps, 0u);
    }

    // Invalid or page-crossing Power Management register set: zero commands.
    power.offNotification = true;
    {
        FakePowerBus bus;
        SwitchSdExtFunction crosses = powerFunc;
        crosses.address = 510;
        EXPECT_EQ(switchSdPowerOffNotify(true, crosses, power, bus).step, SwitchSdPowerOffStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
        EXPECT_EQ(switchSdPowerOffNotify(true, SwitchSdExtFunction{}, power, bus).step,
                  SwitchSdPowerOffStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
        EXPECT_EQ(bus.sleeps, 0u);
    }

    // Fast path at @0x00000 (SanDisk SR01T layout) and at a non-zero page/offset: POFR=1 on 1st CMD48 with 0 sleeps.
    {
        FakePowerBus bus;
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kDone);
        EXPECT_EQ(r.status, kSdPowerOffSupport | kSdPowerOffReady);
        EXPECT_EQ(bus.sleeps, 0u);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_TRUE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].fno, 1u);
        EXPECT_EQ(bus.ops[0].address, kSdPowerSetting);
        EXPECT_EQ(bus.ops[0].value, kSdPowerOffNotify);
        EXPECT_FALSE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].fno, 1u);
        EXPECT_EQ(bus.ops[1].address, kSdPowerStatus);
        EXPECT_EQ(bus.ops[1].length, 1u);
    }
    {
        const SwitchSdExtFunction shifted{true, 1, 2 * 512 + 509};
        FakePowerBus bus;
        bus.base = shifted.address;
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, shifted, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kDone);
        EXPECT_EQ(bus.sleeps, 0u);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_EQ(bus.ops[0].address, 2u * 512 + 511);
        EXPECT_EQ(bus.ops[1].address, 2u * 512 + 510);
    }

    // Delayed POFR (SD 6.00 5.8.1.3 post-busy window): sleeps and re-reads byte 1 until POFR=1.
    {
        FakePowerBus bus;
        bus.readyAfterSleeps = 3;
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kDone);
        EXPECT_EQ(r.status, kSdPowerOffSupport | kSdPowerOffReady);
        EXPECT_EQ(bus.sleeps, 3u);
        ASSERT_EQ(bus.ops.size(), 5u);
        EXPECT_TRUE(bus.ops[0].write);
        for (size_t i = 1; i < bus.ops.size(); ++i) {
            EXPECT_FALSE(bus.ops[i].write);
            EXPECT_EQ(bus.ops[i].fno, 1u);
            EXPECT_EQ(bus.ops[i].address, kSdPowerStatus);
            EXPECT_EQ(bus.ops[i].length, 1u);
        }
    }

    // POFR stays 0 until the post-busy deadline expires: sleeps up to the limit, performs one final read, returns kNotReady.
    {
        FakePowerBus bus;
        bus.readyAfterSleeps = UINT32_MAX;
        const uint64_t expectedSleeps =
            kSdPowerOffReadyLimitNs / (static_cast<uint64_t>(kSdPowerOffSleepMs) * 1000000ULL);
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kNotReady);
        EXPECT_EQ(r.status, kSdPowerOffSupport);
        EXPECT_EQ(bus.sleeps, expectedSleeps);
        EXPECT_EQ(bus.ops.size(), 2u + expectedSleeps);
    }

    // CMD49 failure (bus or R1 error) stops after one command; no CMD48 and no sleep.
    {
        FakePowerBus bus;
        bus.failAt = 1;
        bus.failError = 6;
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kNotifyFailed);
        EXPECT_EQ(r.error, 6);
        EXPECT_EQ(bus.ops.size(), 1u);
        EXPECT_EQ(bus.sleeps, 0u);
    }
    {
        FakePowerBus bus;
        bus.failAt = 1;
        bus.failR1 = 1u << 22;  // ILLEGAL_COMMAND
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kNotifyFailed);
        EXPECT_EQ(r.r1, 1u << 22);
        EXPECT_EQ(bus.ops.size(), 1u);
        EXPECT_EQ(bus.sleeps, 0u);
    }

    // CMD48 failure (1st read or retry read, bus or R1 error) stops immediately without further retries.
    {
        FakePowerBus bus;
        bus.failAt = 2;
        bus.failError = 3;
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kReadBackFailed);
        EXPECT_EQ(r.error, 3);
        EXPECT_EQ(bus.ops.size(), 2u);
        EXPECT_EQ(bus.sleeps, 0u);
    }
    {
        FakePowerBus bus;
        bus.failAt = 2;
        bus.failR1 = 1u << 19;  // ERROR
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kReadBackFailed);
        EXPECT_EQ(r.r1, 1u << 19);
        EXPECT_EQ(bus.ops.size(), 2u);
        EXPECT_EQ(bus.sleeps, 0u);
    }
    {
        FakePowerBus bus;
        bus.readyAfterSleeps = UINT32_MAX;
        bus.failAt = 3;
        bus.failError = 3;
        const SwitchSdPowerOff r = switchSdPowerOffNotify(true, powerFunc, power, bus);
        EXPECT_EQ(r.step, SwitchSdPowerOffStep::kReadBackFailed);
        EXPECT_EQ(r.error, 3);
        EXPECT_EQ(bus.ops.size(), 3u);
        EXPECT_EQ(bus.sleeps, 1u);
    }
}

TEST(SdCard, EnableAndFlushCache)
{
    struct Op {
        bool write;
        uint8_t fno;
        uint32_t address;
        uint32_t length;
        uint8_t value;
    };

    struct FakeCacheBus {
        uint32_t base = 3 * 512;
        uint8_t cacheByte = 0;
        uint8_t flushByte = 0;
        bool rejectEnable = false;
        uint32_t clearAfterSleeps = 0;
        uint32_t sleeps = 0;
        uint64_t clockNs = 1000000000ULL;
        int failAt = 0;
        int failError = 0;
        uint32_t failR1 = 0;
        std::vector<Op> ops;

        int writeByte(uint8_t fno, uint32_t address, uint8_t value, uint32_t *r1)
        {
            ops.push_back({true, fno, address, 1, value});
            *r1 = 0;
            if (static_cast<int>(ops.size()) == failAt) {
                *r1 = failR1;
                return failError;
            }
            if (address == base + kSdPerfCacheControl) {
                cacheByte = rejectEnable ? 0 : value;
            } else if (address == base + kSdPerfFlushControl && (value & kSdFlushCache)) {
                flushByte = clearAfterSleeps == 0 ? 0 : kSdFlushCache;
            }
            return 0;
        }

        int readBytes(uint8_t fno, uint32_t address, uint32_t length, uint8_t *out, uint32_t *r1)
        {
            ops.push_back({false, fno, address, length, 0});
            *r1 = 0;
            if (static_cast<int>(ops.size()) == failAt) {
                *r1 = failR1;
                return failError;
            }
            if (address == base + kSdPerfCacheControl && length == 1)
                out[0] = cacheByte;
            if (address == base + kSdPerfFlushControl && length == 1)
                out[0] = flushByte;
            return 0;
        }

        uint64_t nowNs() const
        {
            return clockNs;
        }

        void sleepMs(uint32_t ms)
        {
            ++sleeps;
            clockNs += static_cast<uint64_t>(ms) * 1000000ULL;
            if (sleeps >= clearAfterSleeps)
                flushByte = 0;
        }
    };

    const SwitchSdExtFunction perfFunc{true, 2, 3 * 512};
    SwitchSdPerf perf = {};
    perf.cache = true;

    // Enable skipped without performance register set or cache support.
    {
        FakeCacheBus bus;
        EXPECT_EQ(switchSdEnableCache(false, perfFunc, perf, bus).step, SwitchSdCacheOnStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
        perf.cache = false;
        EXPECT_EQ(switchSdEnableCache(true, perfFunc, perf, bus).step, SwitchSdCacheOnStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
        perf.cache = true;
    }

    // Enable succeeds and reads back bit 0 set.
    {
        FakeCacheBus bus;
        const SwitchSdCacheOn r = switchSdEnableCache(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdCacheOnStep::kDone);
        EXPECT_EQ(r.cacheEnable, kSdCacheEnable);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_TRUE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfCacheControl);
        EXPECT_EQ(bus.ops[0].value, kSdCacheEnable);
        EXPECT_FALSE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].address, 3u * 512 + kSdPerfCacheControl);
    }

    // Enable rejected by card (bit 0 reads back 0) or command failure.
    {
        FakeCacheBus bus;
        bus.rejectEnable = true;
        EXPECT_EQ(switchSdEnableCache(true, perfFunc, perf, bus).step, SwitchSdCacheOnStep::kNotEnabled);
    }
    {
        FakeCacheBus bus;
        bus.failAt = 1;
        bus.failError = 3;
        EXPECT_EQ(switchSdEnableCache(true, perfFunc, perf, bus).step, SwitchSdCacheOnStep::kEnableFailed);
        EXPECT_EQ(bus.ops.size(), 1u);
    }
    {
        FakeCacheBus bus;
        bus.failAt = 2;
        bus.failR1 = 1u << 19;
        EXPECT_EQ(switchSdEnableCache(true, perfFunc, perf, bus).step, SwitchSdCacheOnStep::kReadBackFailed);
    }

    // Flush fast path: bit 0 cleared when busy ends -> 0 sleeps.
    {
        FakeCacheBus bus;
        const SwitchSdFlush r = switchSdFlushCache(true, perfFunc, bus);
        EXPECT_EQ(r.step, SwitchSdFlushStep::kDone);
        EXPECT_EQ(bus.sleeps, 0u);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_TRUE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfFlushControl);
        EXPECT_EQ(bus.ops[0].value, kSdFlushCache);
        EXPECT_FALSE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].address, 3u * 512 + kSdPerfFlushControl);
    }

    // Flush delayed clear and timeout.
    {
        FakeCacheBus bus;
        bus.clearAfterSleeps = 4;
        const SwitchSdFlush r = switchSdFlushCache(true, perfFunc, bus);
        EXPECT_EQ(r.step, SwitchSdFlushStep::kDone);
        EXPECT_EQ(bus.sleeps, 4u);
    }
    {
        FakeCacheBus bus;
        bus.clearAfterSleeps = UINT32_MAX;
        const SwitchSdFlush r = switchSdFlushCache(true, perfFunc, bus);
        EXPECT_EQ(r.step, SwitchSdFlushStep::kStillPending);
        EXPECT_EQ(r.flushCache, kSdFlushCache);
    }
    {
        FakeCacheBus bus;
        EXPECT_EQ(switchSdFlushCache(false, perfFunc, bus).step, SwitchSdFlushStep::kSkipped);
        SwitchSdExtFunction crosses = perfFunc;
        crosses.address = 3 * 512 + 250;
        EXPECT_EQ(switchSdFlushCache(true, crosses, bus).step, SwitchSdFlushStep::kBadAddress);
    }

    // Split async flush primitives (switchSdFlushStart + switchSdFlushPoll) return kStillPending without sleeping.
    {
        FakeCacheBus bus;
        bus.clearAfterSleeps = 2;
        const SwitchSdFlush started = switchSdFlushStart(true, perfFunc, bus);
        EXPECT_EQ(started.step, SwitchSdFlushStep::kStillPending);
        EXPECT_EQ(bus.sleeps, 0u);
        EXPECT_EQ(switchSdFlushPoll(perfFunc, bus).step, SwitchSdFlushStep::kStillPending);
        bus.flushByte = 0;
        EXPECT_EQ(switchSdFlushPoll(perfFunc, bus).step, SwitchSdFlushStep::kDone);
        EXPECT_EQ(bus.sleeps, 0u);
    }
}

TEST(SdCard, ManualTapWindow)
{
    const auto setRange = [](uint32_t mask[4], uint32_t lo, uint32_t hi) {
        for (uint32_t i = lo; i <= hi; ++i)
            mask[i / 32] |= 1u << (i % 32);
    };
    // Empty and narrow (< 8 taps, DLL-only cards) windows are rejected.
    {
        const uint32_t empty[4] = {};
        const SwitchSdTapWindow w = switchSdBestTapWindow(empty);
        EXPECT_FALSE(w.ok);
        EXPECT_EQ(w.window, 0u);
    }
    {
        uint32_t narrow[4] = {};
        setRange(narrow, 40, 46);  // 7 taps
        const SwitchSdTapWindow w = switchSdBestTapWindow(narrow);
        EXPECT_FALSE(w.ok);
        EXPECT_EQ(w.window, 7u);
    }
    // Picks midpoint of widest contiguous window.
    {
        uint32_t two[4] = {};
        setRange(two, 10, 19);  // 10 taps
        setRange(two, 50, 73);  // 24 taps -> midpoint 61
        const SwitchSdTapWindow w = switchSdBestTapWindow(two);
        EXPECT_TRUE(w.ok);
        EXPECT_EQ(w.window, 24u);
        EXPECT_EQ(w.tap, 61u);
    }
    // Leading [0..7] and trailing [120..127] edges.
    {
        uint32_t lead[4] = {};
        setRange(lead, 0, 7);
        const SwitchSdTapWindow w = switchSdBestTapWindow(lead);
        EXPECT_TRUE(w.ok);
        EXPECT_EQ(w.window, 8u);
        EXPECT_EQ(w.tap, 3u);
    }
    {
        uint32_t trail[4] = {};
        setRange(trail, 120, 127);
        const SwitchSdTapWindow w = switchSdBestTapWindow(trail);
        EXPECT_TRUE(w.ok);
        EXPECT_EQ(w.window, 8u);
        EXPECT_EQ(w.tap, 123u);
    }
    // All 128 taps passing.
    {
        const uint32_t full[4] = {~0u, ~0u, ~0u, ~0u};
        const SwitchSdTapWindow w = switchSdBestTapWindow(full);
        EXPECT_TRUE(w.ok);
        EXPECT_EQ(w.window, 128u);
        EXPECT_EQ(w.tap, 63u);
    }
}

namespace {

struct FakePerfOp {
    bool write;
    uint8_t fno;
    uint32_t address;
    uint32_t length;
    uint8_t value;
};

struct FakePerfBus {
    uint32_t base = 3 * 512;
    uint8_t urgencyByte = 0;
    uint8_t fxByte = 0;
    uint8_t maintByte = 0;
    uint8_t hostStartByte = 0;
    bool rejectFx = false;
    bool rejectMaint = false;
    bool keepHostStartPending = false;
    int failAt = 0;
    int failError = 0;
    uint32_t failR1 = 0;
    std::vector<FakePerfOp> ops;

    int writeByte(uint8_t fno, uint32_t address, uint8_t value, uint32_t *r1)
    {
        ops.push_back({true, fno, address, 1, value});
        *r1 = 0;
        if (static_cast<int>(ops.size()) == failAt) {
            *r1 = failR1;
            return failError;
        }
        if (address == base + kSdPerfFxEnable) {
            fxByte = rejectFx ? 0 : value;
        } else if (address == base + kSdPerfMaintControl) {
            maintByte = rejectMaint ? 0 : value;
        } else if (address == base + kSdPerfHostMaintStart) {
            hostStartByte = (value & kSdHostMaintStart) ? (keepHostStartPending ? kSdHostMaintStart : 0) : 0;
        }
        return 0;
    }

    int readBytes(uint8_t fno, uint32_t address, uint32_t length, uint8_t *out, uint32_t *r1)
    {
        ops.push_back({false, fno, address, length, 0});
        *r1 = 0;
        if (static_cast<int>(ops.size()) == failAt) {
            *r1 = failR1;
            return failError;
        }
        if (length == 1) {
            if (address == base + kSdPerfMaintUrgency) {
                out[0] = urgencyByte;
            } else if (address == base + kSdPerfFxEnable) {
                out[0] = fxByte;
            } else if (address == base + kSdPerfMaintControl) {
                out[0] = maintByte;
            } else if (address == base + kSdPerfHostMaintStart) {
                out[0] = hostStartByte;
            }
        }
        return 0;
    }
};

}  // namespace

TEST(SdCard, EnableFxEvent)
{
    EXPECT_EQ(kSdR1FxEvent, 1u << 6);
    EXPECT_EQ(kSdR1FxEvent & kSdR1Errors, 0u);

    const SwitchSdExtFunction perfFunc{true, 2, 3 * 512};
    SwitchSdPerf perf = {};
    perf.fxEvent = true;

    // Skipped without performance register set or FX_EVENT support.
    {
        FakePerfBus bus;
        EXPECT_EQ(switchSdEnableFxEvent(false, perfFunc, perf, bus).step, SwitchSdFxEventStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
        perf.fxEvent = false;
        EXPECT_EQ(switchSdEnableFxEvent(true, perfFunc, perf, bus).step, SwitchSdFxEventStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
        perf.fxEvent = true;
    }

    // Invalid or page-crossing performance set sends zero commands.
    {
        FakePerfBus bus;
        SwitchSdExtFunction crosses = perfFunc;
        crosses.address = 3 * 512 + 250;
        EXPECT_EQ(switchSdEnableFxEvent(true, crosses, perf, bus).step, SwitchSdFxEventStep::kBadAddress);
        EXPECT_EQ(switchSdEnableFxEvent(true, SwitchSdExtFunction{}, perf, bus).step, SwitchSdFxEventStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
    }

    // Happy path (including base address 0 where byte 257 is non-zero).
    {
        FakePerfBus bus;
        const SwitchSdFxEvent r = switchSdEnableFxEvent(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdFxEventStep::kDone);
        EXPECT_EQ(r.fxEnable, kSdFxEventEnable);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_TRUE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].fno, 2u);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfFxEnable);
        EXPECT_EQ(bus.ops[0].value, kSdFxEventEnable);
        EXPECT_FALSE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].address, 3u * 512 + kSdPerfFxEnable);
    }
    {
        const SwitchSdExtFunction atZero{true, 2, 0};
        FakePerfBus bus;
        bus.base = 0;
        const SwitchSdFxEvent r = switchSdEnableFxEvent(true, atZero, perf, bus);
        EXPECT_EQ(r.step, SwitchSdFxEventStep::kDone);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_EQ(bus.ops[0].address, kSdPerfFxEnable);
    }

    // Read-back mismatch and bus/R1 error paths.
    {
        FakePerfBus bus;
        bus.rejectFx = true;
        const SwitchSdFxEvent r = switchSdEnableFxEvent(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdFxEventStep::kNotEnabled);
        EXPECT_EQ(r.fxEnable, 0u);
    }
    {
        FakePerfBus bus;
        bus.failAt = 1;
        bus.failError = 4;
        const SwitchSdFxEvent r = switchSdEnableFxEvent(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdFxEventStep::kEnableFailed);
        EXPECT_EQ(r.error, 4);
        EXPECT_EQ(bus.ops.size(), 1u);
    }
    {
        FakePerfBus bus;
        bus.failAt = 2;
        bus.failR1 = 1u << 19;
        const SwitchSdFxEvent r = switchSdEnableFxEvent(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdFxEventStep::kReadBackFailed);
        EXPECT_EQ(r.r1, 1u << 19);
        EXPECT_EQ(bus.ops.size(), 2u);
    }
}

TEST(SdCard, EnableCardAndHostMaintenance)
{
    const SwitchSdExtFunction perfFunc{true, 2, 3 * 512};
    SwitchSdPerf perf = {};
    perf.cardMaintenance = true;
    perf.hostMaintenance = true;

    // Skipped when unread or unsupported.
    {
        FakePerfBus bus;
        EXPECT_EQ(switchSdEnableCardMaintenance(false, perfFunc, perf, bus).step, SwitchSdMaintOnStep::kSkipped);
        EXPECT_EQ(switchSdEnableHostMaintenance(false, perfFunc, perf, bus).step, SwitchSdMaintOnStep::kSkipped);
        perf.cardMaintenance = false;
        EXPECT_EQ(switchSdEnableCardMaintenance(true, perfFunc, perf, bus).step, SwitchSdMaintOnStep::kSkipped);
        perf.cardMaintenance = true;
        perf.hostMaintenance = false;
        EXPECT_EQ(switchSdEnableHostMaintenance(true, perfFunc, perf, bus).step, SwitchSdMaintOnStep::kSkipped);
        EXPECT_TRUE(bus.ops.empty());
        perf.hostMaintenance = true;
    }

    // Bad address sends zero commands.
    {
        FakePerfBus bus;
        SwitchSdExtFunction crosses = perfFunc;
        crosses.address = 3 * 512 + 250;
        EXPECT_EQ(switchSdEnableCardMaintenance(true, crosses, perf, bus).step, SwitchSdMaintOnStep::kBadAddress);
        EXPECT_EQ(switchSdEnableHostMaintenance(true, SwitchSdExtFunction{}, perf, bus).step,
                  SwitchSdMaintOnStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
    }

    // Card maintenance happy path, plus preserving supported host enable while stripping unsupported bits.
    {
        FakePerfBus bus;
        const SwitchSdMaintOn r = switchSdEnableCardMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdMaintOnStep::kDone);
        EXPECT_EQ(r.maintenanceEnable, kSdCardMaintEnable);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_TRUE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfMaintControl);
        EXPECT_EQ(bus.ops[0].value, kSdCardMaintEnable);
    }
    {
        FakePerfBus bus;
        perf.maintenanceEnable = kSdHostMaintEnable | 0x80u;
        const SwitchSdMaintOn r = switchSdEnableCardMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdMaintOnStep::kDone);
        EXPECT_EQ(r.maintenanceEnable, kSdMaintEnableMask);
        EXPECT_EQ(bus.ops[0].value, kSdMaintEnableMask);
        perf.hostMaintenance = false;
        FakePerfBus bus2;
        const SwitchSdMaintOn r2 = switchSdEnableCardMaintenance(true, perfFunc, perf, bus2);
        EXPECT_EQ(r2.step, SwitchSdMaintOnStep::kDone);
        EXPECT_EQ(bus2.ops[0].value, kSdCardMaintEnable);
        perf.hostMaintenance = true;
        perf.maintenanceEnable = 0;
    }

    // Host maintenance enable preserves card maintenance when set; rejects and errors propagate.
    {
        FakePerfBus bus;
        perf.maintenanceEnable = kSdCardMaintEnable;
        const SwitchSdMaintOn r = switchSdEnableHostMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdMaintOnStep::kDone);
        EXPECT_EQ(r.maintenanceEnable, kSdMaintEnableMask);
        EXPECT_EQ(bus.ops[0].value, kSdMaintEnableMask);
        perf.maintenanceEnable = 0;
    }
    {
        FakePerfBus bus;
        bus.rejectMaint = true;
        EXPECT_EQ(switchSdEnableCardMaintenance(true, perfFunc, perf, bus).step, SwitchSdMaintOnStep::kNotEnabled);
    }
    {
        FakePerfBus bus;
        bus.failAt = 1;
        bus.failError = 5;
        const SwitchSdMaintOn r = switchSdEnableCardMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdMaintOnStep::kEnableFailed);
        EXPECT_EQ(r.error, 5);
        EXPECT_EQ(bus.ops.size(), 1u);
    }
    {
        FakePerfBus bus;
        bus.failAt = 2;
        bus.failR1 = 1u << 22;
        const SwitchSdMaintOn r = switchSdEnableCardMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdMaintOnStep::kReadBackFailed);
        EXPECT_EQ(r.r1, 1u << 22);
    }
}

TEST(SdCard, StartAndPollHostMaintenance)
{
    const SwitchSdExtFunction perfFunc{true, 2, 3 * 512};
    SwitchSdPerf perf = {};
    perf.cardMaintenance = true;
    perf.hostMaintenance = true;

    // Skipped and bad address.
    {
        FakePerfBus bus;
        EXPECT_EQ(switchSdStartHostMaintenance(false, perfFunc, perf, bus).step, SwitchSdHostMaintStep::kSkipped);
        perf.hostMaintenance = false;
        EXPECT_EQ(switchSdStartHostMaintenance(true, perfFunc, perf, bus).step, SwitchSdHostMaintStep::kSkipped);
        perf.hostMaintenance = true;
        SwitchSdExtFunction crosses = perfFunc;
        crosses.address = 3 * 512 + 250;
        EXPECT_EQ(switchSdStartHostMaintenance(true, crosses, perf, bus).step, SwitchSdHostMaintStep::kBadAddress);
        EXPECT_EQ(switchSdPollHostMaintenance(crosses, bus).step, SwitchSdHostMaintStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
    }

    // Fast path when host maintenance is already enabled in perf.maintenanceEnable: 2 ops (write 259, poll 259).
    {
        FakePerfBus bus;
        perf.maintenanceEnable = kSdHostMaintEnable;
        const SwitchSdHostMaint r = switchSdStartHostMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdHostMaintStep::kDone);
        EXPECT_EQ(r.maintenanceEnable, kSdHostMaintEnable);
        EXPECT_EQ(r.hostMaintStart, 0u);
        ASSERT_EQ(bus.ops.size(), 2u);
        EXPECT_TRUE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfHostMaintStart);
        EXPECT_EQ(bus.ops[0].value, kSdHostMaintStart);
        EXPECT_FALSE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].address, 3u * 512 + kSdPerfHostMaintStart);
        perf.maintenanceEnable = 0;
    }

    // Auto-enable path preserves card maintenance bit on byte 258, then starts byte 259 async and polls to completion.
    {
        FakePerfBus bus;
        bus.maintByte = kSdCardMaintEnable;
        bus.keepHostStartPending = true;
        const SwitchSdHostMaint started = switchSdStartHostMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(started.step, SwitchSdHostMaintStep::kStillPending);
        EXPECT_EQ(started.maintenanceEnable, kSdMaintEnableMask);
        EXPECT_EQ(started.hostMaintStart, kSdHostMaintStart);
        ASSERT_EQ(bus.ops.size(), 5u);
        EXPECT_FALSE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfMaintControl);
        EXPECT_TRUE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].value, kSdMaintEnableMask);
        EXPECT_FALSE(bus.ops[2].write);
        EXPECT_TRUE(bus.ops[3].write);
        EXPECT_EQ(bus.ops[3].address, 3u * 512 + kSdPerfHostMaintStart);
        EXPECT_EQ(bus.ops[3].value, kSdHostMaintStart);
        EXPECT_FALSE(bus.ops[4].write);
        EXPECT_EQ(bus.ops[4].address, 3u * 512 + kSdPerfHostMaintStart);

        EXPECT_EQ(switchSdPollHostMaintenance(perfFunc, bus).step, SwitchSdHostMaintStep::kStillPending);
        bus.hostStartByte = 0;
        const SwitchSdHostMaint done = switchSdPollHostMaintenance(perfFunc, bus);
        EXPECT_EQ(done.step, SwitchSdHostMaintStep::kDone);
        EXPECT_EQ(done.hostMaintStart, 0u);
    }

    // If card already has byte 258 bit 1 set on hardware, skips rewriting byte 258.
    {
        FakePerfBus bus;
        bus.maintByte = kSdMaintEnableMask;
        const SwitchSdHostMaint r = switchSdStartHostMaintenance(true, perfFunc, perf, bus);
        EXPECT_EQ(r.step, SwitchSdHostMaintStep::kDone);
        EXPECT_EQ(r.maintenanceEnable, kSdMaintEnableMask);
        ASSERT_EQ(bus.ops.size(), 3u);
        EXPECT_FALSE(bus.ops[0].write);
        EXPECT_TRUE(bus.ops[1].write);
        EXPECT_EQ(bus.ops[1].address, 3u * 512 + kSdPerfHostMaintStart);
    }

    // Enable rejection and write/read errors stop immediately.
    {
        FakePerfBus bus;
        bus.rejectMaint = true;
        EXPECT_EQ(switchSdStartHostMaintenance(true, perfFunc, perf, bus).step, SwitchSdHostMaintStep::kNotEnabled);
        EXPECT_EQ(bus.ops.size(), 3u);
    }
    {
        FakePerfBus bus;
        bus.failAt = 2;
        bus.failError = 7;
        EXPECT_EQ(switchSdStartHostMaintenance(true, perfFunc, perf, bus).step, SwitchSdHostMaintStep::kEnableFailed);
        EXPECT_EQ(bus.ops.size(), 2u);
    }
    {
        FakePerfBus bus;
        perf.maintenanceEnable = kSdHostMaintEnable;
        bus.failAt = 1;
        bus.failR1 = 1u << 19;
        EXPECT_EQ(switchSdStartHostMaintenance(true, perfFunc, perf, bus).step, SwitchSdHostMaintStep::kStartFailed);
        EXPECT_EQ(bus.ops.size(), 1u);
        FakePerfBus bus2;
        bus2.failAt = 2;
        bus2.failError = 3;
        EXPECT_EQ(switchSdStartHostMaintenance(true, perfFunc, perf, bus2).step,
                  SwitchSdHostMaintStep::kReadBackFailed);
        perf.maintenanceEnable = 0;
    }
}

TEST(SdCard, ReadMaintenanceUrgency)
{
    const SwitchSdExtFunction perfFunc{true, 2, 3 * 512};
    SwitchSdPerf perf = {};
    perf.hostMaintenance = true;

    {
        FakePerfBus bus;
        EXPECT_EQ(switchSdReadMaintUrgency(false, perfFunc, perf, bus).step, SwitchSdMaintUrgencyStep::kSkipped);
        perf.hostMaintenance = false;
        EXPECT_EQ(switchSdReadMaintUrgency(true, perfFunc, perf, bus).step, SwitchSdMaintUrgencyStep::kSkipped);
        perf.hostMaintenance = true;
        SwitchSdExtFunction crosses = perfFunc;
        crosses.address = 3 * 512 + 250;
        EXPECT_EQ(switchSdReadMaintUrgency(true, crosses, perf, bus).step, SwitchSdMaintUrgencyStep::kBadAddress);
        EXPECT_TRUE(bus.ops.empty());
    }
    {
        FakePerfBus bus;
        bus.urgencyByte = 0xfau;
        const SwitchSdMaintUrgency u = switchSdReadMaintUrgency(true, perfFunc, perf, bus);
        EXPECT_EQ(u.step, SwitchSdMaintUrgencyStep::kDone);
        EXPECT_EQ(u.urgency, 2u);
        ASSERT_EQ(bus.ops.size(), 1u);
        EXPECT_FALSE(bus.ops[0].write);
        EXPECT_EQ(bus.ops[0].address, 3u * 512 + kSdPerfMaintUrgency);
    }
    {
        FakePerfBus bus;
        bus.failAt = 1;
        bus.failR1 = 1u << 19;
        const SwitchSdMaintUrgency u = switchSdReadMaintUrgency(true, perfFunc, perf, bus);
        EXPECT_EQ(u.step, SwitchSdMaintUrgencyStep::kReadFailed);
        EXPECT_EQ(u.r1, 1u << 19);
    }
}
