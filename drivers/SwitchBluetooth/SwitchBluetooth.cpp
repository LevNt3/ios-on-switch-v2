// SPDX-License-Identifier: BSD-2-Clause-Patent
// Switch OLED Bluetooth: the BCM4356A3's Bluetooth core on UART-D, brought up here and handed to iOS's Bluetooth
// daemons as the H4 byte stream they open on an iPad. Boot-arg switch-no-bt turns it off; see SwitchBluetooth.h.
//
// Hardware (switchroot tegra210b01-nx-common.dtsi / tegra210b01-fric-{gpio,pinmux}.dtsi, the OLED DTB):
// serial@70006300 is "nvidia,tegra114-hsuart" with a "brcm,bcm43438-bt" child: max-speed 3000000, RTS/CTS on
// uart4_{tx,rx,rts,cts}_pi4..7 (function uartd), shutdown-gpios PH4 (BT_REG_ON, active high), device-wakeup-gpios
// PH3 (active low), PH5 the chip's host wake (input). Interrupt: GIC SPI 90, level high = INTID 122 (Linux
// tegra210.dtsi:655 `interrupts = <GIC_SPI 90 IRQ_TYPE_LEVEL_HIGH>`; OLED DTB serial@70006300 `<0x00 0x5a 0x04>`;
// MyEcoria/nxk user/bluetooth "UART-D interrupt: SPI 90").
//
// Bring-up (MyEcoria/nxk user/bluetooth/src/{main,bcm,uart}.rs, proven on a Switch; Linux hci_bcm.c / btbcm.c):
// BT_REG_ON low 50 ms, high, 200 ms; HCI Reset at 115200; Broadcom 0xFC18 to 3 Mbaud; 0xFC2E download minidriver,
// 50 ms; the .hcd's own records (0xFC4C Write_RAM ... 0xFC4E Launch_RAM); 500 ms; the patched firmware restarts
// at 115200: Reset, 0xFC18 to 3 Mbaud again, Reset; 0xFC27 sleep mode off (BT_WAKE stays asserted); 0xFC01 BD
// address. A Hardware Error event means only a power cycle helps (nxk: Erista's first bring-up after a cold boot
// gets one for seconds), so the first bring-up retries with 1-8 s pauses.
//
// Why the kernel does the firmware (path "b"), from 21H461's /usr/sbin/BlueTool and /usr/sbin/bluetoothd: on an
// iPad, bluetoothd asks BlueTool (XPC "RunBuiltinScript" {script: boot}) to power and patch the chip. BlueTool picks a
// compiled-in boot function and .hcd from a 247-entry table keyed on MobileGestalt ProductHash, the chip it derives
// from HCI Read Local Version's LMP subversion (BCM4355C0, 4350C5, 4357B1, ...; anything else is "BCM") and
// MobileGestalt WifiVendor. There is no BCM4356A3 entry, and its /etc/bluetool override scripts are read only on
// Vendor/Internal release types. So the controller must arrive ready.
//
// UART-D (Linux serial-tegra.c, T210 = tegra30_uart_chip_data: TX FIFO full in LSR bit 8, no TX FIFO reset in FIFO
// mode; hekate bdk/soc/uart.c and clock.c for the clock): a 16550 with 32-byte FIFOs and hardware RTS/CTS
// (MCR CTS_EN | RTS_EN). Clock source PLLP 408 MHz: 3 Mbaud through the UART fractional divider (8.5 -> 48 MHz,
// divisor latch 1), 115200 from undivided PLLP with divisor latch 221 (hekate clock_uart_use_src_div, uart_init;
// nxk notes Erista needed 115200 outside the 16x divider mode). Everything moves by interrupt: an
// IOFilterInterruptEventSource drains the RX FIFO into a ring and refills the TX FIFO from another (THRI at the
// 16-byte trigger) in primary context; its work loop action hands received bytes to the bring-up's HCI parser or to
// the connected client and wakes waiting writers. A full RX ring masks the RX interrupts; the FIFO then fills and
// RTS stops the chip, so nothing is lost. A wait that times out while the UART shows a pending, enabled condition
// for 50 ms more is a lost interrupt and panics with one line.
// The filter never leaves a condition it cannot clear asserted: a line held low (a core that is not driving its TX,
// so breaks), a stuck BI/FIFOE that comes straight back after the FIFO reset, an IIR condition that survives
// kFilterRounds, or a line that re-fires with IIR showing nothing (kIdleStorm; first cleared as serial-tegra clears
// latched interrupts, clearInterruptsLocked, and masked if it comes back) masks RX (maskRxFaultLocked) until the
// next flush (every bring-up step, every connect) or send (kickTx). Before r8 such a line re-fired the moment the
// filter returned, pinned CPU0 and froze the thread there for good, often holding the work-loop gate: stackshots
// stacks-2026-11-04-045010 (r6k) and -055657 (r7a, "BT Stack Stuck") show bluetoothd's connect 30 s on-core in
// ml_set_interrupts_enabled under the flush's runAction; r7b-r7d's first bring-up never ended (no line at all) and
// every connect timed out after kConnectWaitMs.
//
// TX by APB DMA (r15-offload; ../TegraAPBDMA): what bluetoothd sends (an A2DP stream to AirPods is ~45 KB/s; the
// firmware download at every bring-up ~40 KB) took a THR-empty interrupt per 16 bytes and two register accesses per
// byte. The TX ring now lives in DMA-able memory and leaves as serial-tegra's tegra_uart_start_next_tx sends it: from a
// 4-byte-aligned ring offset, whole 16-byte bursts contiguous to the ring's end go by channel 2 (UART-D's request line,
// flow-controlled by the UART, so CTS still holds the chip's pace), one end-of-count interrupt for the lot; the
// unaligned head and the tail below 16 bytes by PIO and THR-empty as before. The ring's tail moves when the channel's
// end-of-count is taken (txDone, primary interrupt context), which also starts what follows and wakes writers through
// the work loop. Lost interrupt: a transfer that the channel shows ended but no interrupt took, after the 50 ms grace,
// panics (checkDelivery). Never
// booted: a channel that does not open, or a transfer that has not moved with the TX FIFO empty and CTS asserted (the
// UART asked and the channel did not serve), turns TX DMA off for the boot with one line; the ring keeps every byte
// the channel did not take, and PIO sends it.
//
// RX by APB DMA (r17-iodma; SwitchBluetoothRxDma.h, ../TegraAPBDMA): at peak (two Joy-Cons' 59-byte HID reports at
// 120 Hz, AirPods' A2DP completions, LE scanning for AirDrop) every byte took two UART register reads and every 16 bytes
// an interrupt. Linux serial-tegra's RX DMA stops the channel at every packet end (RTS off, a 20 us burst wait, residue,
// PIO, restart); the Joy-Con rails' ring (../SwitchJoyCon) takes the 1-3 bytes below a 4-byte burst by PIO, which is
// safe only because a rail's Joy-Con says nothing until asked again: this controller sends whenever it has something,
// and a byte the channel took while PIO read the FIFO would reorder the H4 stream. So here the channel is the FIFO's
// only reader while the UART is in DMA mode (FCR DMA select, RX trigger 1): channel 3 (UART-D's request line, as TX)
// reads RBR 32 bits at a time, one byte a read, one word a byte (tegra_apbdma_start_rx_words), into transfers that
// always start at word 0 of rxBuf. The CPU takes what moved, cache lines invalidated, into the same ring and framing as
// PIO did, at two points only: the line going idle (EORD, 4 characters after the last byte, the PIO path's RX timeout:
// an isolated packet is one interrupt) and a transfer's end of count, which also starts the next one, sized
// (SwitchBluetoothRxDma.h) to end 5 bytes (the longest H4 header) past the end of the packet it starts in, so a packet
// sent back to back with the next, no idle between, is seen 5 characters after its end where PIO's 16-byte trigger took
// up to 16 (host model at the peak load, test/switch_bluetooth_rx_dma_test: 1531 interrupts/s and 0.96% of CPU0
// against 4343 and 4.5%, the worst HID report's last byte taken 30 us after it against 64). Nothing waits on a timer,
// no transfer is stopped while bytes may flow, no PIO read ever races the channel. A ring with no room for what moved
// leaves the rest in rxBuf and the next transfer unstarted: the FIFO fills and RTS holds the chip, as PIO's stall did;
// resumeRx takes it and starts the channel again. Leaving DMA mode (a flush, power off, a fault, a stuck BI/FIFOE that
// PIO's FIFO reset then takes, the checks below) turns DMA select off first and waits 4 us for a read the channel had
// started, so PIO again sees every byte in order. Line errors lose the framing until the next sync, as an errored byte
// did under PIO. Lost interrupt (checkDelivery): a transfer ended with no interrupt taken, or bytes moved with the line
// idle and no EORD taken, 50 ms on: one line, panic. Never booted (one line, RX by PIO for the boot): a channel that
// does not open; a first packet after power-on that is not an HCI event; bytes left in the FIFO across two line-idle
// interrupts with the channel not moving; and, until a line-idle interrupt has once delivered what the channel moved,
// moved bytes no interrupt took.
//
// Userland interface: kernel control "com.apple.uart.bluetooth" (one client), SOCK_STREAM, raw H4 both ways;
// TIOCGETA / TIOCSETA as SYSPROTO_CONTROL socket options carry a struct termios whose speed is applied to the UART
// (flow control stays on). That is what BlueTool's "device -D" opens (FUN_10001e988) and what bluetoothd's POSIX
// HCI driver opens when named (FUN_1000ddaa8); bluetoothd's unnamed default is the Skywalk variant
// "com.apple.uart.sk.bluetooth", so kern_exec.c names this one in bluetoothd's BT_HCI_TRANSPORT. Its
// chip-boot requests go to the BlueTool stand-in (BlueTool/BlueTool.c, shown at /usr/sbin/BlueTool from the Data
// overlay), which reports success: the work is done here. A client that sent anything leaves the chip in an unknown
// state (an original BlueTool would push its own baud rate and firmware), so the next connect brings the chip up
// again.
//
// BD address: the unit's own from the fuses (publishAddress), or Horizon's when deploy staged hekate's "Dump Joy-Con BT"
// (switchroot/joycon_mac.ini on the FAT, read there by tools/deploy/joycon_pairing.py and written to Data as
// kStagedAddressPath: 6 bytes, display order), as switchroot's U-Boot sets the controller to the host address in
// joycon_mac.bin so that Joy-Cons paired in Horizon reconnect without being paired again. bluetoothd must see one
// address for its whole life: it reads local-mac-address at its start (21H461 FindLocalMacAddress, "Got
// local-mac-address", before it connects) and the controller's (Read BD_ADDR) once its stack is up, and every classic
// link key it keeps carries the local address it was stored under. When its stack starts it drops each key stored
// under another one ("We have a link key for the wrong local device", "Not link key, result 150"), and a link key
// request for that device then finds none. Until r14 the staged address replaced the fuses' only at bluetoothd's
// first connect, after it had read local-mac-address: every boot's stack start dropped the Joy-Con and AirPods keys
// stored under the other address (two or three a boot in r7r's logs), and only the keys joyconpaird imported after
// that check were there for the boot. r7r 11:02:51 dropped the right Joy-Con's (imported
// just before) and kept the left's (just after); at 11:07:43-:46 the right one connected four times and dropped the
// link within 330 ms without authenticating, at :49 its link key request found no key, and after it was put back on
// the rail (re-import, 11:07:57) its key was found. So the staged address is published once Data is mounted, before
// launchd (switch_bluetooth_data_mounted, called by SwitchNVRAM's hook in load_init_program): bluetoothd reads it at
// its start, and its first connect writes it to the controller (0xFC01) before the stream is handed over. Every
// connect then hands the controller's address to the rail Joy-Con driver, which pairs rail Joy-Cons to it
// (switch_joycon_bluetooth_address, ../SwitchJoyCon/SwitchJoyCon.h).
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <os/log.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/fcntl.h>
#include <sys/reboot.h>
#include <sys/termios.h>
#include <sys/ttycom.h>
#include <sys/vnode.h>
#include <sys/conf.h>
#include <miscfs/devfs/devfs.h>
#include <string.h>
#include "SwitchBluetooth.h"
#ifndef SWITCH_IPSW_BUILD
#error "SwitchBluetooth requires the selected IPSW build"
#endif
#include "SwitchBluetoothLeFilter.h"
#include "SwitchBluetoothHci.h"
#include "SwitchBluetoothSleepLe.h"
#include "SwitchBluetoothPatch.h"
#include "firmware/payload.h"
#include "../../kits/SwitchDMA/SwitchDcache.h"
#include "../../kits/SwitchDT/SwitchDTProperty.h"
#include "../../kits/SwitchEndian/SwitchEndian.h"
#include "../../kits/SwitchMMIO/SwitchMMIOKernel.h"
#include "../../kits/SwitchRefusal/SwitchRefusal.h"
#include "SwitchBluetoothLinks.h"
#include "SwitchBluetoothRxDma.h"
#include "../../kits/SwitchLock/SwitchWorkSignal.h"
#include "SwitchCoex.h"
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
#define SWITCH_BT_STATS 1
#else
#define SWITCH_BT_STATS 0
#endif
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_TRACE) && SWITCH_BT_TRACE
#define SWITCH_BT_TRACE_ON 1
#else
#define SWITCH_BT_TRACE_ON 0
#endif
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
#include "SwitchBluetoothProbe.h"
#endif
#if DEVELOPMENT || DEBUG
#include <sys/mount.h>
#include "SwitchBluetoothRomDump.h"
#endif
#include "../ArmGIC/SwitchInterrupts.h"
#include "../TegraAPBDMA/TegraAPBDMA.h"
#include "../TegraGPIO/TegraGPIO.h"
#include "../SwitchSuspend/SwitchWake.h"
#include "../../kits/SwitchBootArgs/SwitchBootArgs.h"
#include "../../kits/SwitchTime/SwitchTime.h"

// The rail Joy-Con driver's strong definition wins when it is linked (../SwitchJoyCon/SwitchJoyCon.h).
extern "C" __attribute__((weak)) void switch_joycon_bluetooth_address(const uint8_t[6])
{}

// SwitchWLAN.cpp: the Wi-Fi infra channel in MHz while associated, else 0 (for AFH, "Coexistence").
extern "C" __attribute__((weak)) uint16_t swlan_awdl_infra_freq(void)
{
    return 0;
}

extern "C" __attribute__((weak)) int swlan_awdl_active(void)
{
    return 0;
}

// SwitchWLAN.cpp: the controller's link count, at every change (the Wi-Fi coexistence mode follows it).
extern "C" __attribute__((weak)) void switch_wlan_bt_links(unsigned)
{}

namespace {
constexpr vm_offset_t kUartPA = 0x70006000, kUartD = 0x300;  // UART-A page; UART-D at +0x300 (hekate uart.c)
constexpr vm_offset_t kCarPA = 0x60006000, kGpioPA = 0x6000D000, kPinmuxPA = 0x70003000, kFusePA = 0x7000F000;
constexpr uint32_t kIntid = 32 + 90;
constexpr uint32_t kPllpHz = 408000000;
constexpr uint32_t kInitBaud = 115200, kFastBaud = 3000000;
constexpr const char *kControlName = "com.apple.uart.bluetooth";
constexpr const char *kStagedAddressPath = "/private/var/Switch/bluetooth/host-address";  // see the header

// Clock and reset controller (hekate bdk/soc/clock.h, clock.c _clock_uart[3]): UARTD is bit 1 of the U registers.
enum : uint32_t {
    RST_DEVICES_U = 0x00c,
    CLK_OUT_ENB_U = 0x018,
    CLK_SOURCE_UARTD = 0x1c0,
    RST_DEV_U_SET = 0x310,
    RST_DEV_U_CLR = 0x314,
    CLK_ENB_U_SET = 0x330,
};

constexpr uint32_t kUartDBit = 1u << 1;

// The fuse block is readable only while clocked (CLK_OUT_ENB_H bit 7) and visible (MISC_CLK_ENB bit 28); an
// unclocked read stalls the bus (hekate clock_enable_fuse; SwitchWLANChip.cpp switch_wlan_mac).
enum : uint32_t {
    CLK_OUT_ENB_H = 0x014,
    MISC_CLK_ENB = 0x048
};

constexpr uint32_t kFuseClock = 1u << 7, kFuseVisible = 1u << 28;
constexpr uint32_t kFuseLotCode0 = 0x800 + 0x208;  // FUSE_OPT_LOT_CODE_0 (FUSE_BASE 0x7000F800 + 0x208)
constexpr uint32_t kUartDivEnable = 1u << 24;      // source bits 31:29 = 0 (PLLP); divider is 7.1 fixed point minus 1

// UART registers (4 bytes apart) and bits: Linux serial_reg.h + serial-tegra.c, hekate bdk/soc/uart.h.
enum : uint32_t {
    THR = 0x00,
    IER = 0x04,
    IIR = 0x08,
    FCR = 0x08,
    LCR = 0x0c,
    MCR = 0x10,
    LSR = 0x14,
    MSR = 0x18,
    SPR = 0x1c,
    IRDA_CSR = 0x20
};

enum : uint32_t {
    IER_RDI = 1u << 0,
    IER_THRI = 1u << 1,
    IER_RLSI = 1u << 2,
    IER_RTOIE = 1u << 4,  // RTOIE: Tegra RX timeout
    IER_EORD = 1u << 5,  // end of receive data: the line idle 4 characters (DMA mode; serial-tegra TEGRA_UART_IER_EORD)
    IER_RX = IER_RDI | IER_RLSI | IER_RTOIE,
    IER_RX_DMA = IER_RLSI | IER_RTOIE | IER_EORD,  // DMA mode: no RDI, the channel takes every byte
    IIR_NO_INT = 1u << 0,
    FCR_ENABLE = 1u << 0,
    FCR_CLEAR_RX = 1u << 1,
    FCR_CLEAR_TX = 1u << 2,
    FCR_DMA = 1u << 3,         // UART_FCR_DMA_SELECT: RX DMA requests (header "RX by APB DMA")
    FCR_RX_TRIG_1 = 0u << 6,   // DMA mode: a request per byte, one APB read each
    FCR_TX_TRIG_16 = 0u << 4,  // Tegra's TX trigger runs backwards: 0 = interrupt at 16 bytes left
    FCR_RX_TRIG_16 = 3u << 6,  // RX data interrupt above 16 bytes; the timeout one takes the rest (RX trigger below)
    LCR_8N1 = 3u,
    LCR_DLAB = 1u << 7,
    MCR_RTS = 1u << 1,
    MCR_CTS_EN = 1u << 5,
    MCR_RTS_EN = 1u << 6,
    LSR_DR = 1u << 0,
    LSR_ERRORS = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4),  // OE PE FE BI
    LSR_BI = 1u << 4,
    LSR_THRE = 1u << 5,
    LSR_TEMT = 1u << 6,
    LSR_FIFOE = 1u << 7,  // an errored character in the RX FIFO
    LSR_TXFIFO_FULL = 1u << 8,
    MSR_CTS = 1u << 4,
};

enum : uint32_t {
    ID_MODEM = 0,
    ID_TX = 1,
    ID_RX = 2,
    ID_LINE = 3,
    ID_EORD = 4,
    ID_RX_TIMEOUT = 6
};  // (IIR >> 1) & 7

constexpr uint32_t kFifoBytes = 32;
constexpr uint32_t kIrqRxBudget =
    64;  // RX bytes one interrupt moves before masking RX and handing the rest to the work loop
constexpr uint32_t kFilterRounds = 32;  // IIR conditions one interrupt services; more is one it cannot clear
constexpr uint32_t kRxDmaSettleUs = 4;  // leaving DMA mode: a read the channel had started lands (one byte, < 1 us)
constexpr uint32_t kFaultRun = 2;       // break / stuck-error events with no good byte between them that mask RX
// Interrupts in a row that find nothing to do, within kIdleStormNs: the line re-fires straight away with IIR showing
// nothing (one such entry after a real interrupt is the level line's deassert latency; ~1 ms apart is normal too).
constexpr uint32_t kIdleStorm = 64, kIdleStormNs = 1000000;

// GPIO (TegraGPIO.h numbering, gpio = port * 8 + pin) and its per-port registers; the masked copies at +0x80
// (bits 15:8 select, 7:0 value) change one pin without a read-modify-write, so TegraGPIO's pins are never touched.
constexpr unsigned PH3 = 7 * 8 + 3, PH4 = 7 * 8 + 4, PH5 = 7 * 8 + 5, PI4 = 8 * 8 + 4;

enum : uint32_t {
    GPIO_CNF = 0x00,
    GPIO_OE = 0x10,
    GPIO_OUT = 0x20,
    GPIO_IN = 0x30,
    GPIO_MSK = 0x80
};

inline uint32_t portReg(unsigned gpio, uint32_t reg)
{
    return (gpio >> 5) * 0x100 + ((gpio >> 3) & 3) * 4 + reg;
}

// Pinmux, low 7 bits of PINMUX_AUX (function 1:0, pull 3:2, tristate 4, park 5 cleared, input 6), as nxk's
// Pads::setup with the switchroot DT values (fric-pinmux.dtsi lines 750-780 and 1149-1173).
enum : uint32_t {
    PM_PULL_DOWN = 1u << 2,
    PM_PULL_UP = 2u << 2,
    PM_TRISTATE = 1u << 4,
    PM_INPUT = 1u << 6,
    PM_LOW = 0x7f
};

constexpr uint16_t kPadBtRst = 0x1c4;

struct Pad {
    uint16_t offset;
    uint8_t value;
};

constexpr Pad kPads[] = {
    {0x114, 0},                                      // uart4_tx_pi4: uartd, driven
    {0x118, PM_PULL_DOWN | PM_TRISTATE | PM_INPUT},  // uart4_rx_pi5
    {0x11c, 0},                                      // uart4_rts_pi6
    {0x120, PM_PULL_DOWN | PM_TRISTATE | PM_INPUT},  // uart4_cts_pi7
    {0x1c0, PM_PULL_UP | PM_INPUT},                  // ap_wake_bt_ph3: active-low wake, pulled high across SC7
    {kPadBtRst, PM_PULL_DOWN | PM_INPUT},            // bt_rst_ph4: pull follows power() so SC7/warmboot holds BT_REG_ON
    {0x1c8, PM_TRISTATE | PM_INPUT},                 // bt_wake_ap_ph5
};

// HCI (Bluetooth Core spec; Broadcom vendor commands as Linux btbcm.c / hci_bcm.c).
enum : uint16_t {
    OP_RESET = 0x0c03,
    OP_READ_LOCAL_NAME = 0x0c14,
    OP_READ_VERSION = 0x1001,
    OP_BCM_WRITE_BDADDR = 0xfc01,
    OP_BCM_UART_BAUD = 0xfc18,
    OP_BCM_SLEEP_MODE = 0xfc27,
    OP_BCM_MINIDRIVER = 0xfc2e,
    OP_BCM_WRITE_RAM = 0xfc4c,
    OP_BCM_LAUNCH_RAM = 0xfc4e,
};

enum : uint8_t {
    H4_COMMAND = 1,
    H4_ACL = 2,
    H4_SCO = 3,
    H4_EVENT = 4
};

enum : uint8_t {
    EV_COMMAND_COMPLETE = 0x0e,
    EV_COMMAND_STATUS = 0x0f,
    EV_HARDWARE_ERROR = 0x10
};

enum : uint8_t {
    EV_NUM_COMPLETED = 0x13,
    EV_LE_META = 0x3e,
    EV_VENDOR = 0xff,
    LE_ADV_REPORT = 0x02
};

#if SWITCH_BT_STATS
enum : uint8_t {
    EV_FLUSH_OCCURRED = 0x11
};  // {handle}: an ACL packet flushed after its flush timeout

constexpr uint16_t OP_READ_BUFFER_SIZE = 0x1005;  // returns {ACL length, SCO length, ACL packets, SCO packets}
#endif

#if SWITCH_BT_STATS
enum : uint8_t {
    LE_CONN_COMPLETE = 0x01,
    LE_ENH_CONN_COMPLETE = 0x0a
};
#endif

// LE commands bluetoothd's own (Apple-chip) choices meet on this controller (BLE section in the client-mode comments).
enum : uint16_t {
    OP_SET_EVENT_MASK = 0x0c01,
    OP_SET_EVENT_MASK_2 = 0x0c63,
    OP_WRITE_LE_HOST_SUPPORT = 0x0c6d,
    OP_LE_SET_ADV_PARAMS = 0x2006,
    OP_LE_SET_SCAN_ENABLE = 0x200c,
    OP_BCM_LE_META = 0xfce9,           // Broadcom LE meta VSC: sub-operation first (bluetoothd _BCM_LEMeta*)
    OP_BCM_MULTI_ADV_PARAMS = 0xfd4a,  // bluetoothd _BCM_SetMultipleAdvInstanceParams
    OP_ACCEPT_CONNECTION = 0x0409,     // Accept Connection Request {address, role} (SwitchBluetoothLinks.h)
    OP_LINK_KEY_REPLY = 0x040b,        // Link Key Request Reply {address, key[16]} (SwitchBluetoothLinks.h)
    OP_DISCONNECT = 0x0406,            // Disconnect {handle, reason}: Command Status, then Disconnection Complete
};

// 0xFCE9 sub-operations not passed on (BLE section): enable features, PCF feature selection, PCF service UUID (and
// its V2/V3 forms).
constexpr uint8_t kRefusedLeMeta[] = {0x01, 0x05, 0x07, 0x50, 0x61};
constexpr uint16_t kAdvIntervalMinNonConnectable = 0x00a0;  // 100 ms: Core 4.x, LE Set Advertising Parameters
constexpr uint8_t kHciVersion50 = 9;                        // Core 5.0 dropped that minimum
// Client-mode completion fix (frameRx): the one command that has no completion event, the LE controller OGF, the
// vendor OGF, and the status bluetoothd already copes with for vendor commands this controller lacks.
constexpr uint16_t OP_HOST_NUMBER_OF_COMPLETED_PACKETS = 0x0c35;
constexpr uint16_t kOgfLe = 0x08, kOgfVendor = 0x3f;
constexpr uint8_t kUnknownCommand = 0x01;
constexpr uint32_t kMaxPending = 16;
constexpr uint16_t kBroadcom = 0x000f;

constexpr uint32_t kPowerOffMs = 50, kPowerOffAfterErrorMs = 500, kPowerOnMs = 200;  // nxk POWER_OFF/ON_MS
constexpr uint32_t kMinidriverMs = 50, kLaunchMs = 500;                              // btbcm, nxk LAUNCH_MS
constexpr uint32_t kCommandMs = 500, kRecordMs = 1000, kGraceMs = 50;
constexpr uint32_t kWriteMs = 2000, kInjectMs = 100, kWakeProbeMs = 200, kConnectWaitMs = 15000;
constexpr uint32_t kClientTxBytes = 32768;
constexpr uint32_t kRetrySeconds[] = {1, 2, 4, 8};
// A bring-up attempt takes about a second and, every wait in it being bounded, ~20 s at worst; a connect less. One
// still running after this has stopped for a reason the driver does not know, and says so once (watch()).
constexpr uint32_t kStuckMs = 60000;
constexpr uint32_t kRingBytes = 16384;
constexpr uint32_t kDeliverMaxBytes = kRingBytes;
constexpr unsigned kDeliverMaxRounds = 4;
static_assert((SWITCH_BT_RX_DMA_WORDS * sizeof(uint32_t)) % SWITCH_DCACHE_LINE == 0,
              "RX DMA buffer must be cache-line aligned for outward dc ivac");
#if SWITCH_BT_STATS
constexpr uint32_t kStatsMs = 10000;          // the stats line: at most this often, and only after traffic (logStats)
constexpr uint32_t kStatsRoutineWindows = 6;  // routine LE scanning only: one line per 6 windows (a minute)
#endif
#if SWITCH_BT_TRACE_ON
constexpr uint32_t kTraceEntries = 80, kTraceParams = 24;
constexpr uint32_t kLinkTraceLines = 600;  // link trace lines a boot (os_log; "Links" section)
constexpr uint16_t kTracedSetup[] = {0x1003, 0x1005, 0x1009, 0x0c31, 0x0c33, 0x0c56,
                                     0x0c7a, 0x0c24, 0x0c18, 0x0c16, 0x0c47, 0x0c43};
#endif
#if SWITCH_BT_STATS || SWITCH_BT_TRACE_ON || ((DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE)
constexpr uint32_t kTraceReturn = 12;
#endif

inline uint16_t le16(const uint8_t *p)
{
    return switch_le16(p);
}

inline unsigned flag(uint32_t value, uint32_t mask)
{
    return (value & mask) ? 1 : 0;
}

// Header bytes after an outgoing packet's H4 type: a command's 3, ACL's 4, SCO's 3; 0 for anything else.
inline uint8_t txHeaderBytes(uint8_t type)
{
    switch (type) {
    case H4_COMMAND:
    case H4_SCO:
        return 3;
    case H4_ACL:
        return 4;
    default:
        return 0;
    }
}

// Header bytes after an incoming packet's H4 type: an event's 2, ACL's 4, SCO's 3; 0 for anything else.
inline uint8_t rxHeaderBytes(uint8_t type)
{
    switch (type) {
    case H4_EVENT:
        return 2;
    case H4_ACL:
        return 4;
    case H4_SCO:
        return 3;
    default:
        return 0;
    }
}

// A .hcd is HCI commands back to back (opcode, length, parameters): Write_RAM records, Launch_RAM last.
bool validPatch(const uint8_t *p, uint32_t size)
{
    uint32_t at = 0;
    uint32_t records = 0;
    uint16_t op = 0;
    while (at + 3 <= size) {
        op = le16(p + at);
        if (op != OP_BCM_WRITE_RAM && op != OP_BCM_LAUNCH_RAM)
            return false;
        at += 3u + p[at + 2];
        ++records;
    }
    return (records != 0u) && at == size && op == OP_BCM_LAUNCH_RAM;
}

// Single producer, single consumer; indices run free and are masked on use.
struct Ring {
    uint8_t *data;
    uint32_t head, tail;

    uint32_t used() const
    {
        return __atomic_load_n(&head, __ATOMIC_ACQUIRE) - __atomic_load_n(&tail, __ATOMIC_ACQUIRE);
    }

    uint32_t space() const
    {
        return kRingBytes - used();
    }
};

// H4 framing of what the controller sends while the kernel itself talks to it.
struct H4Parser {
    uint8_t state;  // 0 packet type, 1 header, 2 payload
    uint8_t type, need, have;
    uint8_t header[4];
    uint16_t length, got;
    uint8_t payload[255];
};

struct TxFrame {
    uint8_t state, type, have, need;
    uint8_t header[4];
    uint32_t left;
};

size_t advanceTxFrame(TxFrame &f, bool &lost, const uint8_t *bytes, size_t length)
{
    if (lost)
        return length;
    size_t i = 0;
    while (i < length && !lost) {
        if (f.state == 0) {
            f.type = bytes[i++];
            f.need = txHeaderBytes(f.type);
            f.have = 0;
            if (f.need) {
                f.state = 1;
            } else {
                lost = true;
            }
        } else if (f.state == 1) {
            f.header[f.have++] = bytes[i++];
            if (f.have < f.need)
                continue;
            f.left = f.type == H4_ACL ? le16(f.header + 2) : f.header[2];
            f.state = f.left ? 2 : 0;
            if (!f.state)
                break;
        } else {
            const size_t skip = length - i < f.left ? length - i : f.left;
            i += skip;
            f.left -= static_cast<uint32_t>(skip);
            if (!f.left) {
                f.state = 0;
                break;
            }
        }
    }
    return lost ? length : i;
}

enum : uint32_t {
    kWorkDeliver = 1u << 0,
    kWorkCoex = 1u << 1,
    kWorkBtwake = 1u << 2,
    kWorkRxDmaStop = 1u << 3,
    kWorkRxFifoReset = 1u << 4,
    kWorkConnectWake = 1u << 5,
#if DEVELOPMENT || DEBUG
    kWorkRomAllocDone = 1u << 6,
#endif
};

enum State {
    kStarting,
    kBusy,
    kReady,
    kFailed
};

enum Mode {
    kIdle,
    kKernel,
    kClient
};  // who receives the controller's bytes
}

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage (its kalloc type view)
class SwitchBluetooth : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchBluetooth)

        volatile uint8_t *uart = nullptr,
                         *car = nullptr, *gpio = nullptr, *pinmux = nullptr;
    IOWorkLoop *loop = nullptr;
    IOCommandGate *gate = nullptr;
    SwitchWorkSignal *workSignal = nullptr;
    IOFilterInterruptEventSource *irq = nullptr;
    IOTimerEventSource *bringUpTimer = nullptr;
    IOTimerEventSource *baudTimer = nullptr;
    IOTimerEventSource *uartTimer = nullptr;
    IOTimerEventSource *injectTimer = nullptr;
    IOTimerEventSource *coexTimer = nullptr;
    IOTimerEventSource *lpmTimer = nullptr;
    IOTimerEventSource *stuckTimer = nullptr;
    IOSimpleLock *hwLock = nullptr;  // primary ISR (filter / APB DMA) <-> work loop UART registers & rings
    bool irqEnabled = false;
    bool hwReady = false;
    bool tornDown = false;
    Ring rx = {}, tx = {};
    uint32_t ier = 0, baud = 0;
    bool chipOn = false;              // BT_REG_ON high; RX interrupts are only on while it is (hwLock)
    bool rxStalled = false;           // RX interrupts masked: ring full or an interrupt's budget spent (hwLock)
    bool rxFault = false;             // RX masked until the next flush or send: see maskRxFaultLocked (hwLock)
    bool rxFifoResetPending = false;  // PIO stuck BI/FIFOE: reset deferred from primary ISR to work loop (hwLock)
    uint32_t rxFaultRun = 0;          // break / stuck-error events since the last good byte (hwLock)
    bool txWanted = false;            // work loop waits for ring space or an empty ring (hwLock)
    uint32_t pendingBaud = 0;         // client TIOCSETA baud switch waiting for TX drain (work loop)
    bool pendingBaudSettle = false;   // host baud changed, waiting for 2-char settle on baudTimer
    uint32_t irqs = 0, rxBytes = 0, txBytes = 0, lineErrors = 0, dropped = 0, resyncs = 0, hardwareErrors = 0;
    uint32_t idleIrqs = 0, rxResets = 0;  // interrupts that moved no byte; RX FIFO resets for a stuck BI/FIFOE
    tegra_apbdma_channel *txDma = nullptr;
    tegra_apbdma_buffer txBuf = {};
    uint32_t txDmaBytes = 0, txDmaRuns = 0;
    uint32_t txDmaIrqsAtStart = 0, txDmaGen = 0;
    bool txDmaOff = false, txQuiesced = false;
    static void txDone(void *context);
    void finishTxDmaFailure(uint32_t moved);
    tegra_apbdma_channel *rxDma = nullptr;
    tegra_apbdma_buffer rxBuf = {};
    bool rxDmaOn = false, rxDmaArmed = false, rxDmaOff = false, rxDmaProven = false, rxDmaChecked = false;
    bool rxDmaIdleFull = false;
    bool rxDmaStopPending = false, rxDmaStopKeep = false, rxDmaStopArmed = false;
    uint32_t rxDmaLength = 0, rxDmaTaken = 0, rxDmaIdleMoved = 0;
    uint32_t rxDmaIrqsAtStart = 0, rxDmaGen = 0;
    uint32_t rxDmaTransfers = 0, rxDmaEnds = 0, rxDmaIdleTakes = 0, rxDmaBytes = 0;
    const char *rxDmaFailed = nullptr;
    char rxDmaWhy[96] = {};
#if SWITCH_BT_STATS
    uint64_t isrTicks = 0;
#endif
    static void rxDone(void *context);
    bool takeRxDmaLocked(uint32_t movedBytes, bool ended);
    bool endRxDmaLocked();
    bool rxDmaIdleLocked(bool idle, bool lineError);
    void armRxDmaLocked();
    void enterRxDmaLocked();
    bool leaveRxDmaLocked(bool keep);
    void rxDmaFailedLocked(const char *why);
    void scheduleRxDmaStop();
    void completeRxDmaStop();
    uint32_t rxFaults = 0;  // times RX was masked for a fault
    uint32_t idleRun = 0;   // idle interrupts in a row (hwLock), the first at idleSince
    uint64_t idleSince = 0, idleStormAbs = 0;
    bool stormCleared = false;       // a storm got clearInterruptsLocked; the next one masks (hwLock)
    const char *lastFault = "none";  // what the last RX fault was, for describe() and a failed bring-up
    switch_bt_h4_frame rxFrame = {};
    bool rxPacketDone = false;  // a packet ended in the ring since the last wakeup
    bool framePackets = false;  // client mode: wake the work loop at packet ends only
    void frameByteLocked(uint8_t byte);
    void syncFramerLocked();

    // Kernel HCI (bring-up / sleep), work loop only.
    H4Parser h4 = {};
    uint16_t cmdOpcode = 0;
    bool cmdWaiting = false;

    // Userland side and framing, work loop only.
    kern_ctl_ref control = nullptr;
    State state = kStarting;
    Mode mode = kIdle;
    uint32_t client = 0;
    bool clientUsed = false, chipDirty = false, clientBlocked = false, clientChipLost = false;
    struct termios tio = {};

    // Client-mode HCI bookkeeping (frameRx / noteClientTx), work loop only.
    uint16_t sentCmds[kMaxPending] = {};
    uint32_t sentCount = 0;
    TxFrame txFrame = {};

    uint32_t rxPacketLeft = 0;  // bytes of the controller's packet being passed on still to go
    bool framingLost = false;   // either stream stopped parsing as H4: everything goes through untouched
    bool rxDrop = false;        // the packet being taken is a completion the client did not ask for: not passed on
    bool sentOverflow = false;  // a command left `sentCmds` unanswered: unknown completions pass as they come
    uint32_t completionFixes = 0, strayDrops = 0;
    uint16_t strayOps[8] = {};  // opcodes of the stray completions logged this boot
    uint32_t strayOpCount = 0;
    void resetClientFraming();
    size_t noteClientTx(const uint8_t *bytes, size_t length);
    void noteCommand(uint16_t opcode);
    bool frameRx(uint32_t avail);
    bool takePending(uint16_t opcode);
    uint16_t takeVendor();

    // BLE (client-mode comments): whole commands looked at before they go out, the answers given here.
    uint8_t hciVersion = 0;      // Read Local Version's HCI version at the last bring-up (0 unknown)
    uint8_t lastCredits = 1;     // the controller's Num_HCI_Command_Packets in its last completion (work loop)
    uint8_t answers[4][8] = {};  // Command Complete events made here, not yet passed on (work loop)
    uint32_t answerHead = 0, answerTail = 0;
    switch_le_filter leFilter = {};
    bool leApcf = false, leScanning = false, leCapsLogged = false;
    bool fwOffloadActive = false, fwOffloadLogged = false;
    bool answer(uint16_t opcode, uint8_t status, int sub);
    uint8_t *clientTxData = nullptr;
    switch_bt_tx_queue clientTx = {};
    switch_bt_hci_seq hciSeq = {};
    uint32_t injectTimerSeq = 0;
    bool txPaused = false;
    void signalDeliver();
    void pumpTx();
    void finishInjectResult(const switch_bt_hci_done &done);
    void onInjectComplete(uint8_t status, const uint8_t *ret, uint8_t retLength);
    static void injectTimerFired(OSObject *owner, IOTimerEventSource *sender);
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
    switch_bt_probe hciProbe = {};
#endif
#if SWITCH_BT_TRACE_ON
    struct Traced {
        uint16_t opcode;
        uint8_t sub;     // 0xFCE9's sub-operation, else 0
        uint8_t state;   // 1 sent, waiting for its completion; 2 logged
        uint8_t length;  // parameter bytes the command had
        uint8_t params[kTraceParams];
    } traced[kTraceEntries] = {};

    uint32_t tracedCount = 0;
#endif
#if SWITCH_BT_STATS
    struct Stats {
        uint32_t actions;                                // runs of the work loop handler
        uint32_t events, acl, sco;                       // controller packets passed to the client
        uint32_t cc, cs, nocp, le, vendor, otherEvents;  // events by code
        uint32_t leAdv, leAdvReports, leConn, leOther;   // LE meta events by sub-event
        uint32_t commands, leCommands, vendorCommands;   // client commands
        uint32_t answered, advFixed, scanOn, scanOff;    // answered here, intervals raised, LE scan enables
        uint32_t central;                                // gamepads accepted as central (acceptAsCentral)
    } st = {}, stLogged = {};

    struct Failed {
        uint16_t opcode;
        uint8_t status;
        uint32_t count;
    } failed[8] = {}, failedLogged[8] = {};  // completions with a non-zero status, by opcode (work loop)

    uint32_t irqsLogged = 0, rxBytesLogged = 0, txBytesLogged = 0;
    uint32_t rxDmaBytesLogged = 0, rxDmaTransfersLogged = 0, rxDmaEndsLogged = 0, rxDmaIdleTakesLogged = 0;
    uint32_t txDmaRunsLogged = 0;
    uint64_t isrTicksLogged = 0;
    uint64_t statsAt = 0;      // mach_absolute_time of the last stats line
    uint64_t statsWindow = 0;  // kStatsMs in absolute time units
    void countCompletion(uint16_t opcode, uint8_t result);
    void logStats(bool force);
#endif
    errno_t clientCommand(uint8_t *packet, size_t size);
    bool answerHere(uint16_t opcode, const uint8_t *params, uint8_t length);
    bool fixAdvertising(uint16_t opcode, uint8_t *params, uint8_t length);
#if SWITCH_BT_TRACE_ON
    void traceCommand(uint16_t opcode, const uint8_t *params, uint8_t length, bool answered);
    void traceCompletion(uint16_t opcode, bool status, uint8_t result, const uint8_t *ret, uint32_t retLength);
#endif
    bool passAnswers();
    bool clientRoom(size_t need);

    // Links ("Links" section, SwitchBluetoothLinks.h).
    switch_bt_links links = {};
    uint8_t roleAddr[6] = {};
    uint8_t role = SWITCH_BT_ROLE_UNKNOWN;
#if SWITCH_BT_TRACE_ON
    uint32_t linkLines = 0;
#endif
    switch_bt_requests requests = {};
    bool centralLogged = false;
    bool acceptAsCentral(uint8_t *params, uint8_t length);

    // Coexistence ("Coexistence" section, SwitchCoex.h).
    switch_coex_bt coex = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, SWITCH_COEX_NO_HANDLE, 0};
    void coexCommand(uint16_t opcode, const uint8_t *params, uint8_t length);
    uint16_t injectOp = 0;
    bool sleepInject = false, wakeProbeInject = false, wakeRestoreInject = false;
    switch_bt_sleep_le sleepLe = {};
    static constexpr uint8_t kInjectMax = sizeof(switch_le_command::params);
#if SWITCH_BT_STATS
    IOSimpleLock *coexLock = nullptr;  // leaf lock for lock-free SwitchWLAN coexSnapshot reads

    struct CoexSnap {
        bool valid;
        switch_coex_bt coex;
        unsigned acl;
        unsigned le;
        unsigned activeCount;
        uint16_t active[SWITCH_BT_LINKS];
        uint32_t held;
        uint16_t heldBy;
        uint16_t aclBuffers;
        uint32_t flushes;
    } coexSnap = {};

    uint32_t coexFlushes = 0, coexFlushesSeen = 0;
    uint16_t aclBuffers = 0;
    void publishCoexSnapshot();
#endif
    uint16_t afhMhz = 0;
    uint64_t afhCheckAt = 0;
    unsigned afhLinks = 0;
    bool afhSet = false, afhRefused = false;
    uint8_t rawLeScan[7] = {}, appliedLeScan[7] = {};
    uint8_t rawLeScanLen = 0, leScanFilterDup = 0;
    bool haveRawLeScan = false, haveAppliedLeScan = false;
    void scheduleCoex(uint64_t deadline = 0);
    void coexSync();
    static void coexTimerFired(OSObject *owner, IOTimerEventSource *sender);

    // System sleep (SwitchBluetooth.h), event-driven on the work loop; SwitchSuspend waits once on gate->commandSleep.
    bool asleep = false, slept = false, shuttingDown = false;
    bool sleepDone = true, sleepHostWake = false, sleepBoundary = false, sleepCmdUnanswered = false,
         sleepDrained = true, sleepClearTx = false;
    bool resumeBringUp = false, resumeBringUpInitial = false;
    bool disconnectPendingAfterSleep = false;

    enum SleepPhase : uint8_t {
        kSleepIdle = 0,
        kSleepWaitPending,
        kSleepDisconnect,
        kSleepDisconnectWait,
        kSleepPauseLe,
        kSleepModeCmd,
        kSleepDrain,
        kSleepUartWait,
        kSleepDmaStop,
        kSleepDmaSettle,
    };

    SleepPhase sleepPhase = kSleepIdle;
    uint16_t sleepHandles[SWITCH_BT_BUTTON_LINKS] = {};
    unsigned sleepHandleCount = 0, sleepHandleIdx = 0, sleepAsked = 0, sleepLinksDropped = 0;
    uint32_t sleepDiscBefore = 0;
    uint32_t disconnects = 0;
    IOInterruptEventSource *hostWakeIrq = nullptr;
    bool btwakeOpenState = false;  // atomic: true while /dev/btwake is open (XNU d_close fires only on last close)
    uint64_t lpmLastActivityAbs = 0;
    bool lpmEnabled = false, btWakeAsserted = true, lpmTimerArmed = false;
    bool isInternalInjectReply(uint32_t avail) const;
    bool injectClientCmd(uint16_t opcode, const uint8_t *params, uint8_t length, uint32_t timeoutMs);
    void startSleepOnLoop();
    void advanceSleepOnLoop();
    void finishSleepOnLoop();
    void onSleepCmdDone(int error);
    void wakeOnLoop();
    void finishWakeOnLoop();
    void completeWakeOnLoop();
    void stepWakeRestoreOnLoop();
    void onWakeRestoreDone(int error);
    void finishClientDisconnect();
    void onWakeProbeDone(int error);
    void notifyClientChipLost(const char *why);
    void wakeConnectWaiters();

    bool systemShuttingDown() const
    {
        return __atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || get_system_inshutdown() != 0 ||
               IOPMRootDomainGetWillShutdown() != 0;
    }

    void setBtWake(bool assertWake);
    void scheduleBtWakeRelease();
    static void lpmTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void hostWakeAction(OSObject *owner, IOInterruptEventSource *sender, int count);

public:
    bool sleep();
    void wake();
    void shutdown();
    void setBtwakeOpen(bool open);

    void signalConnectWake()
    {
        if (workSignal && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
            workSignal->trigger(kWorkConnectWake);
    }
#if SWITCH_BT_STATS
    bool coexSnapshot(switch_coex_bt *out, char *linksText, size_t size);
#endif
    void awdlActiveChanged();

private:
    uint8_t linkParams[255] = {};
#if SWITCH_BT_TRACE_ON
    char linkText[200] = {};
    void linkCommand(uint16_t opcode, const uint8_t *params, uint8_t length);
    void linkCompletion(uint16_t opcode, bool status, uint8_t result);
    void linkLog(const char *direction, const char *line, const switch_bt_link *last = nullptr);
#endif
#if SWITCH_BT_STATS
    switch_bt_links statsLinks = {};
    char statsHeld[520] = {};
    char statsLine[1024] = {};
#endif
    void linkEvent(uint8_t code, uint32_t length);

    const OSData *patch = nullptr;
    uint8_t address[6] = {};
    bool haveAddress = false;
    const char *addressFrom = "ADT";
    uint8_t chipAddress[6] = {};  // what the controller was last given (Write BD_ADDR), valid with chipAddressSet
    bool chipAddressSet = false;
    bool stagedChecked = false;
    bool adoptStagedAddress();
    void publishAddressProperties();

    // Off-workloop worker for IORegistry property updates and debug ROM dump alloc/flush (THREAD_CALL_OPTIONS_ONCE).
    IOSimpleLock *offloadLock = nullptr;
    thread_call_t offloadCall = nullptr;
    bool offloadStopping = false;
    bool offloadBringUpPropsPending = false;
    char offloadLocalName[256] = {};
    uint16_t offloadSubversion = 0;
    uint8_t offloadHciVersion = 0;
    uint32_t offloadBaud = 0;
    bool offloadErrorPropPending = false;
    char offloadError[128] = {};
    bool offloadAddrPending = false;
    uint8_t offloadAddr[6] = {};
    void queueBringUpProperties();
    void queueErrorProperty();
    void queueAddressProperties();
    void offloadWorker();
    static void offloadCallEntry(thread_call_param_t arg, thread_call_param_t);

    // Async UART reconfiguration, FIFO reset, and RX DMA stop settle stepped on uartTimer.
    enum UartStep : uint8_t {
        kUartIdle = 0,
        kUartDmaStopWait,
        kUartSetupReset,
        kUartSetupFifo,
        kUartSetupSettle,
        kUartFifoResetOff,
        kUartFifoResetOn,
    };

    enum UartDone : uint8_t {
        kUartDoneNone = 0,
        kUartDoneStart,
        kUartDoneWake,
        kUartDoneReenableRx,
        kUartDoneSendReset,
        kUartDoneSendPostReset,
        kUartDoneAfterBaud,
        kUartDoneClientConnect,
    };

    UartStep uartStep = kUartIdle;
    UartDone uartDone = kUartDoneNone;
    bool uartSetupRts = true;
    uint32_t uartSetupBaud = kInitBaud;
    bool uartFifoAfterDmaStop = false;
    bool uartStartDone = true;
    bool connectFlushDone = true, connectAborted = false;
    uint32_t connectWaiters = 0;
    bool connectWait = false;
    bool wakeDone = true;

    enum BuPhase : uint8_t {
        kBuIdle = 0,
        kBuPowerOffWait,
        kBuPowerOnWait,
        kBuBaudSettle,
        kBuResetCmd,
        kBuReadVerRom,
        kBuFastCmd,
        kBuFastSettle,
        kBuFastVerify,
        kBuMinidriverCmd,
        kBuMinidriverWait,
        kBuPatchRecord,
        kBuLaunchWait,
        kBuPostWakeHighWait,
        kBuPostResetCmd,
        kBuReadVerPost,
        kBuReadName,
        kBuProbeFw,
        kBuVendorCaps,
#if DEVELOPMENT || DEBUG
        kBuRomDumpAllocWait,
        kBuRomDump,
#endif
        kBuSleepMode,
        kBuWriteBdAddr,
        kBuReaddressCmd,
        kBuWakeProbe,
        kBuRetryWait,
        kBuCheckDeliveryGrace,
    };

    BuPhase buPhase = kBuIdle;
    BuPhase buAfterBaud = kBuIdle;
    BuPhase buFastReturn = kBuIdle;
    BuPhase buGraceReturn = kBuIdle;
    bool buInitialBoot = false;
    bool buFastOk = false;
    bool buPostFast = false;
    bool buWakeHighActive = false;
    uint8_t buResetStage = 0;
    uint8_t buTriesLeft = 0;
    uint8_t buHciVersion = 0;
    unsigned buAttempt = 0;
    uint32_t buOffMs = kPowerOffMs;
    uint32_t buOldBaud = 0;
    uint32_t buFaultsBefore = 0;
    uint16_t buRomSubversion = 0, buManufacturer = 0, buSubversion = 0;
    uint16_t buLastOp = 0;
    uint32_t buRecords = 0;
    char buLocalName[256] = {};
    char buWhy[128] = {};
    char buLastWhy[128] = {};
    switch_bt_hcd_iter buHcdIter = {};

    // Non-blocking delivery grace check snapshot (work loop only).
    const char *graceWhat = nullptr;
    uint32_t graceTxInFlight = 0;
    bool graceTxCheck = false;
    bool graceRxCheck = false;
    uint32_t graceRxSeen = 0, graceRxMoved = 0;
    bool graceUartCheck = false;
    uint32_t graceUartSeen = 0;

    void startBringUp(bool onlyReaddress, bool initialBoot);
    void beginPowerCycle();
    void startFastSwitch(BuPhase returnPhase);
    void finishFastSwitch(bool ok);
    void startResetStep();
    void startPostResetStep();
    void beginPatchDownload();
    void sendNextPatchRecord();
    void advanceAfterProbe();
    void finishBringUpSuccess();
    void failBringUp(const char *reason);
    void sendKernelCmd(uint16_t opcode, const uint8_t *params, uint8_t length, uint32_t timeoutMs, BuPhase waitPhase);
    void onBringUpCmdDone(int error, const uint8_t *data, uint8_t length);
    void onBringUpTimer();
    static void bringUpTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void baudTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void uartTimerFired(OSObject *owner, IOTimerEventSource *sender);
    bool startDeliveryGrace(const char *what, BuPhase returnPhase);
    void finishDeliveryGrace();

public:
    void kickReaddress();

private:
    const char *stuckWhat = nullptr;
    static void stuckTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void watch(const char *what);
    void unwatch();

    template <typename F> void onLoop(F &&fn)
    {
        gate->runAction(
            [](OSObject *, void *arg, void *, void *, void *) -> IOReturn {
                (*static_cast<F *>(arg))();
                return kIOReturnSuccess;
            },
            &fn);
    }

    // Registers and pins.
    void setPin(unsigned pin, uint32_t reg, bool on)
    {
        switch_mmio_write32(gpio, portReg(pin, reg) + GPIO_MSK, (1u << (pin & 7)) << 8 | (on ? 1u << (pin & 7) : 0));
    }

    bool pin(unsigned p, uint32_t reg) const
    {
        return (switch_mmio_read32(gpio, portReg(p, reg)) & (1u << (p & 7))) != 0u;
    }

    void setIrqEnabled(bool on);
    void setupPins();
    void power(bool on);
    uint32_t readLsrLocked();
    bool txBusy() const;
    bool txHasRoomOrWait(uint32_t need);
    bool txDrainedOrWait(bool armWait);
    void clearTxWanted();

    void beginResetRxFifo(UartDone done);
    void beginFlushRx(UartDone done);
    void finishFlushRx();
    void beginSetupUart(bool rts, uint32_t rate, UartDone done);
    void stepUartTimer();
    void cancelUartOps(bool restoreFifo);
    void maskRxFaultLocked(const char *what);
    bool rxFaultEventLocked(const char *what);
    void clearInterruptsLocked();
    void setBaudLocked(uint32_t rate);
    void beginHostBaud(uint32_t rate);
    void finishHostBaud();
    void describe(char *buffer, size_t size, bool readLsr = false);

    // Interrupt path.
    static bool filter(OSObject *owner, IOFilterInterruptEventSource *sender);
    static void irqAction(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void workHandler(void *context, uint32_t bits);
    bool drainRx(uint32_t &budget, bool stallWhenSpent);
    bool resumeRx();
    bool fillTx();
    void kickTx();
    void deliver();

    // Kernel HCI parser (work loop).
    void parse(const uint8_t *bytes, uint32_t length);
    void event(uint8_t code, const uint8_t *params, uint8_t length);
#if DEVELOPMENT || DEBUG
    struct RomDumpSlot {
        uint8_t *data;
        uint32_t capacity;
        uint32_t length;
        int readError;
        int probeError;
    };

    bool romDumped = false;
    bool romDumpReady = false;
    RomDumpSlot romDump[SWITCH_BT_ROM_DUMP_REGIONS] = {};
    RomDumpSlot buRomSlots[SWITCH_BT_ROM_DUMP_REGIONS] = {};
    bool offloadRomAllocPending = false;
    bool offloadRomAllocDone = false;
    bool offloadRomAllocOk = false;
    RomDumpSlot offloadRomAllocSlots[SWITCH_BT_ROM_DUMP_REGIONS] = {};
    bool offloadRomFlushPending = false;
    size_t buRomRegion = 0;
    uint32_t buRomOffset = 0;
    uint8_t buRomChunkLen = 0;
    bool buRomTailPhase = false;
    bool buRomAnyProbeStop = false;
    bool buRomVerifyCmd = false;
    bool startRomDumpIfRequested();
    void onRomDumpAllocDone();
    void sendNextRomDumpCmd();
    void onRomDumpCmdDone(int error, const uint8_t *data, uint8_t length);
    void finishRomDump(bool stalled);
#endif

    void setMode(Mode m);
    void teardown();

    // Kernel control.
    static errno_t ctlConnect(kern_ctl_ref ref, struct sockaddr_ctl *sac, void **unitinfo);
    static errno_t ctlDisconnect(kern_ctl_ref ref, u_int32_t unit, void *unitinfo);
    static errno_t ctlSend(kern_ctl_ref ref, u_int32_t unit, void *unitinfo, mbuf_t m, int flags);
    errno_t clientSend(u_int32_t unit, mbuf_t m);
    static errno_t ctlSetopt(kern_ctl_ref ref, u_int32_t unit, void *unitinfo, int opt, void *data, size_t len);
    static errno_t ctlGetopt(kern_ctl_ref ref, u_int32_t unit, void *unitinfo, int opt, void *data, size_t *len);
    static void ctlRcvd(kern_ctl_ref ref, u_int32_t unit, void *unitinfo, int flags);

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    void run();
#if DEVELOPMENT || DEBUG
    void flushRomDump();
#endif
};

OSDefineMetaClassAndStructors(SwitchBluetooth, IOService)

    namespace
{
    SwitchBluetooth *gDriver;
    bool gAddressFromFuses;
#if DEVELOPMENT || DEBUG
    bool gRomDataMounted;

    bool romDumpEnabled()
    {
        return switch_boot_flag("switch-bt-dump-rom");
    }

    int writeRomDumpFile(const char *filename, const uint8_t *bytes, uint32_t length, char *writtenPath,
                         size_t writtenPathSize)
    {
        static const char *const kDirs[] = {
            "/private/var/Switch/bluetooth",
            "/private/var/Switch",
        };
        vfs_context_t ctx = vfs_context_kernel();
        vnode_t vp = NULLVP;
        int error = ENOENT;
        writtenPath[0] = '\0';
        for (const char *dir : kDirs) {
            snprintf(writtenPath, writtenPathSize, "%s/%s", dir, filename);
            error = vnode_open(writtenPath, O_CREAT | FWRITE | O_NOFOLLOW, 0644, 0, &vp, ctx);
            if (!error)
                break;
            if (error != ENOENT)
                return error;
        }
        if (error)
            return error;
        uint32_t done = 0;
        while (!error && done < length) {
            const uint32_t chunk = length - done;
            int resid = 0;
            error = vn_rdwr(UIO_WRITE, vp, reinterpret_cast<caddr_t>(reinterpret_cast<uintptr_t>(bytes + done)),
                            static_cast<int>(chunk), static_cast<off_t>(done), UIO_SYSSPACE, IO_NOAUTH | IO_UNIT,
                            vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
            if (!error && resid == static_cast<int>(chunk))
                error = EIO;
            if (!error)
                done += chunk - static_cast<uint32_t>(resid);
        }
        if (!error) {
            struct vnode_attr va;
            VATTR_INIT(&va);
            VATTR_SET(&va, va_data_size, static_cast<uint64_t>(length));
            error = vnode_setattr(vp, &va, ctx);
        }
        if (!error)
            error = VNOP_FSYNC(vp, MNT_WAIT, ctx);
        const int closeError = vnode_close(vp, FWRITE, ctx);
        return error ? error : closeError;
    }
#endif

    // The staged address (see the header, "BD address"), looked for once Data is mounted, before launchd
    // (switch_bluetooth_data_mounted): atomic CAS kStagedUnread -> kStagedReading -> kStagedFound/kStagedNone.
    enum {
        kStagedUnread,
        kStagedReading,
        kStagedNone,
        kStagedFound,
    };

    int gStagedState = kStagedUnread;  // atomic; gStaged is written before kStagedFound is stored (release)
    uint8_t gStaged[6];

    // Single cached CAR mapping shared between publishAddress() and SwitchBluetooth::start().
    volatile uint8_t *mapCar()
    {
        static volatile uint8_t *gCar = nullptr;
        volatile uint8_t *mapped = __atomic_load_n(&gCar, __ATOMIC_ACQUIRE);
        if (mapped)
            return mapped;
        mapped = switch_mmio_map(kCarPA, 0x1000);
        if (mapped)
            __atomic_store_n(&gCar, mapped, __ATOMIC_RELEASE);
        return mapped;
    }

    // Leaf lock guarding gRailKeys between SwitchJoyConRail workloops and SwitchBluetooth's workloop.
    IOSimpleLock *gRailKeyLock = nullptr;
    switch_bt_rail_keys gRailKeys = {};

    bool patchRailLinkKey(uint8_t *params, uint8_t length)
    {
        IOSimpleLock *lock = __atomic_load_n(&gRailKeyLock, __ATOMIC_ACQUIRE);
        if (!lock)
            return false;
        IOSimpleLockLock(lock);
        const bool patched = switch_bt_rail_key_patch(&gRailKeys, params, length);
        IOSimpleLockUnlock(lock);
        return patched;
    }

    void clearRailLinkKey(const uint8_t addr[6])
    {
        IOSimpleLock *lock = __atomic_load_n(&gRailKeyLock, __ATOMIC_ACQUIRE);
        if (!lock)
            return;
        IOSimpleLockLock(lock);
        switch_bt_rail_key_clear(&gRailKeys, addr);
        IOSimpleLockUnlock(lock);
    }

    // kStagedAddressPath, read with the kernel's context: true with a unicast address in `out`. A missing file is the
    // normal case (no dump staged); anything else is one line and no staged address.
    bool readStagedAddress(uint8_t out[6])
    {
        vfs_context_t ctx = vfs_context_kernel();
        vnode_t vp = NULLVP;
        const int opened = vnode_open(kStagedAddressPath, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
        if (opened) {
            if (opened != ENOENT)
                IOLog("SwitchBluetooth: %s not opened (%d)\n", kStagedAddressPath, opened);
            return false;
        }
        uint8_t staged[7] = {};
        int resid = 0;
        const int error = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(staged), sizeof(staged), 0, UIO_SYSSPACE,
                                  IO_NOAUTH, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        vnode_close(vp, FREAD, ctx);
        static const uint8_t zero[6] = {};
        static const uint8_t ones[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
        // Exactly 6 bytes (one more asked for, so a longer file shows), a unicast address.
        if (error || resid != 1 || !memcmp(staged, zero, 6) || !memcmp(staged, ones, 6) || (staged[0] & 1)) {
            IOLog("SwitchBluetooth: %s is not a BD address (error %d, %d bytes); ignored\n", kStagedAddressPath, error,
                  static_cast<int>(sizeof(staged)) - resid);
            return false;
        }
        memcpy(out, staged, 6);
        return true;
    }

    int ensureStagedAddressLoaded(bool *loadedHere = nullptr)
    {
        if (loadedHere)
            *loadedHere = false;
        int expected = kStagedUnread;
        if (__atomic_compare_exchange_n(&gStagedState, &expected, kStagedReading, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE)) {
            uint8_t staged[6];
            if (readStagedAddress(staged)) {
                memcpy(gStaged, staged, sizeof(gStaged));
                __atomic_store_n(&gStagedState, kStagedFound, __ATOMIC_RELEASE);
                if (SwitchBluetooth *driver = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
                    driver->signalConnectWake();
                if (loadedHere)
                    *loadedHere = true;
                return kStagedFound;
            }
            __atomic_store_n(&gStagedState, kStagedNone, __ATOMIC_RELEASE);
            if (SwitchBluetooth *driver = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
                driver->signalConnectWake();
            return kStagedNone;
        }
        return expected;
    }

    // Where bluetoothd (/arm-io/bluetooth local-mac-address) and MobileGestalt (/chosen mac-address-bluetooth0) read
    // the address.
    void publishAddressBytes(const uint8_t bytes[6])
    {
        OSData *value = OSData::withBytes(bytes, 6);
        IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
        IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
        if (value && node)
            node->setProperty("local-mac-address", value);
        if (value && chosen)
            chosen->setProperty("mac-address-bluetooth0", value);
        OSSafeReleaseNULL(chosen);
        OSSafeReleaseNULL(node);
        OSSafeReleaseNULL(value);
    }

    // The rails pair seated Joy-Cons to the address bluetoothd reads at its start, before backboardd and
    // gamecontrollerd open their HID devices: pairing replaces a running Joy-Con's device, and done at bluetoothd's
    // first connect it took away both devices gamecontrollerd had just prepared. That connect then finds the same
    // address and pairs nothing.
    void announceAddressToRails()
    {
        const IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
        uint8_t unit[6];
        if (switch_dt_value(node, "local-mac-address", &unit))
            switch_joycon_bluetooth_address(unit);
        OSSafeReleaseNULL(node);
    }

    // The unit's own BD address, as U-Boot derives device_bt_mac (switchroot board/nintendo/switch/nintendo-switch.c
    // generate_and_set_serial): Nintendo's OUI 98:B6:E9, bits 23:16 and 15:8 of FUSE_OPT_LOT_CODE_0, its low byte + 1
    // (+2 is Wi-Fi's).
    void publishAddress()
    {
        if (__atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE) == kStagedFound)
            return;
        volatile uint8_t *car = mapCar();
        if (!car || !(switch_mmio_read32(car, CLK_OUT_ENB_H) & kFuseClock) ||
            !(switch_mmio_read32(car, MISC_CLK_ENB) & kFuseVisible))
            return;
        volatile uint8_t *fuse = switch_mmio_map(kFusePA, 0x1000);
        const uint32_t lot0 = fuse ? switch_mmio_read32(fuse, kFuseLotCode0) : 0;
        if (!lot0)
            return;
        const uint8_t unit[6] = {0x98,
                                 0xb6,
                                 0xe9,
                                 static_cast<uint8_t>(lot0 >> 16),
                                 static_cast<uint8_t>(lot0 >> 8),
                                 static_cast<uint8_t>(lot0 + 1)};
        publishAddressBytes(unit);
        gAddressFromFuses = true;
    }

    constexpr uint32_t kFifoResetFcr = FCR_RX_TRIG_16 | FCR_TX_TRIG_16;
}

// ---- Setup -------------------------------------------------------------------------------------------------------

void SwitchBluetooth::setIrqEnabled(bool on)
{
    if (!irq || irqEnabled == on)
        return;
    if (on)
        irq->enable();
    else
        irq->disable();
    irqEnabled = on;
}

uint32_t SwitchBluetooth::readLsrLocked()
{
    const uint32_t lsr = switch_mmio_read32(uart, LSR);
    if (lsr & LSR_ERRORS) {
        ++lineErrors;
        if (rxDmaOn)
            rxFrame.lost = true;
    }
    return lsr;
}

bool SwitchBluetooth::txBusy() const
{
    return (tx.used() != 0u) || (__atomic_load_n(&txDmaBytes, __ATOMIC_ACQUIRE) != 0u);
}

bool SwitchBluetooth::txHasRoomOrWait(uint32_t need)
{
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    const bool ok = tx.space() >= need;
    if (!ok)
        txWanted = true;
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    return ok;
}

bool SwitchBluetooth::txDrainedOrWait(bool armWait)
{
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    const bool drained = (tx.used() == 0u) && (__atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED) == 0u);
    if (drained) {
        txWanted = false;
    } else if (armWait) {
        txWanted = true;
    }
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    return drained;
}

void SwitchBluetooth::clearTxWanted()
{
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    txWanted = false;
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
}

void SwitchBluetooth::power(bool on)
{
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    chipOn = on;
    bool leftDma = false;
    if (!on) {
        leftDma = leaveRxDmaLocked(false);
        ier &= ~IER_RX;
        __atomic_store_n(&rxStalled, false, __ATOMIC_RELEASE);
        rxFifoResetPending = false;
        switch_mmio_write32(uart, IER, ier);
    }
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    switch_mmio_rmw32(pinmux, kPadBtRst, PM_LOW, (on ? PM_PULL_UP : PM_PULL_DOWN) | PM_INPUT);
    setPin(PH4, GPIO_OUT, on);
    if (leftDma && !asleep)
        scheduleRxDmaStop();
}

bool SwitchBluetooth::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    uart = switch_mmio_map(kUartPA, 0x1000);
    if (uart)
        uart += kUartD;
    car = mapCar();
    gpio = switch_mmio_map(kGpioPA, 0x1000);
    pinmux = switch_mmio_map(kPinmuxPA, 0x1000);
    hwLock = IOSimpleLockAlloc();
    offloadLock = IOSimpleLockAlloc();
#if SWITCH_BT_STATS
    coexLock = IOSimpleLockAlloc();
#endif
    offloadCall = thread_call_allocate_with_options(&SwitchBluetooth::offloadCallEntry, this,
                                                    THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
    rx.data = static_cast<uint8_t *>(IOMallocData(kRingBytes));
    tx.data = tegra_apbdma_alloc(kRingBytes, &txBuf) ? txBuf.va : static_cast<uint8_t *>(IOMallocData(kRingBytes));
    clientTxData = static_cast<uint8_t *>(IOMallocData(kClientTxBytes));
    if (clientTxData)
        switch_bt_tx_queue_init(&clientTx, clientTxData, kClientTxBytes);
    loop = IOWorkLoop::workLoop();
    gate = loop ? IOCommandGate::commandGate(this) : nullptr;
    workSignal = SwitchWorkSignal::withHandler(this, &SwitchBluetooth::workHandler, this);
    bringUpTimer = IOTimerEventSource::timerEventSource(this, &SwitchBluetooth::bringUpTimerFired);
    baudTimer = IOTimerEventSource::timerEventSource(this, &SwitchBluetooth::baudTimerFired);
    uartTimer = IOTimerEventSource::timerEventSource(this, &SwitchBluetooth::uartTimerFired);
    injectTimer = IOTimerEventSource::timerEventSource(this, &SwitchBluetooth::injectTimerFired);
    coexTimer = IOTimerEventSource::timerEventSource(this, &SwitchBluetooth::coexTimerFired);
    lpmTimer = IOTimerEventSource::timerEventSource(this, &SwitchBluetooth::lpmTimerFired);
    stuckTimer = IOTimerEventSource::timerEventSource(this, &SwitchBluetooth::stuckTimerFired);
    idleStormAbs = switch_abs_from_ns(kIdleStormNs);
#if SWITCH_BT_STATS
    statsWindow = switch_abs_from_ms(kStatsMs);
#endif
    if (!uart || !car || !gpio || !pinmux || !hwLock || !offloadLock || !offloadCall ||
#if SWITCH_BT_STATS
        !coexLock ||
#endif
        !rx.data || !tx.data || !clientTxData || !loop || !gate || !workSignal || !bringUpTimer || !baudTimer ||
        !uartTimer || !injectTimer || !coexTimer || !lpmTimer || !stuckTimer ||
        loop->addEventSource(gate) != kIOReturnSuccess || loop->addEventSource(workSignal) != kIOReturnSuccess ||
        loop->addEventSource(bringUpTimer) != kIOReturnSuccess || loop->addEventSource(baudTimer) != kIOReturnSuccess ||
        loop->addEventSource(uartTimer) != kIOReturnSuccess || loop->addEventSource(injectTimer) != kIOReturnSuccess ||
        loop->addEventSource(coexTimer) != kIOReturnSuccess || loop->addEventSource(lpmTimer) != kIOReturnSuccess ||
        loop->addEventSource(stuckTimer) != kIOReturnSuccess) {
        IOLog("SwitchBluetooth: out of memory or mappings\n");
        teardown();
        return false;
    }

    // The packager's /arm-io/bluetooth node (it is also the IOService bluetoothd finds by name). The patch must be
    // whole Write_RAM records ending in Launch_RAM before the chip ever sees it.
    if (const IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane)) {
        const OSData *data = switch_dt_data(node, "switch,patchram");
        if (data && validPatch(static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength())) {
            patch = data;
            patch->retain();
        } else if (data) {
            IOLog("SwitchBluetooth: switch,patchram is not a .hcd record list (%u bytes); ignored\n",
                  data->getLength());
        }
        if (switch_dt_value(node, "local-mac-address", &address)) {  // the unit's, see publishAddress()
            haveAddress = true;
            if (__atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE) == kStagedFound && !memcmp(address, gStaged, 6)) {
                addressFrom = "staged";
            } else if (gAddressFromFuses) {
                addressFrom = "fuses";
            }
        }
        node->release();
    }

    setupPins();
    hwReady = true;
    gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
        auto *self = static_cast<SwitchBluetooth *>(owner);
        self->uartStartDone = false;
        self->beginSetupUart(true, kInitBaud, kUartDoneStart);
        while (!self->uartStartDone)
            self->gate->commandSleep(&self->uartStartDone, THREAD_UNINT);
        return kIOReturnSuccess;
    });

    // UART-D's level interrupt (switch_interrupt_nub sleeps until ArmCpu has the GIC up).
    IOService *nub = switch_interrupt_nub(kIntid, false);
    irq = nub ? IOFilterInterruptEventSource::filterInterruptEventSource(this, &SwitchBluetooth::irqAction,
                                                                         &SwitchBluetooth::filter, nub, 0)
              : nullptr;
    if (!irq || loop->addEventSource(irq) != kIOReturnSuccess) {
        char gic[160];
        switch_interrupt_describe(kIntid, gic, sizeof(gic));
        panic("SwitchBluetooth: cannot attach the UART-D interrupt (INTID %u): %s", kIntid, gic);
    }
    // RX interrupts stay off: setupPins left the core unpowered (see power()); the first flush after power-on enables them.
    setIrqEnabled(true);
    if (IOService *wakeNub = tegra_gpio_interrupt_nub(PH5, TEGRA_GPIO_EDGE_BOTH)) {
        hostWakeIrq = IOInterruptEventSource::interruptEventSource(this, &SwitchBluetooth::hostWakeAction, wakeNub, 0);
        if (hostWakeIrq && loop->addEventSource(hostWakeIrq) == kIOReturnSuccess)
            hostWakeIrq->enable();
        else
            OSSafeReleaseNULL(hostWakeIrq);
    }
    // TX by DMA (header): the ring is sent by PIO without it.
    char why[128] = "the TX ring is not DMA-able";
    if (txBuf.va)
        txDma = tegra_apbdma_open(TEGRA_APBDMA_CH_UARTD_TX, loop, &SwitchBluetooth::txDone, this, why, sizeof(why));
    if (!txDma)
        IOLog("SwitchBluetooth: TX DMA off (%s): TX by THR-empty interrupt\n", why);
    // RX by DMA (header "RX by APB DMA"): PIO without it. DMA mode starts at the first flush after power-on.
    char rxWhy[128] = "no DMA-able memory for its buffer";
    if (tegra_apbdma_alloc(SWITCH_BT_RX_DMA_WORDS * 4, &rxBuf)) {
        switch_dcache_invalidate(rxBuf.va, rxBuf.size);
        rxDma = tegra_apbdma_open(TEGRA_APBDMA_CH_UARTD_RX, loop, &SwitchBluetooth::rxDone, this, rxWhy, sizeof(rxWhy));
        if (!rxDma)
            tegra_apbdma_free(&rxBuf);
    }
    if (!rxDma)
        IOLog("SwitchBluetooth: RX DMA off (%s): RX by interrupt per FIFO trigger\n", rxWhy);

    tio.c_iflag = IGNPAR;
    tio.c_cflag = CS8 | CREAD | CLOCAL | CRTSCTS;
    tio.c_ispeed = tio.c_ospeed = kFastBaud;
    registerService();
    return true;
}

void SwitchBluetooth::teardown()
{
    if (__atomic_exchange_n(&tornDown, true, __ATOMIC_ACQ_REL))
        return;
    SwitchBluetooth *expected = this;
    (void)__atomic_compare_exchange_n(&gDriver, &expected, static_cast<SwitchBluetooth *>(nullptr), false,
                                      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
    if (control) {
        (void)ctl_deregister(control);
        control = nullptr;
    }
    bool needRxDmaStop = false;
    if (loop && gate && gate->getWorkLoop() == loop) {
        onLoop([&] {
            if (bringUpTimer)
                bringUpTimer->cancelTimeout();
            if (baudTimer)
                baudTimer->cancelTimeout();
            if (uartTimer)
                uartTimer->cancelTimeout();
            if (injectTimer)
                injectTimer->cancelTimeout();
            if (coexTimer)
                coexTimer->cancelTimeout();
            if (lpmTimer)
                lpmTimer->cancelTimeout();
            if (stuckTimer)
                stuckTimer->cancelTimeout();
            lpmTimerArmed = false;
            if (hostWakeIrq)
                hostWakeIrq->disable();
            setIrqEnabled(false);
            if (workSignal)
                workSignal->disable();
            if (hwReady && uart && gpio && hwLock) {
                asleep = true;
                power(false);
                const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
                txQuiesced = true;
                ier = 0;
                switch_mmio_write32(uart, IER, 0);
                needRxDmaStop = rxDmaStopPending;
                rxDmaOn = rxDmaArmed = rxDmaStopPending = rxDmaStopKeep = rxDmaStopArmed = false;
                __atomic_store_n(&txDmaBytes, 0u, __ATOMIC_RELEASE);
                IOSimpleLockUnlockEnableInterrupt(hwLock, s);
            }
            if (offloadLock) {
                const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
                offloadStopping = true;
                offloadBringUpPropsPending = false;
                offloadErrorPropPending = false;
                offloadAddrPending = false;
#if DEVELOPMENT || DEBUG
                offloadRomAllocPending = false;
                offloadRomFlushPending = false;
#endif
                IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
            }
            uartStep = kUartIdle;
            uartDone = kUartDoneNone;
            uartFifoAfterDmaStop = false;
            if (!sleepDone) {
                sleepDone = true;
                gate->commandWakeup(&sleepDone, true);
            }
            if (!uartStartDone) {
                uartStartDone = true;
                gate->commandWakeup(&uartStartDone, true);
            }
            if (!connectFlushDone) {
                connectAborted = true;
                connectFlushDone = true;
                gate->commandWakeup(&connectFlushDone, true);
            }
            wakeProbeInject = false;
            wakeRestoreInject = false;
            switch_bt_sleep_le_reset(&sleepLe);
            clientChipLost = false;
            if (!wakeDone) {
                wakeDone = true;
                gate->commandWakeup(&wakeDone, true);
            }
            wakeConnectWaiters();
        });
    } else if (offloadLock) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
        offloadStopping = true;
        offloadBringUpPropsPending = false;
        offloadErrorPropPending = false;
        offloadAddrPending = false;
#if DEVELOPMENT || DEBUG
        offloadRomAllocPending = false;
        offloadRomFlushPending = false;
#endif
        IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    }
    if (offloadCall) {
        (void)thread_call_cancel_wait(offloadCall);
        thread_call_free(offloadCall);
        offloadCall = nullptr;
    }
    if (rxDma) {
        if (needRxDmaStop)
            delay_for_interval_with_leeway(kRxDmaSettleUs, 4, NSEC_PER_USEC);
        tegra_apbdma_stop(rxDma);
        rxDma = nullptr;
    }
    if (txDma) {
        tegra_apbdma_stop(txDma);
        txDma = nullptr;
    }
    auto detach = [this](auto *&src) {
        if (!src)
            return;
        if (loop && src->getWorkLoop() == loop)
            loop->removeEventSource(src);
        OSSafeReleaseNULL(src);
    };
    auto detachTimer = [&](IOTimerEventSource *&t) {
        if (t)
            t->cancelTimeout();
        detach(t);
    };
    if (irq) {
        setIrqEnabled(false);
        detach(irq);
    }
    if (hostWakeIrq) {
        hostWakeIrq->disable();
        detach(hostWakeIrq);
    }
    detachTimer(bringUpTimer);
    detachTimer(baudTimer);
    detachTimer(uartTimer);
    detachTimer(injectTimer);
    detachTimer(coexTimer);
    detachTimer(lpmTimer);
    detachTimer(stuckTimer);
    if (workSignal) {
        workSignal->disable();
        detach(workSignal);
    }
    detach(gate);
    OSSafeReleaseNULL(loop);
    if (rxBuf.memory)
        tegra_apbdma_free(&rxBuf);
    if (txBuf.memory) {
        tegra_apbdma_free(&txBuf);
        tx.data = nullptr;
    } else if (tx.data) {
        IOFreeData(tx.data, kRingBytes);
        tx.data = nullptr;
    }
    if (rx.data) {
        IOFreeData(rx.data, kRingBytes);
        rx.data = nullptr;
    }
    if (clientTxData) {
        IOFreeData(clientTxData, kClientTxBytes);
        clientTxData = nullptr;
    }
    OSSafeReleaseNULL(patch);
#if DEVELOPMENT || DEBUG
    for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i) {
        if (romDump[i].data)
            IOFreeData(romDump[i].data, romDump[i].capacity);
        romDump[i] = {};
        if (buRomSlots[i].data)
            IOFreeData(buRomSlots[i].data, buRomSlots[i].capacity);
        buRomSlots[i] = {};
        if (offloadRomAllocSlots[i].data)
            IOFreeData(offloadRomAllocSlots[i].data, offloadRomAllocSlots[i].capacity);
        offloadRomAllocSlots[i] = {};
    }
#endif
#if SWITCH_BT_STATS
    if (coexLock) {
        IOSimpleLockFree(coexLock);
        coexLock = nullptr;
    }
#endif
    if (offloadLock) {
        IOSimpleLockFree(offloadLock);
        offloadLock = nullptr;
    }
    if (hwLock) {
        IOSimpleLockFree(hwLock);
        hwLock = nullptr;
    }
}

void SwitchBluetooth::stop(IOService *provider)
{
    teardown();
    IOService::stop(provider);
}

void SwitchBluetooth::free()
{
    teardown();
    IOService::free();
}

// UART pads to the UART (GPIO CNF 0 = special function), BT_WAKE asserted (low) and BT_REG_ON low (core off),
// host wake an input. Masked GPIO writes only; nxk Pads::setup and power() order.
void SwitchBluetooth::setupPins()
{
    for (const Pad &pad : kPads)
        switch_mmio_rmw32(pinmux, pad.offset, PM_LOW, pad.value);
    for (unsigned p = PI4; p < PI4 + 4; ++p)
        setPin(p, GPIO_CNF, false);
    setPin(PH3, GPIO_OUT, false);
    setPin(PH3, GPIO_OE, true);
    setPin(PH3, GPIO_CNF, true);
    setPin(PH4, GPIO_OUT, false);
    setPin(PH4, GPIO_OE, true);
    setPin(PH4, GPIO_CNF, true);
    setPin(PH5, GPIO_OE, false);
    setPin(PH5, GPIO_CNF, true);
    (void)switch_mmio_read32(gpio, portReg(PH4, GPIO_OUT));
}

// Reset and clock UART-D asynchronously on uartTimer: 8N1, FIFOs on (RX trigger 16, TX trigger 16), target baud,
// hardware flow control.
void SwitchBluetooth::beginSetupUart(bool rts, uint32_t rate, UartDone done)
{
    uartTimer->cancelTimeout();
    uartSetupRts = rts;
    uartSetupBaud = rate;
    uartDone = done;
    uartFifoAfterDmaStop = false;
    uartStep = kUartSetupReset;
    switch_mmio_write32(car, RST_DEV_U_SET, kUartDBit);
    switch_mmio_write32(car, CLK_ENB_U_SET, kUartDBit);
    switch_mmio_write32(car, CLK_SOURCE_UARTD, 0);
    uartTimer->setTimeoutUS(10);
}

void SwitchBluetooth::cancelUartOps(bool restoreFifo)
{
    uartTimer->cancelTimeout();
    if (restoreFifo && uartStep == kUartFifoResetOff && hwLock) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        switch_mmio_write32(uart, FCR, kFifoResetFcr | FCR_ENABLE);
        (void)switch_mmio_read32(uart, SPR);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    const UartDone wasDone = uartDone;
    uartStep = kUartIdle;
    uartDone = kUartDoneNone;
    uartFifoAfterDmaStop = false;
    if (wasDone == kUartDoneWake && !wakeDone) {
        wakeDone = true;
        gate->commandWakeup(&wakeDone, true);
    }
    if (!connectFlushDone) {
        client = 0;
        connectAborted = true;
        connectFlushDone = true;
        gate->commandWakeup(&connectFlushDone, true);
    }
    wakeConnectWaiters();
}

void SwitchBluetooth::uartTimerFired(OSObject *owner, IOTimerEventSource *)
{
    static_cast<SwitchBluetooth *>(owner)->stepUartTimer();
}

void SwitchBluetooth::stepUartTimer()
{
    switch (uartStep) {
    case kUartIdle:
        return;
    case kUartDmaStopWait:
        completeRxDmaStop();
        return;
    case kUartSetupReset: {
        switch_mmio_write32(car, RST_DEV_U_CLR, kUartDBit);
        (void)switch_mmio_read32(car, RST_DEVICES_U);
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        switch_mmio_write32(uart, IER, 0);
        switch_mmio_write32(uart, LCR, LCR_8N1);
        switch_mmio_write32(uart, IRDA_CSR, 0);
        switch_mmio_write32(uart, FCR, FCR_ENABLE);
        (void)switch_mmio_read32(uart, SPR);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        uartStep = kUartSetupFifo;
        uartTimer->setTimeoutUS(20);
        return;
    }
    case kUartSetupFifo: {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        setBaudLocked(uartSetupBaud);
        switch_mmio_write32(uart, FCR, FCR_ENABLE | FCR_CLEAR_RX | FCR_CLEAR_TX | FCR_RX_TRIG_16 | FCR_TX_TRIG_16);
        switch_mmio_write32(uart, MCR, uartSetupRts ? MCR_CTS_EN | MCR_RTS_EN | MCR_RTS : MCR_CTS_EN);
        (void)switch_mmio_read32(uart, SPR);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        uartStep = kUartSetupSettle;
        uartTimer->setTimeoutUS(100);
        return;
    }
    case kUartSetupSettle: {
        uartStep = kUartIdle;
        const UartDone done = uartDone;
        uartDone = kUartDoneNone;
        if (done == kUartDoneStart) {
            uartStartDone = true;
            gate->commandWakeup(&uartStartDone, true);
        } else if (done == kUartDoneWake) {
            if (slept) {
                finishFlushRx();
                const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
                switch_mmio_write32(uart, MCR, MCR_CTS_EN | MCR_RTS_EN | MCR_RTS);
                IOSimpleLockUnlockEnableInterrupt(hwLock, s);
                setBtWake(true);
                switch_power_journal("SwitchBluetooth: wake: UART-D at %u baud again, awake LPM %s", baud,
                                     lpmEnabled ? "on" : "off");
            }
            finishWakeOnLoop();
            wakeDone = true;
            gate->commandWakeup(&wakeDone, true);
        }
        wakeConnectWaiters();
        return;
    }
    case kUartFifoResetOff: {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        switch_mmio_write32(uart, FCR, kFifoResetFcr | FCR_CLEAR_RX);
        switch_mmio_write32(uart, FCR, kFifoResetFcr | FCR_ENABLE);
        (void)switch_mmio_read32(uart, SPR);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        uartStep = kUartFifoResetOn;
        uartTimer->setTimeoutUS(20);
        return;
    }
    case kUartFifoResetOn: {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        switch_mmio_write32(uart, IER, ier);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        uartStep = kUartIdle;
        const UartDone done = uartDone;
        uartDone = kUartDoneNone;
        if (done == kUartDoneReenableRx) {
            const IOInterruptState s2 = IOSimpleLockLockDisableInterrupt(hwLock);
            if (chipOn && !__atomic_load_n(&rxFault, __ATOMIC_RELAXED) &&
                !__atomic_load_n(&rxStalled, __ATOMIC_RELAXED) && !asleep) {
                ier |= IER_RX;
                switch_mmio_write32(uart, IER, ier);
            }
            IOSimpleLockUnlockEnableInterrupt(hwLock, s2);
        } else if (done == kUartDoneSendReset) {
            finishFlushRx();
            if (!asleep && state == kBusy && buPhase == kBuResetCmd)
                sendKernelCmd(OP_RESET, nullptr, 0, kCommandMs, kBuResetCmd);
        } else if (done == kUartDoneSendPostReset) {
            finishFlushRx();
            if (!asleep && state == kBusy && buPhase == kBuPostResetCmd)
                sendKernelCmd(OP_RESET, nullptr, 0, kCommandMs, kBuPostResetCmd);
        } else if (done == kUartDoneAfterBaud) {
            finishFlushRx();
            if (!asleep && state == kBusy && buPhase == kBuBaudSettle) {
                const BuPhase next = buAfterBaud;
                buAfterBaud = kBuIdle;
                if (next == kBuResetCmd) {
                    sendKernelCmd(OP_RESET, nullptr, 0, kCommandMs, kBuResetCmd);
                } else if (next == kBuPostResetCmd) {
                    sendKernelCmd(OP_RESET, nullptr, 0, kCommandMs, kBuPostResetCmd);
                } else if (next == kBuFastSettle) {
                    sendKernelCmd(OP_READ_VERSION, nullptr, 0, kCommandMs, kBuFastVerify);
                } else if (next == kBuFastVerify) {
                    finishFastSwitch(false);
                }
            }
        } else if (done == kUartDoneClientConnect) {
            finishFlushRx();
            if (!asleep && client != 0)
                setMode(kClient);
            else
                connectAborted = true;
            connectFlushDone = true;
            gate->commandWakeup(&connectFlushDone, true);
        }
        wakeConnectWaiters();
        return;
    }
    }
}

// hekate clock_uart_use_src_div + uart_init. 3 M and 1 M come from PLLP through the fractional divider (8.5 ->
// 48 MHz, 25.5 -> 16 MHz, 16x oversampling, divisor latch 1); other rates from undivided PLLP and the divisor latch.
// IER and the data registers are banked behind DLAB, so the filter must not run meanwhile (hwLock held).
void SwitchBluetooth::setBaudLocked(uint32_t rate)
{
    uint32_t divisor = 1;
    if (rate == 3000000) {
        switch_mmio_write32(car, CLK_SOURCE_UARTD, kUartDivEnable | 15);
    } else if (rate == 1000000) {
        switch_mmio_write32(car, CLK_SOURCE_UARTD, kUartDivEnable | 49);
    } else {
        switch_mmio_write32(car, CLK_SOURCE_UARTD, 2);
        divisor = (8 * rate + kPllpHz) / (16 * rate);
    }
    switch_mmio_write32(uart, LCR, LCR_DLAB | LCR_8N1);
    switch_mmio_write32(uart, THR, divisor & 0xff);
    switch_mmio_write32(uart, IER, (divisor >> 8) & 0xff);
    switch_mmio_write32(uart, LCR, LCR_8N1);
    (void)switch_mmio_read32(uart, SPR);
    baud = rate;
}

// Clear latched interrupts, mask IER while the clock and divisor change; caller re-enables IER after a timer settle.
void SwitchBluetooth::beginHostBaud(uint32_t rate)
{
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    clearInterruptsLocked();
    switch_mmio_write32(uart, IER, 0);
    setBaudLocked(rate);
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
}

void SwitchBluetooth::finishHostBaud()
{
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    switch_mmio_write32(uart, IER, ier);
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
}

void SwitchBluetooth::baudTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchBluetooth *>(owner);
    if (!self->pendingBaudSettle)
        return;
    self->pendingBaudSettle = false;
    self->finishHostBaud();
}

// ---- Interrupt path ----------------------------------------------------------------------------------------------

// Primary interrupt context on CPU0 (every SPI targets it). Always returns false so GIC INTID 122 stays enabled
// across workloop dispatch; wakes the workloop through the lock-free SwitchBluetoothWorkSignal.
bool SwitchBluetooth::filter(OSObject *owner, IOFilterInterruptEventSource *)
{
    auto *self = static_cast<SwitchBluetooth *>(owner);
#if SWITCH_BT_STATS
    const uint64_t entered = mach_absolute_time();
#endif
    bool work = false;
    bool rxWork = false;
    bool idle = false;
    bool done = false;
    bool dmaRx = false;
    bool dmaLineError = false;
    bool dmaStuck = false;
    IOSimpleLockLock(self->hwLock);
    ++self->irqs;
    const uint32_t rxBefore = self->rx.head;
    const uint32_t txBefore = self->tx.tail;
    const uint32_t resetsBefore = self->rxResets;
    const uint32_t faultsBefore = self->rxFaults;
    const uint32_t errorsBefore = self->lineErrors;
    uint32_t budget = kIrqRxBudget;
    for (unsigned round = 0; round < kFilterRounds && !done; ++round) {
        const uint32_t iir = switch_mmio_read32(self->uart, IIR);
        if (iir & IIR_NO_INT) {
            done = true;
            break;
        }
        const uint32_t id = (iir >> 1) & 7;
        if (self->rxDmaOn && id != ID_TX && id != ID_MODEM) {
            if (!dmaRx) {
                switch_mmio_write32(self->uart, IER, self->ier | IER_RDI);
                switch_mmio_write32(self->uart, IER, self->ier & ~(IER_RX | IER_EORD));
            }
            dmaRx = true;
            idle |= id == ID_EORD || id == ID_RX_TIMEOUT;
            if (id == ID_LINE) {
                const uint32_t lsr = switch_mmio_read32(self->uart, LSR);  // the read clears the error bits
                if (lsr & LSR_ERRORS) {
                    ++self->lineErrors;
                    dmaLineError = true;
                }
                dmaStuck |= ((lsr & LSR_DR) == 0u) && ((lsr & (LSR_BI | LSR_FIFOE)) != 0u);
            }
            continue;
        }
        switch (id) {
        case ID_TX:
            work |= self->fillTx();
            break;
        case ID_RX_TIMEOUT:
            idle = true;
            [[fallthrough]];
        case ID_RX:
        case ID_LINE:
        case ID_EORD:
            rxWork |= self->drainRx(budget, true);
            break;
        case ID_MODEM:
            (void)switch_mmio_read32(self->uart, MSR);
            break;
        default:
            break;
        }
        if (__atomic_load_n(&self->rxStalled, __ATOMIC_RELAXED) || __atomic_load_n(&self->rxFault, __ATOMIC_RELAXED))
            done = true;
    }
    if (dmaRx)
        rxWork |= self->rxDmaIdleLocked(idle, dmaLineError);
    if (dmaStuck) {
        (void)self->leaveRxDmaLocked(true);
        rxWork = true;
    }
    const bool stalled = __atomic_load_n(&self->rxStalled, __ATOMIC_RELAXED);
    const bool faulted = __atomic_load_n(&self->rxFault, __ATOMIC_RELAXED);
    if (rxWork && self->framePackets && !self->rxFrame.lost && !self->rxPacketDone && !idle && !stalled && !faulted &&
        self->lineErrors == errorsBefore)
        rxWork = false;
    if (rxWork)
        self->rxPacketDone = false;
    work |= rxWork;
    if (!done) {
        self->maskRxFaultLocked("an IIR condition no read clears");
        if (!(switch_mmio_read32(self->uart, IIR) & IIR_NO_INT)) {
            self->ier = 0;
            switch_mmio_write32(self->uart, IER, 0);
        }
    }
    if (self->rx.head == rxBefore && self->tx.tail == txBefore && self->rxResets == resetsBefore &&
        self->rxFaults == faultsBefore) {
        ++self->idleIrqs;
        const uint64_t now = mach_absolute_time();
        if (!self->idleRun++)
            self->idleSince = now;
        if (self->idleRun >= kIdleStorm) {
            if (now - self->idleSince < self->idleStormAbs) {
                if (!self->stormCleared) {
                    self->clearInterruptsLocked();
                    self->stormCleared = true;
                } else if (!__atomic_load_n(&self->rxFault, __ATOMIC_RELAXED)) {
                    self->maskRxFaultLocked("an interrupt storm with IIR clear");
                } else {
                    self->ier = 0;
                    switch_mmio_write32(self->uart, IER, 0);
                }
            }
            self->idleRun = 0;
        }
    } else {
        self->idleRun = 0;
        self->stormCleared = false;
    }
    work |= self->rxFaults != faultsBefore;
    work |= __atomic_load_n(&self->rxDmaFailed, __ATOMIC_ACQUIRE) != nullptr;
    uint32_t workBits = work ? kWorkDeliver : 0u;
    if (self->rxDmaStopPending)
        workBits |= kWorkRxDmaStop;
    if (self->rxFifoResetPending)
        workBits |= kWorkRxFifoReset;
#if SWITCH_BT_STATS
    self->isrTicks += mach_absolute_time() - entered;
#endif
    IOSimpleLockUnlock(self->hwLock);
    if (workBits && self->workSignal)
        self->workSignal->trigger(workBits);
    return false;
}

void SwitchBluetooth::irqAction(OSObject *, IOInterruptEventSource *, int)
{}

// hwLock held. Reading LSR clears its error bits, so they are counted here; a byte with an error is still kept
// (H4 resynchronises on the next packet type).
bool SwitchBluetooth::drainRx(uint32_t &budget, bool stallWhenSpent)
{
    uint32_t head = rx.head;
    const uint32_t tail = __atomic_load_n(&rx.tail, __ATOMIC_ACQUIRE);
    bool any = false;
    uint32_t lsr = 0;
    while ((lsr = switch_mmio_read32(uart, LSR)) & LSR_DR) {
        if (lsr & LSR_ERRORS)
            ++lineErrors;
        if (head - tail == kRingBytes || budget == 0) {
            if (head - tail == kRingBytes || stallWhenSpent) {
                ier &= ~IER_RX;
                switch_mmio_write32(uart, IER, ier);
                __atomic_store_n(&rxStalled, true, __ATOMIC_RELEASE);
            }
            break;
        }
        const uint8_t byte = static_cast<uint8_t>(switch_mmio_read32(uart, THR));
        rx.data[head++ & (kRingBytes - 1)] = byte;
        if (lsr & LSR_ERRORS)
            rxFrame.lost = true;
        frameByteLocked(byte);
        --budget;
        any = true;
        if (lsr & LSR_BI) {
            if (rxFaultEventLocked("the line held low (break)"))
                break;
        } else if (!(lsr & LSR_ERRORS)) {
            rxFaultRun = 0;
        }
    }
    // T210 (serial-tegra tegra_uart_decode_rx_error): defer RX FIFO reset for stuck BI/FIFOE to the work loop.
    if (!__atomic_load_n(&rxFault, __ATOMIC_RELAXED) && !(lsr & LSR_DR) && (lsr & (LSR_BI | LSR_FIFOE)) &&
        !rxFaultEventLocked("a stuck BI/FIFOE")) {
        ier &= ~IER_RX;
        switch_mmio_write32(uart, IER, ier);
        rxFifoResetPending = true;
        ++rxResets;
    }
    rxBytes += head - rx.head;
    __atomic_store_n(&rx.head, head, __ATOMIC_RELEASE);
    return any || __atomic_load_n(&rxStalled, __ATOMIC_RELAXED) || __atomic_load_n(&rxFault, __ATOMIC_RELAXED) ||
           rxFifoResetPending;
}

void SwitchBluetooth::frameByteLocked(uint8_t byte)
{
    if (switch_bt_h4_frame_byte(&rxFrame, byte))
        rxPacketDone = true;
}

void SwitchBluetooth::syncFramerLocked()
{
    rxFrame = {};
    rxPacketDone = false;
    rxFrame.lost = framingLost;
    if (rxPacketLeft) {
        rxFrame.state = 2;
        rxFrame.left = rxPacketLeft;
    }
}

bool SwitchBluetooth::rxFaultEventLocked(const char *what)
{
    if (++rxFaultRun < kFaultRun)
        return false;
    maskRxFaultLocked(what);
    return true;
}

void SwitchBluetooth::maskRxFaultLocked(const char *what)
{
    (void)leaveRxDmaLocked(true);
    ier &= ~IER_RX;
    switch_mmio_write32(uart, IER, ier);
    if (!__atomic_load_n(&rxFault, __ATOMIC_RELAXED))
        ++rxFaults;
    __atomic_store_n(&rxFault, true, __ATOMIC_RELEASE);
    rxFaultRun = 0;
    lastFault = what;
}

void SwitchBluetooth::clearInterruptsLocked()
{
    switch_mmio_write32(uart, IER, ier | IER_RDI);
    (void)switch_mmio_read32(uart, IER);
    switch_mmio_write32(uart, IER, 0);
    (void)switch_mmio_read32(uart, IER);
    switch_mmio_write32(uart, IER, ier);
}

bool SwitchBluetooth::fillTx()
{
    if (txQuiesced)
        return false;
    if (__atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED) != 0u) {
        if (ier & IER_THRI) {
            ier &= ~IER_THRI;
            switch_mmio_write32(uart, IER, ier);
        }
        return txWanted;
    }
    uint32_t tail = tx.tail;
    const uint32_t head = __atomic_load_n(&tx.head, __ATOMIC_ACQUIRE);
    uint32_t stop = head;
    if (txDma && !txDmaOff && tail != head) {
        const uint32_t at = tail & (kRingBytes - 1);
        const uint32_t run = head - tail < kRingBytes - at ? head - tail : kRingBytes - at;
        if (!(at & 3) && run >= 16) {
            const uint32_t bytes = run & ~15u;
            __atomic_store_n(&txDmaBytes, bytes, __ATOMIC_RELEASE);
            switch_dcache_clean(tx.data + at, bytes);
            if (ier & IER_THRI) {
                ier &= ~IER_THRI;
                switch_mmio_write32(uart, IER, ier);
            }
            // Snapshot interrupts before start (so fast CPU0 completion is never masked) and generation after.
            txDmaIrqsAtStart = tegra_apbdma_interrupts(txDma);
            tegra_apbdma_start_once(txDma, static_cast<uint32_t>(kUartPA + kUartD + THR), TEGRA_APBDMA_REQ_UARTD,
                                    txBuf.pa + at, bytes);
            txDmaGen = tegra_apbdma_generation(txDma);
            return txWanted;
        }
        const uint32_t piece = (at & 3) ? 4 - (at & 3) : run;
        stop = tail + (piece < run ? piece : run);
    }
    while (tail != stop && !(readLsrLocked() & LSR_TXFIFO_FULL))
        switch_mmio_write32(uart, THR, tx.data[tail++ & (kRingBytes - 1)]);
    txBytes += tail - tx.tail;
    __atomic_store_n(&tx.tail, tail, __ATOMIC_RELEASE);
    if (tail == head && (ier & IER_THRI)) {
        ier &= ~IER_THRI;
        switch_mmio_write32(uart, IER, ier);
    }
    return txWanted;
}

void SwitchBluetooth::kickTx()
{
    setBtWake(true);
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    (void)fillTx();
    uint32_t want = ier;
    if (tx.used() && __atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED) == 0u)
        want |= IER_THRI;
    if (__atomic_load_n(&rxFault, __ATOMIC_RELAXED) && chipOn && !__atomic_load_n(&rxStalled, __ATOMIC_RELAXED)) {
        __atomic_store_n(&rxFault, false, __ATOMIC_RELEASE);
        rxFaultRun = 0;
        stormCleared = false;
        if (!rxDmaStopPending && !rxFifoResetPending && uartStep == kUartIdle)
            want |= IER_RX;
    }
    if (want != ier) {
        ier = want;
        switch_mmio_write32(uart, IER, ier);
    }
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
}

void SwitchBluetooth::txDone(void *context)
{
    auto *self = static_cast<SwitchBluetooth *>(context);
#if SWITCH_BT_STATS
    const uint64_t entered = mach_absolute_time();
#endif
    IOSimpleLockLock(self->hwLock);
    const uint32_t inFlight = __atomic_load_n(&self->txDmaBytes, __ATOMIC_RELAXED);
    const bool completed = inFlight != 0u && tegra_apbdma_generation(self->txDma) == self->txDmaGen &&
                           tegra_apbdma_interrupts(self->txDma) != self->txDmaIrqsAtStart &&
                           !tegra_apbdma_running(self->txDma);
    if (!completed) {
#if SWITCH_BT_STATS
        self->isrTicks += mach_absolute_time() - entered;
#endif
        IOSimpleLockUnlock(self->hwLock);
        return;
    }
    __atomic_store_n(&self->tx.tail, self->tx.tail + inFlight, __ATOMIC_RELEASE);
    self->txBytes += inFlight;
    __atomic_store_n(&self->txDmaBytes, 0u, __ATOMIC_RELEASE);
    ++self->txDmaRuns;
    if (!self->txQuiesced) {
        (void)self->fillTx();
        if (self->tx.used() && __atomic_load_n(&self->txDmaBytes, __ATOMIC_RELAXED) == 0u && !(self->ier & IER_THRI)) {
            self->ier |= IER_THRI;
            switch_mmio_write32(self->uart, IER, self->ier);
        }
    }
    const bool wake = self->txWanted;
#if SWITCH_BT_STATS
    self->isrTicks += mach_absolute_time() - entered;
#endif
    IOSimpleLockUnlock(self->hwLock);
    if (wake && self->workSignal)
        self->workSignal->trigger(kWorkDeliver);
}

// Called on work loop OUTSIDE hwLock after marking txDmaOff and masking IER_THRI under hwLock.
void SwitchBluetooth::finishTxDmaFailure(uint32_t moved)
{
    tegra_apbdma_stop(txDma);
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    const uint32_t inFlight = __atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED);
    if (inFlight != 0u) {
        const bool completed = tegra_apbdma_interrupts(txDma) != txDmaIrqsAtStart;
        const uint32_t adv = completed ? inFlight : (moved < inFlight ? moved : inFlight);
        __atomic_store_n(&tx.tail, tx.tail + adv, __ATOMIC_RELEASE);
        txBytes += adv;
        __atomic_store_n(&txDmaBytes, 0u, __ATOMIC_RELEASE);
    }
    if (!txQuiesced) {
        (void)fillTx();
        if (tx.used() && !(ier & IER_THRI)) {
            ier |= IER_THRI;
            switch_mmio_write32(uart, IER, ier);
        }
    }
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
}

// ---- RX by APB DMA (header "RX by APB DMA") -------------------------------------------------------------------------

bool SwitchBluetooth::takeRxDmaLocked(uint32_t movedBytes, bool ended)
{
    const uint32_t visible = switch_bt_rx_dma_visible(rxDmaLength, movedBytes, ended, rxDmaTaken);
    const uint32_t count = visible - rxDmaTaken;
    if (!count)
        return false;
    uint32_t head = rx.head;
    const uint32_t room = kRingBytes - (head - __atomic_load_n(&rx.tail, __ATOMIC_ACQUIRE));
    const uint32_t n = count < room ? count : room;
    if (n) {
        // rxBuf is DMA-RX-only; outward line alignment guarantees pure dc ivac with no dirty writeback.
        switch_dcache_invalidate_aligned_lines(rxBuf.va, static_cast<size_t>(rxDmaTaken) * sizeof(uint32_t),
                                               static_cast<size_t>(n) * sizeof(uint32_t));
        switch_dcache_sync();
        const uint32_t *words = reinterpret_cast<const uint32_t *>(rxBuf.va) + rxDmaTaken;
        if (!rxDmaChecked && !rxFrame.lost) {
            rxDmaChecked = true;
            const uint8_t type = static_cast<uint8_t>(words[0]);
            const uint8_t code = n > 1 ? static_cast<uint8_t>(words[1]) : EV_COMMAND_COMPLETE;
            if (rxDmaTaken || type != H4_EVENT ||
                (code != EV_COMMAND_COMPLETE && code != EV_COMMAND_STATUS && code != EV_HARDWARE_ERROR &&
                 code != EV_VENDOR)) {
                snprintf(rxDmaWhy, sizeof(rxDmaWhy), "the first bytes by DMA after power-on were %02x %02x at word %u",
                         type, n > 1 ? static_cast<uint8_t>(words[1]) : 0, rxDmaTaken);
                rxDmaOff = true;
                __atomic_store_n(&rxDmaFailed, rxDmaWhy, __ATOMIC_RELEASE);
            }
        }
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t byte = static_cast<uint8_t>(words[i]);
            rx.data[head++ & (kRingBytes - 1)] = byte;
            frameByteLocked(byte);
        }
        rxDmaTaken += n;
        rxBytes += n;
        rxDmaBytes += n;
        __atomic_store_n(&rx.head, head, __ATOMIC_RELEASE);
    }
    if (n < count && !__atomic_load_n(&rxStalled, __ATOMIC_RELAXED)) {
        __atomic_store_n(&rxStalled, true, __ATOMIC_RELEASE);
        ier &= ~(IER_RX | IER_EORD);
        switch_mmio_write32(uart, IER, ier);
    }
    return n != 0;
}

bool SwitchBluetooth::rxDmaIdleLocked(bool idle, bool lineError)
{
    if (lineError)
        rxFrame.lost = true;
    bool took = false;
    bool ended = false;
    const uint32_t moved = rxDmaArmed ? tegra_apbdma_moved(rxDma, &ended) : 0;
    const bool completed =
        rxDmaArmed && (ended || ((tegra_apbdma_interrupts(rxDma) != rxDmaIrqsAtStart) && !tegra_apbdma_running(rxDma)));
    if (completed) {
        took = endRxDmaLocked();
        if (idle)
            ++rxDmaIdleTakes;
    } else if (rxDmaArmed) {
        took = takeRxDmaLocked(moved, false);
        if (idle) {
            ++rxDmaIdleTakes;
            if (took)
                rxDmaProven = true;
            const bool waiting = (readLsrLocked() & LSR_DR) != 0u;
            if (waiting && rxDmaIdleFull && moved == rxDmaIdleMoved)
                rxDmaFailedLocked("bytes waited in the FIFO across two line-idle interrupts and the channel took none");
            rxDmaIdleFull = waiting;
            rxDmaIdleMoved = moved;
        }
    }
    if (rxDmaOff && rxDmaOn)
        (void)leaveRxDmaLocked(true);
    if (rxDmaOn && !__atomic_load_n(&rxStalled, __ATOMIC_RELAXED))
        switch_mmio_write32(uart, IER, ier);
    return took || lineError || __atomic_load_n(&rxStalled, __ATOMIC_RELAXED) ||
           (__atomic_load_n(&rxDmaFailed, __ATOMIC_ACQUIRE) != nullptr);
}

bool SwitchBluetooth::endRxDmaLocked()
{
    rxDmaArmed = false;
    ++rxDmaEnds;
    const bool took = takeRxDmaLocked(rxDmaLength * 4, true);
    if (rxDmaOff)
        (void)leaveRxDmaLocked(true);
    if (!__atomic_load_n(&rxStalled, __ATOMIC_RELAXED))
        armRxDmaLocked();
    return took;
}

void SwitchBluetooth::armRxDmaLocked()
{
    if (!rxDmaOn || rxDmaArmed)
        return;
    rxDmaLength = switch_bt_rx_dma_length(&rxFrame);
    rxDmaTaken = 0;
    rxDmaIdleFull = false;
    rxDmaIrqsAtStart = tegra_apbdma_interrupts(rxDma);
    tegra_apbdma_start_rx_words(rxDma, static_cast<uint32_t>(kUartPA + kUartD + THR), TEGRA_APBDMA_REQ_UARTD, rxBuf.pa,
                                rxDmaLength);
    rxDmaGen = tegra_apbdma_generation(rxDma);
    rxDmaArmed = true;
    ++rxDmaTransfers;
}

void SwitchBluetooth::rxDone(void *context)
{
    auto *self = static_cast<SwitchBluetooth *>(context);
#if SWITCH_BT_STATS
    const uint64_t entered = mach_absolute_time();
#endif
    IOSimpleLockLock(self->hwLock);
    bool work = false;
    bool stopPending = false;
    if (self->rxDmaOn && self->rxDmaArmed && tegra_apbdma_generation(self->rxDma) == self->rxDmaGen &&
        tegra_apbdma_interrupts(self->rxDma) != self->rxDmaIrqsAtStart && !tegra_apbdma_running(self->rxDma)) {
        const bool took = self->endRxDmaLocked();
        work = (took && (!self->framePackets || self->rxPacketDone || self->rxFrame.lost)) ||
               __atomic_load_n(&self->rxStalled, __ATOMIC_RELAXED) ||
               (__atomic_load_n(&self->rxDmaFailed, __ATOMIC_ACQUIRE) != nullptr);
        if (work)
            self->rxPacketDone = false;
        stopPending = self->rxDmaStopPending;
    }
#if SWITCH_BT_STATS
    self->isrTicks += mach_absolute_time() - entered;
#endif
    IOSimpleLockUnlock(self->hwLock);
    const uint32_t workBits = (work ? kWorkDeliver : 0u) | (stopPending ? kWorkRxDmaStop : 0u);
    if (workBits && self->workSignal)
        self->workSignal->trigger(workBits);
}

void SwitchBluetooth::enterRxDmaLocked()
{
    if (!rxDma || rxDmaOff || rxDmaOn || rxDmaStopPending || !chipOn || __atomic_load_n(&rxFault, __ATOMIC_RELAXED))
        return;
    uint32_t budget = kFifoBytes;
    (void)drainRx(budget, false);
    if (__atomic_load_n(&rxFault, __ATOMIC_RELAXED))
        return;
    rxDmaOn = true;
    rxDmaArmed = false;
    rxDmaLength = rxDmaTaken = 0;
    const bool stalled = __atomic_load_n(&rxStalled, __ATOMIC_RELAXED);
    if (!stalled)
        armRxDmaLocked();
    switch_mmio_write32(uart, FCR, FCR_ENABLE | FCR_DMA | FCR_RX_TRIG_1 | FCR_TX_TRIG_16);
    ier = (ier & IER_THRI) | (stalled ? 0 : IER_RX_DMA);
    switch_mmio_write32(uart, IER, ier);
}

// hwLock held: clears FCR_DMA and masks RX; defers the 4 us settle and channel stop off-IRQ onto uartTimer.
bool SwitchBluetooth::leaveRxDmaLocked(bool keep)
{
    if (!rxDmaOn) {
        if (!keep)
            rxDmaStopKeep = false;
        return rxDmaStopPending;
    }
    switch_mmio_write32(uart, FCR, FCR_ENABLE | FCR_RX_TRIG_16 | FCR_TX_TRIG_16);
    (void)switch_mmio_read32(uart, SPR);
    rxDmaOn = false;
    rxDmaStopArmed = rxDmaArmed;
    rxDmaArmed = false;
    rxDmaStopPending = true;
    rxDmaStopKeep = keep;
    ier &= ~(IER_RX | IER_EORD);
    switch_mmio_write32(uart, IER, ier);
    return true;
}

void SwitchBluetooth::rxDmaFailedLocked(const char *why)
{
    if (rxDmaOff)
        return;
    snprintf(rxDmaWhy, sizeof(rxDmaWhy), "%s", why);
    rxDmaOff = true;
    __atomic_store_n(&rxDmaFailed, rxDmaWhy, __ATOMIC_RELEASE);
    (void)leaveRxDmaLocked(true);
}

void SwitchBluetooth::scheduleRxDmaStop()
{
    if (asleep || uartStep != kUartIdle)
        return;
    uartStep = kUartDmaStopWait;
    uartTimer->setTimeoutUS(kRxDmaSettleUs);
}

void SwitchBluetooth::completeRxDmaStop()
{
    bool took = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        const bool keep = rxDmaStopKeep;
        const bool armed = rxDmaStopArmed;
        rxDmaStopKeep = false;
        rxDmaStopArmed = false;
        if (keep && rxDma) {
            bool ended = !armed;
            const uint32_t moved = armed ? tegra_apbdma_moved(rxDma, &ended) : rxDmaLength * 4;
            const bool completed = ended || (armed && (tegra_apbdma_interrupts(rxDma) != rxDmaIrqsAtStart) &&
                                             !tegra_apbdma_running(rxDma));
            took = takeRxDmaLocked(moved, completed);
            const uint32_t left = switch_bt_rx_dma_visible(rxDmaLength, moved, completed, rxDmaTaken) - rxDmaTaken;
            if (left) {
                dropped += left;
                rxFrame.lost = true;
            }
        }
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    if (rxDma)
        tegra_apbdma_stop(rxDma);
    bool startFifoReset = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        rxDmaStopPending = false;
        if (uartFifoAfterDmaStop) {
            uartFifoAfterDmaStop = false;
            switch_mmio_write32(uart, IER, 0);
            switch_mmio_write32(uart, FCR, kFifoResetFcr);
            startFifoReset = true;
        } else if (!asleep && chipOn && !__atomic_load_n(&rxFault, __ATOMIC_RELAXED) &&
                   !__atomic_load_n(&rxStalled, __ATOMIC_RELAXED) && !rxFifoResetPending) {
            ier = (ier & IER_THRI) | IER_RX;
            switch_mmio_write32(uart, IER, ier);
            uint32_t budget = kFifoBytes;
            took |= drainRx(budget, false);
        }
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    if (startFifoReset) {
        if (took)
            deliver();
        uartStep = kUartFifoResetOff;
        uartTimer->setTimeoutUS(60);
        return;
    }
    uartStep = kUartIdle;
    bool needReset = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        if (rxFifoResetPending && !asleep) {
            needReset = true;
            rxFifoResetPending = false;
        }
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    if (needReset)
        beginResetRxFifo(kUartDoneReenableRx);
    else
        wakeConnectWaiters();
    if (took)
        deliver();
}

void SwitchBluetooth::workHandler(void *context, uint32_t bits)
{
    auto *self = static_cast<SwitchBluetooth *>(context);
    if (__atomic_load_n(&self->shuttingDown, __ATOMIC_ACQUIRE))
        return;
#if SWITCH_BT_STATS
    ++self->st.actions;
#endif
    if (__atomic_load_n(&self->rxDmaFailed, __ATOMIC_ACQUIRE) != nullptr) {
        if (const char *why = __atomic_exchange_n(&self->rxDmaFailed, nullptr, __ATOMIC_ACQ_REL)) {
            char dma[320];
            tegra_apbdma_describe(self->rxDma, dma, sizeof(dma));
            IOLog("SwitchBluetooth: RX DMA off for this boot (%s): RX by interrupt per FIFO trigger; %s\n", why, dma);
        }
    }
    bool needDmaStop = false;
    bool needReset = false;
    if (bits & (kWorkRxDmaStop | kWorkRxFifoReset)) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(self->hwLock);
        needDmaStop = self->rxDmaStopPending;
        if (self->rxFifoResetPending && !self->asleep) {
            needReset = true;
            self->rxFifoResetPending = false;
        }
        IOSimpleLockUnlockEnableInterrupt(self->hwLock, s);
    }
    if (needReset && !self->asleep) {
        if (self->uartStep == kUartIdle) {
            self->beginResetRxFifo(kUartDoneReenableRx);
        } else if (self->uartStep == kUartDmaStopWait) {
            self->uartFifoAfterDmaStop = true;
            if (self->uartDone == kUartDoneNone)
                self->uartDone = kUartDoneReenableRx;
        }
    } else if (needDmaStop && !self->asleep) {
        self->scheduleRxDmaStop();
    }
    if (bits & kWorkBtwake) {
        if (__atomic_load_n(&self->btwakeOpenState, __ATOMIC_ACQUIRE)) {
            if (!self->asleep && self->chipOn) {
                self->setBtWake(true);
                if (self->lpmTimerArmed) {
                    self->lpmTimerArmed = false;
                    self->lpmTimer->cancelTimeout();
                }
            }
        } else {
            self->scheduleBtWakeRelease();
        }
    }
    if (bits & kWorkCoex)
        self->coexSync();
    if (bits & kWorkConnectWake)
        self->wakeConnectWaiters();
#if DEVELOPMENT || DEBUG
    if (bits & kWorkRomAllocDone)
        self->onRomDumpAllocDone();
#endif
    if (bits & (kWorkDeliver | kWorkRxDmaStop | kWorkRxFifoReset))
        self->deliver();
}

bool SwitchBluetooth::isInternalInjectReply(uint32_t avail) const
{
    if (!injectOp || avail < 3)
        return false;
    const uint32_t tail = rx.tail;
    const auto at = [this, tail](uint32_t i) -> uint8_t {
        return rx.data[(tail + i) & (kRingBytes - 1)];
    };
    if (at(0) != H4_EVENT)
        return false;
    const uint8_t code = at(1);
    const uint8_t len = at(2);
    const bool isStatus = code == EV_COMMAND_STATUS;
    const bool completion = isStatus ? len >= 4 : code == EV_COMMAND_COMPLETE && len >= 3;
    if (!completion || avail < 3u + len)
        return false;
    const uint32_t op = isStatus ? 5u : 4u;
    const uint16_t opcode = static_cast<uint16_t>(at(op) | static_cast<unsigned>(at(op + 1)) << 8);
    return opcode == injectOp;
}

// Work loop. Received bytes go to the kernel's HCI parser during a bring-up, to the client once connected
// (as much as its socket takes; the rest when it reads, ctlRcvd), and are dropped otherwise.
void SwitchBluetooth::deliver()
{
    const bool inactive = asleep || __atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE);
    if (!inactive && pendingBaud && txDrainedOrWait(false)) {
        const uint32_t rate = pendingBaud;
        pendingBaud = 0;
        pendingBaudSettle = true;
        beginHostBaud(rate);
        baudTimer->setTimeoutMS(2);
    }
    if (!__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) && sleepPhase == kSleepDrain && txDrainedOrWait(false))
        advanceSleepOnLoop();
    uint32_t budget = kDeliverMaxBytes;
    unsigned round = 0;
    bool capped = false;
    for (;;) {
        if (mode == kClient && !framingLost && !rxPacketLeft)
            (void)passAnswers();
        for (uint32_t avail = 0; (avail = rx.used());) {
            if (budget == 0) {
                capped = true;
                break;
            }
            const uint32_t tail = rx.tail;
            const uint32_t at = tail & (kRingBytes - 1);
            uint32_t chunk = avail < kRingBytes - at ? avail : kRingBytes - at;
            if (chunk > budget)
                chunk = budget;
            if (mode == kKernel) {
                parse(rx.data + at, chunk);
            } else if (mode == kClient) {
                if (!framingLost && !rxPacketLeft) {
                    if (!isInternalInjectReply(avail) && !passAnswers())
                        break;
                    if (!frameRx(avail))
                        break;
                }
                if (!framingLost && chunk > rxPacketLeft)
                    chunk = rxPacketLeft;
                if (!framingLost && rxDrop) {
                    rxPacketLeft -= chunk;
                    rxDrop = rxPacketLeft != 0;
                    budget -= chunk;
                    __atomic_store_n(&rx.tail, tail + chunk, __ATOMIC_RELEASE);
                    continue;
                }
                if (client == 0) {
                    dropped += chunk;
                } else {
                    size_t room = 0;
                    if (ctl_getenqueuespace(control, client, &room) != 0)
                        room = chunk;
                    if (room < chunk)
                        chunk = static_cast<uint32_t>(room);
                    if (!chunk) {
                        if (clientRoom(1))
                            continue;
                        break;
                    }
                    if (ctl_enqueuedata(control, client, rx.data + at, chunk, 0) != 0)
                        dropped += chunk;
                }
                if (!framingLost)
                    rxPacketLeft -= chunk;
            } else {
                dropped += chunk;
            }
            budget -= chunk;
            __atomic_store_n(&rx.tail, tail + chunk, __ATOMIC_RELEASE);
        }
        if (!asleep && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&rxStalled, __ATOMIC_ACQUIRE) && rx.space() >= kRingBytes / 2) {
            if (budget == 0 || ++round >= kDeliverMaxRounds) {
                capped = true;
                break;
            }
            if (resumeRx())
                continue;
        }
        break;
    }
    if (capped && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) && (!asleep || sleepPhase != kSleepIdle))
        signalDeliver();
    if (mode == kClient && !asleep && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE)) {
        pumpTx();
        if (!framingLost && !rxPacketLeft)
            (void)passAnswers();
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        if (!rx.used())
            syncFramerLocked();
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
#if SWITCH_BT_STATS
        publishCoexSnapshot();
        logStats(false);
#endif
    }
    if (!asleep && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
        scheduleBtWakeRelease();
}

bool SwitchBluetooth::clientRoom(size_t need)
{
    if (client == 0)
        return true;
    size_t room = 0;
    if (ctl_getenqueuespace(control, client, &room) != 0 || room >= need)
        return true;
    __atomic_store_n(&clientBlocked, true, __ATOMIC_SEQ_CST);
    if (ctl_getenqueuespace(control, client, &room) == 0 && room >= need) {
        __atomic_store_n(&clientBlocked, false, __ATOMIC_SEQ_CST);
        return true;
    }
    return false;
}

// ---- Client-mode completions ---------------------------------------------------------------------------------------
//
// bluetoothd takes this BCM4356A3 for the BCM4355C0 of the J120 table and adds a peer's IRK (MagicPairing's key update
// from AirPods) with Broadcom's RPA vendor command, _BCM_LEMetaAddIrk: opcode 0xFCE9, sub-command 2, IRK, address type,
// address (24 bytes; Android's HCI_VENDOR_BLE_RPA_VSC BTM_BLE_META_ADD_IRK_ENTRY). This firmware evidently answers it
// with the Command Complete of the standard command it maps it to, LE Add Device To Resolving List (0x2027; Command
// Disallowed while LE scanning runs): with the controller's single command credit the vendor command was the only one
// outstanding when that completion came. bluetoothd has no 0x2027 outstanding, and an unknown completion of a
// non-vendor command makes it restart ("Command Complete, orphan event, opcode: 2027", then "Bluetooth error -
// restarting { reason=635 }"; r6k 04:49:39, r7j 17:27:50), every time AirPods connect. A completion of a vendor command
// it did not expect it lets pass. So here a Command Complete or Status for an LE command the client has not
// outstanding, while a vendor command is, is passed on as that vendor command's, status Unknown HCI Command: the answer
// bluetoothd already gets, and copes with, for every other vendor command this controller lacks (its Stack.VSC "status
// 701" lines). The credits in the event stay the controller's.
//
// The firmware also answers 0xFCE9 properly (Command Complete, status 0) and then, tens of ms later, sends that LE
// completion for 0x2027 anyway, with nothing of the client's outstanding (r7m 18:52:29 and :39: bluetoothd's
// startup loads a paired device's IRK, so it restarted on every start). Any Command Complete or Status for an opcode
// the client has not outstanding (and that the rule above does not take) is not passed on at all: bluetoothd sets its
// command credits from every completion it gets and counts them down as it sends, so one whose credit belongs to no
// command of its own (even as the no-op form, opcode 0) would let it send a second command past the controller's
// single slot. One line per opcode per boot. If `sentCmds` ever pushed a command off unanswered, completions it
// cannot place pass as they come, as before, until the client reconnects.
//
// BLE. bluetoothd drives this controller's LE side with the Broadcom vendor commands of J120's BCM4355C0, which this
// firmware (CYW4356A3) implements in part; r7p5 (23:08:34-:55, AirDrop's 21 s advert) and the r7p6 live log show three
// mismatches, and each command bluetoothd sends whole (clientCommand) is looked at for them before it goes out:
// - Advertising. bluetoothd's multi-advertising instances (_BCM_*MultipleAdvInstance*: 0xFD48 create, 0xFD4A set
//   parameters {instance, interval min, interval max, type, channel map, filter policy}, 0xFD4B data, 0xFD4D enable,
//   0xFD4E address) work on this firmware: the same AirDrop advert started at once (status 0) when sharingd slowed it
//   to 181.25 ms. Asked for 30 ms (interval 48, ADV_NONCONN_IND), 0xFD4A got Invalid HCI Command Parameters ("STATUS
//   718"): Core 4.x sets a 100 ms floor (0x00A0) for scannable and non-connectable advertising, which 5.0 removed
//   and bluetoothd's chips are newer than. Each refusal made bluetoothd force-stop its 4 instances twice (0xFD4D
//   enable 0 with no callback, Command Disallowed: "status 712, hlCb" the no-op default) and start again at once,
//   ~140 times a second: 23,608 of those and 2,951 refusals in 21 s, the SwitchBluetooth thread at the top of kprof.
//   So on a controller older than 5.0 (HCI version from Read Local Version), the interval of 0xFD4A and of LE Set
//   Advertising Parameters (0x2006) for those two types is raised to the floor (fixAdvertising): the fastest this
//   controller can advertise them at all, one SwitchRefusal line and a count in the stats.
// - Scanning. bluetoothd filters adverts in the controller with two Broadcom LE meta (0xFCE9) features together: the
//   packet content filter (sub-operations 5 feature selection and 7 service UUID, status 0 here) holding the
//   service UUIDs some sessions scan for, and Apple's matching rules (0x32/0x33/0x1E/0x35: Unknown HCI Command here,
//   "Failed to add rule") passing the Apple-manufacturer adverts the others want, both switched on by 0xFCE9
//   sub-operation 1 (enable features, 0xA043 seen). With the rules missing, only adverts carrying the one UUID
//   asked for passed: 23 scan windows on r7p5 and every window since on r7p6 ended "0 Advertising Events" with
//   filter policy 0, a 30/300 ms window and passive scanning. A controller without those features answers Unknown
//   HCI Command, as this one already does for the matching rules, and bluetoothd then gets every advert and filters
//   in the host; so 0xFCE9 sub-operations 1, 5 and 7 (and the UUID filter's later forms 0x50, 0x61) are answered here
//   with that status and never reach the controller, which keeps its default of reporting every advert
//   (answerHere: a Command Complete with the controller's last credit count, passed on between its packets).
//   A controller with Android's APCF (0xFD53 at bring-up) takes the filtering: bluetoothd's UUIDs, Apple matching
//   rules, address list and duplicate bypass become three APCF filters (SwitchBluetoothLeFilter.h), programmed by
//   injected commands as each of those commands changes them, and each is answered here with the status of that
//   programming and its sub-operation. An APCF command refused, unanswered or not taken leaves APCF off until the next
//   bring-up; the rest stay refused, one SwitchRefusal line per sub-operation.
// - The stats line (logStats, os_log only: at most every kStatsMs and only after traffic, and when the client goes)
//   counts the controller's packets and events by type, LE meta events by sub-event with the advertising reports
//   they carry, the client's commands, those answered here, intervals raised, scan enables, and the completions
//   with a non-zero status by opcode; the first of each LE and vendor command (and the event mask commands) is
//   logged once per boot with its parameters and its completion (traceCommand, traceCompletion).

void SwitchBluetooth::resetClientFraming()
{
    rxPacketLeft = 0;
    framingLost = false;
    rxDrop = false;
    injectTimer->cancelTimeout();
    coexTimer->cancelTimeout();
    switch_bt_tx_queue_reset(&clientTx);
    switch_bt_hci_seq_reset(&hciSeq);
    txFrame = {};
    sentCount = 0;
    sentOverflow = false;
    answerHead = answerTail = 0;
    links = {};  // a new client: the controller has no links (a used one was brought up again)
    leFilter = {};
    leFilter.apcf = __atomic_load_n(&leApcf, __ATOMIC_RELAXED);
    switch_wake_bt_reset();  // nor any controller's buttons held
    requests = {};
    role = SWITCH_BT_ROLE_UNKNOWN;
    switch_coex_bt_reset(&coex);  // and none of its scans or priorities
    injectOp = 0;
    sleepInject = false;
    wakeProbeInject = false;
    wakeRestoreInject = false;
    leScanning = false;
    switch_bt_sleep_le_reset(&sleepLe);
#if SWITCH_BT_STATS
    coexFlushesSeen = __atomic_load_n(&coexFlushes, __ATOMIC_RELAXED);
    publishCoexSnapshot();
#endif
    afhMhz = 0;
    afhCheckAt = 0;
    afhLinks = 0;
    afhSet = false;
    rawLeScanLen = 0;
    leScanFilterDup = 0;
    haveRawLeScan = haveAppliedLeScan = false;
    switch_wlan_bt_links(0);
}

// Work loop (clientSend), before the bytes go out: the commands in the client's H4 stream join `sentCmds`. ACL and SCO
// payloads are skipped by their lengths. Anything that is not H4 turns the bookkeeping off for the connection. Returns
// how many of `bytes` were taken: up to the end of the first packet that ends in them, so that ctlSend can look at a
// whole command that starts next (clientCommand), else all of them.
size_t SwitchBluetooth::noteClientTx(const uint8_t *bytes, size_t length)
{
    if (framingLost)
        return length;
    auto &f = txFrame;
    size_t i = 0;
    while (i < length && !framingLost) {
        if (f.state == 0) {
            f.type = bytes[i++];
            f.need = txHeaderBytes(f.type);
            f.have = 0;
            if (f.need) {
                f.state = 1;
            } else {
                framingLost = true;
            }
        } else if (f.state == 1) {
            f.header[f.have++] = bytes[i++];
            if (f.have < f.need)
                continue;
            f.left = f.type == H4_ACL ? le16(f.header + 2) : f.header[2];
            if (f.type == H4_COMMAND) {
                const uint16_t op = le16(f.header);
                noteCommand(op);
                switch_bt_sleep_le_on_client_split_tx(&sleepLe, op);
            }
            if (f.type == H4_ACL)
                switch_bt_link_tx(&links, switch_bt_acl_handle(f.header));
            f.state = f.left ? 2 : 0;
            if (!f.state)
                break;
        } else {
            const size_t skip = length - i < f.left ? length - i : f.left;
            i += skip;
            f.left -= static_cast<uint32_t>(skip);
            if (!f.left) {
                f.state = 0;
                break;
            }
        }
    }
    return framingLost ? length : i;
}

void SwitchBluetooth::noteCommand(uint16_t opcode)
{
    if (opcode == OP_HOST_NUMBER_OF_COMPLETED_PACKETS)
        return;
    if (sentCount == kMaxPending) {  // a command that was never answered: the oldest goes
        memmove(sentCmds, sentCmds + 1, (kMaxPending - 1) * sizeof(sentCmds[0]));
        --sentCount;
        sentOverflow = true;
    }
    sentCmds[sentCount++] = opcode;
}

bool SwitchBluetooth::takePending(uint16_t opcode)
{
    for (uint32_t i = 0; i < sentCount; ++i) {
        if (sentCmds[i] != opcode)
            continue;
        memmove(sentCmds + i, sentCmds + i + 1, (sentCount - i - 1) * sizeof(sentCmds[0]));
        --sentCount;
        return true;
    }
    return false;
}

uint16_t SwitchBluetooth::takeVendor()
{
    for (uint32_t i = 0; i < sentCount; ++i) {
        if ((sentCmds[i] >> 10) != kOgfVendor)
            continue;
        const uint16_t opcode = sentCmds[i];
        (void)takePending(opcode);
        return opcode;
    }
    return 0;
}

// Work loop, client mode, at a packet boundary of the controller's stream: the next packet's length into
// rxPacketLeft. A Command Complete or Status waits until it is all in the ring and is matched against `sentCmds` first
// (top of section). False while what is needed has not arrived; the next interrupt's action comes back here.
bool SwitchBluetooth::frameRx(uint32_t avail)
{
    const uint32_t tail = rx.tail;
    const auto at = [this, tail](uint32_t i) -> uint8_t & {
        return rx.data[(tail + i) & (kRingBytes - 1)];
    };
    uint32_t total = 0;
    switch (at(0)) {
    case H4_EVENT: {
        if (avail < 3)
            return false;
        total = 3u + at(2);
        const uint8_t code = at(1);
        const bool status = code == EV_COMMAND_STATUS;  // Status: status, credits, opcode; Complete: credits, opcode
        const bool completion = status ? at(2) >= 4 : code == EV_COMMAND_COMPLETE && at(2) >= 3;
        if (code == EV_LE_META && avail < (total < 5 ? total : 5))
            return false;
        const uint8_t leMetaSub = code == EV_LE_META && at(2) ? at(3) : 0;
        const bool trackLeMeta = code == EV_LE_META && (leMetaSub == SWITCH_BT_LE_META_CONN_COMPLETE ||
                                                        leMetaSub == SWITCH_BT_LE_META_ENH_CONN_COMPLETE ||
                                                        leMetaSub == SWITCH_BT_LE_META_SCAN_TIMEOUT);
        const bool linked = !completion && switch_bt_event_wanted(code, leMetaSub);
        if ((completion || linked || trackLeMeta) && avail < total)
            return false;
        if (linked)
            linkEvent(code, at(2));
        if (trackLeMeta) {
            uint8_t metaParams[4] = {};
            const uint8_t metaLen = at(2) > 1u ? static_cast<uint8_t>((at(2) - 1u) < 4u ? (at(2) - 1u) : 4u) : 0u;
            for (uint8_t i = 0; i < metaLen; ++i)
                metaParams[i] = at(4u + i);
            switch_bt_sleep_le_on_le_meta(&sleepLe, leMetaSub, metaParams, metaLen);
        }
#if SWITCH_BT_STATS
        ++st.events;
        switch (code) {
        case EV_COMMAND_COMPLETE:
            ++st.cc;
            break;
        case EV_COMMAND_STATUS:
            ++st.cs;
            break;
        case EV_NUM_COMPLETED:
            ++st.nocp;
            break;
        case EV_VENDOR:
            ++st.vendor;
            break;
        case EV_FLUSH_OCCURRED:
            __atomic_fetch_add(&coexFlushes, 1, __ATOMIC_RELAXED);
            ++st.otherEvents;
            break;
        case EV_LE_META: {
            ++st.le;
            const uint8_t sub = at(2) >= 1 ? at(3) : 0;
            if (sub == LE_ADV_REPORT) {
                ++st.leAdv;
                st.leAdvReports += at(2) >= 2 ? at(4) : 0;
            } else if (sub == LE_CONN_COMPLETE || sub == LE_ENH_CONN_COMPLETE) {
                ++st.leConn;
            } else {
                ++st.leOther;
            }
            break;
        }
        default:
            ++st.otherEvents;
            break;
        }
#endif
        if (!completion)
            break;
        const uint8_t credits = status ? at(4) : at(3);
        if (credits)
            lastCredits = credits;
        const uint32_t op = status ? 5 : 4;
        const uint16_t opcode = static_cast<uint16_t>(at(op) | static_cast<unsigned>(at(op + 1)) << 8);
        if (!opcode)
            break;  // credits only
        uint16_t vendor = 0;
        bool stray = false;
        if (injectOp && opcode == injectOp) {  // our own command's answer ("Coexistence"): never the client's
            uint8_t injected = 0xff;
            if (status) {
                injected = at(3);
            } else if (at(2) >= 4) {
                injected = at(6);
            }
            uint8_t ret[16] = {};
            uint8_t retLen = 0;
            for (uint32_t i = 7; !status && i < 3u + at(2) && retLen < sizeof(ret); ++i)
                ret[retLen++] = at(i);
            const bool wasSleep = sleepInject;
            const bool wasWakeProbe = wakeProbeInject;
            const bool wasWakeRestore = wakeRestoreInject;
            injectOp = 0;
            sleepInject = false;
            wakeProbeInject = false;
            wakeRestoreInject = false;
            if (wasSleep) {
                onSleepCmdDone(injected ? EIO : 0);
            } else if (wasWakeProbe) {
                onWakeProbeDone(injected ? EIO : 0);
                if (asleep && sleepPhase == kSleepWaitPending && sentCount == 0u && injectOp == 0u)
                    advanceSleepOnLoop();
            } else if (wasWakeRestore) {
                onWakeRestoreDone(injected ? EIO : 0);
                if (asleep && sleepPhase == kSleepWaitPending && sentCount == 0u && injectOp == 0u)
                    advanceSleepOnLoop();
            } else {
                onInjectComplete(injected, ret, retLen);
                if (sleepPhase == kSleepWaitPending && sentCount == 0u && injectOp == 0u)
                    advanceSleepOnLoop();
            }
            rxDrop = true;
            break;
        }
        if (!takePending(opcode)) {
            if ((opcode >> 10) == kOgfLe)
                vendor = takeVendor();
            stray = (vendor == 0u) && !sentOverflow;
        }
        uint8_t *statusByte = nullptr;
        if (status) {
            statusByte = &at(3);
        } else if (at(2) >= 4) {
            statusByte = &at(6);
        }
        if (!stray)
            switch_bt_sleep_le_on_client_complete(&sleepLe, opcode, status, statusByte ? *statusByte : 0xffu);
        if (sleepPhase == kSleepWaitPending && sentCount == 0u && injectOp == 0u)
            advanceSleepOnLoop();
        const unsigned was = statusByte ? *statusByte : 0;
        if (!stray) {
#if SWITCH_BT_STATS || SWITCH_BT_TRACE_ON || ((DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE)
            uint8_t ret[kTraceReturn];
            uint32_t retLength = 0;
            if (!status && at(2) > 4)
                retLength = at(2) - 4u < kTraceReturn ? at(2) - 4u : kTraceReturn;
            for (uint32_t i = 0; i < retLength; ++i)
                ret[i] = at(7 + i);
#endif
#if SWITCH_BT_STATS
            countCompletion(opcode, static_cast<uint8_t>(was));
            if (opcode == OP_READ_BUFFER_SIZE && !was && retLength >= 5)
                aclBuffers = le16(ret + 3);
#endif
#if SWITCH_BT_TRACE_ON
            traceCompletion(opcode, status, static_cast<uint8_t>(was), ret, retLength);
            linkCompletion(opcode, status, static_cast<uint8_t>(was));
#endif
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
            switch_bt_probe_completion(opcode, vendor, status, static_cast<uint8_t>(was), ret, retLength);
#endif
        }
        if (stray) {  // not passed on (top of section)
            rxDrop = true;
            ++strayDrops;
            bool logged = false;
            for (uint32_t i = 0; i < strayOpCount && !logged; ++i)
                logged = strayOps[i] == opcode;
            if (!logged && strayOpCount < sizeof(strayOps) / sizeof(strayOps[0])) {
                strayOps[strayOpCount++] = opcode;
                IOLog("SwitchBluetooth: the controller sent a Command %s for %#06x (status 0x%02x) with no such "
                      "command of the client's outstanding; not passed on\n",
                      status ? "Status" : "Complete", opcode, was);
            }
            break;
        }
        if (!vendor)
            break;
        at(op) = static_cast<uint8_t>(vendor);
        at(op + 1) = static_cast<uint8_t>(vendor >> 8);
        if (statusByte)
            *statusByte = kUnknownCommand;
        if (!completionFixes++) {
            IOLog("SwitchBluetooth: the controller answered vendor command %#06x with a Command %s for %#06x (status "
                  "%#04x); passed on as Unknown HCI Command for %#06x\n",
                  vendor, status ? "Status" : "Complete", opcode, was, vendor);
        }
        break;
    }
    case H4_ACL: {
        if (avail < 5)
            return false;
        total = 5u + (at(3) | static_cast<uint32_t>(at(4)) << 8);
        const uint32_t peek = 1u + SWITCH_WAKE_BT_PEEK < total ? 1u + SWITCH_WAKE_BT_PEEK : total;
        if (avail < peek)
            return false;
#if SWITCH_BT_STATS
        ++st.acl;
#endif
        const uint8_t header[2] = {at(1), at(2)};
        switch_bt_link_rx(&links, switch_bt_acl_handle(header));
        uint8_t acl[SWITCH_WAKE_BT_PEEK];
        for (uint32_t i = 1; i < peek; ++i)
            acl[i - 1] = at(i);
        switch_wake_bt_acl(acl, peek - 1);
        break;
    }
    case H4_SCO:
        if (avail < 4)
            return false;
        total = 4u + at(3);
#if SWITCH_BT_STATS
        ++st.sco;
#endif
        break;
    default:
        framingLost = true;
        return true;  // not H4: pass everything on as it comes
    }
    rxPacketLeft = total;
    return true;
}

void SwitchBluetooth::signalDeliver()
{
    if (workSignal)
        workSignal->trigger(kWorkDeliver);
}

void SwitchBluetooth::finishInjectResult(const switch_bt_hci_done &done)
{
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
    if (done.apcf_probe)
        switch_bt_probe_injected(&done.apcf_probe_cmd, done.apcf_probe_status, done.apcf_probe_ret,
                                 done.apcf_probe_ret_len);
#endif
    if (done.apcf_failed) {
        const char *what = "refused";
        if (done.apcf_failure.status == SWITCH_LE_SEND_BUSY) {
            what = "not issued: a command before it was never answered";
        } else if (done.apcf_failure.status == SWITCH_LE_SEND_NOT_SENT) {
            what = "not taken by the UART";
        } else if (done.apcf_failure.status == SWITCH_LE_SEND_NO_ANSWER) {
            what = "not answered in time";
        }
        const switch_le_command &c = done.apcf_failure.command;
        IOLog("SwitchBluetooth: APCF %04x/%02x action %u %s (%#04x): bluetoothd answered %#04x, LE adverts filter in "
              "the host until the next bring-up\n",
              c.opcode, c.params[0], c.length > 1 ? c.params[1] : 0u, what, done.apcf_failure.status,
              done.answer_status);
        __atomic_store_n(&leApcf, false, __ATOMIC_RELAXED);
    }
    if (done.send_answer) {
        if (answer(done.answer_opcode, done.answer_status, done.answer_sub))
            signalDeliver();
    }
    if (done.coex_scan_state_changed)
        switch_bt_sleep_le_on_coex_scan(&sleepLe, done.coex_scan_enabled, done.coex_scan_filter_dup);
    if (done.coex_scan_applied) {
        memcpy(appliedLeScan, done.coex_scan_params, done.coex_scan_len);
        haveAppliedLeScan = true;
        coexCommand(SWITCH_COEX_OP_LE_SCAN_PARAMS, done.coex_scan_params, done.coex_scan_len);
    }
    if (done.afh_withdrawn) {
        afhSet = false;
#if SWITCH_BT_TRACE_ON
        os_log(OS_LOG_DEFAULT,
               "SwitchBluetooth: coex: AFH host classification withdrawn (Wi-Fi %u MHz): %u "
               "channels usable, status %#04x",
               done.afh_want_mhz, done.afh_usable, done.afh_status);
#endif
    }
    if (done.afh_reads_done) {
#if SWITCH_BT_TRACE_ON
        char text[200];
        size_t at = 0;
        text[0] = 0;
        for (unsigned i = 0; i < done.afh_handle_count && at < sizeof(text); ++i) {
            const switch_bt_afh_read_res &r = done.afh_reads[i];
            int k = 0;
            if (r.status || r.ret_len < 13) {
                k = snprintf(text + at, sizeof(text) - at, "%s%04x status %#04x", i ? ", " : "", r.handle, r.status);
            } else {
                unsigned inside = 0;
                const unsigned used = switch_coex_afh_used(r.ret + 3, done.afh_first, done.afh_last, &inside);
                k = snprintf(text + at, sizeof(text) - at, "%s%04x AFH %s, %u channels (%u in Wi-Fi's)", i ? ", " : "",
                             r.handle, r.ret[2] ? "on" : "off", used, inside);
            }
            at += k > 0 ? static_cast<size_t>(k) : 0;
        }
        const bool alreadySet = afhSet;
#endif
        bool startSet = false;
        afhCheckAt = 0;
        if (done.afh_on_wifi && !afhSet && !afhRefused && afhMhz == done.afh_mhz) {
            uint8_t map[10];
            unsigned first = 0;
            unsigned last = 0;
            const unsigned usable = switch_coex_afh_map(afhMhz, map, &first, &last);
            switch_bt_hci_seq_start_afh_set(&hciSeq, afhMhz, map, first, last, usable);
            startSet = true;
        }
#if SWITCH_BT_TRACE_ON
        os_log(OS_LOG_DEFAULT, "SwitchBluetooth: coex: AFH maps with Wi-Fi at %u MHz (Bluetooth channels %u-%u)%s: %s",
               done.afh_mhz, done.afh_first, done.afh_last, alreadySet ? ", our classification set" : "", text);
#endif
        if (startSet && !asleep && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
            pumpTx();
    }
    if (done.afh_set_done) {
        if (done.afh_status) {
            afhRefused = true;
            IOLog("SwitchBluetooth: coex: AFH host channel classification refused (status %#04x)\n", done.afh_status);
        } else {
            afhSet = true;
#if SWITCH_BT_TRACE_ON
            const uint64_t nextCheck = mach_absolute_time() + switch_abs_from_ms(5000);
            afhCheckAt = nextCheck;
            if (!asleep && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
                scheduleCoex(nextCheck);
            os_log(OS_LOG_DEFAULT,
                   "SwitchBluetooth: coex: AFH host channel classification set: channels %u-%u bad (Wi-Fi %u "
                   "MHz), %u usable",
                   done.afh_first, done.afh_last, done.afh_mhz, done.afh_usable);
#endif
        }
    }
}

void SwitchBluetooth::onInjectComplete(uint8_t status, const uint8_t *ret, uint8_t retLength)
{
    injectTimer->cancelTimeout();
    switch_bt_hci_done done = {};
    switch_bt_hci_seq_complete(&hciSeq, &leFilter, status, ret, retLength, &done);
    finishInjectResult(done);
    if (!asleep && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
        pumpTx();
}

void SwitchBluetooth::injectTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchBluetooth *>(owner);
    if (!self->hciSeq.active || self->hciSeq.seq != self->injectTimerSeq)
        return;
    if (!self->sleepInject && self->injectOp == self->hciSeq.opcode)
        self->injectOp = 0;
    switch_bt_hci_done done = {};
    switch_bt_hci_seq_complete(&self->hciSeq, &self->leFilter, SWITCH_LE_SEND_NO_ANSWER, nullptr, 0, &done);
    if (self->sleepPhase == kSleepWaitPending && self->sentCount == 0u && self->injectOp == 0u)
        self->advanceSleepOnLoop();
    self->finishInjectResult(done);
    self->pumpTx();
}

void SwitchBluetooth::pumpTx()
{
    bool kicked = false;
    if (!txPaused && mode == kClient && client != 0 && chipOn) {
        const bool sentActive = sentCount != 0u;
        bool injActive = injectOp != 0u;
        const bool atBoundary = txFrame.state == 0u && !framingLost;
        if (!sentActive && !injActive && atBoundary && !hciSeq.active && switch_bt_hci_seq_has_work(&hciSeq)) {
            switch_le_command c = {};
            const uint32_t need = 4u + sizeof(c.params);
            const bool room = tx.space() >= need || txHasRoomOrWait(need);
            if (room && switch_bt_hci_seq_next(&hciSeq, &c)) {
                uint8_t packet[4 + sizeof(c.params)];
                packet[0] = H4_COMMAND;
                packet[1] = static_cast<uint8_t>(c.opcode);
                packet[2] = static_cast<uint8_t>(c.opcode >> 8);
                packet[3] = c.length;
                if (c.length)
                    memcpy(packet + 4, c.params, c.length);
                const uint32_t total = 4u + c.length;
                injectOp = c.opcode;
                sleepInject = false;
                uint32_t head = tx.head;
                for (uint32_t i = 0; i < total; ++i)
                    tx.data[head++ & (kRingBytes - 1)] = packet[i];
                __atomic_store_n(&tx.head, head, __ATOMIC_RELEASE);
                injActive = true;
                kicked = true;
                injectTimerSeq = hciSeq.seq;
                injectTimer->setTimeoutMS(kInjectMs);
            }
        }
        while (const switch_bt_tx_item *item = switch_bt_tx_queue_peek(&clientTx)) {
            if (item->is_cmd && injActive)
                break;
            const uint32_t len = item->length;
            if (tx.space() < len && !txHasRoomOrWait(len))
                break;
            if (item->is_cmd) {
                noteCommand(item->opcode);
                if (len >= 4u) {
                    const uint32_t mask = clientTx.capacity - 1u;
                    const uint8_t paramLen = clientTx.data[(clientTx.byte_tail + 3u) & mask];
                    uint8_t params[SWITCH_BT_SLEEP_LE_MAX_PARAMS] = {};
                    const uint8_t copyLen =
                        paramLen < SWITCH_BT_SLEEP_LE_MAX_PARAMS ? paramLen : SWITCH_BT_SLEEP_LE_MAX_PARAMS;
                    const uint8_t avail = len >= 4u + copyLen ? copyLen : 0u;
                    for (uint8_t i = 0; i < avail; ++i)
                        params[i] = clientTx.data[(clientTx.byte_tail + 4u + i) & mask];
                    switch_bt_sleep_le_on_client_tx(&sleepLe, item->opcode, params, avail);
                }
            }
            uint32_t head = tx.head;
            const uint32_t mask = clientTx.capacity - 1u;
            uint32_t src = clientTx.byte_tail;
            for (uint32_t i = 0; i < len; ++i)
                tx.data[head++ & (kRingBytes - 1)] = clientTx.data[src++ & mask];
            __atomic_store_n(&tx.head, head, __ATOMIC_RELEASE);
            switch_bt_tx_queue_pop(&clientTx);
            kicked = true;
        }
        if (!pendingBaud && sleepPhase != kSleepDrain && switch_bt_tx_queue_empty(&clientTx) &&
            (!switch_bt_hci_seq_has_work(&hciSeq) || injActive))
            clearTxWanted();
    }
    if (kicked) {
        kickTx();
        scheduleBtWakeRelease();
    }
}

// Answered here (answerHere), or queued after fixAdvertising. Capacity is verified before mutating any state.
errno_t SwitchBluetooth::clientCommand(uint8_t *packet, size_t size)
{
    if (!switch_bt_tx_queue_can_push(&clientTx, size, 1)) {
        pumpTx();
        if (!switch_bt_tx_queue_can_push(&clientTx, size, 1))
            return ENOBUFS;
    }
    const uint16_t opcode = le16(packet + 1);
    uint8_t *const params = packet + 4;
    const uint8_t length = packet[3];
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
    const switch_bt_probe_command issued = switch_bt_probe_issue(&hciProbe, opcode, params, length);
#endif
#if SWITCH_BT_STATS
    ++st.commands;
    if ((opcode >> 10) == kOgfLe)
        ++st.leCommands;
    if ((opcode >> 10) == kOgfVendor)
        ++st.vendorCommands;
#endif
    const bool fwOffload = __atomic_load_n(&fwOffloadActive, __ATOMIC_RELAXED);
    if (opcode == OP_LE_SET_SCAN_ENABLE && length) {
#if SWITCH_BT_STATS
        if (params[0])
            ++st.scanOn;
        else
            ++st.scanOff;
#endif
        if (length >= 2)
            leScanFilterDup = params[1];
        leScanning = params[0] != 0;
        if (!fwOffload) {
            switch_le_filter_scan_enable(&leFilter, params, length);
            if (length >= 2)
                leScanFilterDup = params[1];
        }
    }
    if (opcode == OP_RESET) {
        injectTimer->cancelTimeout();
        switch_bt_hci_seq_reset(&hciSeq);
        leFilter.programmedCount = 0;  // which APCF filters a reset controller keeps is not known
        rawLeScanLen = 0;
        leScanFilterDup = 0;
        leScanning = false;
        haveRawLeScan = haveAppliedLeScan = false;
        afhMhz = 0;
        afhCheckAt = 0;
        afhLinks = 0;
        afhSet = false;
        if (!sleepInject && !wakeProbeInject && !wakeRestoreInject)
            injectOp = 0;
    }
    if (!fwOffload && answerHere(opcode, params, length)) {
#if SWITCH_BT_TRACE_ON
        traceCommand(opcode, params, length, true);
#endif
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
        const bool haveAnswer = answerHead != answerTail;
        uint8_t lastAnswer[8] = {};
        if (haveAnswer)
            memcpy(lastAnswer, answers[(answerHead - 1u) % (sizeof(answers) / sizeof(answers[0]))], sizeof(lastAnswer));
        if (haveAnswer)
            switch_bt_probe_answered(&issued, lastAnswer);
#endif
        return 0;
    }
    if (!fwOffload && fixAdvertising(opcode, params, length)) {
#if SWITCH_BT_STATS
        ++st.advFixed;
#endif
    }
    if (opcode == SWITCH_COEX_OP_LE_SCAN_PARAMS && length >= 5 && length <= sizeof(rawLeScan)) {
        const unsigned clamp = switch_coex_le_scan_clamp_mode(swlan_awdl_active() != 0, swlan_awdl_infra_freq());
        memcpy(rawLeScan, params, length);
        rawLeScanLen = length;
        haveRawLeScan = true;
        switch_coex_le_scan_shape_mode(clamp, opcode, params, length);
        memcpy(appliedLeScan, params, length);
        haveAppliedLeScan = true;
    } else if (opcode == SWITCH_COEX_OP_LE_EXT_SCAN_PARAMS) {
        const unsigned clamp = switch_coex_le_scan_clamp_mode(swlan_awdl_active() != 0, swlan_awdl_infra_freq());
        switch_coex_le_scan_shape_mode(clamp, opcode, params, length);
    }
    if (opcode == OP_ACCEPT_CONNECTION && acceptAsCentral(params, length)) {
#if SWITCH_BT_STATS
        ++st.central;
#endif
    }
    if (opcode == OP_LINK_KEY_REPLY && patchRailLinkKey(params, length)) {
#if SWITCH_BT_TRACE_ON
        char a[18];
        switch_bt_format_addr(a, params);
        os_log(OS_LOG_DEFAULT, "SwitchBluetooth: substituted current rail link key for %s", a);
#endif
    }
#if SWITCH_BT_TRACE_ON
    traceCommand(opcode, params, length, false);
    linkCommand(opcode, params, length);
#endif
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
    switch_bt_probe_forwarded(&issued, params);
#endif
    coexCommand(opcode, params, length);
    if (opcode != OP_RESET) {
        const uint16_t infra = swlan_awdl_infra_freq();
        const uint16_t want = infra >= 2412 && infra <= 2484 ? infra : 0;
        const bool due = want != afhMhz || (afhCheckAt && mach_absolute_time() >= afhCheckAt);
        if (due)
            scheduleCoex();
    }
    const bool queued = switch_bt_tx_queue_push(&clientTx, packet, size, true, opcode);
    return queued ? 0 : ENOBUFS;
}

bool SwitchBluetooth::answerHere(uint16_t opcode, const uint8_t *params, uint8_t length)
{
    const uint32_t queued = answerHead - answerTail;
    if (!length || framingLost || queued >= sizeof(answers) / sizeof(answers[0]))
        return false;
    uint8_t sub = 0;
    bool tookFilter = false;
    switch_bt_hci_done immediate = {};
    if (!hciSeq.apcf_pending && switch_le_filter_take(&leFilter, opcode, params, length, &sub))
        tookFilter = switch_bt_hci_seq_start_apcf(&hciSeq, &leFilter, opcode, sub, &immediate);
    if (tookFilter) {
        if (immediate.send_answer) {
            if (answer(immediate.answer_opcode, immediate.answer_status, immediate.answer_sub))
                signalDeliver();
        } else {
            pumpTx();
        }
        return true;
    }
    if (opcode != OP_BCM_LE_META)
        return false;
    bool refused = false;
    for (const uint8_t refusedSub : kRefusedLeMeta)
        refused |= params[0] == refusedSub;
    if (!refused)
        return false;
    switch_refusal_k(switch_refusal_key_with(switch_refusal_key("bluetooth", "le-meta"), params[0]), "bluetooth",
                     "le-meta", "0xFCE9 sub-operation %#x refused: %s", params[0],
                     leFilter.apcf ? "not expressible in APCF" : "no APCF in use, adverts filter in the host");
    if (!answer(opcode, kUnknownCommand, -1))
        return false;
    signalDeliver();
    return true;
}

bool SwitchBluetooth::answer(uint16_t opcode, uint8_t status, int sub)
{
    const bool room = answerHead - answerTail < sizeof(answers) / sizeof(answers[0]);
    if (room) {
        uint8_t *const e = answers[answerHead++ % (sizeof(answers) / sizeof(answers[0]))];
        e[0] = H4_EVENT;
        e[1] = EV_COMMAND_COMPLETE;
        e[2] = sub < 0 ? 4 : 5;  // credits, opcode, status[, sub-operation]
        e[3] = lastCredits ? lastCredits : 1;
        e[4] = static_cast<uint8_t>(opcode);
        e[5] = static_cast<uint8_t>(opcode >> 8);
        e[6] = status;
        e[7] = static_cast<uint8_t>(sub);
#if SWITCH_BT_STATS
        ++st.answered;
#endif
    }
    return room;
}

bool SwitchBluetooth::passAnswers()
{
    constexpr uint32_t kSlots = sizeof(answers) / sizeof(answers[0]);
    if (client == 0) {
        answerTail = answerHead;
        return true;
    }
    while (answerHead != answerTail) {
        const uint8_t *const e = answers[answerTail % kSlots];
        const size_t length = 3u + e[2];
        if (!clientRoom(length))
            return false;
        if (ctl_enqueuedata(control, client, const_cast<uint8_t *>(e), length, 0) != 0)
            dropped += length;
        ++answerTail;
    }
    return true;
}

bool SwitchBluetooth::fixAdvertising(uint16_t opcode, uint8_t *params, uint8_t length)
{
    uint8_t *interval = nullptr;
    uint8_t type = 0;
    if (opcode == OP_BCM_MULTI_ADV_PARAMS && length >= 6) {
        interval = params + 1;
        type = params[5];
    } else if (opcode == OP_LE_SET_ADV_PARAMS && length >= 5) {
        interval = params;
        type = params[4];
    } else {
        return false;
    }
    const uint8_t version = __atomic_load_n(&hciVersion, __ATOMIC_RELAXED);
    if (!version || version >= kHciVersion50 || (type != 2 && type != 3))
        return false;  // ADV_SCAN_IND, ADV_NONCONN_IND
    const uint16_t min = le16(interval);
    const uint16_t max = le16(interval + 2);
    if (min >= kAdvIntervalMinNonConnectable)
        return false;
    const uint16_t newMax = max < kAdvIntervalMinNonConnectable ? kAdvIntervalMinNonConnectable : max;
    interval[0] = static_cast<uint8_t>(kAdvIntervalMinNonConnectable);
    interval[1] = static_cast<uint8_t>(kAdvIntervalMinNonConnectable >> 8);
    interval[2] = static_cast<uint8_t>(newMax);
    interval[3] = static_cast<uint8_t>(newMax >> 8);
    switch_refusal("bluetooth", "adv-interval",
                   "%s advertising interval %u-%u (%u ms) raised to %u-%u (%#06x): this controller (HCI version %u, "
                   "older than 5.0) refuses it below 100 ms",
                   type == 3 ? "non-connectable" : "scannable", min, max, min * 5 / 8, kAdvIntervalMinNonConnectable,
                   newMax, opcode, version);
    return true;
}

#if SWITCH_BT_TRACE_ON
namespace {
void hex(char *out, size_t size, const uint8_t *bytes, uint32_t count)
{
    size_t at = 0;
    out[0] = 0;
    for (uint32_t i = 0; i < count && at + 3 < size; ++i)
        at += static_cast<size_t>(snprintf(out + at, size - at, "%02x", bytes[i]));
}
}  // namespace

void SwitchBluetooth::traceCommand(uint16_t opcode, const uint8_t *params, uint8_t length, bool answered)
{
    const uint16_t ogf = opcode >> 10;
    bool setup = false;
    for (const uint16_t op : kTracedSetup)
        setup |= opcode == op;
    if (ogf != kOgfLe && ogf != kOgfVendor && opcode != OP_SET_EVENT_MASK && opcode != OP_SET_EVENT_MASK_2 &&
        opcode != OP_WRITE_LE_HOST_SUPPORT && !setup)
        return;
    const uint8_t sub = opcode == OP_BCM_LE_META && length ? params[0] : 0;
    uint32_t i = 0;
    while (i < tracedCount && (traced[i].opcode != opcode || traced[i].sub != sub))
        ++i;
    if (i != tracedCount || tracedCount >= kTraceEntries)
        return;
    Traced &t = traced[tracedCount++];
    t.opcode = opcode;
    t.sub = sub;
    t.length = length;
    memcpy(t.params, params, length < kTraceParams ? length : kTraceParams);
    t.state = answered ? 2 : 1;
    if (!answered)
        return;
    char p[2 * kTraceParams + 1];
    hex(p, sizeof(p), t.params, t.length < kTraceParams ? t.length : kTraceParams);
    os_log(OS_LOG_DEFAULT, "SwitchBluetooth: HCI %04x/%02x %u bytes [%s] -> answered here", opcode, sub, t.length, p);
}

void SwitchBluetooth::traceCompletion(uint16_t opcode, bool status, uint8_t result, const uint8_t *ret,
                                      uint32_t retLength)
{
    for (uint32_t i = 0; i < tracedCount; ++i) {
        if (traced[i].opcode != opcode || traced[i].state != 1)
            continue;
        traced[i].state = 2;
        char p[2 * kTraceParams + 1];
        char r[2 * kTraceReturn + 1];
        hex(p, sizeof(p), traced[i].params, traced[i].length < kTraceParams ? traced[i].length : kTraceParams);
        hex(r, sizeof(r), ret, retLength);
        os_log(OS_LOG_DEFAULT, "SwitchBluetooth: HCI %04x/%02x %u bytes [%s] -> Command %s, status %#04x [%s]", opcode,
               traced[i].sub, traced[i].length, p, status ? "Status" : "Complete", result, r);
        return;
    }
}
#endif

void SwitchBluetooth::coexCommand(uint16_t opcode, const uint8_t *params, uint8_t length)
{
    const unsigned changed = switch_coex_bt_command(&coex, opcode, params, length);
#if SWITCH_BT_TRACE_ON
    if (!(changed & (static_cast<unsigned>(SWITCH_COEX_LE_PARAMS) | SWITCH_COEX_CLASSIC_SCAN | SWITCH_COEX_PRIORITY)))
        return;
    char text[160];
    switch_coex_describe(&coex, text, sizeof(text));
    os_log(OS_LOG_DEFAULT, "SwitchBluetooth: coex: %s", text);
#else
    (void)changed;
#endif
}

#if SWITCH_BT_STATS
void SwitchBluetooth::publishCoexSnapshot()
{
    if (!coexLock)
        return;
    CoexSnap next = {};
    if (mode == kClient) {
        next.valid = true;
        next.coex = coex;
        for (switch_bt_link &l : links.link) {
            if (l.kind == SWITCH_BT_LINK_LE)
                ++next.le;
            if (l.kind == SWITCH_BT_LINK_FREE)
                continue;
            if (l.window > next.held) {
                next.held = l.window;
                next.heldBy = l.handle;
            }
            l.window = l.tx - l.done;
            if (l.kind != SWITCH_BT_LINK_ACL)
                continue;
            ++next.acl;
            if (l.mode == 0 && next.activeCount < SWITCH_BT_LINKS)
                next.active[next.activeCount++] = l.handle;
        }
        next.aclBuffers = aclBuffers;
        next.flushes = __atomic_load_n(&coexFlushes, __ATOMIC_RELAXED);
    }
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(coexLock);
    if (next.valid && coexSnap.valid && coexSnap.held > next.held) {
        next.held = coexSnap.held;
        next.heldBy = coexSnap.heldBy;
    }
    coexSnap = next;
    IOSimpleLockUnlockEnableInterrupt(coexLock, s);
}

// Any thread (leaf IOSimpleLock, never nests work loop gates across drivers).
bool SwitchBluetooth::coexSnapshot(switch_coex_bt *out, char *linksText, size_t size)
{
    if (!coexLock)
        return false;
    CoexSnap snap = {};
    uint32_t flushed = 0;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(coexLock);
    snap = coexSnap;
    if (snap.valid) {
        flushed = snap.flushes - coexFlushesSeen;
        coexFlushesSeen = snap.flushes;
        coexSnap.held = 0;
        coexSnap.heldBy = 0;
    }
    IOSimpleLockUnlockEnableInterrupt(coexLock, s);
    if (!snap.valid)
        return false;
    *out = snap.coex;
    if (!size)
        return true;
    int n = snprintf(linksText, size, "%u ACL", snap.acl);
    size_t at = n > 0 ? static_cast<size_t>(n) : 0;
    if (at < size && snap.le) {
        n = snprintf(linksText + at, size - at, ", %u LE", snap.le);
        at += n > 0 ? static_cast<size_t>(n) : 0;
    }
    for (unsigned i = 0; i < snap.activeCount && at < size; ++i) {
        n = snprintf(linksText + at, size - at, "%s%04x", i ? " " : ", active ", snap.active[i]);
        at += n > 0 ? static_cast<size_t>(n) : 0;
    }
    if (at < size && snap.held) {
        n = snprintf(linksText + at, size - at, ", held at most %u of %u (%04x)", snap.held, snap.aclBuffers,
                     snap.heldBy);
        at += n > 0 ? static_cast<size_t>(n) : 0;
    }
    if (at < size && flushed)
        snprintf(linksText + at, size - at, ", %u flushed", flushed);
    return true;
}
#endif

void SwitchBluetooth::scheduleCoex(uint64_t deadline)
{
    if (asleep || __atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || !coexTimer)
        return;
    if (deadline) {
        const uint64_t now = mach_absolute_time();
        if (deadline > now) {
            coexTimer->setTimeoutUS(static_cast<uint32_t>(switch_abs_to_us(deadline - now)));
            return;
        }
    }
    coexTimer->setTimeoutUS(0);
}

void SwitchBluetooth::coexTimerFired(OSObject *owner, IOTimerEventSource *)
{
    static_cast<SwitchBluetooth *>(owner)->coexSync();
}

void SwitchBluetooth::coexSync()
{
    if (asleep || __atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) || mode != kClient || client == 0 ||
        state != kReady || !chipOn || framingLost)
        return;
    const uint16_t infra = swlan_awdl_infra_freq();
    const uint16_t want = infra >= 2412 && infra <= 2484 ? infra : 0;
    uint16_t handles[SWITCH_BT_AFH_MAX_HANDLES];
    unsigned count = 0;
    unsigned acl = 0;
    for (const switch_bt_link &l : links.link) {
        if (l.kind != SWITCH_BT_LINK_ACL)
            continue;
        ++acl;
        if (count < SWITCH_BT_AFH_MAX_HANDLES)
            handles[count++] = l.handle;
    }
    const uint64_t settle = switch_abs_from_ms(5000);
    uint64_t nextDeadline = 0;
    bool queued = false;
    if (!txPaused) {
        if (haveRawLeScan && rawLeScanLen >= 5 && rawLeScanLen <= sizeof(rawLeScan)) {
            uint8_t target[sizeof(rawLeScan)];
            memcpy(target, rawLeScan, rawLeScanLen);
            switch_coex_le_scan_shape_mode(switch_coex_le_scan_clamp_mode(swlan_awdl_active() != 0, infra),
                                           SWITCH_COEX_OP_LE_SCAN_PARAMS, target, rawLeScanLen);
            if (!haveAppliedLeScan || memcmp(target, appliedLeScan, rawLeScanLen) != 0) {
                switch_bt_hci_seq_start_coex_scan(&hciSeq, leScanning, leScanFilterDup, target, rawLeScanLen);
                queued = true;
            }
        }
        if (hciSeq.afh_phase == SWITCH_BT_AFH_IDLE) {
            if (want != afhMhz || acl != afhLinks) {
                if (want != afhMhz && afhSet && !afhRefused) {
                    uint8_t map[10];
                    const unsigned usable = switch_coex_afh_map(want, map, nullptr, nullptr);
                    switch_bt_hci_seq_start_afh_withdraw(&hciSeq, want, map, usable);
                    queued = true;
                }
                afhMhz = want;
                afhLinks = acl;
                afhCheckAt = want && acl ? mach_absolute_time() + settle : 0;
                nextDeadline = afhCheckAt;
            } else if (afhCheckAt) {
                const uint64_t now = mach_absolute_time();
                if (now < afhCheckAt) {
                    nextDeadline = afhCheckAt;
                } else if (count) {
                    uint8_t map[10];
                    unsigned first = 0;
                    unsigned last = 0;
                    const unsigned usable = switch_coex_afh_map(afhMhz, map, &first, &last);
                    switch_bt_hci_seq_start_afh_read(&hciSeq, afhMhz, map, first, last, usable, handles, count);
                    queued = true;
                } else {
                    afhCheckAt = 0;
                }
            }
        }
    }
    if (nextDeadline)
        scheduleCoex(nextDeadline);
    if (queued)
        pumpTx();
}

void SwitchBluetooth::awdlActiveChanged()
{
    if (workSignal)
        workSignal->trigger(kWorkCoex);
}

extern "C" bool switch_bluetooth_coex(struct switch_coex_bt *state, char *links, size_t size)
{
    if (size)
        links[0] = 0;
#if SWITCH_BT_STATS
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    return (self != nullptr) && self->coexSnapshot(state, links, size);
#else
    (void)state;
    return false;
#endif
}

extern "C" void switch_bluetooth_awdl_changed(void)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    if (self)
        self->awdlActiveChanged();
}

// ---- Links -------------------------------------------------------------------------------------------------------

#if SWITCH_BT_TRACE_ON
void SwitchBluetooth::linkLog(const char *direction, const char *line, const switch_bt_link *last)
{
    const uint32_t n = __atomic_fetch_add(&linkLines, 1, __ATOMIC_RELAXED);
    if (n > kLinkTraceLines)
        return;
    if (n == kLinkTraceLines) {
        os_log(OS_LOG_DEFAULT, "SwitchBluetooth: link trace: %u lines this boot, no more", kLinkTraceLines);
        return;
    }
    if (last) {
        os_log(OS_LOG_DEFAULT, "SwitchBluetooth: link %s %s: rx %u tx %u done %u outstanding %u peak %u", direction,
               line, last->rx, last->tx, last->done, last->tx - last->done, last->peak);
    } else {
        os_log(OS_LOG_DEFAULT, "SwitchBluetooth: link %s %s", direction, line);
    }
}

void SwitchBluetooth::linkCommand(uint16_t opcode, const uint8_t *params, uint8_t length)
{
    if (!switch_bt_link_command_name(opcode))
        return;
    char line[160];
    switch_bt_describe_command(line, sizeof(line), opcode, params, length);
    linkLog("->", line);
}

void SwitchBluetooth::linkCompletion(uint16_t opcode, bool status, uint8_t result)
{
    const char *name = switch_bt_link_command_name(opcode);
    if (!name)
        return;
    char line[96];
    snprintf(line, sizeof(line), "Command %s for %s: 0x%02x", status ? "Status" : "Complete", name, result);
    linkLog("<-", line);
}
#endif

void SwitchBluetooth::linkEvent(uint8_t code, uint32_t length)
{
    uint8_t *const p = linkParams;
    const uint32_t tail = rx.tail;
    for (uint32_t i = 0; i < length; ++i)
        p[i] = rx.data[(tail + 3 + i) & (kRingBytes - 1)];
    switch_bt_link closed = {};
    bool wasOpen = false;
    switch (code) {
    case SWITCH_BT_EV_NUM_COMPLETED:
        (void)switch_bt_links_completed(&links, p, length);
        break;
    case SWITCH_BT_EV_CONNECTION_REQUEST:
        if (length >= 10) {
            switch_bt_request_note(&requests, p,
                                   p[6] | static_cast<uint32_t>(p[7]) << 8 | static_cast<uint32_t>(p[8]) << 16);
        }
        break;
    case SWITCH_BT_EV_CONNECTION_COMPLETE:
        if (length >= 11) {
            const bool gamepad = switch_bt_take_accepted_gamepad(&requests, p + 3);
            if (!p[0]) {
                const uint16_t handle = switch_bt_le16(p + 1);
                (void)switch_bt_link_open(&links, handle, SWITCH_BT_LINK_ACL, p + 3,
                                          memcmp(p + 3, roleAddr, 6) ? static_cast<uint8_t>(SWITCH_BT_ROLE_UNKNOWN)
                                                                     : role);
                if (gamepad)
                    switch_wake_bt_gamepad_connect(handle);
            }
        }
        break;
    case SWITCH_BT_EV_LE_META:
        if (length >= 19 && !p[1]) {
            (void)switch_bt_link_open(&links, static_cast<uint16_t>(switch_bt_le16(p + 2) & 0x0fffu), SWITCH_BT_LINK_LE,
                                      p + 6, p[4]);
        }
        break;
    case SWITCH_BT_EV_DISCONNECTION_COMPLETE:
        if (length >= 4 && !p[0])
            wasOpen = switch_bt_link_close(&links, switch_bt_le16(p + 1), &closed);
        if (length >= 4 && !p[0])
            switch_wake_bt_gone(switch_bt_le16(p + 1));  // its controller's buttons go
        ++disconnects;
        if (sleepPhase == kSleepDisconnectWait && disconnects - sleepDiscBefore >= sleepAsked)
            advanceSleepOnLoop();
        break;
    case SWITCH_BT_EV_ROLE_CHANGE:
        if (length >= 8 && !p[0]) {
            memcpy(roleAddr, p + 1, 6);
            role = p[7];
            for (switch_bt_link &l : links.link) {
                if (l.kind != SWITCH_BT_LINK_FREE && !memcmp(l.addr, p + 1, 6))
                    l.role = p[7];
            }
        }
        break;
    case SWITCH_BT_EV_MODE_CHANGE: {
        switch_bt_link *l = length >= 6 && !p[0] ? switch_bt_link_find(&links, switch_bt_le16(p + 1)) : nullptr;
        if (l) {
            l->mode = p[3];
            l->interval = switch_bt_le16(p + 4);
        }
        break;
    }
    case SWITCH_BT_EV_ENCRYPTION_CHANGE: {
        switch_bt_link *l = length >= 4 && !p[0] ? switch_bt_link_find(&links, switch_bt_le16(p + 1)) : nullptr;
        if (l)
            l->encrypted = p[3];
        break;
    }
    case SWITCH_BT_EV_LINK_KEY_NOTIFICATION:
        if (length >= 23)
            clearRailLinkKey(p);
        break;
    default:
        break;
    }
    unsigned linkCount = 0;
    const bool linksMayChange = code == SWITCH_BT_EV_CONNECTION_COMPLETE || code == SWITCH_BT_EV_LE_META ||
                                code == SWITCH_BT_EV_DISCONNECTION_COMPLETE;
    if (linksMayChange) {
        for (const switch_bt_link &l : links.link)
            linkCount += static_cast<unsigned int>(l.kind != SWITCH_BT_LINK_FREE);
    }
    if (linksMayChange) {
        switch_wlan_bt_links(linkCount);  // the Wi-Fi coexistence mode follows ("Coexistence")
        if (!asleep && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) &&
            (code == SWITCH_BT_EV_CONNECTION_COMPLETE || code == SWITCH_BT_EV_DISCONNECTION_COMPLETE))
            scheduleCoex();
    }
#if SWITCH_BT_TRACE_ON
    if (code == SWITCH_BT_EV_NUM_COMPLETED)
        return;
    switch_bt_describe_event(linkText, sizeof(linkText), code, p, length);
    linkLog("<-", linkText, wasOpen ? &closed : nullptr);
#else
    (void)wasOpen;
    (void)closed;
#endif
}

bool SwitchBluetooth::acceptAsCentral(uint8_t *params, uint8_t length)
{
    uint32_t cod = 0;
    const bool changed = switch_bt_accept_as_central(&requests, params, length, &cod);
    if (changed && !centralLogged) {
        centralLogged = true;
        char a[18];
        switch_bt_format_addr(a, params);
        IOLog(
            "SwitchBluetooth: gamepad %s (class %#08x) accepted as central, so the controller switches roles while it "
            "connects instead of the gamepad after it\n",
            a, cod);
    }
    return changed;
}

#if SWITCH_BT_STATS
void SwitchBluetooth::countCompletion(uint16_t opcode, uint8_t result)
{
    if (!result)
        return;
    Failed *slot = nullptr;
    for (Failed &f : failed) {
        if (f.count && f.opcode == opcode && f.status == result) {
            slot = &f;
            break;
        }
        if (!f.count && !slot)
            slot = &f;
    }
    if (!slot)
        return;
    if (!slot->count) {
        slot->opcode = opcode;
        slot->status = result;
    }
    ++slot->count;
}

void SwitchBluetooth::logStats(bool force)
{
    const uint64_t now = mach_absolute_time();
    if (!force && now - statsAt < statsWindow)
        return;
    Stats n = st;
    uint32_t irqsNow = 0, rxNow = 0, txNow = 0;
    uint32_t rxDmaBytesNow = 0, rxDmaTransfersNow = 0, rxDmaEndsNow = 0, rxDmaIdleTakesNow = 0, txDmaRunsNow = 0;
    uint64_t isrTicksNow = 0;
    bool snapRxDmaOn = false, snapRxDmaOff = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        irqsNow = irqs;
        rxNow = rxBytes;
        txNow = txBytes;
        rxDmaBytesNow = rxDmaBytes;
        rxDmaTransfersNow = rxDmaTransfers;
        rxDmaEndsNow = rxDmaEnds;
        rxDmaIdleTakesNow = rxDmaIdleTakes;
        txDmaRunsNow = txDmaRuns;
        isrTicksNow = isrTicks;
        snapRxDmaOn = rxDmaOn;
        snapRxDmaOff = rxDmaOff;
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    const Stats &o = stLogged;
    if (n.events == o.events && n.acl == o.acl && n.sco == o.sco && n.commands == o.commands &&
        n.answered == o.answered) {
        statsAt = now;
        return;
    }
    bool failedMoved = false;
    for (uint32_t i = 0; i < sizeof(failed) / sizeof(failed[0]); ++i)
        failedMoved |= failed[i].count != failedLogged[i].count;
    const bool routine = n.acl == o.acl && n.sco == o.sco && n.vendorCommands == o.vendorCommands &&
                         n.answered == o.answered && n.leConn == o.leConn && n.leOther == o.leOther &&
                         n.vendor == o.vendor && n.otherEvents == o.otherEvents && n.nocp == o.nocp &&
                         n.central == o.central && !failedMoved;
    if (!force && routine && now - statsAt < kStatsRoutineWindows * statsWindow)
        return;
    char fails[200] = "";
    size_t at = 0;
    for (uint32_t i = 0; i < sizeof(failed) / sizeof(failed[0]) && at + 24 < sizeof(fails); ++i) {
        if (failed[i].count == failedLogged[i].count)
            continue;
        at += static_cast<size_t>(snprintf(fails + at, sizeof(fails) - at, " %04x=%#04x x%u", failed[i].opcode,
                                           failed[i].status, failed[i].count - failedLogged[i].count));
    }
    switch_bt_links &snapshot = statsLinks;
    snapshot = links;
    char *const held = statsHeld;
    constexpr size_t kHeld = sizeof(statsHeld);
    held[0] = '\0';
    size_t used = 0;
    for (const switch_bt_link &l : snapshot.link) {
        if (l.kind == SWITCH_BT_LINK_FREE)
            continue;
        char a[18];
        switch_bt_format_addr(a, l.addr);
        const char *roleName = l.role == 1 ? "peripheral" : "?";
        if (l.role == 0)
            roleName = "central";
        const int w = snprintf(held + used, kHeld - used,
                               " %04x %s %s role %s %s %u, rx %u tx %u done %u outstanding %u peak %u;", l.handle, a,
                               l.kind == SWITCH_BT_LINK_LE ? "LE" : "ACL", roleName, l.mode == 2 ? "sniff" : "active",
                               l.interval, l.rx, l.tx, l.done, l.tx - l.done, l.peak);
        if (w < 0 || used + static_cast<size_t>(w) >= kHeld) {
            held[used] = '\0';
            break;
        }
        used += static_cast<size_t>(w);
    }
    if (snapshot.strayTx || snapshot.strayDone) {
        const int w = snprintf(held + used, kHeld - used, " unknown handles: tx %u done %u", snapshot.strayTx,
                               snapshot.strayDone);
        if (w < 0 || used + static_cast<size_t>(w) >= kHeld)
            held[used] = '\0';
    }
    const uint64_t ns = switch_abs_to_ns(now - statsAt);
    const uint64_t isrNs = switch_abs_to_ns(isrTicksNow - isrTicksLogged);
    const uint32_t isrBasis = ns ? static_cast<uint32_t>(isrNs * 10000 / ns) : 0;
    char *const line = statsLine;
    snprintf(
        line, sizeof(statsLine),
        "SwitchBluetooth: stats %llu ms: rx %u B, tx %u B, %u interrupts, %u wakeups; from the controller %u events "
        "(complete %u, status %u, completed packets %u, vendor %u, other %u), LE meta %u (advertising reports "
        "%u in %u events, connections %u, other %u), ACL %u, SCO %u; to it %u commands (LE %u, vendor %u), "
        "answered here %u, advertising intervals raised %u, scan on %u off %u, gamepads accepted as central %u; "
        "failed:%s; "
        "links:%s",
        static_cast<unsigned long long>(ns / 1000000), rxNow - rxBytesLogged, txNow - txBytesLogged,
        irqsNow - irqsLogged, n.actions - o.actions, n.events - o.events, n.cc - o.cc, n.cs - o.cs, n.nocp - o.nocp,
        n.vendor - o.vendor, n.otherEvents - o.otherEvents, n.le - o.le, n.leAdvReports - o.leAdvReports,
        n.leAdv - o.leAdv, n.leConn - o.leConn, n.leOther - o.leOther, n.acl - o.acl, n.sco - o.sco,
        n.commands - o.commands, n.leCommands - o.leCommands, n.vendorCommands - o.vendorCommands,
        n.answered - o.answered, n.advFixed - o.advFixed, n.scanOn - o.scanOn, n.scanOff - o.scanOff,
        n.central - o.central, at ? fails : " none", held[0] ? held : " none");
    os_log(OS_LOG_DEFAULT, "%s", line);
    os_log(OS_LOG_DEFAULT,
           "SwitchBluetooth: transport %llu ms: rx %u B (%u by DMA in %u transfers: %u ends of count, %u line-idle "
           "takes; DMA %s), tx %u B (%u DMA transfers), %u UART interrupts, interrupt time %llu us = %u.%02u%% of CPU0",
           (unsigned long long)(ns / 1000000), rxNow - rxBytesLogged, rxDmaBytesNow - rxDmaBytesLogged,
           rxDmaTransfersNow - rxDmaTransfersLogged, rxDmaEndsNow - rxDmaEndsLogged,
           rxDmaIdleTakesNow - rxDmaIdleTakesLogged,
           !rxDma || snapRxDmaOff ? "off"
           : snapRxDmaOn          ? "on"
                                  : "pio now",
           txNow - txBytesLogged, txDmaRunsNow - txDmaRunsLogged, irqsNow - irqsLogged,
           (unsigned long long)(isrNs / 1000), isrBasis / 100, isrBasis % 100);
    stLogged = n;
    memcpy(failedLogged, failed, sizeof(failed));
    irqsLogged = irqsNow;
    rxBytesLogged = rxNow;
    txBytesLogged = txNow;
    rxDmaBytesLogged = rxDmaBytesNow;
    rxDmaTransfersLogged = rxDmaTransfersNow;
    rxDmaEndsLogged = rxDmaEndsNow;
    rxDmaIdleTakesLogged = rxDmaIdleTakesNow;
    txDmaRunsLogged = txDmaRunsNow;
    isrTicksLogged = isrTicksNow;
    statsAt = now;
}
#endif

bool SwitchBluetooth::resumeRx()
{
    if (asleep || __atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
        return false;
    bool took = false;
    bool needDmaStop = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        __atomic_store_n(&rxStalled, false, __ATOMIC_RELEASE);
        if (rxDmaOn) {
            bool ended = false;
            const uint32_t moved = rxDmaArmed ? tegra_apbdma_moved(rxDma, &ended) : 0;
            const bool completed =
                rxDmaArmed &&
                (ended || ((tegra_apbdma_interrupts(rxDma) != rxDmaIrqsAtStart) && !tegra_apbdma_running(rxDma)));
            if (completed) {
                took = endRxDmaLocked();
            } else {
                took = takeRxDmaLocked(rxDmaArmed ? moved : rxDmaLength * 4, !rxDmaArmed);
            }
            if (rxDmaOff) {
                needDmaStop = leaveRxDmaLocked(true);
            } else if (!__atomic_load_n(&rxStalled, __ATOMIC_RELAXED)) {
                armRxDmaLocked();
                ier = (ier & IER_THRI) | IER_RX_DMA;
                switch_mmio_write32(uart, IER, ier);
            }
        } else if (chipOn && !__atomic_load_n(&rxFault, __ATOMIC_RELAXED) && !rxDmaStopPending && !rxFifoResetPending &&
                   uartStep == kUartIdle) {
            ier |= IER_RX;
            switch_mmio_write32(uart, IER, ier);
            const uint32_t before = rx.head;
            uint32_t budget = kFifoBytes;
            (void)drainRx(budget, false);
            took = rx.head != before;
        }
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    if (needDmaStop)
        scheduleRxDmaStop();
    return took;
}

bool SwitchBluetooth::startDeliveryGrace(const char *what, BuPhase returnPhase)
{
    graceTxCheck = graceRxCheck = graceUartCheck = false;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    const uint32_t lsr = readLsrLocked();
    const uint32_t msr = switch_mmio_read32(uart, MSR);
    const uint32_t inFlight = __atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED);
    if (txDma && inFlight) {
        bool ended = false;
        (void)tegra_apbdma_moved(txDma, &ended);
        if (ended || ((lsr & LSR_THRE) && (msr & MSR_CTS))) {
            graceTxCheck = true;
            graceTxInFlight = inFlight;
        }
    }
    const bool stalled = __atomic_load_n(&rxStalled, __ATOMIC_RELAXED);
    if (rxDma && rxDmaOn && rxDmaArmed && !stalled) {
        bool ended = false;
        const uint32_t moved = tegra_apbdma_moved(rxDma, &ended);
        if (ended || switch_bt_rx_dma_visible(rxDmaLength, moved, false, rxDmaTaken) > rxDmaTaken) {
            graceRxCheck = true;
            graceRxSeen = irqs + tegra_apbdma_interrupts(rxDma);
            graceRxMoved = moved;
        }
    }
    const uint32_t enabled = ier;
    if ((((lsr & LSR_DR) != 0u) && ((enabled & IER_RDI) != 0u) && !stalled) ||
        ((tx.used() != 0u) && ((enabled & IER_THRI) != 0u) && ((lsr & LSR_THRE) != 0u))) {
        graceUartCheck = true;
        graceUartSeen = irqs;
    }
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    if (!graceTxCheck && !graceRxCheck && !graceUartCheck)
        return false;
    graceWhat = what;
    buGraceReturn = returnPhase;
    buPhase = kBuCheckDeliveryGrace;
    bringUpTimer->setTimeoutMS(kGraceMs);
    return true;
}

void SwitchBluetooth::finishDeliveryGrace()
{
    const char *what = graceWhat ? graceWhat : "an HCI command";
    const BuPhase retPhase = buGraceReturn;
    buGraceReturn = kBuIdle;
    buPhase = retPhase;
    if (graceTxCheck && txDma) {
        bool txFailed = false;
        bool txLost = false;
        uint32_t inFlight = 0;
        {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
            bool ended = false;
            inFlight = __atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED);
            const uint32_t moved = inFlight ? tegra_apbdma_moved(txDma, &ended) : 0;
            const uint32_t lsr = readLsrLocked();
            const uint32_t msr = switch_mmio_read32(uart, MSR);
            if (inFlight && !ended && !moved && (lsr & LSR_THRE) && (msr & MSR_CTS)) {
                ier &= ~IER_THRI;
                switch_mmio_write32(uart, IER, ier);
                txDmaOff = true;
                txFailed = true;
            } else if (inFlight && ended) {
                txLost = true;
            }
            IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        }
        if (txFailed) {
            finishTxDmaFailure(0);
            char dma[320];
            tegra_apbdma_describe(txDma, dma, sizeof(dma));
            IOLog(
                "SwitchBluetooth: TX DMA off for this boot (the channel moved none of %u bytes with the TX FIFO empty "
                "and CTS asserted during %s): TX by THR-empty interrupt; %s\n",
                inFlight, what, dma);
            onBringUpCmdDone(ETIMEDOUT, nullptr, 0);
            return;
        }
        if (txLost) {
            char dma[320];
            tegra_apbdma_describe(txDma, dma, sizeof(dma));
            panic("SwitchBluetooth: UART-D TX DMA end-of-count interrupt lost during %s: %u bytes, %s", what, inFlight,
                  dma);
        }
    }
    if (graceRxCheck && rxDma) {
        bool rxStopNeeded = false;
        {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
            bool ended = false;
            bool pending = false;
            uint32_t moved = 0;
            if (rxDmaOn && rxDmaArmed && !__atomic_load_n(&rxStalled, __ATOMIC_RELAXED)) {
                moved = tegra_apbdma_moved(rxDma, &ended);
                pending = ended || switch_bt_rx_dma_visible(rxDmaLength, moved, false, rxDmaTaken) > rxDmaTaken;
            }
            const uint32_t seen = irqs + tegra_apbdma_interrupts(rxDma);
            if (pending && seen == graceRxSeen && moved == graceRxMoved) {
                if (!ended && !rxDmaProven) {
                    rxDmaFailedLocked("bytes the channel moved raised no line-idle interrupt (EORD)");
                    rxStopNeeded = rxDmaStopPending;
                    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
                } else {
                    const uint32_t taken = rxDmaTaken;
                    const uint32_t length = rxDmaLength;
                    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
                    char dma[320];
                    tegra_apbdma_describe(rxDma, dma, sizeof(dma));
                    panic("SwitchBluetooth: UART-D RX DMA %s interrupt lost during %s: %u of %u words taken, %u moved, "
                          "%s",
                          ended ? "end-of-count" : "line-idle (EORD)", what, taken, length, moved / 4, dma);
                }
            } else {
                IOSimpleLockUnlockEnableInterrupt(hwLock, s);
            }
        }
        if (rxStopNeeded) {
            scheduleRxDmaStop();
            signalDeliver();
        }
    }
    if (graceUartCheck) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        const uint32_t lsr = readLsrLocked();
        const uint32_t enabled = ier;
        const uint32_t seen = irqs;
        const bool pending =
            (((lsr & LSR_DR) != 0u) && ((enabled & IER_RDI) != 0u) && !__atomic_load_n(&rxStalled, __ATOMIC_RELAXED)) ||
            ((tx.used() != 0u) && ((enabled & IER_THRI) != 0u) && ((lsr & LSR_THRE) != 0u));
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        if (pending && seen == graceUartSeen) {
            char line[400];
            describe(line, sizeof(line), true);
            panic("SwitchBluetooth: UART-D interrupt lost during %s: %s", what, line);
        }
    }
    onBringUpCmdDone(ETIMEDOUT, nullptr, 0);
}

// One line for a panic, failed bring-up, or connect/disconnect: snapshots hwLock-owned UART registers & counters
// atomically; only performs the destructive LSR read when `readLsr` is true (error/panic paths).
void SwitchBluetooth::describe(char *buffer, size_t size, bool readLsr)
{
    uint32_t snapLsr = 0, snapMsr = 0, snapMcr = 0, snapLcr = 0, snapIer = 0, snapBaud = 0;
    uint32_t snapRxBytes = 0, snapTxBytes = 0, snapTxUsed = 0, snapTxDmaBytes = 0, snapTxDmaRuns = 0;
    uint32_t snapRxDmaTaken = 0, snapRxDmaLength = 0, snapRxDmaTransfers = 0, snapRxDmaEnds = 0, snapRxDmaIdleTakes = 0;
    uint32_t snapIrqs = 0, snapIdleIrqs = 0, snapLineErrors = 0, snapRxResets = 0, snapRxFaults = 0;
    uint32_t snapDropped = 0;
    bool snapTxDmaOff = false, snapRxDmaOn = false, snapRxDmaArmed = false, snapRxDmaOff = false, snapRxFault = false;
    const char *snapLastFault = "none";
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        if (readLsr)
            snapLsr = readLsrLocked();
        snapMsr = switch_mmio_read32(uart, MSR);
        snapMcr = switch_mmio_read32(uart, MCR);
        snapLcr = switch_mmio_read32(uart, LCR);
        snapIer = ier;
        snapBaud = baud;
        snapRxBytes = rxBytes;
        snapTxBytes = txBytes;
        snapTxUsed = tx.used();
        snapTxDmaBytes = __atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED);
        snapTxDmaRuns = txDmaRuns;
        snapTxDmaOff = txDmaOff;
        snapRxDmaOn = rxDmaOn;
        snapRxDmaArmed = rxDmaArmed;
        snapRxDmaOff = rxDmaOff;
        snapRxDmaTaken = rxDmaTaken;
        snapRxDmaLength = rxDmaLength;
        snapRxDmaTransfers = rxDmaTransfers;
        snapRxDmaEnds = rxDmaEnds;
        snapRxDmaIdleTakes = rxDmaIdleTakes;
        snapIrqs = irqs;
        snapIdleIrqs = idleIrqs;
        snapLineErrors = lineErrors;
        snapRxResets = rxResets;
        snapRxFaults = rxFaults;
        snapLastFault = lastFault;
        snapRxFault = __atomic_load_n(&rxFault, __ATOMIC_RELAXED);
        snapDropped = dropped;
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    char gic[160];
    switch_interrupt_describe(kIntid, gic, sizeof(gic));
    const uint32_t port = portReg(PH4, 0);
    const auto mux = [this](uint32_t o) {
        return switch_mmio_read32(pinmux, o) & PM_LOW;
    };
    const char *rxDmaState = "pio";
    if (snapRxDmaOn)
        rxDmaState = snapRxDmaArmed ? "armed" : "idle";
    if (!rxDma || snapRxDmaOff)
        rxDmaState = "off";
    char lsrBuf[16] = "n/a";
    if (readLsr)
        snprintf(lsrBuf, sizeof(lsrBuf), "%#x", snapLsr);
    snprintf(buffer, size,
             "lsr %s msr %#x (cts %u) ier %#x mcr %#x lcr %#x baud %u; rx %u tx %u queued %u (dma %u, %u done%s) "
             "rx-dma %s %u/%u words, %u transfers %u ends %u idle takes; irqs %u (idle %u) "
             "errors %u rx-resets %u rx-faults %u (last %s)%s dropped %u resyncs %u hw-errors %u fixes %u strays %u; "
             "gpio H cnf/oe/out/in "
             "%02x/%02x/%02x/%02x; pinmux %x/%x/%x/%x %x/%x/%x; car clk %u rst %u src %#x; %s",
             lsrBuf, snapMsr, flag(snapMsr, MSR_CTS), snapIer, snapMcr, snapLcr, snapBaud, snapRxBytes, snapTxBytes,
             snapTxUsed, snapTxDmaBytes, snapTxDmaRuns, txDma && !snapTxDmaOff ? "" : " off", rxDmaState,
             snapRxDmaTaken, snapRxDmaLength, snapRxDmaTransfers, snapRxDmaEnds, snapRxDmaIdleTakes, snapIrqs,
             snapIdleIrqs, snapLineErrors, snapRxResets, snapRxFaults, snapLastFault, snapRxFault ? " RX off" : "",
             snapDropped, resyncs, hardwareErrors, completionFixes, strayDrops,
             switch_mmio_read32(gpio, port + GPIO_CNF) & 0xff, switch_mmio_read32(gpio, port + GPIO_OE) & 0xff,
             switch_mmio_read32(gpio, port + GPIO_OUT) & 0xff, switch_mmio_read32(gpio, port + GPIO_IN) & 0xff,
             mux(0x114), mux(0x118), mux(0x11c), mux(0x120), mux(0x1c0), mux(0x1c4), mux(0x1c8),
             flag(switch_mmio_read32(car, CLK_OUT_ENB_U), kUartDBit),
             flag(switch_mmio_read32(car, RST_DEVICES_U), kUartDBit), switch_mmio_read32(car, CLK_SOURCE_UARTD), gic);
}

void SwitchBluetooth::watch(const char *what)
{
    stuckWhat = what;
    stuckTimer->setTimeoutMS(kStuckMs);
}

void SwitchBluetooth::unwatch()
{
    stuckTimer->cancelTimeout();
    stuckWhat = nullptr;
}

void SwitchBluetooth::stuckTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchBluetooth *>(owner);
    static bool said;
    if (said || !self->stuckWhat)
        return;
    said = true;
    char line[400];
    self->describe(line, sizeof(line), true);
    IOLog("SwitchBluetooth: %s still running after %u s: [%s]\n", self->stuckWhat, kStuckMs / 1000, line);
}

// ---- Kernel HCI and bring-up state machine -----------------------------------------------------------------------

// Work loop, kernel mode only: H4 framing; events go to event(), ACL/SCO and garbage are skipped.
void SwitchBluetooth::parse(const uint8_t *bytes, uint32_t length)
{
    H4Parser &p = h4;
    for (uint32_t i = 0; i < length; ++i) {
        const uint8_t b = bytes[i];
        switch (p.state) {
        case 0:
            p.type = b;
            p.have = 0;
            p.need = rxHeaderBytes(b);
            if (p.need) {
                p.state = 1;
            } else {
                ++resyncs;
            }
            break;
        case 1:
            p.header[p.have++] = b;
            if (p.have < p.need)
                break;
            p.length = p.header[2];
            if (p.type == H4_EVENT)
                p.length = p.header[1];
            if (p.type == H4_ACL)
                p.length = le16(p.header + 2);
            p.got = 0;
            p.state = p.length ? 2 : 0;
            if (!p.length && p.type == H4_EVENT)
                event(p.header[0], p.payload, 0);
            break;
        default:
            if (p.type == H4_EVENT)
                p.payload[p.got] = b;
            if (++p.got < p.length)
                break;
            if (p.type == H4_EVENT)
                event(p.header[0], p.payload, static_cast<uint8_t>(p.length));
            p.state = 0;
            break;
        }
    }
}

void SwitchBluetooth::event(uint8_t code, const uint8_t *params, uint8_t length)
{
    if (!cmdWaiting) {
        if (code == EV_HARDWARE_ERROR)
            ++hardwareErrors;
        return;
    }
    int error = 0;
    const uint8_t *data = nullptr;
    uint8_t dataLen = 0;
    if (code == EV_COMMAND_COMPLETE && length >= 4 && le16(params + 1) == cmdOpcode) {
        data = params + 3;
        dataLen = static_cast<uint8_t>(length - 3);
        error = dataLen && data[0] ? EIO : 0;
    } else if (code == EV_COMMAND_STATUS && length >= 4 && le16(params + 2) == cmdOpcode && params[0]) {
        data = params;
        dataLen = 1;
        error = EIO;
    } else if (code == EV_HARDWARE_ERROR) {
        ++hardwareErrors;
        error = EPROTO;
    } else {
        return;
    }
    cmdWaiting = false;
    bringUpTimer->cancelTimeout();
    if (asleep && sleepPhase != kSleepIdle)
        onSleepCmdDone(error);
    else
        onBringUpCmdDone(error, data, dataLen);
}

void SwitchBluetooth::sendKernelCmd(uint16_t opcode, const uint8_t *params, uint8_t length, uint32_t timeoutMs,
                                    BuPhase waitPhase)
{
    const uint32_t total = 4u + length;
    buLastOp = opcode;
    if (!asleep)
        buPhase = waitPhase;
    if (tx.space() < total) {
        cmdWaiting = false;
        if (asleep && sleepPhase != kSleepIdle)
            onSleepCmdDone(ETIMEDOUT);
        else
            onBringUpCmdDone(ETIMEDOUT, nullptr, 0);
        return;
    }
    cmdOpcode = opcode;
    cmdWaiting = true;
    uint32_t head = tx.head;
    tx.data[head++ & (kRingBytes - 1)] = H4_COMMAND;
    tx.data[head++ & (kRingBytes - 1)] = static_cast<uint8_t>(opcode);
    tx.data[head++ & (kRingBytes - 1)] = static_cast<uint8_t>(opcode >> 8);
    tx.data[head++ & (kRingBytes - 1)] = length;
    for (uint8_t i = 0; i < length; ++i)
        tx.data[head++ & (kRingBytes - 1)] = params[i];
    __atomic_store_n(&tx.head, head, __ATOMIC_RELEASE);
    kickTx();
    scheduleBtWakeRelease();
    bringUpTimer->setTimeoutMS(timeoutMs);
}

void SwitchBluetooth::queueBringUpProperties()
{
    if (!offloadLock || !offloadCall)
        return;
    bool enter = false;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
    if (!offloadStopping) {
        strlcpy(offloadLocalName, buLocalName, sizeof(offloadLocalName));
        offloadSubversion = buSubversion;
        offloadHciVersion = buHciVersion;
        offloadBaud = baud;
        offloadBringUpPropsPending = true;
        enter = true;
    }
    IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    if (enter)
        thread_call_enter(offloadCall);
}

void SwitchBluetooth::queueErrorProperty()
{
    if (!offloadLock || !offloadCall)
        return;
    bool enter = false;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
    if (!offloadStopping) {
        strlcpy(offloadError, buWhy, sizeof(offloadError));
        offloadErrorPropPending = true;
        enter = true;
    }
    IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    if (enter)
        thread_call_enter(offloadCall);
}

void SwitchBluetooth::queueAddressProperties()
{
    if (!offloadLock || !offloadCall)
        return;
    bool enter = false;
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
    if (!offloadStopping) {
        memcpy(offloadAddr, address, sizeof(offloadAddr));
        offloadAddrPending = true;
        enter = true;
    }
    IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    if (enter)
        thread_call_enter(offloadCall);
}

void SwitchBluetooth::offloadCallEntry(thread_call_param_t arg, thread_call_param_t)
{
    static_cast<SwitchBluetooth *>(arg)->offloadWorker();
}

void SwitchBluetooth::offloadWorker()
{
    for (;;) {
        bool doProps = false;
        char localName[256] = {};
        uint16_t subver = 0;
        uint8_t hciVer = 0;
        uint32_t curBaud = 0;

        bool doError = false;
        char errText[128] = {};

        bool doAddr = false;
        uint8_t addr[6] = {};

#if DEVELOPMENT || DEBUG
        bool doRomAlloc = false;
        bool doRomFlush = false;
#endif
        {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
            if (offloadStopping) {
                IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
                return;
            }
            if (offloadBringUpPropsPending) {
                offloadBringUpPropsPending = false;
                doProps = true;
                strlcpy(localName, offloadLocalName, sizeof(localName));
                subver = offloadSubversion;
                hciVer = offloadHciVersion;
                curBaud = offloadBaud;
            }
            if (offloadErrorPropPending) {
                offloadErrorPropPending = false;
                doError = true;
                strlcpy(errText, offloadError, sizeof(errText));
            }
            if (offloadAddrPending) {
                offloadAddrPending = false;
                doAddr = true;
                memcpy(addr, offloadAddr, sizeof(addr));
            }
#if DEVELOPMENT || DEBUG
            if (offloadRomAllocPending) {
                offloadRomAllocPending = false;
                doRomAlloc = true;
            }
            if (offloadRomFlushPending) {
                offloadRomFlushPending = false;
                doRomFlush = true;
            }
#endif
            IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
        }

        bool didWork = false;
        if (doProps) {
            didWork = true;
            setProperty("local-name", localName);
            setProperty("lmp-subversion", subver, 16);
            setProperty("hci-version", hciVer, 8);
            setProperty("baud", curBaud, 32);
        }
        if (doError) {
            didWork = true;
            setProperty("error", errText);
        }
        if (doAddr) {
            didWork = true;
            publishAddressBytes(addr);
        }
#if DEVELOPMENT || DEBUG
        if (doRomAlloc) {
            didWork = true;
            size_t count = 0;
            const switch_bt_dump_region_spec *plan = switch_bt_dump_plan(&count);
            RomDumpSlot slots[SWITCH_BT_ROM_DUMP_REGIONS] = {};
            bool allocOk = true;
            for (size_t i = 0; i < count; ++i) {
                const uint32_t cap = switch_bt_dump_region_max_len(&plan[i]);
                slots[i].data = static_cast<uint8_t *>(IOMallocData(cap));
                slots[i].capacity = slots[i].data ? cap : 0u;
                if (!slots[i].data)
                    allocOk = false;
            }
            if (!allocOk) {
                for (size_t i = 0; i < count; ++i) {
                    if (slots[i].data)
                        IOFreeData(slots[i].data, slots[i].capacity);
                    slots[i] = {};
                }
            }
            bool stopping = false;
            {
                const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
                stopping = offloadStopping;
                if (!stopping) {
                    for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i)
                        offloadRomAllocSlots[i] = slots[i];
                    offloadRomAllocOk = allocOk;
                    offloadRomAllocDone = true;
                }
                IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
            }
            if (stopping) {
                for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i) {
                    if (slots[i].data)
                        IOFreeData(slots[i].data, slots[i].capacity);
                }
                return;
            }
            if (workSignal)
                workSignal->trigger(kWorkRomAllocDone);
        }
        if (doRomFlush) {
            didWork = true;
            flushRomDump();
        }
#endif
        if (!didWork)
            return;
    }
}

#if DEVELOPMENT || DEBUG
bool SwitchBluetooth::startRomDumpIfRequested()
{
    if (romDumped || !romDumpEnabled() || !offloadLock || !offloadCall)
        return false;
    bool enter = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
        if (!offloadStopping) {
            offloadRomAllocPending = true;
            offloadRomAllocDone = false;
            enter = true;
        }
        IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    }
    if (!enter)
        return false;
    romDumped = true;
    buPhase = kBuRomDumpAllocWait;
    thread_call_enter(offloadCall);
    return true;
}

void SwitchBluetooth::onRomDumpAllocDone()
{
    RomDumpSlot slots[SWITCH_BT_ROM_DUMP_REGIONS] = {};
    bool ready = false;
    bool allocOk = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
        ready = offloadRomAllocDone;
        if (ready) {
            offloadRomAllocDone = false;
            allocOk = offloadRomAllocOk;
            for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i) {
                slots[i] = offloadRomAllocSlots[i];
                offloadRomAllocSlots[i] = {};
            }
        }
        IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    }
    if (!ready)
        return;
    if (buPhase != kBuRomDumpAllocWait || asleep || state != kBusy) {
        for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i) {
            if (slots[i].data)
                IOFreeData(slots[i].data, slots[i].capacity);
        }
        return;
    }
    if (!allocOk) {
        IOLog("SwitchBluetooth: ROM dump skipped (out of memory)\n");
        uint8_t sleepParams[SWITCH_BT_SLEEP_PARAMS];
        switch_bt_sleep_mode_params(sleepParams, true);
        sendKernelCmd(OP_BCM_SLEEP_MODE, sleepParams, sizeof(sleepParams), kCommandMs, kBuSleepMode);
        return;
    }
    for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i)
        buRomSlots[i] = slots[i];
    watch("ROM dump");
    buRomRegion = 0;
    buRomOffset = 0;
    buRomTailPhase = false;
    buRomAnyProbeStop = false;
    buRomVerifyCmd = false;
    sendNextRomDumpCmd();
}

void SwitchBluetooth::sendNextRomDumpCmd()
{
    size_t count = 0;
    const switch_bt_dump_region_spec *plan = switch_bt_dump_plan(&count);
    while (true) {
        if (!buRomTailPhase) {
            if (buRomRegion >= count) {
                buRomTailPhase = true;
                buRomRegion = 0;
                buRomOffset = 0;
                continue;
            }
            const switch_bt_dump_region_spec &spec = plan[buRomRegion];
            if (buRomOffset >= spec.guaranteed_len) {
                buRomSlots[buRomRegion].length = buRomOffset;
                ++buRomRegion;
                buRomOffset = 0;
                continue;
            }
            const uint32_t remain = spec.guaranteed_len - buRomOffset;
            const uint8_t chunk = remain > SWITCH_BT_READ_RAM_CHUNK ? static_cast<uint8_t>(SWITCH_BT_READ_RAM_CHUNK)
                                                                    : static_cast<uint8_t>(remain);
            buRomChunkLen = chunk;
            uint8_t params[5];
            switch_bt_read_ram_params(params, spec.base + buRomOffset, chunk);
            sendKernelCmd(SWITCH_BT_OP_READ_RAM, params, sizeof(params), kCommandMs, kBuRomDump);
            return;
        }
        while (buRomRegion < count) {
            const switch_bt_dump_region_spec &spec = plan[buRomRegion];
            const uint32_t tailStart = spec.base + spec.guaranteed_len;
            if (buRomSlots[buRomRegion].readError != 0 || spec.probe_end <= tailStart) {
                ++buRomRegion;
                buRomOffset = 0;
                continue;
            }
            if (buRomOffset < spec.guaranteed_len)
                buRomOffset = spec.guaranteed_len;
            const uint32_t addr = spec.base + buRomOffset;
            if (addr >= spec.probe_end) {
                buRomSlots[buRomRegion].length = buRomOffset;
                ++buRomRegion;
                buRomOffset = 0;
                continue;
            }
            const uint32_t step = spec.probe_step ? spec.probe_step : SWITCH_BT_ROM_DUMP_PROBE_STEP;
            const uint32_t pageOff = (addr - tailStart) % step;
            uint32_t pageRem = step - pageOff;
            const uint32_t totalRem = spec.probe_end - addr;
            if (totalRem < pageRem)
                pageRem = totalRem;
            const uint8_t chunk = pageRem > SWITCH_BT_READ_RAM_CHUNK ? static_cast<uint8_t>(SWITCH_BT_READ_RAM_CHUNK)
                                                                     : static_cast<uint8_t>(pageRem);
            buRomChunkLen = chunk;
            uint8_t params[5];
            switch_bt_read_ram_params(params, addr, chunk);
            sendKernelCmd(SWITCH_BT_OP_READ_RAM, params, sizeof(params), kCommandMs, kBuRomDump);
            return;
        }
        if (buRomAnyProbeStop && !buRomVerifyCmd) {
            buRomVerifyCmd = true;
            sendKernelCmd(OP_READ_VERSION, nullptr, 0, kCommandMs, kBuRomDump);
            return;
        }
        finishRomDump(false);
        return;
    }
}

void SwitchBluetooth::onRomDumpCmdDone(int error, const uint8_t *data, uint8_t length)
{
    if (buRomVerifyCmd) {
        finishRomDump(error != 0);
        return;
    }
    int err = error;
    if (!err && switch_bt_read_ram_reply_len(data, length, buRomChunkLen) != buRomChunkLen)
        err = EIO;
    RomDumpSlot &slot = buRomSlots[buRomRegion];
    if (!err) {
        if (buRomChunkLen > slot.capacity - buRomOffset) {
            err = ENOSPC;
        } else {
            memcpy(slot.data + buRomOffset, data + 1, buRomChunkLen);
            buRomOffset += buRomChunkLen;
            slot.length = buRomOffset;
        }
    }
    if (err) {
        if (!buRomTailPhase) {
            slot.length = buRomOffset;
            slot.readError = err;
            if (err != EIO) {
                finishRomDump(true);
                return;
            }
        } else {
            slot.length = buRomOffset;
            slot.probeError = err;
            buRomAnyProbeStop = true;
            if (err != EIO) {
                finishRomDump(true);
                return;
            }
        }
        ++buRomRegion;
        buRomOffset = 0;
    }
    sendNextRomDumpCmd();
}

void SwitchBluetooth::finishRomDump(bool stalled)
{
    bool enter = false;
    if (offloadLock) {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
        for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i) {
            romDump[i] = buRomSlots[i];
            buRomSlots[i] = {};
        }
        romDumpReady = true;
        if (!offloadStopping && offloadCall && __atomic_load_n(&gRomDataMounted, __ATOMIC_ACQUIRE)) {
            offloadRomFlushPending = true;
            enter = true;
        }
        IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    }
    if (enter)
        thread_call_enter(offloadCall);
    watch("bring-up");
    if (stalled) {
        failBringUp("ROM dump stalled the controller");
        return;
    }
    uint8_t sleepParams[SWITCH_BT_SLEEP_PARAMS];
    switch_bt_sleep_mode_params(sleepParams, true);
    sendKernelCmd(OP_BCM_SLEEP_MODE, sleepParams, sizeof(sleepParams), kCommandMs, kBuSleepMode);
}

void SwitchBluetooth::flushRomDump()
{
    if (__atomic_load_n(&tornDown, __ATOMIC_ACQUIRE) || !offloadLock)
        return;
    RomDumpSlot slots[SWITCH_BT_ROM_DUMP_REGIONS] = {};
    bool haveSlots = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(offloadLock);
        if (romDumpReady) {
            for (size_t i = 0; i < SWITCH_BT_ROM_DUMP_REGIONS; ++i) {
                slots[i] = romDump[i];
                romDump[i] = {};
            }
            romDumpReady = false;
            haveSlots = true;
        }
        IOSimpleLockUnlockEnableInterrupt(offloadLock, s);
    }
    if (!haveSlots)
        return;

    size_t count = 0;
    const switch_bt_dump_region_spec *plan = switch_bt_dump_plan(&count);
    char summary[384] = {};
    size_t at = 0;
    for (size_t i = 0; i < count; ++i) {
        char path[96] = {};
        int writeErr = 0;
        if (slots[i].data && slots[i].length > 0u) {
            writeErr = writeRomDumpFile(plan[i].filename, slots[i].data, slots[i].length, path, sizeof(path));
        } else {
            strlcpy(path, plan[i].filename, sizeof(path));
        }
        if (slots[i].data)
            IOFreeData(slots[i].data, slots[i].capacity);
        const char *sep = i == 0 ? "" : ", ";
        int n = 0;
        if (writeErr) {
            n = snprintf(summary + at, sizeof(summary) - at, "%s%s write err %d (%u B)", sep, path, writeErr,
                         slots[i].length);
        } else if (slots[i].readError) {
            n = snprintf(summary + at, sizeof(summary) - at, "%s%s=%u B (read err %d)", sep, path, slots[i].length,
                         slots[i].readError);
        } else {
            n = snprintf(summary + at, sizeof(summary) - at, "%s%s=%u B", sep, path, slots[i].length);
        }
        if (n > 0) {
            const size_t added = static_cast<size_t>(n);
            at = added < sizeof(summary) - at ? at + added : sizeof(summary) - 1;
        }
    }
    IOLog("SwitchBluetooth: ROM dump: %s\n", summary);
}
#endif

void SwitchBluetooth::startBringUp(bool onlyReaddress, bool initialBoot)
{
    if (state == kBusy || client != 0 || asleep || systemShuttingDown())
        return;
    state = kBusy;
    buInitialBoot = initialBoot;
    buAttempt = 0;
    buOffMs = kPowerOffMs;
    buWhy[0] = buLastWhy[0] = '\0';
    if (!stagedChecked) {
        const int stagedState = __atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE);
        if (stagedState == kStagedFound || stagedState == kStagedNone) {
            stagedChecked = true;
            (void)adoptStagedAddress();
        }
    }
    if (onlyReaddress && haveAddress && !chipDirty && !__atomic_load_n(&rxFault, __ATOMIC_ACQUIRE)) {
        if (chipAddressSet && !memcmp(chipAddress, address, sizeof(address))) {
            state = kReady;
            chipDirty = false;
            wakeConnectWaiters();
            return;
        }
        setMode(kKernel);
        const uint8_t le[6] = {address[5], address[4], address[3], address[2], address[1], address[0]};
        sendKernelCmd(OP_BCM_WRITE_BDADDR, le, sizeof(le), kCommandMs, kBuReaddressCmd);
        return;
    }
    beginPowerCycle();
}

void SwitchBluetooth::beginPowerCycle()
{
    watch("bring-up");
    buFaultsBefore = rxFaults;
    buRecords = 0;
    buFastOk = false;
    buPostFast = false;
    buWakeHighActive = false;
    setMode(kKernel);
    power(false);
    chipAddressSet = false;
    setPin(PH3, GPIO_OUT, false);
    btWakeAsserted = true;
    buPhase = kBuPowerOffWait;
    bringUpTimer->setTimeoutMS(buOffMs);
}

void SwitchBluetooth::startFastSwitch(BuPhase returnPhase)
{
    buFastReturn = returnPhase;
    if (baud == kFastBaud) {
        finishFastSwitch(true);
        return;
    }
    buOldBaud = baud;
    const uint8_t p[6] = {0,
                          0,
                          static_cast<uint8_t>(kFastBaud),
                          static_cast<uint8_t>(kFastBaud >> 8),
                          static_cast<uint8_t>(kFastBaud >> 16),
                          static_cast<uint8_t>(kFastBaud >> 24)};
    sendKernelCmd(OP_BCM_UART_BAUD, p, sizeof(p), kCommandMs, kBuFastCmd);
}

void SwitchBluetooth::finishFastSwitch(bool ok)
{
    if (buFastReturn == kBuMinidriverCmd) {
        buFastOk = ok;
        __atomic_store_n(&fwOffloadActive, false, __ATOMIC_RELAXED);
        if (patch) {
            sendKernelCmd(OP_BCM_MINIDRIVER, nullptr, 0, kRecordMs, kBuMinidriverCmd);
        } else if (baud != kFastBaud) {
            failBringUp("ROM firmware refused 3 Mbaud");
        } else {
            sendKernelCmd(OP_READ_VERSION, nullptr, 0, kCommandMs, kBuReadVerPost);
        }
    } else {
        if (!ok) {
            failBringUp("patched firmware refused 3 Mbaud");
            return;
        }
        sendKernelCmd(OP_READ_VERSION, nullptr, 0, kCommandMs, kBuReadVerPost);
    }
}

void SwitchBluetooth::startResetStep()
{
    const uint32_t rate = buResetStage == 0 ? kInitBaud : kFastBaud;
    if (baud != rate) {
        beginHostBaud(rate);
        buAfterBaud = kBuResetCmd;
        buPhase = kBuBaudSettle;
        bringUpTimer->setTimeoutMS(2);
        return;
    }
    buPhase = kBuResetCmd;
    beginFlushRx(kUartDoneSendReset);
}

void SwitchBluetooth::startPostResetStep()
{
    const uint32_t rate = (buResetStage == 0 || buResetStage == 2) ? kInitBaud : kFastBaud;
    if (baud != rate) {
        beginHostBaud(rate);
        buAfterBaud = kBuPostResetCmd;
        buPhase = kBuBaudSettle;
        bringUpTimer->setTimeoutMS(2);
        return;
    }
    buPhase = kBuPostResetCmd;
    beginFlushRx(kUartDoneSendPostReset);
}

void SwitchBluetooth::beginPatchDownload()
{
    const uint8_t *p = static_cast<const uint8_t *>(patch->getBytesNoCopy());
    const uint32_t size = patch->getLength();
    switch_bt_hcd_plan plan = {};
    if (switch_bt_hcd_plan_init(p, size, switch_bt_fw_begin, switch_bt_fw_end, &plan)) {
        switch_bt_hcd_iter_init_patched(&buHcdIter, p, size, &plan, switch_bt_fw_begin, switch_bt_fw_entry,
                                        switch_bt_fw_payload, static_cast<uint32_t>(sizeof(switch_bt_fw_payload)),
                                        SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI);
    } else {
        switch_bt_hcd_iter_init_raw(&buHcdIter, p, size);
    }
    sendNextPatchRecord();
}

void SwitchBluetooth::sendNextPatchRecord()
{
    uint16_t op = 0;
    uint8_t len = 0;
    uint8_t params[255];
    if (!switch_bt_hcd_iter_next(&buHcdIter, &op, params, &len)) {
        buRecords = buHcdIter.records;
        buPhase = kBuLaunchWait;
        bringUpTimer->setTimeoutMS(kLaunchMs);
        return;
    }
    buRecords = buHcdIter.records;
    sendKernelCmd(op, params, len, kRecordMs, kBuPatchRecord);
}

void SwitchBluetooth::advanceAfterProbe()
{
#if DEVELOPMENT || DEBUG
    if (startRomDumpIfRequested())
        return;
#endif
    uint8_t sleepParams[SWITCH_BT_SLEEP_PARAMS];
    switch_bt_sleep_mode_params(sleepParams, true);
    sendKernelCmd(OP_BCM_SLEEP_MODE, sleepParams, sizeof(sleepParams), kCommandMs, kBuSleepMode);
}

void SwitchBluetooth::finishBringUpSuccess()
{
    buPhase = kBuIdle;
    setMode(kIdle);
    IOLog("SwitchBluetooth: %s up at %u baud, manufacturer %#06x, LMP subversion %#06x (ROM %#06x), %s %u records, "
          "BD %02x:%02x:%02x:%02x:%02x:%02x (%s), HCI version %u\n",
          buLocalName, baud, buManufacturer, buSubversion, buRomSubversion, patch ? "patch RAM" : "ROM firmware, patch",
          buRecords, address[0], address[1], address[2], address[3], address[4], address[5],
          haveAddress ? addressFrom : "none: chip default", buHciVersion);
    if (buManufacturer != kBroadcom)
        IOLog("SwitchBluetooth: manufacturer %#06x is not Broadcom\n", buManufacturer);
    queueBringUpProperties();
    unwatch();
    if (buInitialBoot && buAttempt > 0)
        IOLog("SwitchBluetooth: up at attempt %u; the one before failed: %s\n", buAttempt + 1, buLastWhy);
    state = kReady;
    chipDirty = false;
    buInitialBoot = false;
    wakeConnectWaiters();
}

void SwitchBluetooth::failBringUp(const char *reason)
{
    if (reason != buWhy)
        strlcpy(buWhy, reason, sizeof(buWhy));
    if (rxFaults != buFaultsBefore) {
        char masked[80];
        snprintf(masked, sizeof(masked), ", RX masked for %s", lastFault);
        strlcat(buWhy, masked, sizeof(buWhy));
    }
    setMode(kIdle);
    power(false);
    unwatch();
    if (buInitialBoot && buAttempt < sizeof(kRetrySeconds) / sizeof(kRetrySeconds[0])) {
        strlcpy(buLastWhy, buWhy, sizeof(buLastWhy));
        const uint32_t waitMs = kRetrySeconds[buAttempt] * 1000u;
        ++buAttempt;
        buOffMs = kPowerOffAfterErrorMs;
        buPhase = kBuRetryWait;
        bringUpTimer->setTimeoutMS(waitMs);
        return;
    }
    buPhase = kBuIdle;
    if (buInitialBoot) {
        char line[400];
        describe(line, sizeof(line), true);
        IOLog("SwitchBluetooth: bring-up failed (%u attempts): %s [%s]\n", buAttempt + 1, buWhy, line);
        queueErrorProperty();
        buInitialBoot = false;
    } else {
        static bool said;
        if (!said) {
            said = true;
            char line[400];
            describe(line, sizeof(line), true);
            IOLog("SwitchBluetooth: bring-up for a client failed: %s [%s]\n", buWhy, line);
        }
    }
    state = kFailed;
    chipDirty = false;
    wakeConnectWaiters();
}

void SwitchBluetooth::onBringUpCmdDone(int error, const uint8_t *data, uint8_t length)
{
    switch (buPhase) {
    case kBuResetCmd:
        if (!error) {
            sendKernelCmd(OP_READ_VERSION, nullptr, 0, kCommandMs, kBuReadVerRom);
            return;
        }
        if (error != EPROTO && --buTriesLeft > 0) {
            beginFlushRx(kUartDoneSendReset);
            return;
        }
        if (error == ETIMEDOUT && buResetStage == 0) {
            buResetStage = 1;
            buTriesLeft = 2;
            startResetStep();
            return;
        }
        snprintf(buWhy, sizeof(buWhy), "no HCI Reset answer (error %d)", error);
        failBringUp(buWhy);
        return;
    case kBuReadVerRom:
        if (error || length < 9) {
            snprintf(buWhy, sizeof(buWhy), "Read Local Version failed (error %d)", error);
            failBringUp(buWhy);
            return;
        }
        buRomSubversion = le16(data + 7);
        startFastSwitch(kBuMinidriverCmd);
        return;
    case kBuFastCmd:
        if (error) {
            finishFastSwitch(false);
            return;
        }
        beginHostBaud(kFastBaud);
        buAfterBaud = kBuFastSettle;
        buPhase = kBuBaudSettle;
        bringUpTimer->setTimeoutMS(10);
        return;
    case kBuFastVerify:
        if (!error) {
            finishFastSwitch(true);
            return;
        }
        beginHostBaud(buOldBaud);
        buAfterBaud = kBuFastVerify;
        buPhase = kBuBaudSettle;
        bringUpTimer->setTimeoutMS(2);
        return;
    case kBuMinidriverCmd:
        if (error) {
            snprintf(buWhy, sizeof(buWhy), "download minidriver failed (error %d)%s", error,
                     buFastOk ? "" : " after the 3 Mbaud switch failed");
            failBringUp(buWhy);
            return;
        }
        buPhase = kBuMinidriverWait;
        bringUpTimer->setTimeoutMS(kMinidriverMs);
        return;
    case kBuPatchRecord:
        if (error) {
            snprintf(buWhy, sizeof(buWhy), "patch record %u (opcode %#06x) failed (error %d)",
                     buRecords ? buRecords - 1u : 0u, buLastOp, error);
            failBringUp(buWhy);
            return;
        }
        sendNextPatchRecord();
        return;
    case kBuPostResetCmd:
        if (!error) {
            if (buWakeHighActive) {
                setPin(PH3, GPIO_OUT, false);
                btWakeAsserted = true;
                buWakeHighActive = false;
            }
            startFastSwitch(kBuReadVerPost);
            return;
        }
        if (error != EPROTO && --buTriesLeft > 0) {
            beginFlushRx(kUartDoneSendPostReset);
            return;
        }
        if (error == ETIMEDOUT) {
            if (buResetStage == 0) {
                buResetStage = 1;
                buTriesLeft = 2;
                startPostResetStep();
                return;
            }
            if (buResetStage == 1) {
                setPin(PH3, GPIO_OUT, true);
                btWakeAsserted = false;
                buWakeHighActive = true;
                buPhase = kBuPostWakeHighWait;
                bringUpTimer->setTimeoutMS(20);
                return;
            }
            if (buResetStage == 2) {
                buResetStage = 3;
                buTriesLeft = 2;
                startPostResetStep();
                return;
            }
        }
        if (buWakeHighActive) {
            setPin(PH3, GPIO_OUT, false);
            btWakeAsserted = true;
            buWakeHighActive = false;
        }
        snprintf(buWhy, sizeof(buWhy), "no answer after the patch (%u records, error %d)", buRecords, error);
        failBringUp(buWhy);
        return;
    case kBuReadVerPost:
        if (error || length < 9) {
            snprintf(buWhy, sizeof(buWhy), "Read Local Version after the patch failed (error %d)", error);
            failBringUp(buWhy);
            return;
        }
        buManufacturer = le16(data + 5);
        buSubversion = le16(data + 7);
        buHciVersion = data[1];
        __atomic_store_n(&hciVersion, buHciVersion, __ATOMIC_RELAXED);
        sendKernelCmd(OP_READ_LOCAL_NAME, nullptr, 0, kCommandMs, kBuReadName);
        return;
    case kBuReadName:
        if (error || length < 2) {
            strlcpy(buLocalName, "unnamed", sizeof(buLocalName));
        } else {
            const size_t copy = length - 1u < sizeof(buLocalName) - 1u ? length - 1u : sizeof(buLocalName) - 1u;
            memcpy(buLocalName, data + 1, copy);
            buLocalName[copy] = '\0';
        }
        if (patch) {
            sendKernelCmd(SWITCH_BT_OP_FW_PROBE, nullptr, 0, kCommandMs, kBuProbeFw);
        } else {
            __atomic_store_n(&fwOffloadActive, false, __ATOMIC_RELAXED);
            sendKernelCmd(SWITCH_LE_OP_VENDOR_CAPS, nullptr, 0, kCommandMs, kBuVendorCaps);
        }
        return;
    case kBuProbeFw: {
        uint8_t fwFeatures = 0;
        const bool fwActive =
            (error == 0) && switch_bt_fw_probe_ok(data, length, SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI, &fwFeatures);
        __atomic_store_n(&fwOffloadActive, fwActive, __ATOMIC_RELAXED);
        if (fwActive) {
            __atomic_store_n(&leApcf, false, __ATOMIC_RELAXED);
            if (!fwOffloadLogged) {
                fwOffloadLogged = true;
                IOLog("SwitchBluetooth: firmware offloads active (v%u, features %#04x, rule type@%u rssi@%u, "
                      "island %#08x..%#08x)\n",
                      SWITCH_BT_FW_VERSION, fwFeatures, SWITCH_LE_RULE_TYPE, SWITCH_LE_RULE_RSSI, switch_bt_fw_begin,
                      switch_bt_fw_end);
            }
            advanceAfterProbe();
        } else {
            if (patch && !fwOffloadLogged) {
                fwOffloadLogged = true;
                IOLog("SwitchBluetooth: firmware offloads inactive (probe error %d, len %u): using host fallbacks\n",
                      error, length);
            }
            sendKernelCmd(SWITCH_LE_OP_VENDOR_CAPS, nullptr, 0, kCommandMs, kBuVendorCaps);
        }
        return;
    }
    case kBuVendorCaps: {
        const bool apcf = (error == 0) && switch_le_filter_capabilities(data, length);
        __atomic_store_n(&leApcf, apcf, __ATOMIC_RELAXED);
        if (!leCapsLogged) {
            leCapsLogged = true;
            IOLog("SwitchBluetooth: LE vendor capabilities (0xFD53): %s, filter support %u, %u filters: LE adverts "
                  "filter in the %s\n",
                  error ? "refused" : "answered", length > 6 ? data[6] : 0, length > 7 ? data[7] : 0,
                  apcf ? "controller" : "host");
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_BT_PROBE) && SWITCH_BT_PROBE
            switch_bt_probe_capabilities(error, data, length);
#endif
        }
        advanceAfterProbe();
        return;
    }
#if DEVELOPMENT || DEBUG
    case kBuRomDump:
        onRomDumpCmdDone(error, data, length);
        return;
#endif
    case kBuSleepMode: {
        lpmEnabled = error == 0;
        if (lpmEnabled)
            scheduleBtWakeRelease();
        const int stagedState = __atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE);
        if (stagedState == kStagedFound || stagedState == kStagedNone) {
            (void)adoptStagedAddress();
            stagedChecked = true;
        }
        if (haveAddress) {
            const uint8_t le[6] = {address[5], address[4], address[3], address[2], address[1], address[0]};
            sendKernelCmd(OP_BCM_WRITE_BDADDR, le, sizeof(le), kCommandMs, kBuWriteBdAddr);
        } else {
            finishBringUpSuccess();
        }
        return;
    }
    case kBuWriteBdAddr:
        if (error) {
            snprintf(buWhy, sizeof(buWhy), "Write BD_ADDR failed (error %d)", error);
            failBringUp(buWhy);
            return;
        }
        memcpy(chipAddress, address, sizeof(chipAddress));
        chipAddressSet = true;
        finishBringUpSuccess();
        return;
    case kBuReaddressCmd:
        setMode(kIdle);
        if (!error) {
            memcpy(chipAddress, address, sizeof(chipAddress));
            chipAddressSet = true;
            buPhase = kBuIdle;
            state = kReady;
            chipDirty = false;
            wakeConnectWaiters();
            return;
        }
        IOLog("SwitchBluetooth: Write BD_ADDR for the staged address failed (error %d)\n", error);
        beginPowerCycle();
        return;
    case kBuWakeProbe:
        if (!error) {
            buPhase = kBuIdle;
            setMode(kIdle);
            state = kReady;
            wakeConnectWaiters();
            scheduleBtWakeRelease();
            return;
        }
        {
            char line[400];
            describe(line, sizeof(line), true);
            IOLog("SwitchBluetooth: wake: controller unresponsive after SC7 (error %d); re-initializing [%s]\n", error,
                  line);
        }
        lpmEnabled = false;
        chipDirty = true;
        buInitialBoot = false;
        buAttempt = 0;
        buOffMs = kPowerOffMs;
        buWhy[0] = buLastWhy[0] = '\0';
        {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
            __atomic_store_n(&tx.head, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&tx.tail, 0u, __ATOMIC_RELEASE);
            IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        }
        beginPowerCycle();
        return;
    default:
        break;
    }
}

void SwitchBluetooth::onBringUpTimer()
{
    if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
        return;
    if (asleep && sleepPhase != kSleepIdle) {
        if (sleepPhase == kSleepWaitPending || sleepPhase == kSleepDisconnectWait || sleepPhase == kSleepUartWait ||
            sleepPhase == kSleepDmaStop) {
            advanceSleepOnLoop();
        } else if (sleepPhase == kSleepDmaSettle) {
            finishSleepOnLoop();
        } else if (sleepPhase == kSleepDisconnect || sleepPhase == kSleepPauseLe || sleepPhase == kSleepModeCmd) {
            cmdWaiting = false;
            if (sleepInject) {
                injectOp = 0;
                sleepInject = false;
            }
            onSleepCmdDone(ETIMEDOUT);
        } else if (sleepPhase == kSleepDrain) {
            sleepDrained = txDrainedOrWait(false);
            sleepPhase = kSleepUartWait;
            bringUpTimer->setTimeoutUS((kFifoBytes + 1) * 10 * 1000000 / baud + 1);
        }
        return;
    }
    if (!asleep && wakeProbeInject) {
        wakeProbeInject = false;
        if (injectOp == OP_READ_VERSION)
            injectOp = 0;
        onWakeProbeDone(ETIMEDOUT);
        return;
    }
    if (!asleep && wakeRestoreInject) {
        wakeRestoreInject = false;
        injectOp = 0;
        onWakeRestoreDone(ETIMEDOUT);
        return;
    }
    if (cmdWaiting) {
        cmdWaiting = false;
        if (startDeliveryGrace("an HCI command", buPhase))
            return;
        onBringUpCmdDone(ETIMEDOUT, nullptr, 0);
        return;
    }
    switch (buPhase) {
    case kBuPowerOffWait:
        beginHostBaud(kInitBaud);
        power(true);
        buPhase = kBuPowerOnWait;
        bringUpTimer->setTimeoutMS(kPowerOnMs);
        break;
    case kBuPowerOnWait:
        finishHostBaud();
        buResetStage = 0;
        buTriesLeft = 6;
        startResetStep();
        break;
    case kBuBaudSettle:
        finishHostBaud();
        beginFlushRx(kUartDoneAfterBaud);
        break;
    case kBuMinidriverWait:
        beginPatchDownload();
        break;
    case kBuLaunchWait:
        buResetStage = 0;
        buTriesLeft = 2;
        buWakeHighActive = false;
        startPostResetStep();
        break;
    case kBuPostWakeHighWait:
        buResetStage = 2;
        buTriesLeft = 2;
        startPostResetStep();
        break;
    case kBuRetryWait:
        beginPowerCycle();
        break;
    case kBuCheckDeliveryGrace:
        finishDeliveryGrace();
        break;
    default:
        break;
    }
}

void SwitchBluetooth::bringUpTimerFired(OSObject *owner, IOTimerEventSource *)
{
    static_cast<SwitchBluetooth *>(owner)->onBringUpTimer();
}

// ---- Work loop UART/mode helpers ---------------------------------------------------------------------------------

// Work loop: T210 cannot clear the RX FIFO in FIFO mode, so FIFO mode goes off, clears, then comes back on.
// Stepped asynchronously on uartTimer.
void SwitchBluetooth::beginResetRxFifo(UartDone done)
{
    uartTimer->cancelTimeout();
    bool waitDmaStop = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        (void)leaveRxDmaLocked(false);
        rxFrame.lost = true;
        uartDone = done;
        if (rxDmaStopPending) {
            uartFifoAfterDmaStop = true;
            waitDmaStop = true;
        } else {
            switch_mmio_write32(uart, IER, 0);
            switch_mmio_write32(uart, FCR, kFifoResetFcr);
        }
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    if (waitDmaStop) {
        uartStep = kUartDmaStopWait;
        uartTimer->setTimeoutUS(kRxDmaSettleUs);
    } else {
        uartStep = kUartFifoResetOff;
        uartTimer->setTimeoutUS(60);
    }
}

void SwitchBluetooth::beginFlushRx(UartDone done)
{
    beginResetRxFifo(done);
}

void SwitchBluetooth::finishFlushRx()
{
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    __atomic_store_n(&rx.tail, __atomic_load_n(&rx.head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_store_n(&rxStalled, false, __ATOMIC_RELEASE);
    __atomic_store_n(&rxFault, false, __ATOMIC_RELEASE);
    rxFifoResetPending = false;
    rxFaultRun = 0;
    stormCleared = false;
    rxFrame = {};
    rxPacketDone = false;
    uint32_t want = chipOn ? ier | IER_RX : ier & ~IER_RX;
    if (tx.used() && __atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED) == 0u)
        want |= IER_THRI;
    if (want != ier) {
        ier = want;
        switch_mmio_write32(uart, IER, ier);
    }
    enterRxDmaLocked();
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    h4.state = 0;
}

void SwitchBluetooth::setMode(Mode m)
{
    const Mode was = mode;
    mode = m;
#if SWITCH_BT_STATS
    if (was == kClient && mode != kClient)
        logStats(true);
    if (mode == kClient && was != kClient)
        statsAt = mach_absolute_time();
#else
    (void)was;
#endif
    if (mode == kClient)
        resetClientFraming();
    const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
    framePackets = mode == kClient;
    if (framePackets && !rx.used())
        syncFramerLocked();
    IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    __atomic_store_n(&clientBlocked, false, __ATOMIC_SEQ_CST);
#if SWITCH_BT_STATS
    publishCoexSnapshot();
#endif
    deliver();
}

// ---- BD address --------------------------------------------------------------------------------------------------

void SwitchBluetooth::publishAddressProperties()
{
    queueAddressProperties();
}

bool SwitchBluetooth::adoptStagedAddress()
{
    const int found = __atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE);
    if (found != kStagedFound)
        return false;
    uint8_t staged[6];
    memcpy(staged, gStaged, sizeof(staged));
    if (haveAddress && !memcmp(staged, address, 6))
        return false;
    IOLog("SwitchBluetooth: BD %02x:%02x:%02x:%02x:%02x:%02x from the staged Joy-Con pairing (Horizon's), was "
          "%02x:%02x:%02x:%02x:%02x:%02x (%s)\n",
          staged[0], staged[1], staged[2], staged[3], staged[4], staged[5], address[0], address[1], address[2],
          address[3], address[4], address[5], haveAddress ? addressFrom : "chip default");
    memcpy(address, staged, 6);
    haveAddress = true;
    addressFrom = "staged";
    publishAddressProperties();
    return true;
}

// ---- Kernel control ----------------------------------------------------------------------------------------------

void SwitchBluetooth::kickReaddress()
{
    onLoop([this] {
        if (!asleep && !systemShuttingDown() && state == kReady && !client && !chipDirty &&
            !__atomic_load_n(&rxFault, __ATOMIC_ACQUIRE)) {
            stagedChecked = false;
            startBringUp(true, false);
        }
    });
}

void SwitchBluetooth::wakeConnectWaiters()
{
    if (gate && connectWaiters != 0u)
        gate->commandWakeup(&connectWait, false);
}

errno_t SwitchBluetooth::ctlConnect(kern_ctl_ref, struct sockaddr_ctl *sac, void **unitinfo)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    if (!self || self->systemShuttingDown())
        return ENXIO;
    AbsoluteTime deadline = 0;
    clock_interval_to_deadline(kConnectWaitMs, kMillisecondScale, &deadline);
    bool loadedStaged = false;
    int stagedState = ensureStagedAddressLoaded(&loadedStaged);
    if (stagedState == kStagedReading) {
        errno_t waitErr = 0;
        self->onLoop([&] {
            ++self->connectWaiters;
            while (__atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE) == kStagedReading) {
                if (self->systemShuttingDown()) {
                    waitErr = ENXIO;
                    break;
                }
                const IOReturn w = self->gate->commandSleep(&self->connectWait, deadline, THREAD_ABORTSAFE);
                if (w == THREAD_INTERRUPTED) {
                    waitErr = EINTR;
                    break;
                }
                if (w == THREAD_TIMED_OUT) {
                    waitErr = EAGAIN;
                    break;
                }
            }
            --self->connectWaiters;
        });
        if (waitErr)
            return waitErr;
        stagedState = __atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE);
    }
    if (loadedStaged && stagedState == kStagedFound) {
        uint8_t staged[6];
        memcpy(staged, gStaged, sizeof(staged));
        publishAddressBytes(staged);
    }
    errno_t error = 0;
    char line[400] = {};
    uint8_t addr[6] = {};
    bool copyAddr = false;
    self->onLoop([&] {
        ++self->connectWaiters;
        bool triggeredBringUp = false;
        for (;;) {
            if (self->systemShuttingDown()) {
                error = ENXIO;
                break;
            }
            if (self->client != 0) {
                error = EBUSY;
                break;
            }
            if (self->asleep || self->state <= kBusy || self->uartStep != kUartIdle) {
                const IOReturn w = self->gate->commandSleep(&self->connectWait, deadline, THREAD_ABORTSAFE);
                if (w == THREAD_INTERRUPTED) {
                    error = EINTR;
                    break;
                }
                if (w == THREAD_TIMED_OUT) {
                    error = EAGAIN;
                    break;
                }
                continue;
            }
            const bool stagedPending =
                !self->stagedChecked && __atomic_load_n(&gStagedState, __ATOMIC_ACQUIRE) != kStagedNone;
            const bool readdress =
                stagedPending ||
                (self->haveAddress &&
                 (!self->chipAddressSet || (memcmp(self->chipAddress, self->address, sizeof(self->address)) != 0)));
            const bool needFullBringUp = self->state == kFailed || self->chipDirty || !self->chipOn ||
                                         __atomic_load_n(&self->rxFault, __ATOMIC_ACQUIRE);
            if (needFullBringUp || readdress) {
                if (triggeredBringUp) {
                    error = EIO;
                    break;
                }
                triggeredBringUp = true;
                self->startBringUp(!needFullBringUp, false);
                continue;
            }
            self->client = sac->sc_unit;
            self->clientUsed = false;
            self->clientChipLost = false;
            self->connectFlushDone = false;
            self->connectAborted = false;
            self->beginFlushRx(kUartDoneClientConnect);
            while (!self->connectFlushDone)
                self->gate->commandSleep(&self->connectFlushDone, THREAD_UNINT);
            if (self->connectAborted || self->client != sac->sc_unit) {
                if (self->systemShuttingDown()) {
                    error = ENXIO;
                    break;
                }
                continue;
            }
            self->describe(line, sizeof(line));
            copyAddr = self->haveAddress;
            if (copyAddr)
                memcpy(addr, self->address, sizeof(addr));
            break;
        }
        --self->connectWaiters;
    });
    if (error)
        return error;
    *unitinfo = self;
    IOLog("SwitchBluetooth: client %u connected: %s\n", sac->sc_unit, line);
    if (copyAddr)
        switch_joycon_bluetooth_address(addr);
    return 0;
}

void SwitchBluetooth::finishClientDisconnect()
{
    if (wakeProbeInject || wakeRestoreInject) {
        const bool wasRestore = wakeRestoreInject;
        wakeProbeInject = false;
        wakeRestoreInject = false;
        bringUpTimer->cancelTimeout();
        if (wasRestore || injectOp == OP_READ_VERSION)
            injectOp = 0;
        txPaused = false;
    }
    switch_bt_sleep_le_reset(&sleepLe);
    clientChipLost = false;
    setMode(kIdle);
    switch_wake_bt_reset();
    const bool inShutdown = systemShuttingDown();
    if (chipDirty || inShutdown)
        power(false);
    if (inShutdown) {
        setBtWake(false);
        wakeConnectWaiters();
        return;
    }
    if (chipDirty && !asleep)
        startBringUp(false, false);
    else
        wakeConnectWaiters();
}

errno_t SwitchBluetooth::ctlDisconnect(kern_ctl_ref, u_int32_t unit, void *)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    if (!self)
        return 0;
    bool mine = false;
    bool wasStalled = false;
    char line[400] = {};
    self->onLoop([&] {
        mine = self->client == unit;
        if (!mine)
            return;
        self->client = 0;
        self->chipDirty |= self->clientUsed;
        self->pendingBaud = 0;
        if (self->pendingBaudSettle) {
            self->pendingBaudSettle = false;
            self->baudTimer->cancelTimeout();
            self->finishHostBaud();
        }
        wasStalled = __atomic_load_n(&self->rxStalled, __ATOMIC_ACQUIRE);
        if (self->systemShuttingDown()) {
            self->disconnectPendingAfterSleep = false;
            self->finishClientDisconnect();
            self->describe(line, sizeof(line));
            return;
        }
        if (self->asleep) {
            self->disconnectPendingAfterSleep = true;
            self->describe(line, sizeof(line));
            return;
        }
        self->finishClientDisconnect();
        self->describe(line, sizeof(line));
    });
    if (mine)
        IOLog("SwitchBluetooth: client %u gone%s: %s\n", unit, wasStalled ? " (RX was stalled)" : "", line);
    return 0;
}

errno_t SwitchBluetooth::ctlSend(kern_ctl_ref, u_int32_t unit, void *, mbuf_t m, int)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    if (!self) {
        mbuf_freem(m);
        return ENXIO;
    }
    return self->clientSend(unit, m);
}

errno_t SwitchBluetooth::clientSend(u_int32_t unit, mbuf_t m)
{
    errno_t error = 0;
    onLoop([&] {
        if (client != unit) {
            error = ENOTCONN;
            return;
        }
        if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE)) {
            error = ENXIO;
            return;
        }
        if (asleep) {
            error = EAGAIN;
            return;
        }
        if (clientChipLost || !chipOn || mode != kClient) {
            error = EIO;
            return;
        }
        size_t total = 0;
        for (mbuf_t n = m; n; n = mbuf_next(n))
            total += mbuf_len(n);
        TxFrame simFrame = txFrame;
        bool simLost = framingLost;
        size_t needBytes = 0;
        uint32_t needItems = 0;
        {
            mbuf_t n = m;
            size_t base = 0;
            size_t off = 0;
            while (off < total) {
                while (base + mbuf_len(n) <= off) {
                    base += mbuf_len(n);
                    n = mbuf_next(n);
                }
                const uint8_t *bytes = static_cast<const uint8_t *>(mbuf_data(n)) + (off - base);
                if (!simFrame.state && !simLost && bytes[0] == H4_COMMAND && total - off >= 4) {
                    uint8_t hdr[4];
                    if (!mbuf_copydata(m, off, 4, hdr) && total - off >= 4u + hdr[3]) {
                        const size_t size = 4u + hdr[3];
                        needBytes += size;
                        ++needItems;
                        off += size;
                        continue;
                    }
                }
                const size_t taken = advanceTxFrame(simFrame, simLost, bytes, base + mbuf_len(n) - off);
                needBytes += taken;
                ++needItems;
                off += taken;
            }
        }
        if (needItems != 0u && !switch_bt_tx_queue_can_push(&clientTx, needBytes, needItems)) {
            pumpTx();
            if (!switch_bt_tx_queue_can_push(&clientTx, needBytes, needItems)) {
                error = ENOBUFS;
                return;
            }
        }
        clientUsed = true;
        mbuf_t n = m;
        size_t base = 0;
        size_t off = 0;
        while (!error && off < total) {
            while (base + mbuf_len(n) <= off) {
                base += mbuf_len(n);
                n = mbuf_next(n);
            }
            const uint8_t *bytes = static_cast<const uint8_t *>(mbuf_data(n)) + (off - base);
            if (!txFrame.state && !framingLost && bytes[0] == H4_COMMAND && total - off >= 4) {
                uint8_t packet[4 + 255];
                if (!mbuf_copydata(m, off, 4, packet) && total - off >= 4u + packet[3] &&
                    !mbuf_copydata(m, off, 4u + packet[3], packet)) {
                    const size_t size = 4u + packet[3];
                    error = clientCommand(packet, size);
                    off += size;
                    continue;
                }
            }
            const size_t taken = noteClientTx(bytes, base + mbuf_len(n) - off);
            if (!switch_bt_tx_queue_push(&clientTx, bytes, taken, false, 0))
                error = ENOBUFS;
            off += taken;
        }
        pumpTx();
#if SWITCH_BT_STATS
        publishCoexSnapshot();
#endif
    });
    mbuf_freem(m);
    return error;
}

// struct termios in, as a tty: output speed switches asynchronously once queued TX bytes leave the ring.
errno_t SwitchBluetooth::ctlSetopt(kern_ctl_ref, u_int32_t unit, void *, int opt, void *data, size_t len)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    if (!self)
        return ENXIO;
    const uint32_t name = static_cast<uint32_t>(opt);
    if (name != TIOCSETA && name != TIOCSETAW && name != TIOCSETAF)
        return ENOPROTOOPT;
    if (!data || len < sizeof(struct termios))
        return EINVAL;
    struct termios t;
    memcpy(&t, data, sizeof(t));
    const uint32_t rate = static_cast<uint32_t>(t.c_ospeed ? t.c_ospeed : t.c_ispeed);
    if (rate && rate != 3000000 && rate != 1000000 && (rate < 9600 || rate > 921600))
        return EINVAL;
    errno_t error = 0;
    self->onLoop([&] {
        if (self->client != unit) {
            error = ENOTCONN;
            return;
        }
        if (self->asleep) {
            error = EAGAIN;
            return;
        }
        if (self->clientChipLost || !self->chipOn || self->mode != kClient) {
            error = EIO;
            return;
        }
        if (rate && rate != self->baud) {
            self->clientUsed = true;
            self->pumpTx();
            if (self->txDrainedOrWait(true)) {
                self->pendingBaud = 0;
                self->pendingBaudSettle = true;
                self->beginHostBaud(rate);
                self->baudTimer->setTimeoutMS(2);
            } else {
                self->pendingBaud = rate;
            }
        }
        self->tio = t;
        self->tio.c_ispeed = self->tio.c_ospeed = rate ? rate : self->baud;
    });
    return error;
}

errno_t SwitchBluetooth::ctlGetopt(kern_ctl_ref, u_int32_t, void *, int opt, void *data, size_t *len)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    if (!self)
        return ENXIO;
    if (static_cast<uint32_t>(opt) != TIOCGETA)
        return ENOPROTOOPT;
    if (!data) {
        *len = sizeof(struct termios);
        return 0;
    }
    if (*len < sizeof(struct termios))
        return EINVAL;
    struct termios snapshot = {};
    self->onLoop([&] {
        self->tio.c_ispeed = self->tio.c_ospeed = self->pendingBaud ? self->pendingBaud : self->baud;
        snapshot = self->tio;
    });
    memcpy(data, &snapshot, sizeof(snapshot));
    *len = sizeof(struct termios);
    return 0;
}

// The client read: room again in its socket for what deliver() had to leave in the ring.
void SwitchBluetooth::ctlRcvd(kern_ctl_ref, u_int32_t, void *, int)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    if (self && !__atomic_load_n(&self->shuttingDown, __ATOMIC_ACQUIRE) &&
        __atomic_exchange_n(&self->clientBlocked, false, __ATOMIC_SEQ_CST))
        self->signalDeliver();
}

// ---- Start -------------------------------------------------------------------------------------------------------

void SwitchBluetooth::run()
{
    struct kern_ctl_reg reg = {};
    strlcpy(reg.ctl_name, kControlName, sizeof(reg.ctl_name));
    reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM | CTL_FLAG_REG_EXTENDED;
    reg.ctl_sendsize = 64 * 1024;
    reg.ctl_recvsize = 64 * 1024;
    reg.ctl_connect = &SwitchBluetooth::ctlConnect;
    reg.ctl_disconnect = &SwitchBluetooth::ctlDisconnect;
    reg.ctl_send = &SwitchBluetooth::ctlSend;
    reg.ctl_setopt = &SwitchBluetooth::ctlSetopt;
    reg.ctl_getopt = &SwitchBluetooth::ctlGetopt;
    reg.ctl_rcvd = &SwitchBluetooth::ctlRcvd;
    const errno_t registered = ctl_register(&reg, &control);
    if (registered)
        IOLog("SwitchBluetooth: kernel control %s not registered (%d)\n", kControlName, registered);

    if (!patch)
        IOLog("SwitchBluetooth: no /arm-io/bluetooth switch,patchram; trying the ROM firmware\n");
    onLoop([this] {
        startBringUp(false, true);
    });
}

namespace {
void startThread(void *, wait_result_t)
{
    SwitchBluetooth *driver = OSTypeAlloc(SwitchBluetooth);
    IOService *resources = IOService::getResourceService();
    if (!driver || !driver->init() || !resources || !driver->attach(resources)) {
        IOLog("SwitchBluetooth: attach failed\n");
        OSSafeReleaseNULL(driver);
        return;
    }
    if (!driver->start(resources)) {
        driver->detach(resources);
        driver->release();
        return;
    }
    __atomic_store_n(&gDriver, driver, __ATOMIC_RELEASE);
    driver->run();
    driver->release();  // the attachment keeps it
}
}

// ---- System sleep --------------------------------------------------------------------------------------------------

void SwitchBluetooth::setBtWake(bool assertWake)
{
    if (assertWake) {
        lpmLastActivityAbs = mach_absolute_time();
        if (btWakeAsserted)
            return;
        if (lpmTimerArmed) {
            lpmTimerArmed = false;
            lpmTimer->cancelTimeout();
        }
        btWakeAsserted = true;
        setPin(PH3, GPIO_OUT, false);
        return;
    }
    if (!btWakeAsserted)
        return;
    btWakeAsserted = false;
    setPin(PH3, GPIO_OUT, true);
}

void SwitchBluetooth::scheduleBtWakeRelease()
{
    if (!btWakeAsserted || !lpmEnabled || !lpmTimer || asleep || __atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE) ||
        !chipOn)
        return;
    if (__atomic_load_n(&btwakeOpenState, __ATOMIC_ACQUIRE) || !pin(PH5, GPIO_IN))
        return;
    lpmLastActivityAbs = mach_absolute_time();
    if (lpmTimerArmed)
        return;
    lpmTimerArmed = true;
    lpmTimer->setTimeoutMS(200);
}

void SwitchBluetooth::lpmTimerFired(OSObject *owner, IOTimerEventSource *)
{
    auto *self = static_cast<SwitchBluetooth *>(owner);
    self->lpmTimerArmed = false;
    if (!self->btWakeAsserted || !self->lpmEnabled || self->asleep ||
        __atomic_load_n(&self->shuttingDown, __ATOMIC_ACQUIRE) || !self->chipOn)
        return;
    // Rising-edge PH5 IRQ or /dev/btwake close re-arms release; do not poll while either holds the chip awake.
    if (__atomic_load_n(&self->btwakeOpenState, __ATOMIC_ACQUIRE) || !self->pin(PH5, GPIO_IN))
        return;
    if (self->txBusy()) {
        self->lpmTimerArmed = true;
        self->lpmTimer->setTimeoutMS(200);
        return;
    }
    const uint64_t now = mach_absolute_time();
    const uint64_t idleAbs = switch_abs_from_ms(200);
    if (now < self->lpmLastActivityAbs + idleAbs) {
        uint32_t remUs = static_cast<uint32_t>(switch_abs_to_us((self->lpmLastActivityAbs + idleAbs) - now));
        if (remUs < 1000u)
            remUs = 1000u;
        self->lpmTimerArmed = true;
        self->lpmTimer->setTimeoutUS(remUs);
        return;
    }
    self->setBtWake(false);
}

void SwitchBluetooth::hostWakeAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = static_cast<SwitchBluetooth *>(owner);
    if (self->asleep || __atomic_load_n(&self->shuttingDown, __ATOMIC_ACQUIRE) || !self->chipOn)
        return;
    if (!self->pin(PH5, GPIO_IN)) {
        self->setBtWake(true);
        if (self->lpmTimerArmed) {
            self->lpmTimerArmed = false;
            self->lpmTimer->cancelTimeout();
        }
    } else {
        self->scheduleBtWakeRelease();
    }
}

void SwitchBluetooth::setBtwakeOpen(bool open)
{
    __atomic_store_n(&btwakeOpenState, open, __ATOMIC_RELEASE);
    if (workSignal && !__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE))
        workSignal->trigger(kWorkBtwake);
}

void SwitchBluetooth::startSleepOnLoop()
{
    if (__atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE)) {
        sleepHostWake = false;
        sleepDone = true;
        gate->commandWakeup(&sleepDone, true);
        return;
    }
    asleep = true;
    txPaused = true;
    sleepClearTx = false;
    sleepCmdUnanswered = false;
    pendingBaud = 0;
    baudTimer->cancelTimeout();
    if (pendingBaudSettle) {
        pendingBaudSettle = false;
        finishHostBaud();
    }
    bringUpTimer->cancelTimeout();
    injectTimer->cancelTimeout();
    coexTimer->cancelTimeout();
    lpmTimer->cancelTimeout();
    lpmTimerArmed = false;
    cancelUartOps(true);
    if (hostWakeIrq)
        hostWakeIrq->disable();
    if (state == kBusy) {
        resumeBringUp = true;
        resumeBringUpInitial = buInitialBoot;
        sleepClearTx = true;
        buPhase = kBuIdle;
        buAfterBaud = kBuIdle;
        buGraceReturn = kBuIdle;
        cmdWaiting = false;
        unwatch();
        setMode(kIdle);
        setBtWake(false);
        power(false);
        {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
            txQuiesced = true;
            if (__atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED) == 0u) {
                __atomic_store_n(&tx.head, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&tx.tail, 0u, __ATOMIC_RELEASE);
            }
            IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        }
        state = kStarting;
        wakeProbeInject = false;
        wakeRestoreInject = false;
        switch_bt_sleep_le_reset(&sleepLe);
    }
    const bool up = state == kReady && chipOn;
    slept = up;
    sleepHostWake = false;
    if (!up) {
        bool needSettle = false;
        {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
            (void)leaveRxDmaLocked(false);
            needSettle = rxDmaStopPending;
            IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        }
        if (needSettle) {
            sleepDone = false;
            sleepPhase = kSleepDmaSettle;
            bringUpTimer->setTimeoutUS(kRxDmaSettleUs);
            return;
        }
        finishSleepOnLoop();
        return;
    }
    sleepDone = false;
    setBtWake(true);
    sleepLinksDropped = 0;
    sleepHandleCount = 0;
    sleepHandleIdx = 0;
    sleepAsked = 0;
    sleepDrained = true;
    sleepBoundary = mode != kClient || ((txFrame.state == 0u) && !framingLost);
    if (sleepBoundary) {
        sleepHandleCount = switch_wake_bt_controllers(sleepHandles, SWITCH_BT_BUTTON_LINKS);
        sleepDiscBefore = disconnects;
        if (mode == kClient && (sentCount != 0u || injectOp != 0u)) {
            sleepPhase = kSleepWaitPending;
            bringUpTimer->setTimeoutMS(kInjectMs);
            return;
        }
        sleepPhase = kSleepDisconnect;
    } else {
        wakeProbeInject = false;
        wakeRestoreInject = false;
        sleepPhase = kSleepDrain;
    }
    advanceSleepOnLoop();
}

bool SwitchBluetooth::injectClientCmd(uint16_t opcode, const uint8_t *params, uint8_t length, uint32_t timeoutMs)
{
    if (tx.space() < 4u + length)
        return false;
    injectOp = opcode;
    uint32_t head = tx.head;
    tx.data[head++ & (kRingBytes - 1)] = H4_COMMAND;
    tx.data[head++ & (kRingBytes - 1)] = static_cast<uint8_t>(opcode);
    tx.data[head++ & (kRingBytes - 1)] = static_cast<uint8_t>(opcode >> 8);
    tx.data[head++ & (kRingBytes - 1)] = length;
    for (uint8_t i = 0; i < length; ++i)
        tx.data[head++ & (kRingBytes - 1)] = params[i];
    __atomic_store_n(&tx.head, head, __ATOMIC_RELEASE);
    kickTx();
    bringUpTimer->setTimeoutMS(timeoutMs);
    return true;
}

void SwitchBluetooth::advanceSleepOnLoop()
{
    if (sleepPhase == kSleepWaitPending) {
        bringUpTimer->cancelTimeout();
        if (sentCount != 0u || injectOp != 0u) {
            if (wakeProbeInject || wakeRestoreInject) {
                const bool wasRestore = wakeRestoreInject;
                wakeProbeInject = false;
                wakeRestoreInject = false;
                if (wasRestore || injectOp == OP_READ_VERSION)
                    injectOp = 0;
            }
            setBtWake(false);
            sleepCmdUnanswered = true;
            sleepPhase = kSleepDrain;
        } else {
            sleepPhase = kSleepDisconnect;
        }
    }
    if (sleepPhase == kSleepDisconnect) {
        if (sleepHandleIdx < sleepHandleCount) {
            const uint16_t h = sleepHandles[sleepHandleIdx++];
            const uint8_t p[3] = {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), 0x15};
            if (mode == kClient) {
                if (injectClientCmd(OP_DISCONNECT, p, sizeof(p), kInjectMs)) {
                    sleepInject = true;
                } else {
                    onSleepCmdDone(ETIMEDOUT);
                }
            } else {
                setMode(kKernel);
                sendKernelCmd(OP_DISCONNECT, p, sizeof(p), kCommandMs, kBuIdle);
            }
            return;
        }
        if (sleepAsked > 0 && disconnects - sleepDiscBefore < sleepAsked) {
            sleepPhase = kSleepDisconnectWait;
            bringUpTimer->setTimeoutMS(1000);
            return;
        }
        sleepPhase = kSleepDisconnectWait;
    }
    if (sleepPhase == kSleepDisconnectWait) {
        bringUpTimer->cancelTimeout();
        const unsigned done = disconnects - sleepDiscBefore;
        if (sleepAsked != sleepHandleCount || done < sleepAsked)
            IOLog("SwitchBluetooth: sleep: %u of %u controllers disconnected (%u asked)\n", done, sleepHandleCount,
                  sleepAsked);
        for (unsigned i = 0; i < sleepHandleCount; ++i)
            switch_wake_bt_gone(sleepHandles[i]);
        sleepLinksDropped = done < sleepAsked ? done : sleepAsked;
        switch_bt_sleep_le_begin_pause(&sleepLe);
        sleepPhase = kSleepPauseLe;
    }
    if (sleepPhase == kSleepPauseLe) {
        switch_bt_sleep_le_cmd cmd = {};
        if (mode == kClient && switch_bt_sleep_le_next_pause(&sleepLe, &cmd)) {
            if (injectClientCmd(cmd.opcode, cmd.params, cmd.length, kInjectMs)) {
                sleepInject = true;
            } else {
                onSleepCmdDone(ETIMEDOUT);
            }
            return;
        }
        sleepPhase = kSleepModeCmd;
    }
    if (sleepPhase == kSleepModeCmd) {
        if (lpmEnabled) {
            sleepHostWake = true;
            sleepPhase = kSleepDrain;
        } else {
            uint8_t params[SWITCH_BT_SLEEP_PARAMS];
            switch_bt_sleep_mode_params(params, true);
            if (mode == kClient) {
                if (injectClientCmd(OP_BCM_SLEEP_MODE, params, sizeof(params), kInjectMs)) {
                    sleepInject = true;
                } else {
                    onSleepCmdDone(ETIMEDOUT);
                }
            } else {
                setMode(kKernel);
                sendKernelCmd(OP_BCM_SLEEP_MODE, params, sizeof(params), kCommandMs, kBuIdle);
            }
            return;
        }
    }
    if (sleepPhase == kSleepDrain) {
        if (!txDrainedOrWait(true)) {
            bringUpTimer->setTimeoutMS(kWriteMs);
            return;
        }
        bringUpTimer->cancelTimeout();
        sleepDrained = true;
        sleepPhase = kSleepUartWait;
        bringUpTimer->setTimeoutUS((kFifoBytes + 1) * 10 * 1000000 / baud + 1);
        return;
    }
    if (sleepPhase == kSleepUartWait) {
        setBtWake(false);
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        switch_mmio_write32(uart, MCR, MCR_CTS_EN);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        sleepPhase = kSleepDmaStop;
        bringUpTimer->setTimeoutUS(2 * 10 * 1000000 / baud + 20);
        return;
    }
    if (sleepPhase == kSleepDmaStop) {
        bool needSettle = false;
        {
            const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
            (void)leaveRxDmaLocked(true);
            needSettle = rxDmaStopPending;
            IOSimpleLockUnlockEnableInterrupt(hwLock, s);
        }
        if (needSettle) {
            sleepPhase = kSleepDmaSettle;
            bringUpTimer->setTimeoutUS(kRxDmaSettleUs);
            return;
        }
        finishSleepOnLoop();
    }
}

void SwitchBluetooth::onSleepCmdDone(int error)
{
    bringUpTimer->cancelTimeout();
    if (sleepPhase == kSleepDisconnect) {
        if (!error)
            ++sleepAsked;
        if (mode == kKernel && sleepHandleIdx >= sleepHandleCount)
            setMode(kIdle);
        advanceSleepOnLoop();
    } else if (sleepPhase == kSleepPauseLe) {
        switch_bt_sleep_le_pause_done(&sleepLe, error == 0);
        advanceSleepOnLoop();
    } else if (sleepPhase == kSleepModeCmd) {
        if (mode == kKernel)
            setMode(kIdle);
        sleepHostWake = error == 0;
        lpmEnabled = sleepHostWake;
        sleepPhase = kSleepDrain;
        advanceSleepOnLoop();
    }
}

void SwitchBluetooth::finishSleepOnLoop()
{
    sleepPhase = kSleepIdle;
    bool stopRx = false;
    bool stopTx = false;
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        if (slept && rxDmaStopPending && rxDmaStopKeep && rxDma) {
            const bool armed = rxDmaStopArmed;
            bool ended = !armed;
            const uint32_t moved = armed ? tegra_apbdma_moved(rxDma, &ended) : rxDmaLength * 4;
            const bool completed = ended || (armed && (tegra_apbdma_interrupts(rxDma) != rxDmaIrqsAtStart) &&
                                             !tegra_apbdma_running(rxDma));
            (void)takeRxDmaLocked(moved, completed);
        }
        stopRx = rxDma && (rxDmaStopPending || rxDmaOn || rxDmaArmed);
        rxDmaOn = false;
        rxDmaArmed = false;
        rxDmaStopPending = false;
        rxDmaStopKeep = false;
        rxDmaStopArmed = false;
        txQuiesced = true;
        ier = 0;
        txWanted = false;
        switch_mmio_write32(uart, IER, 0);
        stopTx = txDma && (__atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED) != 0u);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    if (stopRx)
        tegra_apbdma_stop(rxDma);
    if (stopTx) {
        bool ended = false;
        const uint32_t movedBefore = tegra_apbdma_moved(txDma, &ended);
        tegra_apbdma_stop(txDma);
        const uint32_t movedAfter = tegra_apbdma_moved(txDma, nullptr);
        const uint32_t moved = movedAfter > movedBefore ? movedAfter : movedBefore;
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        const uint32_t cur = __atomic_load_n(&txDmaBytes, __ATOMIC_RELAXED);
        if (cur != 0u) {
            const bool completed = ended || (tegra_apbdma_interrupts(txDma) != txDmaIrqsAtStart);
            const uint32_t advance = completed ? cur : (moved < cur ? moved : cur);
            __atomic_store_n(&tx.tail, tx.tail + advance, __ATOMIC_RELEASE);
            txBytes += advance;
            __atomic_store_n(&txDmaBytes, 0u, __ATOMIC_RELEASE);
        }
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    if (sleepClearTx) {
        sleepClearTx = false;
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        __atomic_store_n(&tx.head, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&tx.tail, 0u, __ATOMIC_RELEASE);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    setIrqEnabled(false);
    if (slept)
        deliver();
    if (slept) {
#if DEVELOPMENT || DEBUG
        const char *const leNote = switch_bt_sleep_le_paused_note(&sleepLe);
#else
        const char *const leNote = "";
#endif
        switch_power_journal("SwitchBluetooth: sleep: %u controllers dropped, host wake %s%s%s%s", sleepLinksDropped,
                             sleepHostWake ? "on (PH5, PMC 52)" : "off (chip powered off)",
                             sleepCmdUnanswered ? " (command unanswered)"
                                                : (sleepBoundary ? "" : " (client mid-packet)"),
                             sleepDrained ? "" : "; TX not drained", leNote);
        if (!sleepHostWake) {
            // Host wake is not armed: power off the chip cleanly instead of holding BT_WAKE low all night.
            setBtWake(false);
            power(false);
            lpmEnabled = false;
            chipDirty = true;
            slept = false;
            resumeBringUp = true;
            resumeBringUpInitial = false;
            state = kStarting;
            switch_bt_sleep_le_reset(&sleepLe);
            {
                const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
                __atomic_store_n(&tx.head, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&tx.tail, 0u, __ATOMIC_RELEASE);
                IOSimpleLockUnlockEnableInterrupt(hwLock, s);
            }
            if (mode == kClient)
                setMode(kIdle);
        }
    }
    sleepDone = true;
    gate->commandWakeup(&sleepDone, true);
}

// Returns whether the controller will wake the host (PMC wake event 52).
bool SwitchBluetooth::sleep()
{
    bool hostWake = false;
    gate->runAction(
        [](OSObject *owner, void *out, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchBluetooth *>(owner);
            self->startSleepOnLoop();
            while (!self->sleepDone)
                self->gate->commandSleep(&self->sleepDone, THREAD_UNINT);
            *static_cast<bool *>(out) = self->sleepHostWake;
            return kIOReturnSuccess;
        },
        &hostWake);
    return hostWake;
}

void SwitchBluetooth::wakeOnLoop()
{
    if (!asleep || __atomic_load_n(&shuttingDown, __ATOMIC_ACQUIRE)) {
        wakeDone = true;
        return;
    }
    wakeDone = false;
    // RTS stays off when slept=true so data held by the controller arrives only after baud & RX DMA are restored.
    beginSetupUart(!slept, slept ? baud : kInitBaud, kUartDoneWake);
}

void SwitchBluetooth::notifyClientChipLost(const char *why)
{
    char line[400];
    describe(line, sizeof(line), true);
    const bool canSendEvent = !framingLost && rxPacketLeft == 0u;
    const u_int32_t unit = client;
    clientChipLost = true;
    wakeProbeInject = false;
    wakeRestoreInject = false;
    injectOp = 0;
    sleepInject = false;
    switch_bt_sleep_le_reset(&sleepLe);
    lpmEnabled = false;
    chipDirty = true;
    state = kStarting;
    txPaused = false;
    injectTimer->cancelTimeout();
    coexTimer->cancelTimeout();
    switch_bt_tx_queue_reset(&clientTx);
    switch_bt_hci_seq_reset(&hciSeq);
    setBtWake(false);
    power(false);
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        __atomic_store_n(&tx.head, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&tx.tail, 0u, __ATOMIC_RELEASE);
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    setMode(kIdle);
    int enqErr = EBUSY;
    if (unit != 0 && control && canSendEvent) {
        uint8_t hwErr[4] = {H4_EVENT, EV_HARDWARE_ERROR, 0x01, 0x00};
        enqErr = ctl_enqueuedata(control, unit, hwErr, sizeof(hwErr), 0);
    }
    IOLog("SwitchBluetooth: wake: %s; client %u notified (%s) [%s]\n", why, unit,
          enqErr == 0 ? "Hardware Error sent" : "EIO on send", line);
}

void SwitchBluetooth::completeWakeOnLoop()
{
    txPaused = false;
    if (hciSeq.active) {
        injectTimerSeq = hciSeq.seq;
        injectTimer->setTimeoutMS(kInjectMs);
    }
    scheduleCoex();
    if (chipOn && tx.used())
        kickTx();
    pumpTx();
    scheduleBtWakeRelease();
}

void SwitchBluetooth::stepWakeRestoreOnLoop()
{
    if (asleep || systemShuttingDown() || mode != kClient || !chipOn) {
        if (!asleep)
            completeWakeOnLoop();
        return;
    }
    switch_bt_sleep_le_cmd cmd = {};
    if (!switch_bt_sleep_le_next_restore(&sleepLe, &cmd)) {
        completeWakeOnLoop();
        return;
    }
    if (injectClientCmd(cmd.opcode, cmd.params, cmd.length, kInjectMs)) {
        sleepInject = false;
        wakeProbeInject = false;
        wakeRestoreInject = true;
    } else {
        switch_bt_sleep_le_restore_done(&sleepLe, false, true);
        stepWakeRestoreOnLoop();
    }
}

void SwitchBluetooth::onWakeRestoreDone(int error)
{
    if (!asleep)
        bringUpTimer->cancelTimeout();
    // Keep paused flags intact on dark-wake re-sleep; only clear on wake-side error so restore does not stall.
    switch_bt_sleep_le_restore_done(&sleepLe, error == 0, !asleep);
    if (asleep || systemShuttingDown())
        return;
    stepWakeRestoreOnLoop();
}

void SwitchBluetooth::onWakeProbeDone(int error)
{
    if (!asleep)
        bringUpTimer->cancelTimeout();
    if (asleep || systemShuttingDown())
        return;
    if (error != 0) {
        if (client != 0)
            notifyClientChipLost("controller unresponsive after SC7");
        return;
    }
    if (switch_bt_sleep_le_has_paused(&sleepLe)) {
        switch_bt_sleep_le_begin_restore(&sleepLe);
        stepWakeRestoreOnLoop();
        return;
    }
    completeWakeOnLoop();
}

void SwitchBluetooth::finishWakeOnLoop()
{
    {
        const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
        txQuiesced = false;
        IOSimpleLockUnlockEnableInterrupt(hwLock, s);
    }
    setIrqEnabled(true);
    if (hostWakeIrq)
        hostWakeIrq->enable();
    const bool wasSlept = slept;
    asleep = slept = false;
    if (disconnectPendingAfterSleep) {
        disconnectPendingAfterSleep = false;
        resumeBringUp = false;
        resumeBringUpInitial = false;
        txPaused = false;
        finishClientDisconnect();
        return;
    }
    if (resumeBringUp) {
        const bool initial = resumeBringUpInitial;
        resumeBringUp = false;
        resumeBringUpInitial = false;
        txPaused = false;
        if (client != 0) {
            notifyClientChipLost("chip was powered off during sleep");
            return;
        }
        startBringUp(false, initial);
        return;
    }
    if (client != 0 && clientChipLost) {
        txPaused = false;
        return;
    }
    if (wasSlept && state == kReady && chipOn) {
        if (client == 0) {
            txPaused = false;
            state = kBusy;
            setMode(kKernel);
            sendKernelCmd(OP_READ_VERSION, nullptr, 0, kWakeProbeMs, kBuWakeProbe);
            return;
        }
        if (mode == kClient && txFrame.state == 0u && !framingLost && sentCount == 0u && injectOp == 0u &&
            injectClientCmd(OP_READ_VERSION, nullptr, 0, kWakeProbeMs)) {
            sleepInject = false;
            wakeRestoreInject = false;
            wakeProbeInject = true;
            return;
        }
    }
    switch_bt_sleep_le_clear_paused(&sleepLe);
    txPaused = false;
    if (hciSeq.active) {
        injectTimerSeq = hciSeq.seq;
        injectTimer->setTimeoutMS(kInjectMs);
    }
    scheduleCoex();
    if (chipOn && tx.used())
        kickTx();
    pumpTx();
    scheduleBtWakeRelease();
    wakeConnectWaiters();
}

void SwitchBluetooth::wake()
{
    gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
        auto *self = static_cast<SwitchBluetooth *>(owner);
        self->wakeOnLoop();
        if (!self->wakeDone) {
            AbsoluteTime deadline = 0;
            clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
            while (!self->wakeDone) {
                if (self->gate->commandSleep(&self->wakeDone, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
                    IOLog("SwitchBluetooth: wake timed out waiting for UART setup (step %u)\n", self->uartStep);
                    self->cancelUartOps(false);
                    self->wakeDone = true;
                    break;
                }
            }
        }
        return kIOReturnSuccess;
    });
}

void SwitchBluetooth::shutdown()
{
    if (__atomic_exchange_n(&shuttingDown, true, __ATOMIC_ACQ_REL))
        return;
    bool needRxDmaSettle = false;
    bool stopRx = false;
    bool stopTx = false;
    if (loop && gate && gate->getWorkLoop() == loop) {
        onLoop([&] {
            asleep = true;
            slept = false;
            txPaused = true;
            sleepPhase = kSleepIdle;
            sleepHostWake = false;
            sleepClearTx = false;
            resumeBringUp = false;
            resumeBringUpInitial = false;
            disconnectPendingAfterSleep = false;
            wakeProbeInject = false;
            wakeRestoreInject = false;
            switch_bt_sleep_le_reset(&sleepLe);
            clientChipLost = false;
            buPhase = kBuIdle;
            buAfterBaud = kBuIdle;
            buGraceReturn = kBuIdle;
            cmdWaiting = false;
            pendingBaud = 0;
            pendingBaudSettle = false;
            lpmEnabled = false;
            lpmTimerArmed = false;
            if (bringUpTimer)
                bringUpTimer->cancelTimeout();
            if (baudTimer)
                baudTimer->cancelTimeout();
            if (uartTimer)
                uartTimer->cancelTimeout();
            if (injectTimer)
                injectTimer->cancelTimeout();
            if (coexTimer)
                coexTimer->cancelTimeout();
            if (lpmTimer)
                lpmTimer->cancelTimeout();
            if (stuckTimer)
                stuckTimer->cancelTimeout();
            unwatch();
            if (hostWakeIrq)
                hostWakeIrq->disable();
            setIrqEnabled(false);
            client = 0;
            mode = kIdle;
            switch_wake_bt_reset();
            switch_wlan_bt_links(0);
            if (hwReady && uart && gpio && hwLock) {
                const IOInterruptState s = IOSimpleLockLockDisableInterrupt(hwLock);
                (void)leaveRxDmaLocked(false);
                needRxDmaSettle = rxDmaStopPending;
                stopRx = rxDma != nullptr;
                stopTx = txDma != nullptr;
                rxDmaOn = false;
                rxDmaArmed = false;
                rxDmaStopPending = false;
                rxDmaStopKeep = false;
                rxDmaStopArmed = false;
                txQuiesced = true;
                ier = 0;
                txWanted = false;
                switch_mmio_write32(uart, IER, 0);
                switch_mmio_write32(uart, MCR, MCR_CTS_EN);
                __atomic_store_n(&tx.head, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&tx.tail, 0u, __ATOMIC_RELEASE);
                __atomic_store_n(&txDmaBytes, 0u, __ATOMIC_RELEASE);
                IOSimpleLockUnlockEnableInterrupt(hwLock, s);
                setBtWake(false);
                power(false);
            }
            uartStep = kUartIdle;
            uartDone = kUartDoneNone;
            uartFifoAfterDmaStop = false;
            if (!sleepDone) {
                sleepDone = true;
                gate->commandWakeup(&sleepDone, true);
            }
            if (!uartStartDone) {
                uartStartDone = true;
                gate->commandWakeup(&uartStartDone, true);
            }
            if (!connectFlushDone) {
                connectAborted = true;
                connectFlushDone = true;
                gate->commandWakeup(&connectFlushDone, true);
            }
            if (!wakeDone) {
                wakeDone = true;
                gate->commandWakeup(&wakeDone, true);
            }
            wakeConnectWaiters();
        });
    }
    if (stopRx && rxDma) {
        if (needRxDmaSettle)
            delay_for_interval_with_leeway(kRxDmaSettleUs, 4, NSEC_PER_USEC);
        tegra_apbdma_stop(rxDma);
    }
    if (stopTx && txDma)
        tegra_apbdma_stop(txDma);
}

extern "C" bool switch_bluetooth_suspend(void)
{
    SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE);
    return (self != nullptr) && self->sleep();
}

extern "C" void switch_bluetooth_resume(void)
{
    if (SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
        self->wake();
}

extern "C" void switch_bluetooth_shutdown(void)
{
    if (SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
        self->shutdown();
}

// ---- /dev/btwake ---------------------------------------------------------------------------------------------------
//
// bluetoothd's HCI transport is H4BC (BT_HCI_TRANSPORT, set for it by kern_exec.c; J120's ADT transport-encoding 3):
// H4 framing over the same POSIX driver and kernel control, plus Apple's BT_WAKE line as a device it opens before it
// sends after an idle spell and closes 200 ms after the last packet (21H461 bluetoothd sub_1000dd9f0 / sub_1000dda74),
// and a prepare-to-terminate step the plain "H4" transport lacks: its ops table has a NULL there (+0x60), so every
// stack terminate jumped to address 0 (r8a 11-05 15:19:42: SIGSEGV when Bluetooth was turned off in Settings, then a
// crash loop, each relaunch terminating the stack again for the saved "off"). Here BT_WAKE stays asserted while the
// chip is up (sleep mode off, bring-up), so the device's open and close succeed and change nothing; without the node
// H4BC would log "Unable to turn on BT)_WAKE signal" at every wake. One line at the first open.
namespace {
uint32_t gBtwakeOpens;

int btwakeOpen(dev_t, int, int, struct proc *)
{
    if (!__atomic_fetch_add(&gBtwakeOpens, 1, __ATOMIC_RELAXED))
        os_log(OS_LOG_DEFAULT, "SwitchBluetooth: /dev/btwake opened (H4BC awake LPM active on PH3/PH5)");
    if (SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
        self->setBtwakeOpen(true);
    return 0;
}

int btwakeClose(dev_t, int, int, struct proc *)
{
    if (SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
        self->setBtwakeOpen(false);
    return 0;
}

const struct cdevsw kBtwake = {btwakeOpen, btwakeClose, eno_rdwrt, eno_rdwrt, eno_ioctl, eno_stop, eno_reset,
                               nullptr,    eno_select,  eno_mmap,  eno_strat, eno_getc,  eno_putc, 0};

void publishBtwake()
{
    const int major = cdevsw_add(-1, &kBtwake);
    if (major < 0 ||
        !devfs_make_node(makedev(static_cast<uint32_t>(major), 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "btwake")) {
        IOLog("SwitchBluetooth: /dev/btwake not created (major %d); bluetoothd logs a BT_WAKE error at each wake\n",
              major);
    }
}

bool bluetoothDisabled()
{
    return switch_boot_flag("switch-no-bt");
}
}  // namespace

extern "C" void switch_bluetooth_rail_link_key(const uint8_t address[6], const uint8_t key[16])
{
    IOSimpleLock *lock = __atomic_load_n(&gRailKeyLock, __ATOMIC_ACQUIRE);
    if (!lock)
        return;
    uint8_t hciAddr[6];
    switch_bt_addr_from_display(hciAddr, address);
    IOSimpleLockLock(lock);
    switch_bt_rail_key_set(&gRailKeys, hciAddr, key);
    IOSimpleLockUnlock(lock);
}

extern "C" int switch_bluetooth_start(void)
{
    if (bluetoothDisabled())
        return 0;
    static volatile bool started;
    if (__atomic_exchange_n(&started, true, __ATOMIC_ACQ_REL))
        return 0;
    __atomic_store_n(&gRailKeyLock, IOSimpleLockAlloc(), __ATOMIC_RELEASE);
    publishAddress();
    publishBtwake();
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(&startThread, nullptr, &thread) != KERN_SUCCESS) {
        IOLog("SwitchBluetooth: thread start failed\n");
        return -1;
    }
    thread_deallocate(thread);
    return 0;
}

// kern_exec.c load_init_program, through SwitchNVRAM's switch_nvram_data_mounted: Data is mounted and launchd not yet
// started. A staged address is published now, so that bluetoothd reads it as local-mac-address when it starts and
// never sees another one (see the header, "BD address"); the controller gets it at bluetoothd's first connect.
extern "C" void switch_bluetooth_data_mounted(void)
{
    if (bluetoothDisabled())
        return;
#if DEVELOPMENT || DEBUG
    const uint64_t began = mach_absolute_time();
#endif
    bool loadedHere = false;
    const int stagedState = ensureStagedAddressLoaded(&loadedHere);
    if (stagedState == kStagedFound && loadedHere) {
        uint8_t staged[6];
        memcpy(staged, gStaged, sizeof(staged));
        publishAddressBytes(staged);
        IOLog("SwitchBluetooth: BD %02x:%02x:%02x:%02x:%02x:%02x from the staged Joy-Con pairing (Horizon's), in "
              "place before launchd\n",
              staged[0], staged[1], staged[2], staged[3], staged[4], staged[5]);
        if (SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
            self->kickReaddress();
    }
#if DEVELOPMENT || DEBUG
    const uint64_t read = mach_absolute_time();
#endif
    announceAddressToRails();
#if DEVELOPMENT || DEBUG
    IOLog("SwitchBluetooth: before launchd: staged address read in %llu ms, the Joy-Con rails told it in %llu ms\n",
          switch_abs_to_ms(read - began), switch_ms_since(read));
    __atomic_store_n(&gRomDataMounted, true, __ATOMIC_RELEASE);
    if (SwitchBluetooth *self = __atomic_load_n(&gDriver, __ATOMIC_ACQUIRE))
        self->flushRomDump();
#endif
}
