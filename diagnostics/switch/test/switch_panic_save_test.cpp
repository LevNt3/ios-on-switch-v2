// Panic warm-reset guards on SwitchPanicSave.c and SwitchPanicEarly.c: Tegra210/T210B01 hangs on PMC_MAIN_RST while
// SCLK runs on PLLP, so pmc_reset() calls PSCI SYSTEM_RESET first and resets SCLK to POR before the PMC_MAIN_RST
// fallback, using the architectural counter so early panics do not depend on kernel clock state.
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

TEST(SwitchPanicSave, PmcResetCallsPsciSystemResetAndResetsSclkBeforeFallback)
{
    const std::string source = SourceText("../SwitchPanicSave.c");
    const CodeText text(source);
    EXPECT_TRUE(text.has("#define PSCI_SYSTEM_RESET UINT64_C(0x84000009)"));
    EXPECT_TRUE(text.has("#define CAR_PA UINT64_C(0x60006000)"));
    EXPECT_TRUE(text.has("#define CAR_SCLK_BURST_POLICY 0x028u"));
    EXPECT_TRUE(text.has("#define CAR_SUPER_SCLK_DIVIDER 0x030u"));
    EXPECT_TRUE(text.has("#define CAR_SCLK_POR 0x10000000u"));

    const CodeText reset = Block(source, "pmc_reset(void)");
    EXPECT_TRUE(reset.before("~PMC_SCRATCH0_MODES", "\"smc #0\""));
    EXPECT_TRUE(reset.before("register uint64_t x0 __asm__(\"x0\") = PSCI_SYSTEM_RESET;", "\"smc #0\""));
    EXPECT_TRUE(reset.before("\"smc #0\"", "car[CAR_SCLK_BURST_POLICY / 4] = CAR_SCLK_POR;"));
    EXPECT_TRUE(reset.before("car[CAR_SCLK_BURST_POLICY / 4] = CAR_SCLK_POR;", "car[CAR_SUPER_SCLK_DIVIDER / 4] = 0;"));
    EXPECT_TRUE(reset.before("car[CAR_SUPER_SCLK_DIVIDER / 4] = 0;", "wait_us(2);"));
    EXPECT_TRUE(reset.before("wait_us(2);", "pmc[PMC_CNTRL / 4] = pmc[PMC_CNTRL / 4] | PMC_MAIN_RST;"));
    EXPECT_TRUE(reset.before("pmc[PMC_CNTRL / 4] = pmc[PMC_CNTRL / 4] | PMC_MAIN_RST;", "\"wfi\""));
    EXPECT_FALSE(reset.has("mach_absolute_time"));
    EXPECT_FALSE(reset.has("nanoseconds_to_absolutetime"));
}

TEST(SwitchPanicSave, CarMappingAndEarlyWaitAvoidKernelClockState)
{
    const std::string source = SourceText("../SwitchPanicSave.c");
    const CodeText init = Block(source, "void switch_panic_save_init(void)");
    EXPECT_TRUE(init.has("ml_io_map((vm_offset_t)CAR_PA, 4096)"));

    const CodeText early = Block(source, "void switch_panic_save_early(");
    EXPECT_TRUE(early.has("car = (volatile uint32_t *)(uintptr_t)CAR_PA;"));
    EXPECT_TRUE(early.has("wait_us("));
    EXPECT_FALSE(early.has("mach_absolute_time"));
    EXPECT_FALSE(early.has("nanoseconds_to_absolutetime"));

    const CodeText earlyMap(SourceText("../SwitchPanicEarly.c"));
    EXPECT_TRUE(earlyMap.has("#define MMIO_PA UINT64_C(0x40000000)"));

    const CodeText pending = Block(source, "const char *switch_panic_save_pending(");
    EXPECT_TRUE(pending.has("reboot_arg ? reboot_arg : SCREEN_REBOOT_S"));
}

TEST(SwitchPanicSave, T210B01ProgramsBootromPmicResetCommands)
{
    constexpr uint32_t kBlock0 = 0x806f033cu;
    constexpr uint32_t kData0 = 0x99422016u;
    constexpr uint32_t kData1 = 0x00008041u;
    unsigned sum = 0;
    for (const uint32_t word : {kBlock0, kData0, kData1}) {
        for (unsigned shift = 0; shift < 32; shift += 8)
            sum += (word >> shift) & 0xffu;
    }
    EXPECT_EQ(sum & 0xffu, 0u);

    const std::string source = SourceText("../SwitchPanicSave.c");
    const CodeText text(source);
    EXPECT_TRUE(text.has("#define PMC_BR_COMMAND_BASE (0x400u + 0x908u)"));
    EXPECT_TRUE(text.has("#define PMC_BR_CMD_HEADER 0x00005152u"));
    EXPECT_TRUE(text.has("#define PMC_BR_CMD_BLOCK0 0x806f033cu"));
    EXPECT_TRUE(text.has("#define PMC_BR_CMD_DATA0 0x99422016u"));
    EXPECT_TRUE(text.has("#define PMC_BR_CMD_DATA1 0x00008041u"));
    EXPECT_TRUE(text.has("#define APB_MISC_PA UINT64_C(0x70000000)"));
    EXPECT_TRUE(text.has("#define APB_MISC_GP_HIDREV 0x804u"));

    const CodeText detect = Block(source, "detect_t210b01(const volatile uint32_t *apb_misc)");
    EXPECT_TRUE(detect.has("apb_misc[APB_MISC_GP_HIDREV / 4]"));
    EXPECT_TRUE(detect.has("((hidrev >> 8) & 0xffu) == 0x21u && ((hidrev >> 4) & 0xfu) >= 2u"));

    const CodeText program = Block(source, "program_t210b01_bootrom_reset(void)");
    EXPECT_TRUE(program.has("if (!pmc || !t210b01)"));
    EXPECT_TRUE(
        program.before("pmc[PMC_BR_COMMAND_BASE / 4] = 0;", "pmc[PMC_BR_COMMAND_BASE / 4 + 1] = PMC_BR_CMD_BLOCK0;"));
    EXPECT_TRUE(program.before("pmc[PMC_BR_COMMAND_BASE / 4 + 3] = PMC_BR_CMD_DATA1;",
                               "pmc[PMC_BR_COMMAND_BASE / 4] = PMC_BR_CMD_HEADER;"));

    const CodeText init = Block(source, "void switch_panic_save_init(void)");
    EXPECT_TRUE(init.before("switch_ram_reserved(", "ml_io_map((vm_offset_t)APB_MISC_PA, 4096)"));
    EXPECT_TRUE(init.before("t210b01 = detect_t210b01(apb_misc);", "program_t210b01_bootrom_reset();"));

    const CodeText watchdog = Block(source, "arm_watchdog(unsigned seconds)");
    EXPECT_TRUE(watchdog.before("program_t210b01_bootrom_reset();", "tmr[WDT0_CMD / 4] = 1u;"));

    const CodeText reset = Block(source, "pmc_reset(void)");
    EXPECT_TRUE(reset.before("program_t210b01_bootrom_reset();", "\"smc #0\""));

    const CodeText early = Block(source, "void switch_panic_save_early(");
    EXPECT_TRUE(early.before("t210b01 = detect_t210b01(", "program_t210b01_bootrom_reset();"));
}
