// SPDX-License-Identifier: BSD-2-Clause-Patent
// The Switch OLED's 6-axis IMU as iPadOS's accelerometer and gyroscope (CoreMotion, UIAccelerometer) and its
// device-orientation sensor (backboardd's interface rotation; kOrientationPolicy below: every orientation, since r17).
//
// Hardware (switchroot/LineageOS nx-platforms/tegra210-nx-sensor.dtsi imu@0 on spi@7000da00, "multi-driver" probing of
// every part below; L4T drivers/iio/imu/st_lsm6dsx and inv_icm42600, LineageOS inv_icm42607x):
//   * One of six parts, told apart by WHO_AM_I: InvenSense ICM-42607-P (0x60), ICM-42607 (0x67) or ICM-40607 (0x38) at
//     0x75, or ST LSM6DS3H (0x69), LSM6DSE (0x6a) or LSM6DSO (0x6c) at 0x0f. This OLED's is an ICM-42607-P (r7p5-r7p8:
//     0x75 = 0x60; 0x0f = 0x80 is its ACCEL_DATA_Z1 while the accelerometer is off). SPI4 chip select 0, mode 3, 8 MHz
//     (../TegraSPI). Supplied from the battery rail (vdd/vddio-supply = battery_reg), so it is always powered and keeps
//     what an earlier OS set: it is reset here.
//   * Three register maps: the ICM-42607's (TDK DS-000451, the ICM-42670-P's, which the ICM-42607-P shares; TDK's
//     inv_imu_driver.c; Linux inv_icm42607), the ICM-40607's (Linux inv_icm42600) and the ST parts' (st_lsm6dsx).
//   * Data-ready on the part's INT2 (ST st,drdy-int-pin = 2; ICM irq-int2) to GPIO PX2, level high, latched until the
//     status is read (tegra210b01-fric-pinmux.dtsi motion_int_px2: pull-down, input).
//   * Mounting, the DT mount matrices from the part's axes to the console's (handheld landscape: +X right, +Y up, +Z out
//     of the screen): ST X = +y, Y = +x, Z = -z (the 2019-2023 DT); ICM X = -y, Y = +x, Z = +z (CTCaer's 2025 DT, the
//     one that added the ICM-42607-P; the 2023 ICM matrix had Z = -z, a reflection, so one of its signs was wrong). The
//     ICM Z sign is not yet confirmed on this console: the first accelerometer sample of a boot is logged once (post).
//   * Full scale ±8 g and ±2000 dps (ST 0.244 mg and 70 mdps per LSB; ICM 4096 LSB/g and 16.4 LSB/dps, big-endian).
// iPadOS 21H461 (locationd, backboardd and the r7n device logs; SwitchHID.h has the HID side):
//   * locationd and in-process CoreMotion (CLIoHidInterface) open the built-in HID services with usage pairs
//     {0xff00, 3} and {0xff00, 9} (CLAccelerometer/CLGyro::openHidDevice, matching {Built-In: true}), set their
//     "ReportInterval" while a client wants data (0 once none does) and read kIOHIDEventTypeAccelerometer (13: fields
//     0xd0000-2 in g, gravity vector; 0xd0003 = 1 is shake and dropped) and kIOHIDEventTypeGyro (20: 0x140000-2, rad/s)
//     as they come, without conversion. SpringBoard's own device motion (wallpaper parallax, 3AxisDynamicGyro at 90 Hz)
//     is such a client; on r7n it retried both services until it gave up ("is not ready").
//   * backboardd's BKOrientationManager matches {0xff00, 3} for UIAccelerometer clients. Its device orientation comes
//     only from CoreMotion's orientation notifier, which on this hardware type (CoreMotion hwType 62) opens the AOP's
//     device-orientation service {0x20, 0x8a} and takes kIOHIDEventTypeOrientation events (field 0xa0004 = 0x64 +
//     UIDeviceOrientation). Checked in 21H461's CoreMotion: CLOrientationNotifier::openHidDriverInterface opens the
//     AOP's plug-in (type 7ACF5332-1A35-4893-87CB-BA64E1887FAE, AppleSPULib) on the service's grandparent, the
//     orientation SwitchHIDDevice, which publishes it and answers its user client (SwitchOrientationClient.cpp:
//     LastOrientation from switch_motion_last_orientation). onIohidEvent takes events (type 10, usage 0x64..0x6a,
//     orientation = usage - 0x64; anything else is logged and dropped), each with its sample time as a child event
//     (SwitchHID.h SwitchOrientationReport). Before that plug-in existed a client learned the orientation only from an
//     event after it started listening, so the detector still announces again (detectOrientation) whenever the console
//     comes to rest after moving and when the panel comes on, not only on a change.
//   * Third-party apps' CMMotionManager (accelerometer, gyroscope, device motion) is served by locationd over XPC
//     (kCLConnectionMessage...), which reads these same services; SpringBoard and backboardd run CoreMotion in process.
//   * Device motion is fused here, as J120's and J181's motion coprocessor fuses it: CoreMotion's 6-axis device motion
//     (CLSensorFusionService6AxisSPU: capability bit 3 of J120's word on 21H461, bit 4 of J181's on 24B119, which
//     switch_ui_scale_sites_24B119.h keeps) opens the device motion service {0xff0c, 5} (SwitchHID.h), sets its
//     ReportInterval and takes one report per interval instead of streaming both raw services into every client
//     process and fusing there. The part runs at twice the device motion rate (the gyroscope rate CoreMotion's own
//     fusion asks for), every sample is fused (SwitchMotionFusion.h) and each report leaves with its last sample's
//     time; on the ICM-42607 the FIFO watermark is one report's samples, so one interrupt per report.
// Sampling: the part converts only while a client has a nonzero report interval (the services' Report Interval
// feature, SwitchHID.h) or the orientation detector runs, which it does while the panel is lit
// (switch_motion_display_power, SwitchMotion.h): with the panel off nothing converts for it and nothing wakes the CPU.
// The output data rate is the lowest supported rate at or above the fastest request; the gyroscope's data-ready leads
// when it is on (both then share the rate) and each service is decimated to its own interval. Each data-ready interrupt
// reads status and data (one SPI burst; the ICM-42607's status register is apart from its data, so status first, then
// data), which lets the line drop.
// FIFO batching (ICM-42607, r15-offload): the services also carry a Report Latency feature (SwitchHID.h), so
// IOHIDEventDriver hands this driver each client's BatchInterval (CoreMotion: 15 ms for the gyroscope, 20 ms for the
// accelerometer, in r7s's logs; it reaches the device only since r17's Report Latency usage fix, SwitchHIDDevice.cpp).
// The orientation detector batches too (kOrientationBatchUS: 5 records at 25 Hz). With batching asked for, the part
// fills its FIFO and raises FIFO_THS on INT2 once `watermark` records are in (as many sample periods as fit in the
// shortest batch interval: 3 at 200 Hz for 15 ms), and one interrupt drains them with one status/count burst and
// whole-record FIFO_DATA bursts (up to 15 records a TegraSPI transfer) instead of two transfers and an interrupt per
// sample.
// Every sample keeps its own time (switch_hid_post_at: the watermark's record at the interrupt's action, the others a
// sample period apart), so CoreMotion integrates them as before; nothing waits longer than the batch interval the
// client asked for. A batch interval of 0, another family, or a FIFO check that fails on hardware (MCLK, the count
// format, the MREG1 read-back, a count or record that makes no sense: one log line) keeps data-ready per sample.
// The Joy-Cons play no part: device motion and orientation come from this IMU alone, on the rails, detached or absent
// (a Bluetooth Joy-Con's IMU is GameController motion, GCMotion, served by gamecontrollerd from its own reports).
// A 1 s watchdog, armed only while converting, panics if data-ready is raised but never arrives (lost at the GPIO
// controller or the GIC); a part that raises none, or a line that stays high without new data, turns motion off with
// one log line (giveUp). No polling anywhere.
#include <IOKit/IOFilterInterruptEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#if DEVELOPMENT || DEBUG
#include <os/log.h>
#endif
#include <string.h>
#include "../SwitchTouch/SwitchHID.h"
#include "../ArmGIC/SwitchInterrupts.h"
#include "../TegraGPIO/TegraGPIO.h"
#include "../TegraSPI/TegraSPI.h"
#include "SwitchMotion.h"
#include "SwitchMotionFusion.h"
#include "../../kits/SwitchTime/SwitchTime.h"
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
#define SWITCH_MOTION_STATS 1
#include "SwitchMotionStats.h"
#else
#define SWITCH_MOTION_STATS 0
#endif

extern "C" bool switch_display_is_on(void);  // ../SwitchBrightness/SwitchBacklight.cpp

namespace {
constexpr unsigned kBus = 4, kChipSelect = 0;
constexpr uint32_t kWatchdogMS = 1000;  // with as much leeway (switch_check_after_ms): no wakeup of its own
constexpr uint32_t kStepDownHoldoffMS = 2000;
constexpr unsigned kStuckLimit = 64;  // data-ready interrupts in a row with no new data: INT2 is stuck high

// Device orientation (file comment). Off: the service is not published (the device orientation stays unknown).
// LandscapeOnly: face up/down and the two landscapes only (the interface can turn 180 degrees, never to portrait).
// All: every UIDeviceOrientation, as on an iPad (r17, the user's choice: the Switch rotates, and the rotation lock is
// SpringBoard's own again, Control Center's, no longer rewritten by the kernel every boot).
enum class OrientationPolicy {
    Off,
    LandscapeOnly,
    All
};
constexpr OrientationPolicy kOrientationPolicy = OrientationPolicy::All;
constexpr uint32_t kOrientationMilliHz = 25000;  // the detector's accelerometer rate (ST 26 Hz, ICM 25 Hz)
constexpr unsigned kOrientationStable = 10;      // consecutive detector samples (0.4 s) before a new orientation counts
constexpr uint32_t kOrientationBatchUS = 200000;  // FIFO batch for the detector alone: 5 interrupts a second at 25 Hz
// A detector sample further than this from the filtered gravity vector (micro-g) means the console is being moved;
// kOrientationStable samples back within it, and the orientation is announced again (detectOrientation).
constexpr int64_t kOrientationMovingMicroG = 100000;

enum : uint8_t {
    Unknown,
    Portrait,
    PortraitUpsideDown,
    LandscapeLeft,
    LandscapeRight,
    FaceUp,
    FaceDown
};

enum Sensor : unsigned {
    Accel = 0,
    Gyro = 1,
    DeviceMotion = 2,  // a channel only: fused from the other two
};
enum class Family : uint8_t {
    ST,
    ICM40607,
    ICM42607
};

struct Axis {
    uint8_t index;
    int8_t sign;
};

// An output data rate: its register code and, for the ICM-42607 only, its UI low-pass filter's bandwidth code
// (GYRO_CONFIG1, ACCEL_CONFIG1).
struct Rate {
    uint32_t milliHz;
    uint8_t code, filter;
};

struct Part {
    const char *name;
    Family family;
    uint8_t whoAmI;
    uint32_t zeroRateMilliDps;  // the gyroscope's zero-rate offset bound: SwitchMotionFusion's zeroRateNanoRad
};

// The ICM parts first: their WHO_AM_I at 0x75 decides before the ST one at 0x0f, which on an ICM-42607 is
// ACCEL_DATA_Z1 and holds live data if an earlier OS left the accelerometer on. On the ST parts 0x75 is not WHO_AM_I
// (not checked against their datasheets: reserved or a user register). WHO_AM_I 0x67 is the ICM-42607 and also the
// ICM-42670-P (DS-000451): one map.
// Zero-rate bounds: typical initial offset plus its drift over 40 degrees C. ICM-42670-P (DS-000451) and LSM6DSO:
// 1 dps and 0.015 / 0.010 dps/C, so 2 dps. LSM6DS3H: 10 dps and 0.05 dps/C, so 12 dps. No ICM-40607 or LSM6DSE
// figure was found: the ICM-40607 takes its family's (ICM-42605/42688-P 0.5 dps, ICM-40609-D 1 dps; 0.03 dps/C) and the
// LSM6DSE the LSM6DS3H's. The bound only caps the offset the fusion holds (SwitchMotionFusion's biasLimit).
const Part kParts[] = {
    {"ICM-42607-P", Family::ICM42607, 0x60, 2000}, {"ICM-42607", Family::ICM42607, 0x67, 2000},
    {"ICM-40607", Family::ICM40607, 0x38, 2200},   {"LSM6DS3H", Family::ST, 0x69, 12000},
    {"LSM6DSE", Family::ST, 0x6a, 12000},          {"LSM6DSO", Family::ST, 0x6c, 2000},
};

// Per family: the DT mount matrix (rows: console X, Y, Z), data rates, LSB scale to micro-g and micro-rad/s, and how
// long a sensor's first samples are dropped after it is turned on (ST: DRDY_MASK already holds data-ready until the
// filters settle; ICM-40607: inv_icm42600 ACCEL_STARTUP 20 ms, GYRO_STOP 150 ms; ICM-42607: TDK drops 20 ms of
// accelerometer and 60 ms of gyroscope data after enable, the gyroscope starting within 40 ms).
struct FamilyInfo {
    Axis mount[3];
    Rate rates[5];
    int64_t accelNum, accelDen, gyroNum, gyroDen;
    uint32_t accelSettleMS, gyroSettleMS;
};

const FamilyInfo kST = {
    {{1, +1}, {0, +1}, {2, -1}},
    {{12500, 0x1, 0}, {26000, 0x2, 0}, {52000, 0x3, 0}, {104000, 0x4, 0}, {208000, 0x5, 0}},
    244,
    1,
    122173,
    100,  // 0.244 mg; 70 mdps = 1221.73 urad/s
    20,
    80,
};
const FamilyInfo kICM40607 = {
    {{1, -1}, {0, +1}, {2, +1}},
    {{12500, 11, 0}, {25000, 10, 0}, {50000, 9, 0}, {100000, 8, 0}, {200000, 7, 0}},
    15625,
    64,
    1064225,
    1000,  // 1e6 / 4096 ug; pi / 180 / 16.4 rad = 1064.225 urad/s
    20,
    150,
};
// The ICM-42607's ODR codes are one above the ICM-40607's (GYRO_CONFIG0/ACCEL_CONFIG0: 200 Hz = 8 .. 12.5 Hz = 12), and
// its UI filter is set per rate near a quarter of it (7 = 16 Hz, the lowest; 6 = 25 Hz; 4 = 53 Hz): its reset value,
// 180 Hz, would alias at these rates. Scale as the ICM-40607 (DS-000451: 4096 LSB/g, 16.4 LSB/dps).
const FamilyInfo kICM42607 = {
    {{1, -1}, {0, +1}, {2, +1}},
    {{12500, 12, 7}, {25000, 11, 7}, {50000, 10, 7}, {100000, 9, 6}, {200000, 8, 4}},
    15625,
    64,
    1064225,
    1000,
    20,
    60,
};

// ST LSM6DS3H/DSE/DSO registers (the same addresses and bits in all three, st_lsm6dsx_core.c and the datasheets).
namespace st {
enum : uint8_t {
    FifoCtrl = 0x0a,  // DS3H FIFO_CTRL5 / DSO FIFO_CTRL4: 0 = bypass
    Int1Ctrl = 0x0d,
    Int2Ctrl = 0x0e,
    WhoAmI = 0x0f,
    Ctrl1Xl = 0x10,  // ODR 7:4, FS 3:2
    Ctrl2G = 0x11,   // ODR 7:4, FS 3:2
    Ctrl3C = 0x12,
    Ctrl4C = 0x13,
    Status = 0x1e,  // the burst: STATUS, 0x1f, OUT_TEMP, OUTX_L_G .. OUTZ_H_G, OUTX_L_XL .. OUTZ_H_XL
};

enum : unsigned {
    SwReset = 1u << 0,
    IfInc = 1u << 2,
    Bdu = 1u << 6,
    DrdyMask = 1u << 3,  // CTRL4_C: no data-ready until the filters settle
    Fs8g = 3u << 2,
    Fs2000dps = 3u << 2,
    DrdyXl = 1u << 0,  // INT2_CTRL and STATUS bit 0, accelerometer
    DrdyG = 1u << 1,   // gyroscope
};

constexpr size_t kBurst = 16;
}  // namespace st

// InvenSense ICM-40607 registers, user bank 0 (inv_icm42600.h).
namespace icm40607 {
enum : uint8_t {
    DeviceConfig = 0x11,
    DriveConfig = 0x13,
    IntConfig = 0x14,
    FifoConfig = 0x16,
    AccelData = 0x1f,  // the burst: ACCEL X1..Z0, GYRO X1..Z0 (big-endian), TMST_FSYNC, INT_STATUS
    IntStatus = 0x2d,
    IntfConfig0 = 0x4c,
    PwrMgmt0 = 0x4e,
    GyroConfig0 = 0x4f,
    AccelConfig0 = 0x50,
    IntConfig1 = 0x64,
    IntSource0 = 0x65,
    IntSource3 = 0x68,
    WhoAmI = 0x75,
};

enum : unsigned {
    SoftReset = 1u << 0,
    ResetDone = 1u << 4,
    DataReady = 1u << 3,  // INT_STATUS, and UI_DRDY_INT2_EN in INT_SOURCE3
    Int2LatchedPushPullHigh = (1u << 5) | (1u << 4) | (1u << 3),
    AsyncReset = 1u << 4,  // INT_CONFIG1: must be 0 for the INT pins to work
    SpiSlewFastest = 5,    // DRIVE_CONFIG 2:0
    I2CDisable = 3,
    SifsMask = 3,
    BigEndian = 1u << 4,  // INTF_CONFIG0
    TempDisable = 1u << 5,
    GyroLowNoise = 3u << 2,
    AccelLowNoise = 3u << 0,  // PWR_MGMT0
    Fs2000dps = 0u << 5,
    Fs8g = 1u << 5,
};

constexpr size_t kBurst = 15;
}  // namespace icm40607

// InvenSense ICM-42607-P / ICM-42607 registers, user bank 0 (TDK DS-000451 and inv_imu_regmap_rev_a.h; Linux
// inv_icm42607.h). Everything here is in bank 0 but FIFO_CONFIG5, in MREG1 (block 0: written through MADDR_W/M_W and
// read back through MADDR_R/M_R with 10 us after each access, TDK inv_imu_transport.c write_mclk_reg/read_mclk_reg,
// while MCLK runs: MCLK_RDY).
namespace icm42607 {
enum : uint8_t {
    MclkRdy = 0x00,          // MCLK_RDY bit 3: the internal clock runs (sensors on), MREG accesses work
    DeviceConfig = 0x01,     // SPI_AP_4WIRE bit 2 (reset value 0x04: 4-wire), SPI_MODE bit 0 (0: modes 0 and 3)
    SignalPathReset = 0x02,  // SOFT_RESET_DEVICE_CONFIG bit 4
    DriveConfig3 = 0x05,     // SPI_SLEW_RATE 2:0
    IntConfig = 0x06,
    AccelData = 0x0b,  // the burst: ACCEL X1..Z0, GYRO X1..Z0 (big-endian)
    PwrMgmt0 = 0x1f,
    GyroConfig0 = 0x20,   // FS 6:5, ODR 3:0
    AccelConfig0 = 0x21,  // FS 6:5, ODR 3:0
    GyroConfig1 = 0x23,   // UI filter bandwidth 2:0
    AccelConfig1 = 0x24,  // averaging 6:4 (low-power mode only), UI filter bandwidth 2:0
    FifoConfig1 = 0x28,   // FIFO_MODE bit 1 (0 stream), FIFO_BYPASS bit 0 (reset value 0x01: bypassed, empty)
    FifoConfig2 = 0x29,   // FIFO_WM 7:0
    FifoConfig3 = 0x2a,   // FIFO_WM 11:8
    IntSource0 = 0x2b,    // INT1 sources (reset value 0x10: RESET_DONE)
    IntSource3 = 0x2d,    // INT2 sources
    IntfConfig0 = 0x35,
    IntfConfig1 = 0x36,
    IntStatusDrdy = 0x39,  // DATA_RDY_INT bit 0, cleared by the read
    IntStatus = 0x3a,      // RESET_DONE_INT bit 4, FIFO_THS_INT bit 2, FIFO_FULL_INT bit 1, cleared by the read
    FifoCountH = 0x3d,     // FIFO_COUNTH, FIFO_COUNTL: records (FifoCountRecords), big-endian (FifoCountBigEndian)
    FifoData = 0x3f,       // a burst read stays on FIFO_DATA: whole records, oldest first
    WhoAmI = 0x75,
    BlkSelW = 0x79,
    MaddrW = 0x7a,
    MW = 0x7b,
    BlkSelR = 0x7c,
    MaddrR = 0x7d,
    MR = 0x7e,
    FifoConfig5Mreg1 = 0x01,  // MREG1: FIFO_WM_GT_TH bit 5, FIFO_GYRO_EN bit 1, FIFO_ACCEL_EN bit 0 (reset 0x20)
};

// FIFO (DS-000451 FIFO; TDK inv_imu_configure_fifo / inv_imu_get_data_from_fifo / inv_imu_decode_fifo_frame): 16-byte
// records of header, accelerometer X/Y/Z, gyroscope X/Y/Z (big-endian, -32768 for a sensor that is off), temperature
// (1 byte) and a 2-byte timestamp. FIFO_WM_GT_TH raises FIFO_THS at every ODR tick while the count is at or above the
// watermark, so a record that lands while the FIFO is drained re-arms it.
enum : unsigned {
    FifoBypass = 1u << 0,          // FIFO_CONFIG1
    FifoThsInt2 = 1u << 2,         // INT_SOURCE3
    FifoThs = 1u << 2,             // INT_STATUS
    FifoFull = 1u << 1,            // INT_STATUS
    FifoCountRecords = 1u << 6,    // INTF_CONFIG0 FIFO_COUNT_FORMAT: count (and watermark) in records
    FifoCountBigEndian = 1u << 5,  // INTF_CONFIG0 FIFO_COUNT_ENDIAN (its reset value)
    MclkReady = 1u << 3,           // MCLK_RDY
    FifoConfig5 = (1u << 5) | (1u << 1) | (1u << 0),  // FIFO_WM_GT_TH, gyroscope and accelerometer records
    FifoHeaderMsg = 0x80,                             // the FIFO is empty (TDK: header 0x80, "frame invalid")
    FifoHeaderAccel = 0x40,
    FifoHeaderGyro = 0x20,
    FifoHeader20 = 0x10,  // 20-byte records (FIFO_HIRES_EN): never configured here
};

constexpr size_t kFifoRecord = 16;
constexpr unsigned kFifoRecordsPerRead = (TEGRA_SPI_MAX_TRANSFER - 1) / kFifoRecord;  // after the address byte
constexpr unsigned kFifoRecords = 144;                                                // 2.25 KiB of 16-byte records

enum : unsigned {
    Spi4Wire = 1u << 2,
    SoftReset = 1u << 4,
    ResetDone = 1u << 4,
    DataReady = 1u << 0,  // INT_STATUS_DRDY
    DrdyInt2 = 1u << 3,   // INT_SOURCE3
    Int2LatchedPushPullHigh = (1u << 5) | (1u << 4) | (1u << 3),
    SpiSlewFastest = 5,  // DRIVE_CONFIG3, its reset value (bits 7:3 reserved, 0)
    I3cSdr = 1u << 3,
    I3cDdr = 1u << 2,
    ClkSelMask = 3,
    ClkSelPll = 1,  // INTF_CONFIG1: PLL when available, else the RC oscillator (the reset value)
    BigEndian = 1u << 4,
    I2CDisable = 3,           // INTF_CONFIG0 1:0, TDK's "shared SPI bus" setting (AN-000352)
    GyroLowNoise = 3u << 2,   // PWR_MGMT0
    AccelLowNoise = 3u << 0,  // PWR_MGMT0
    Fs2000dps = 0u << 5,
    Fs8g = 1u << 5,
    GyroConfig1Upper = 0x30,   // GYRO_CONFIG1 7:3 (reserved), as reset (0x31)
    AccelConfig1Upper = 0x40,  // ACCEL_CONFIG1 7:3, as reset (0x41: 32x averaging, low-power mode only)
};

constexpr size_t kBurst = 12;
}  // namespace icm42607

static_assert(static_cast<unsigned>(icm40607::WhoAmI) == static_cast<unsigned>(icm42607::WhoAmI),
              "both ICM maps have WHO_AM_I at 0x75");

// Sample decode (host tests: test/switch_motion_test.cpp). ST: STATUS, then gyroscope and accelerometer
// little-endian from offset 4 (st::Status burst). ICM: accelerometer then gyroscope, big-endian, from the burst's
// start; a sensor that is off reads -32768.
const FamilyInfo *familyInfo(Family family)
{
    if (family == Family::ST)
        return &kST;
    return family == Family::ICM40607 ? &kICM40607 : &kICM42607;
}

int16_t le16(const uint8_t *p)
{
    return static_cast<int16_t>(p[0] | static_cast<unsigned>(p[1]) << 8);
}

int16_t be16(const uint8_t *p)
{
    return static_cast<int16_t>(static_cast<unsigned>(p[0]) << 8 | p[1]);
}

void decodeST(const uint8_t *b, int16_t accel[3], int16_t gyro[3], bool fresh[2])
{
    fresh[Accel] = ((b[0] & st::DrdyXl) != 0);
    fresh[Gyro] = ((b[0] & st::DrdyG) != 0);
    for (size_t i = 0; i < 3; ++i) {
        gyro[i] = le16(&b[4 + 2 * i]);
        accel[i] = le16(&b[10 + 2 * i]);
    }
}

void decodeICM(const uint8_t *b, bool dataReady, int16_t accel[3], int16_t gyro[3], bool fresh[2])
{
    constexpr int16_t kInvalid = -32768;
    fresh[Accel] = fresh[Gyro] = dataReady;
    for (size_t i = 0; i < 3; ++i) {
        accel[i] = be16(&b[2 * i]);
        gyro[i] = be16(&b[6 + 2 * i]);
        if (accel[i] == kInvalid)
            fresh[Accel] = false;
        if (gyro[i] == kInvalid)
            fresh[Gyro] = false;
    }
}

// One ICM-42607 FIFO record (icm42607::kFifoRecord bytes; host tests): its accelerometer and gyroscope after the
// header, as the register burst lays them out. False for the empty marker (a count that ran ahead of the data) and for
// a record of a format this driver never configures (20-byte), which stop the drain.
bool decodeFifoRecord(const uint8_t *record, int16_t accel[3], int16_t gyro[3], bool fresh[2])
{
    const uint8_t header = record[0];
    if (header & (icm42607::FifoHeaderMsg | icm42607::FifoHeader20))
        return false;
    decodeICM(record + 1, true, accel, gyro, fresh);
    fresh[Accel] = fresh[Accel] && ((header & icm42607::FifoHeaderAccel) != 0);
    fresh[Gyro] = fresh[Gyro] && ((header & icm42607::FifoHeaderGyro) != 0);
    return true;
}

// FIFO batching (file comment): records per watermark interrupt for the shortest batch interval among the sensors a
// client wants, at a sample period of `periodUS`: as many as fit in it, at least 1 (1 = data-ready per sample), at
// most kMaxWatermark and at most kMaxBatchUS of samples (well inside the 1 s data-ready watchdog).
constexpr unsigned kMaxWatermark = 24;
constexpr uint32_t kMaxBatchUS = 250000;

unsigned watermarkFor(uint32_t batchUS, uint32_t periodUS)
{
    if (!batchUS || !periodUS)
        return 1;
    uint32_t records = (batchUS < kMaxBatchUS ? batchUS : kMaxBatchUS) / periodUS;
    if (records > kMaxWatermark)
        records = kMaxWatermark;
    return records ? records : 1;
}

// iPadOS's device frame from the part's axes (file comment and SwitchHID.h): the console's frame by the DT mount
// matrix, then the portrait panel's, where +X is the console's down and +Y its right (SwitchTouch's landscape (x, y) ->
// portrait (row 1279 - x, column y)). Acceleration is reported as the gravity vector, the negated specific force.
SwitchMotionReport deviceReport(const FamilyInfo &info, Sensor sensor, const int16_t raw[3])
{
    int32_t console[3];
    for (unsigned i = 0; i < 3; ++i)
        console[i] = info.mount[i].sign * static_cast<int32_t>(raw[info.mount[i].index]);
    const int32_t sign = sensor == Accel ? -1 : 1;
    const int32_t device[3] = {-console[1] * sign, console[0] * sign, console[2] * sign};
    const int64_t num = sensor == Accel ? info.accelNum : info.gyroNum;
    const int64_t den = sensor == Accel ? info.accelDen : info.gyroDen;
    return {1, static_cast<int32_t>(device[0] * num / den), static_cast<int32_t>(device[1] * num / den),
            static_cast<int32_t>(device[2] * num / den)};
}

uint64_t msToAbs(uint32_t ms)
{
    return switch_abs_from_ms(ms);
}

constexpr uint64_t packConfig(uint32_t intervalUS, uint32_t batchUS)
{
    return static_cast<uint64_t>(intervalUS) | (static_cast<uint64_t>(batchUS) << 32);
}

constexpr uint32_t configInterval(uint64_t packed)
{
    return static_cast<uint32_t>(packed);
}

constexpr uint32_t configBatch(uint64_t packed)
{
    return static_cast<uint32_t>(packed >> 32);
}
}  // namespace

class SwitchMotion;

namespace {
SwitchMotion *gMotion;
}  // namespace

// NOLINTNEXTLINE(misc-use-internal-linkage): OSDefineMetaClassAndStructors needs the class's external linkage
class SwitchMotion : public IOService {
    // NOLINTNEXTLINE(misc-explicit-constructor): IOKit's structors macro declares the metaclass constructor
    OSDeclareDefaultStructors(SwitchMotion)

        // One per HID service with a report interval: the feature handler's context.
        struct Channel {
        SwitchMotion *owner;
        Sensor sensor;
    };

    enum class AsyncMode : uint8_t {
        Idle,
        Seq,
        Sample,
        FifoDrain,
    };

    enum class SeqKind : uint8_t {
        Write,
        ReadModWrite,
        WaitUS,
        FifoCheckMclk,
        FifoCheckIntf,
        FifoCheckCfg5,
        FifoEnable,
    };

    enum class SeqDone : uint8_t {
        None,
        ApplyProgram,
        ApplyRoute,
        ApplyOff,
        SuspendOff,
        ResumeApply,
        ReenableIrq,
    };

    struct SeqStep {
        SeqKind kind;
        uint8_t reg;
        uint8_t val;    // Write value or ReadModWrite setBits
        uint8_t clear;  // ReadModWrite clearMask
        uint32_t us;    // WaitUS duration
    };

    static constexpr unsigned kMaxSeqSteps = 32;

    IOWorkLoop *loop = nullptr;
    IOFilterInterruptEventSource *irq = nullptr;  // PX2, data-ready
    IOInterruptEventSource *kick = nullptr;       // no provider: a report interval changed (feature handler)
    IOTimerEventSource *stepDownTimer = nullptr;
    IOTimerEventSource *programTimer = nullptr;
    IOTimerEventSource *watchdog = nullptr;
    IOLock *spiLock = nullptr;
    IOService *hid[2] = {}, *orientationHid = nullptr, *motionHid = nullptr;
    bool displayLit = true;  // the panel is on (switch_motion_display_power; atomics), so the detector runs
    Channel channels[3] = {};
    const Part *part = nullptr;
    const FamilyInfo *info = nullptr;
    // Packed {intervalUS (low 32), batchUS (high 32)} per channel, written atomically by featureReceived.
    uint64_t channelConfig[3] = {};
    uint64_t irqStamp = 0;  // primary IRQ timestamp captured in interruptFilter

    // SPI staging buffers (spiZeroTx[1..] stays zeroed so 1-byte reads never zero a 256-byte stack array).
    tegra_spi_request spiReq = {};
    uint8_t spiZeroTx[TEGRA_SPI_MAX_TRANSFER] = {};
    uint8_t spiWriteTx[2] = {};
    uint8_t spiRxBuf[TEGRA_SPI_MAX_TRANSFER] = {};
    uint8_t spiReg = 0;
    bool spiWriteOp = false;
    bool spiInFlight = false;
    bool spiDone = false;
    int spiStatus = 0;
    bool inPump = false;
    bool pumpAgain = false;

    // Async state machine (owned by loop's gate).
    AsyncMode asyncMode = AsyncMode::Idle;
    SeqStep seq[kMaxSeqSteps] = {};
    unsigned seqHead = 0, seqTail = 0;
    bool seqRmwWritePhase = false;
    SeqDone seqDone = SeqDone::None;
    unsigned seqTargetWatermark = 1;
    bool seqRouteAny = false;
    bool pendingApply = false;
    bool pendingAllowStepDown = false;
    bool pendingGiveUpOff = false;
    bool configDirty = false;  // atomic: featureReceived/displayPower -> kicked
    bool suspending = false;
    bool tornDown = false;
    bool sourcesRemoved = false;
    bool stopped = false;

    // Sample / FIFO async state.
    uint64_t sampleNow = 0;
    uint8_t sampleStatus = 0;
    unsigned sampleStep = 0;
    uint64_t fifoNow = 0, fifoReadTime = 0, fifoNewest = 0;
    unsigned fifoTotal = 0, fifoDone = 0, fifoChunk = 0, fifoTaken = 0;
    uint8_t fifoFirstHeader = 0;
    bool fifoReadingData = false;

    // Pending apply log metadata (printed once async program/route settles watermark).
    bool pendingLogProgram = false;
    bool pendingLogRoute = false;
    uint32_t pendingLogBatch = 0;
    uint32_t pendingLogInterval[2] = {};
    uint32_t pendingLogMotionUS = 0;

    // Work loop state.
    bool converting = false, suspended = false, on[2] = {}, hwOn[2] = {}, stream[2] = {};
    bool stepDownPending = false;
    bool broken = false;       // the part misbehaved on its first boots: logged once, motion off for this boot (giveUp)
    int busError = 0;          // the first failed SPI transfer's error (transferFailed); none is attempted after it
    bool firstLogged = false;  // the boot's first trusted accelerometer sample was logged (post)
    unsigned rate = 0;         // index into info->rates while converting
    unsigned every[2] = {}, count[2] = {};  // decimation per service
    uint64_t settle[2] = {};                // first sample time each sensor's output is trusted
    unsigned samples = 0, empty = 0;
    // ICM-42607 FIFO batching (file comment). fifoOn: FIFO_THS on INT2 at `watermark` records, each drain read as one
    // status/count burst and whole-record FIFO_DATA bursts; else data-ready per sample. timedPosts: the HID devices take
    // a report's sample time (switch_hid_post_at), which batching needs. fifoOff: a FIFO check failed, logged once,
    // data-ready for the rest of the boot.
    bool fifoOn = false, fifoOff = false, timedPosts = false, fifoLogged = false, overflowLogged = false;
    unsigned watermark = 1;
    uint64_t periodAbs = 0;       // one sample period at the current rate, in absolute time
    uint64_t lastPosted[2] = {};  // the last sample time posted per service (they only go forward)
#if SWITCH_MOTION_STATS
    uint32_t activeIntervalUS[3] = {}, activeBatchUS[2] = {};
    uint32_t drains = 0, records = 0, overflows = 0;
#endif
    // Orientation detector (detectOrientation): its input decimated to kOrientationMilliHz, the filtered gravity
    // vector, the orientation last announced and a candidate, and whether it was announced since the console moved.
    bool detecting = false;
    unsigned detectorEvery = 1, detectorCount = 0;
    int32_t gravity[3] = {};
    uint8_t orientation = Unknown, candidate = Unknown;
    unsigned candidateCount = 0, still = 0;
    bool announced = false;
    bool timedOrientation = false;
    unsigned orientationSet = 0;
    uint64_t orientationStamp = 0;
    // Device motion (file comment): the filter, gyroscope samples per report, and the last report's time.
    SwitchMotionFusion fusion;
    bool fusing = false;
    unsigned motionEvery = 1, motionCount = 0;
    uint32_t periodUS = 0;
    uint64_t lastMotion = 0, lastGyro = 0;  // 0: the session's first
#if SWITCH_MOTION_STATS
    SwitchMotionStats stats;  // the 10 s line's window (SwitchMotionStats.h)
    void statsInterrupt();

    void statsEmpty()
    {
        ++stats.empty;
    }
#else
    void statsInterrupt()
    {}

    void statsEmpty()
    {}
#endif
#if DEVELOPMENT || DEBUG
    uint64_t motionReports = 0;  // since boot (SwitchMotionTotals.cpp)
#endif
    void statsPosted(Sensor sensor)
    {
#if SWITCH_MOTION_STATS
        ++stats.posted[sensor];
#endif
#if DEVELOPMENT || DEBUG
        if (sensor == DeviceMotion)
            __atomic_store_n(&motionReports, motionReports + 1, __ATOMIC_RELAXED);
#else
        (void)sensor;
#endif
    }

    static void featureReceived(void *context, const uint8_t *report, size_t length);
    static bool interruptFilter(OSObject *owner, IOFilterInterruptEventSource *sender);
    static void interruptOccurred(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void kicked(OSObject *owner, IOInterruptEventSource *sender, int count);
    static void stepDownFired(OSObject *owner, IOTimerEventSource *sender);
    static void programTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void watchdogFired(OSObject *owner, IOTimerEventSource *sender);
    static void spiCompleted(void *ctx, int status);
    void readRegisters(uint8_t reg, uint8_t *buffer, size_t length);
    void writeRegister(uint8_t reg, uint8_t value);
    void submitAsyncRead(uint8_t reg, size_t length);
    void submitAsyncWrite(uint8_t reg, uint8_t value);
    void pushSeq(SeqStep step);
    void pushWrite(uint8_t reg, uint8_t val);
    void pushReadModWrite(uint8_t reg, uint8_t clearMask, uint8_t setBits);
    void pushWaitUS(uint32_t us);
    void enqueueConfigurePart();
    void enqueueProgram(bool accel, bool gyro, unsigned rateIndex, unsigned fifoWatermark);
    void enqueueRoute(bool any, unsigned fifoWatermark);
    void abortFifoAndFallback(const char *why);
    void startSeq(SeqDone done);
    void pumpAsync();
    void stepAsync();
    void advanceSeq();
    void handleSeqSpiDone(int status);
    void finishSeq();
    void handleSampleSpiDone(int status);
    void handleFifoSpiDone(int status);
    void finishAsyncIdle();
    void transferFailed(const char *what, uint8_t reg, int err);
    void giveUp();
    void teardown();
    bool identify();
    bool reset();
    void configurePart();
    void programSyncOff();
    void fifoFailed(const char *what);
    void apply(bool allowStepDown = false);
    void sample();
    void drainFifo(uint64_t now);
    void post(Sensor sensor, const int16_t raw[3], uint64_t now);
    void fuse(Sensor sensor, const SwitchMotionReport &report, uint64_t now);
    void detectOrientation(const int32_t accel[3]);
    void announce(uint8_t which);

public:
#if DEVELOPMENT || DEBUG
    void totals(uint64_t *reports, uint32_t *gyroIntervalUS) const
    {
        *reports = __atomic_load_n(&motionReports, __ATOMIC_RELAXED);
        *gyroIntervalUS = configInterval(__atomic_load_n(&channelConfig[Gyro], __ATOMIC_RELAXED));
    }
#endif
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    void suspend();
    void resume();
    void displayPower(bool lit);
};

OSDefineMetaClassAndStructors(SwitchMotion, IOService)

    void SwitchMotion::readRegisters(uint8_t reg, uint8_t *buffer, size_t length)
{
    memset(buffer, 0, length);
    if (busError)
        return;
    spiZeroTx[0] = static_cast<uint8_t>(0x80 | reg);
    const int err = tegra_spi_transfer(kBus, kChipSelect, spiZeroTx, spiRxBuf, length + 1);
    if (err) {
        transferFailed("read", reg, err);
        return;
    }
    memcpy(buffer, spiRxBuf + 1, length);
}

void SwitchMotion::writeRegister(uint8_t reg, uint8_t value)
{
    if (busError)
        return;
    spiWriteTx[0] = reg;
    spiWriteTx[1] = value;
    const int err = tegra_spi_transfer(kBus, kChipSelect, spiWriteTx, nullptr, sizeof(spiWriteTx));
    if (err)
        transferFailed("write", reg, err);
}

void SwitchMotion::spiCompleted(void *ctx, int status)
{
    auto *self = static_cast<SwitchMotion *>(ctx);
    if (!self || !self->spiLock)
        return;
    IOLockLock(self->spiLock);
    self->spiStatus = status;
    self->spiDone = true;
    self->spiInFlight = false;
    IOLockWakeup(self->spiLock, &self->spiInFlight, false);
    IOLockUnlock(self->spiLock);
    if (!__atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE) && self->kick)
        self->kick->interruptOccurred(nullptr, nullptr, 0);
}

void SwitchMotion::submitAsyncRead(uint8_t reg, size_t length)
{
    spiReg = reg;
    spiWriteOp = false;
    if (busError) {
        spiCompleted(this, busError);
        return;
    }
    spiZeroTx[0] = static_cast<uint8_t>(0x80 | reg);
    IOLockLock(spiLock);
    spiInFlight = true;
    spiDone = false;
    spiStatus = 0;
    IOLockUnlock(spiLock);

    memset(&spiReq, 0, sizeof(spiReq));
    spiReq.cs = kChipSelect;
    spiReq.tx = spiZeroTx;
    spiReq.rx = spiRxBuf;
    spiReq.len = length + 1;
    spiReq.complete = &SwitchMotion::spiCompleted;
    spiReq.ctx = this;
    const int err = tegra_spi_submit_async(kBus, &spiReq);
    if (err != TEGRA_SPI_OK)
        spiCompleted(this, err);
}

void SwitchMotion::submitAsyncWrite(uint8_t reg, uint8_t value)
{
    spiReg = reg;
    spiWriteOp = true;
    if (busError) {
        spiCompleted(this, busError);
        return;
    }
    spiWriteTx[0] = reg;
    spiWriteTx[1] = value;
    IOLockLock(spiLock);
    spiInFlight = true;
    spiDone = false;
    spiStatus = 0;
    IOLockUnlock(spiLock);

    memset(&spiReq, 0, sizeof(spiReq));
    spiReq.cs = kChipSelect;
    spiReq.tx = spiWriteTx;
    spiReq.rx = nullptr;
    spiReq.len = sizeof(spiWriteTx);
    spiReq.complete = &SwitchMotion::spiCompleted;
    spiReq.ctx = this;
    const int err = tegra_spi_submit_async(kBus, &spiReq);
    if (err != TEGRA_SPI_OK)
        spiCompleted(this, err);
}

void SwitchMotion::pushSeq(SeqStep step)
{
    if (seqTail >= kMaxSeqSteps)
        panic("SwitchMotion: async SPI sequence overflow");
    seq[seqTail++] = step;
}

void SwitchMotion::pushWrite(uint8_t reg, uint8_t val)
{
    pushSeq({SeqKind::Write, reg, val, 0, 0});
}

void SwitchMotion::pushReadModWrite(uint8_t reg, uint8_t clearMask, uint8_t setBits)
{
    pushSeq({SeqKind::ReadModWrite, reg, setBits, clearMask, 0});
}

void SwitchMotion::pushWaitUS(uint32_t us)
{
    pushSeq({SeqKind::WaitUS, 0, 0, 0, us});
}

// A transfer that fails is the bus or the part misbehaving, not a lost interrupt (TegraSPI panics for that itself):
// one line, no further transfers, motion off for the boot (start fails, or the work loop gives up after the action).
void SwitchMotion::transferFailed(const char *what, uint8_t reg, int err)
{
    busError = err;
    IOLog("SwitchMotion: off: SPI4 %s of %s register %#x failed (%d)\n", what, part ? part->name : "IMU", reg, err);
}

// Both WHO_AM_I addresses, read only: nothing is written to a part before it is known (as the Linux drivers, which read
// WHO_AM_I first; the ICM-42607's DEVICE_CONFIG resets to 4-wire SPI). The saved r7p5-r7p8 logs read 0x0f = 0x80,
// 0x75 = 0x60, with and without the ICM-40607 bank-1 INTF_CONFIG4 write r10 added here (6238ae2, on the theory that the
// part was a 40607 left in 3-wire mode): it is an ICM-42607-P, where that write landed on reserved 0x76 and MADDR_W,
// and it is gone. An IMU that is missing leaves motion off with one log line; a lost SPI interrupt still panics in the
// transfer.
bool SwitchMotion::identify()
{
    uint8_t icmId = 0;
    uint8_t stId = 0;
    readRegisters(icm42607::WhoAmI, &icmId, 1);
    readRegisters(st::WhoAmI, &stId, 1);
    if (busError)
        return false;
    for (const Part &p : kParts) {
        if ((p.family == Family::ST ? stId : icmId) != p.whoAmI)
            continue;
        part = &p;
        info = familyInfo(p.family);
        fusion.zeroRateNanoRad = static_cast<int64_t>(p.zeroRateMilliDps) * 17453293 / 1000;
        return true;
    }
    char sck[256];
    tegra_gpio_describe(TEGRA_GPIO(C, 5), sck, sizeof(sck));
    IOLog("SwitchMotion: off: no IMU on SPI4 CS0: WHO_AM_I 0x75 = %#x, 0x0f = %#x (expected ICM-42607-P 0x60, "
          "ICM-42607 0x67, ICM-40607 0x38 at 0x75; LSM6DS3H 0x69, LSM6DSE 0x6a, LSM6DSO 0x6c at 0x0f); SCK pad %s\n",
          icmId, stId, sck);
    return false;
}

// Software reset and its completion. ST and ICM-40607: then the FIFO in bypass (a reset leaves the FIFO and its
// interrupt as they were, st_lsm6dsx_init_device). ICM-42607 (TDK inv_imu_device_reset): both MREG block selects to 0
// first, the reset, 1 ms, the SPI interface restated (4-wire, modes 0 and 3: the reset value), then RESET_DONE; the
// reset leaves its FIFO bypassed (FIFO_CONFIG1 0x01). A reset that does not complete leaves motion off with one line.
bool SwitchMotion::reset()
{
    switch (part->family) {
    case Family::ST: {
        writeRegister(st::Ctrl3C, st::SwReset);
        IOSleep(10);
        uint8_t ctrl3 = 0;
        uint8_t who = 0;
        readRegisters(st::Ctrl3C, &ctrl3, 1);
        if (busError)
            return false;
        if (ctrl3 & st::SwReset) {
            readRegisters(st::WhoAmI, &who, 1);
            IOLog("SwitchMotion: off: %s software reset did not complete (CTRL3_C %#x, WHO_AM_I now %#x)\n", part->name,
                  ctrl3, who);
            return false;
        }
        writeRegister(st::FifoCtrl, 0);
        return true;
    }
    case Family::ICM40607: {
        writeRegister(icm40607::DeviceConfig, icm40607::SoftReset);
        IOSleep(2);  // TDK: 1 ms before any further access
        uint8_t status = 0;
        uint8_t config = 0;
        uint8_t who = 0;
        readRegisters(icm40607::IntStatus, &status, 1);
        if (busError)
            return false;
        if (!(status & icm40607::ResetDone)) {
            readRegisters(icm40607::DeviceConfig, &config, 1);
            readRegisters(icm40607::WhoAmI, &who, 1);
            IOLog("SwitchMotion: off: %s software reset did not complete (INT_STATUS %#x, DEVICE_CONFIG %#x, "
                  "WHO_AM_I now %#x)\n",
                  part->name, status, config, who);
            return false;
        }
        writeRegister(icm40607::FifoConfig, 0);
        return true;
    }
    case Family::ICM42607: {
        writeRegister(icm42607::BlkSelR, 0);
        writeRegister(icm42607::BlkSelW, 0);
        writeRegister(icm42607::SignalPathReset, icm42607::SoftReset);
        IOSleep(2);  // TDK: 1 ms before any further access
        writeRegister(icm42607::DeviceConfig, icm42607::Spi4Wire);
        uint8_t status = 0;
        uint8_t config = 0;
        uint8_t who = 0;
        readRegisters(icm42607::IntStatus, &status, 1);
        if (busError)
            return false;
        if (!(status & icm42607::ResetDone)) {
            readRegisters(icm42607::DeviceConfig, &config, 1);
            readRegisters(icm42607::WhoAmI, &who, 1);
            IOLog("SwitchMotion: off: %s software reset did not complete (INT_STATUS %#x, DEVICE_CONFIG %#x, "
                  "WHO_AM_I now %#x)\n",
                  part->name, status, config, who);
            return false;
        }
        return true;
    }
    }
    return false;
}

// Interface and interrupt pin setup, everything converting off. After the reset, and again after sleep.
void SwitchMotion::configurePart()
{
    uint8_t value = 0;
    switch (part->family) {
    case Family::ST:
        writeRegister(st::Ctrl3C, st::Bdu | st::IfInc);  // INT pins active high, push-pull (H_LACTIVE = PP_OD = 0)
        writeRegister(st::Ctrl4C, st::DrdyMask);
        writeRegister(st::Int1Ctrl, 0);
        break;
    case Family::ICM40607:
        readRegisters(icm40607::DriveConfig, &value, 1);
        writeRegister(icm40607::DriveConfig, static_cast<uint8_t>((value & ~7u) | icm40607::SpiSlewFastest));
        readRegisters(icm40607::IntfConfig0, &value, 1);
        writeRegister(icm40607::IntfConfig0,
                      static_cast<uint8_t>((value & ~icm40607::SifsMask) | icm40607::I2CDisable | icm40607::BigEndian));
        writeRegister(icm40607::IntConfig, icm40607::Int2LatchedPushPullHigh);
        readRegisters(icm40607::IntConfig1, &value, 1);
        writeRegister(icm40607::IntConfig1, static_cast<uint8_t>(value & ~icm40607::AsyncReset));
        writeRegister(icm40607::IntSource0, 0);
        break;
    case Family::ICM42607:
        // Linux inv_icm42607 spi_bus_setup and setup, TDK configure_serial_interface: I3C off and the PLL clock,
        // the fastest SPI slew, I2C off (INTF_CONFIG0 1:0, reserved in DS-000451 but set by TDK's own driver) and
        // big-endian data (the reset value), the FIFO count (and watermark) in records, big-endian (TDK
        // inv_imu_configure_fifo counts records too); INT2 latched, push-pull, active high; nothing on INT1.
        readRegisters(icm42607::IntfConfig1, &value, 1);
        writeRegister(icm42607::IntfConfig1,
                      static_cast<uint8_t>((value & ~(icm42607::I3cSdr | icm42607::I3cDdr | icm42607::ClkSelMask)) |
                                           icm42607::ClkSelPll));
        writeRegister(icm42607::DriveConfig3, icm42607::SpiSlewFastest);
        readRegisters(icm42607::IntfConfig0, &value, 1);
        writeRegister(icm42607::IntfConfig0,
                      static_cast<uint8_t>(value | icm42607::I2CDisable | icm42607::BigEndian |
                                           icm42607::FifoCountRecords | icm42607::FifoCountBigEndian));
        writeRegister(icm42607::IntConfig, icm42607::Int2LatchedPushPullHigh);
        writeRegister(icm42607::IntSource0, 0);
        break;
    }
    hwOn[Accel] = hwOn[Gyro] = false;
    programSyncOff();
}

void SwitchMotion::programSyncOff()
{
    const Rate &r = info->rates[0];
    switch (part->family) {
    case Family::ST:
        writeRegister(st::Int2Ctrl, 0);
        writeRegister(st::Ctrl1Xl, 0);
        writeRegister(st::Ctrl2G, 0);
        break;
    case Family::ICM40607:
        writeRegister(icm40607::IntSource3, 0);
        writeRegister(icm40607::GyroConfig0, static_cast<uint8_t>(icm40607::Fs2000dps | r.code));
        writeRegister(icm40607::AccelConfig0, static_cast<uint8_t>(icm40607::Fs8g | r.code));
        writeRegister(icm40607::PwrMgmt0, icm40607::TempDisable);
        break;
    case Family::ICM42607:
        writeRegister(icm42607::IntSource3, 0);
        writeRegister(icm42607::GyroConfig0, static_cast<uint8_t>(icm42607::Fs2000dps | r.code));
        writeRegister(icm42607::AccelConfig0, static_cast<uint8_t>(icm42607::Fs8g | r.code));
        writeRegister(icm42607::GyroConfig1, static_cast<uint8_t>(icm42607::GyroConfig1Upper | r.filter));
        writeRegister(icm42607::AccelConfig1, static_cast<uint8_t>(icm42607::AccelConfig1Upper | r.filter));
        writeRegister(icm42607::PwrMgmt0, 0);
        fifoOn = false;
        watermark = 1;
        break;
    }
    hwOn[Accel] = hwOn[Gyro] = false;
}

void SwitchMotion::enqueueConfigurePart()
{
    switch (part->family) {
    case Family::ST:
        pushWrite(st::Ctrl3C, st::Bdu | st::IfInc);
        pushWrite(st::Ctrl4C, st::DrdyMask);
        pushWrite(st::Int1Ctrl, 0);
        break;
    case Family::ICM40607:
        pushReadModWrite(icm40607::DriveConfig, 7u, icm40607::SpiSlewFastest);
        pushReadModWrite(icm40607::IntfConfig0, icm40607::SifsMask, icm40607::I2CDisable | icm40607::BigEndian);
        pushWrite(icm40607::IntConfig, icm40607::Int2LatchedPushPullHigh);
        pushReadModWrite(icm40607::IntConfig1, icm40607::AsyncReset, 0);
        pushWrite(icm40607::IntSource0, 0);
        break;
    case Family::ICM42607:
        pushReadModWrite(icm42607::IntfConfig1, icm42607::I3cSdr | icm42607::I3cDdr | icm42607::ClkSelMask,
                         icm42607::ClkSelPll);
        pushWrite(icm42607::DriveConfig3, icm42607::SpiSlewFastest);
        pushReadModWrite(icm42607::IntfConfig0, 0,
                         icm42607::I2CDisable | icm42607::BigEndian | icm42607::FifoCountRecords |
                             icm42607::FifoCountBigEndian);
        pushWrite(icm42607::IntConfig, icm42607::Int2LatchedPushPullHigh);
        pushWrite(icm42607::IntSource0, 0);
        break;
    }
    hwOn[Accel] = hwOn[Gyro] = false;
    enqueueProgram(false, false, 0, 1);
}

// Data rates, full scales and power for both sensors, and the data-ready source on INT2: the gyroscope's when it is
// on, else the accelerometer's (ST); the shared one (ICM). The 200 us post-PWR_MGMT0 quiet window is armed via
// programTimer only on actual Off -> On transitions, never on ODR changes or power-off.
void SwitchMotion::enqueueProgram(bool accel, bool gyro, unsigned rateIndex, unsigned fifoWatermark)
{
    const Rate &r = info->rates[rateIndex];
    const bool any = accel || gyro;
    const bool needWakeDelay = (part->family != Family::ST) && ((!hwOn[Accel] && accel) || (!hwOn[Gyro] && gyro));
    hwOn[Accel] = accel;
    hwOn[Gyro] = gyro;
    switch (part->family) {
    case Family::ST: {
        uint8_t routeBits = 0;
        if (gyro) {
            routeBits = st::DrdyG;
        } else if (accel) {
            routeBits = st::DrdyXl;
        }
        if (!routeBits)
            pushWrite(st::Int2Ctrl, 0);
        pushWrite(st::Ctrl1Xl, accel ? static_cast<uint8_t>(static_cast<unsigned>(r.code) << 4 | st::Fs8g) : 0);
        pushWrite(st::Ctrl2G, gyro ? static_cast<uint8_t>(static_cast<unsigned>(r.code) << 4 | st::Fs2000dps) : 0);
        if (routeBits)
            pushWrite(st::Int2Ctrl, routeBits);
        break;
    }
    case Family::ICM40607:
        if (!any)
            pushWrite(icm40607::IntSource3, 0);
        pushWrite(icm40607::GyroConfig0, static_cast<uint8_t>(icm40607::Fs2000dps | r.code));
        pushWrite(icm40607::AccelConfig0, static_cast<uint8_t>(icm40607::Fs8g | r.code));
        pushWrite(icm40607::PwrMgmt0, static_cast<uint8_t>(icm40607::TempDisable | (gyro ? icm40607::GyroLowNoise : 0) |
                                                           (accel ? icm40607::AccelLowNoise : 0)));
        if (needWakeDelay)
            pushWaitUS(200);
        if (any)
            pushWrite(icm40607::IntSource3, icm40607::DataReady);
        break;
    case Family::ICM42607:
        if (!any || fifoOn || fifoWatermark > 1)
            pushWrite(icm42607::IntSource3, 0);
        pushWrite(icm42607::GyroConfig0, static_cast<uint8_t>(icm42607::Fs2000dps | r.code));
        pushWrite(icm42607::AccelConfig0, static_cast<uint8_t>(icm42607::Fs8g | r.code));
        pushWrite(icm42607::GyroConfig1, static_cast<uint8_t>(icm42607::GyroConfig1Upper | r.filter));
        pushWrite(icm42607::AccelConfig1, static_cast<uint8_t>(icm42607::AccelConfig1Upper | r.filter));
        pushWrite(icm42607::PwrMgmt0,
                  static_cast<uint8_t>((gyro ? icm42607::GyroLowNoise : 0) | (accel ? icm42607::AccelLowNoise : 0)));
        if (needWakeDelay)
            pushWaitUS(200);
        enqueueRoute(any, fifoWatermark);
        break;
    }
}

void SwitchMotion::enqueueRoute(bool any, unsigned fifoWatermark)
{
    seqRouteAny = any;
    if (any && fifoWatermark > 1 && !fifoOff) {
        seqTargetWatermark = fifoWatermark;
        pushSeq({SeqKind::FifoCheckMclk, icm42607::MclkRdy, 0, 0, 0});
        pushSeq({SeqKind::FifoCheckIntf, icm42607::IntfConfig0, 0, 0, 0});
        pushWrite(icm42607::FifoConfig1, icm42607::FifoBypass);
        pushWrite(icm42607::FifoConfig2, static_cast<uint8_t>(fifoWatermark & 0xff));
        pushWrite(icm42607::FifoConfig3, static_cast<uint8_t>((fifoWatermark >> 8) & 0x0f));
        pushWrite(icm42607::MaddrW, icm42607::FifoConfig5Mreg1);
        pushWrite(icm42607::MW, icm42607::FifoConfig5);
        pushWaitUS(10);
        pushWrite(icm42607::MaddrR, icm42607::FifoConfig5Mreg1);
        pushWaitUS(10);
        pushSeq({SeqKind::FifoCheckCfg5, icm42607::MR, 0, 0, 0});
        pushWaitUS(10);
        pushSeq({SeqKind::FifoEnable, 0, 0, 0, 0});
        return;
    }
    if (fifoOn)
        pushWrite(icm42607::FifoConfig1, icm42607::FifoBypass);
    fifoOn = false;
    watermark = 1;
    if (any)
        pushWrite(icm42607::IntSource3, icm42607::DrdyInt2);
}

void SwitchMotion::abortFifoAndFallback(const char *why)
{
    fifoFailed(why);
    seqHead = seqTail = 0;
    seqRmwWritePhase = false;
    if (fifoOn)
        pushWrite(icm42607::FifoConfig1, icm42607::FifoBypass);
    fifoOn = false;
    watermark = 1;
    if (seqRouteAny)
        pushWrite(icm42607::IntSource3, icm42607::DrdyInt2);
}

void SwitchMotion::startSeq(SeqDone done)
{
    seqDone = done;
    seqRmwWritePhase = false;
    asyncMode = AsyncMode::Seq;
    if (irq)
        irq->disable();
    pumpAsync();
}

void SwitchMotion::pumpAsync()
{
    if (inPump) {
        pumpAgain = true;
        return;
    }
    inPump = true;
    do {
        pumpAgain = false;
        stepAsync();
    } while (pumpAgain);
    inPump = false;
}

void SwitchMotion::stepAsync()
{
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE))
        return;

    bool xferDone = false;
    int xferStatus = 0;
    if (spiLock) {
        IOLockLock(spiLock);
        if (spiDone) {
            xferDone = true;
            xferStatus = spiStatus;
            spiDone = false;
        }
        IOLockUnlock(spiLock);
    }

    if (xferDone) {
        switch (asyncMode) {
        case AsyncMode::Seq:
            handleSeqSpiDone(xferStatus);
            return;
        case AsyncMode::Sample:
            handleSampleSpiDone(xferStatus);
            return;
        case AsyncMode::FifoDrain:
            handleFifoSpiDone(xferStatus);
            return;
        case AsyncMode::Idle:
            return;
        }
    }

    if (asyncMode == AsyncMode::Seq)
        advanceSeq();
}

void SwitchMotion::advanceSeq()
{
    if (busError) {
        seqHead = seqTail = 0;
        finishSeq();
        return;
    }
    while (seqHead < seqTail) {
        const SeqStep &s = seq[seqHead];
        switch (s.kind) {
        case SeqKind::Write:
            submitAsyncWrite(s.reg, s.val);
            return;
        case SeqKind::ReadModWrite:
            seqRmwWritePhase = false;
            submitAsyncRead(s.reg, 1);
            return;
        case SeqKind::WaitUS:
            ++seqHead;
            programTimer->setTimeoutUS(s.us);
            return;
        case SeqKind::FifoCheckMclk:
        case SeqKind::FifoCheckIntf:
        case SeqKind::FifoCheckCfg5:
            submitAsyncRead(s.reg, 1);
            return;
        case SeqKind::FifoEnable:
            ++seqHead;
            fifoOn = true;
            watermark = seqTargetWatermark;
            pushWrite(icm42607::FifoConfig1, 0);
            pushWrite(icm42607::IntSource3, icm42607::FifoThsInt2);
            break;
        }
    }
    finishSeq();
}

void SwitchMotion::handleSeqSpiDone(int status)
{
    if (status) {
        transferFailed(spiWriteOp ? "write" : "read", spiReg, status);
        seqHead = seqTail = 0;
        seqRmwWritePhase = false;
        finishSeq();
        return;
    }
    if (seqHead >= seqTail) {
        finishSeq();
        return;
    }
    const SeqStep s = seq[seqHead];
    switch (s.kind) {
    case SeqKind::Write:
        ++seqHead;
        break;
    case SeqKind::ReadModWrite:
        if (!seqRmwWritePhase) {
            seqRmwWritePhase = true;
            const uint8_t value = spiRxBuf[1];
            const uint8_t next = static_cast<uint8_t>((value & ~static_cast<unsigned>(s.clear)) | s.val);
            submitAsyncWrite(s.reg, next);
            return;
        }
        seqRmwWritePhase = false;
        ++seqHead;
        break;
    case SeqKind::FifoCheckMclk: {
        ++seqHead;
        const uint8_t value = spiRxBuf[1];
        if (!(value & icm42607::MclkReady)) {
            char why[96];
            snprintf(why, sizeof(why), "MCLK_RDY %#x with the sensors on: no MREG access", value);
            abortFifoAndFallback(why);
        }
        break;
    }
    case SeqKind::FifoCheckIntf: {
        ++seqHead;
        const uint8_t value = spiRxBuf[1];
        if ((value & (icm42607::FifoCountRecords | icm42607::FifoCountBigEndian)) !=
            (icm42607::FifoCountRecords | icm42607::FifoCountBigEndian)) {
            char why[96];
            snprintf(why, sizeof(why), "INTF_CONFIG0 %#x: not the record count format", value);
            abortFifoAndFallback(why);
        }
        break;
    }
    case SeqKind::FifoCheckCfg5: {
        ++seqHead;
        const uint8_t value = spiRxBuf[1];
        if (value != icm42607::FifoConfig5) {
            char why[96];
            snprintf(why, sizeof(why), "FIFO_CONFIG5 (MREG1) read back %#x after writing %#x", value,
                     icm42607::FifoConfig5);
            // Honor the 10 us MREG quiet time before touching FifoConfig1 / IntSource3.
            fifoFailed(why);
            seqHead = seqTail = 0;
            pushWaitUS(10);
            if (fifoOn)
                pushWrite(icm42607::FifoConfig1, icm42607::FifoBypass);
            fifoOn = false;
            watermark = 1;
            if (seqRouteAny)
                pushWrite(icm42607::IntSource3, icm42607::DrdyInt2);
        }
        break;
    }
    case SeqKind::WaitUS:
    case SeqKind::FifoEnable:
        break;
    }
    advanceSeq();
}

void SwitchMotion::finishSeq()
{
    const SeqDone done = seqDone;
    seqDone = SeqDone::None;
    seqHead = seqTail = 0;
    seqRmwWritePhase = false;
    asyncMode = AsyncMode::Idle;

    if (busError) {
        pendingLogProgram = pendingLogRoute = false;
        if (done == SeqDone::SuspendOff) {
            suspending = false;
            IOLockLock(spiLock);
            suspended = true;
            IOLockWakeup(spiLock, &spiInFlight, false);
            IOLockUnlock(spiLock);
            return;
        }
        giveUp();
        return;
    }

    switch (done) {
    case SeqDone::ApplyProgram:
        if (!converting) {
            converting = true;
            samples = empty = 0;
            fusion.restart();  // after sleep or the panel off, the console may lie any way up
            lastGyro = 0;
            switch_hid_forget_latest(motionHid);
            switch_check_after_ms(watchdog, kWatchdogMS);
        }
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
        if (pendingLogProgram) {
            pendingLogProgram = false;
            os_log(
                OS_LOG_DEFAULT,
                "SwitchMotion: %u mHz, accel %d (%u us), gyro %d (%u us), motion %u us, batch %u us, FIFO watermark %u",
                info->rates[rate].milliHz, on[Accel], pendingLogInterval[Accel], on[Gyro], pendingLogInterval[Gyro],
                pendingLogMotionUS, pendingLogBatch, watermark);
        }
#else
        pendingLogProgram = false;
#endif
        break;
    case SeqDone::ApplyRoute:
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
        if (pendingLogRoute) {
            pendingLogRoute = false;
            os_log(OS_LOG_DEFAULT, "SwitchMotion: batch %u us, FIFO watermark %u", pendingLogBatch, watermark);
        }
#else
        pendingLogRoute = false;
#endif
        break;
    case SeqDone::ApplyOff:
        break;
    case SeqDone::SuspendOff:
        suspending = false;
        IOLockLock(spiLock);
        suspended = true;
        IOLockWakeup(spiLock, &spiInFlight, false);
        IOLockUnlock(spiLock);
        return;
    case SeqDone::ResumeApply:
        apply();
        return;
    case SeqDone::ReenableIrq:
    case SeqDone::None:
        break;
    }
    finishAsyncIdle();
}

void SwitchMotion::finishAsyncIdle()
{
    asyncMode = AsyncMode::Idle;
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE))
        return;
    if (pendingGiveUpOff) {
        pendingGiveUpOff = false;
        if (!busError && !suspended && !suspending) {
            seqHead = seqTail = 0;
            enqueueProgram(false, false, 0, 1);
            startSeq(SeqDone::ApplyOff);
            return;
        }
    }
    if (suspending) {
        if (converting && !busError) {
            converting = false;
            on[Accel] = on[Gyro] = false;
            watchdog->cancelTimeout();
            irq->disable();
            seqHead = seqTail = 0;
            enqueueProgram(false, false, 0, 1);
            startSeq(SeqDone::SuspendOff);
            return;
        }
        on[Accel] = on[Gyro] = false;
        converting = false;
        suspending = false;
        IOLockLock(spiLock);
        suspended = true;
        IOLockWakeup(spiLock, &spiInFlight, false);
        IOLockUnlock(spiLock);
        return;
    }
    if (pendingApply) {
        const bool allow = pendingAllowStepDown;
        pendingApply = false;
        pendingAllowStepDown = false;
        apply(allow);
        return;
    }
    if (converting && !suspended && !broken)
        irq->enable();
}

// Work loop: the FIFO path stops for this boot with one line; the next route() leaves the part on data-ready.
void SwitchMotion::fifoFailed(const char *what)
{
    IOLog("SwitchMotion: %s FIFO batching off for this boot (%s); data-ready per sample as before\n", part->name, what);
    fifoOff = true;
}

// Work loop. A part that does not behave as expected on hardware that has not booted this driver before is not worth the
// boot: one log line (the caller's), the part stopped, motion off until the next boot. A lost interrupt still panics
// (tegra_gpio_check_delivery, TegraSPI).
void SwitchMotion::giveUp()
{
    broken = true;
    stepDownTimer->cancelTimeout();
    stepDownPending = false;
    programTimer->cancelTimeout();
    pendingApply = false;
    pendingLogProgram = pendingLogRoute = false;
    const bool wasConverting = converting;
    converting = false;
    on[Accel] = on[Gyro] = false;
    irq->disable();
    watchdog->cancelTimeout();
    bool transferActive = false;
    if (spiLock) {
        IOLockLock(spiLock);
        transferActive = spiInFlight || spiDone;
        IOLockUnlock(spiLock);
    }
    if (!transferActive) {
        seqHead = seqTail = 0;
        seqRmwWritePhase = false;
        seqDone = SeqDone::None;
        asyncMode = AsyncMode::Idle;
    } else if (asyncMode == AsyncMode::Seq) {
        seqHead = seqTail = 0;
        seqDone = SeqDone::None;
    }
    if (suspended) {
        pendingGiveUpOff = false;
        return;
    }
    if (suspending) {
        pendingGiveUpOff = false;
        if (asyncMode == AsyncMode::Idle)
            finishAsyncIdle();
        return;
    }
    if (wasConverting && !busError) {
        if (asyncMode == AsyncMode::Idle) {
            seqHead = seqTail = 0;
            enqueueProgram(false, false, 0, 1);
            startSeq(SeqDone::ApplyOff);
        } else {
            pendingGiveUpOff = true;
        }
    }
}

// Work loop: the clients' intervals (and the orientation detector, while the panel is lit) to a rate, sensors, routing
// and decimation. Step-ups and full-off take effect immediately; step-downs hold off for kStepDownHoldoffMS to absorb
// transient CoreMotion cadence toggles without SPI4 reconfigs.
void SwitchMotion::apply(bool allowStepDown)
{
    if (suspended || suspending || broken || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE))
        return;
    if (asyncMode != AsyncMode::Idle) {
        pendingApply = true;
        pendingAllowStepDown |= allowStepDown;
        return;
    }
    uint32_t interval[2];
    uint32_t channelBatch[2];
    for (unsigned s = 0; s < 2; ++s) {
        const uint64_t cfg = __atomic_load_n(&channelConfig[s], __ATOMIC_ACQUIRE);
        interval[s] = configInterval(cfg);
        channelBatch[s] = configBatch(cfg);
        stream[s] = interval[s] != 0;
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
        activeIntervalUS[s] = interval[s];
        activeBatchUS[s] = channelBatch[s];
#endif
    }
    const bool detector = (orientationHid != nullptr) && __atomic_load_n(&displayLit, __ATOMIC_ACQUIRE);
    if (detector != detecting) {
        // Starts afresh each time: a new filter, nothing announced, so the first stable orientation is announced.
        detecting = detector;
        memset(gravity, 0, sizeof(gravity));
        orientation = candidate = Unknown;
        candidateCount = still = detectorCount = 0;
        announced = false;
    }
    const uint32_t motionUS = configInterval(__atomic_load_n(&channelConfig[DeviceMotion], __ATOMIC_ACQUIRE));
#if SWITCH_MOTION_STATS
    activeIntervalUS[DeviceMotion] = motionUS;
#endif
    if ((motionUS != 0) != fusing) {
        fusing = motionUS != 0;
        fusion.restart();
        motionCount = 0;
        lastGyro = 0;
        switch_hid_forget_latest(motionHid);
    }
    const bool want[2] = {interval[Accel] != 0 || detector || fusing, interval[Gyro] != 0 || fusing};
    uint32_t need = detector ? kOrientationMilliHz : 0;
    for (const uint32_t us : interval) {
        const uint32_t milliHz = us ? static_cast<uint32_t>((1000000000ULL + us - 1) / us) : 0;
        if (milliHz > need)
            need = milliHz;
    }
    const uint32_t motionMilliHz =
        motionUS ? static_cast<uint32_t>(2 * ((1000000000ULL + motionUS - 1) / motionUS)) : 0;
    if (motionMilliHz > need)
        need = motionMilliHz;
    unsigned next = 0;
    while (next + 1 < 5 && info->rates[next].milliHz < need)
        ++next;
    // FIFO batching (file comment): the shortest batch interval among the sensors a client wants and the detector's.
    unsigned fifoWatermark = 1;
    uint32_t batch = 0;
    if (part->family == Family::ICM42607 && timedPosts && !fifoOff) {
        bool seen = detector;
        if (detector)
            batch = kOrientationBatchUS;
        for (unsigned s = 0; s < 2; ++s) {
            if (!interval[s])
                continue;
            const uint32_t b = channelBatch[s];
            if (!seen || b < batch)
                batch = b;
            seen = true;
        }
        if (fusing && (!seen || motionUS < batch))
            batch = motionUS;  // each report as soon as its samples are in
        fifoWatermark = watermarkFor(batch, static_cast<uint32_t>(1000000000ULL / info->rates[next].milliHz));
    }

    if (!want[Accel] && !want[Gyro]) {
        if (stepDownPending) {
            stepDownTimer->cancelTimeout();
            stepDownPending = false;
        }
        if (converting) {
            irq->disable();
            watchdog->cancelTimeout();
            converting = false;
            on[Accel] = on[Gyro] = false;
            seqHead = seqTail = 0;
            enqueueProgram(false, false, 0, 1);
            startSeq(SeqDone::ApplyOff);
#if (DEVELOPMENT || DEBUG) && defined(SWITCH_STATS_IO) && SWITCH_STATS_IO
            os_log(OS_LOG_DEFAULT, "SwitchMotion: off");
#endif
        } else {
            on[Accel] = on[Gyro] = false;
        }
        return;
    }
    const bool hardwareDiffers = !converting || next != rate || want[Accel] != on[Accel] || want[Gyro] != on[Gyro];
    const bool fifoDiffers = converting && part->family == Family::ICM42607 && fifoWatermark != watermark;
    const bool stepUp = !converting || next > rate || (want[Accel] && !on[Accel]) || (want[Gyro] && !on[Gyro]) ||
                        (part->family == Family::ICM42607 && fifoWatermark < watermark);
    bool startedSeq = false;
    if (!allowStepDown && !stepUp && (hardwareDiffers || fifoDiffers)) {
        if (!stepDownPending) {
            stepDownPending = true;
            stepDownTimer->setTimeoutMS(kStepDownHoldoffMS);
        }
    } else {
        if (stepDownPending) {
            stepDownTimer->cancelTimeout();
            stepDownPending = false;
        }
        if (hardwareDiffers) {
            const uint64_t now = mach_absolute_time();
            for (unsigned s = 0; s < 2; ++s) {
                if (want[s] && !on[s])
                    settle[s] = now + msToAbs(s == Accel ? info->accelSettleMS : info->gyroSettleMS);
            }
            on[Accel] = want[Accel];
            on[Gyro] = want[Gyro];
            rate = next;
            periodAbs = switch_abs_from_ns(1000000000000ULL / info->rates[rate].milliHz);
            pendingLogProgram = true;
            pendingLogBatch = batch;
            pendingLogInterval[Accel] = interval[Accel];
            pendingLogInterval[Gyro] = interval[Gyro];
            pendingLogMotionUS = motionUS;
            seqHead = seqTail = 0;
            enqueueProgram(want[Accel], want[Gyro], next, fifoWatermark);
            startedSeq = true;
        } else if (fifoDiffers) {
            // Only the batch interval changed: the FIFO again from empty (route), the sensors untouched.
            pendingLogRoute = true;
            pendingLogBatch = batch;
            seqHead = seqTail = 0;
            pushWrite(icm42607::IntSource3, 0);
            enqueueRoute(true, fifoWatermark);
            startedSeq = true;
        }
    }
    for (unsigned s = 0; s < 2; ++s) {
        const uint64_t perReport = static_cast<uint64_t>(info->rates[rate].milliHz) * interval[s] / 1000000000ULL;
        every[s] = perReport > 1 ? static_cast<unsigned>(perReport) : 1;
        count[s] = 0;
    }
    const uint32_t perDetector = info->rates[rate].milliHz / kOrientationMilliHz;
    detectorEvery = perDetector > 1 ? perDetector : 1;
    const uint64_t perMotion = static_cast<uint64_t>(info->rates[rate].milliHz) * motionUS / 1000000000ULL;
    motionEvery = perMotion > 1 ? static_cast<unsigned>(perMotion) : 1;
    motionCount = 0;
    periodUS = static_cast<uint32_t>(1000000000ULL / info->rates[rate].milliHz);
    if (startedSeq)
        startSeq(pendingLogProgram ? SeqDone::ApplyProgram : SeqDone::ApplyRoute);
}

// One trusted sample to its HID service (deviceReport has the frames). The boot's first accelerometer sample is logged
// once with its raw axes, so one look at the log settles the mount matrix's signs: lying face up, the device frame
// reads z near -1000 mg; held upright in handheld landscape, x near +1000 mg (the portrait panel's +X is the
// console's bottom).
void SwitchMotion::post(Sensor sensor, const int16_t raw[3], uint64_t now)
{
    if (now < settle[sensor])
        return;
    const SwitchMotionReport report = deviceReport(*info, sensor, raw);
    if (sensor == Accel && !firstLogged) {
        firstLogged = true;
        IOLog("SwitchMotion: %s first accelerometer sample: raw %d %d %d, device frame %d %d %d mg (face up: z near "
              "-1000; upright: x near +1000)\n",
              part->name, raw[0], raw[1], raw[2], report.x / 1000, report.y / 1000, report.z / 1000);
    }
    if (fusing)
        fuse(sensor, report, now);
    if (sensor == Accel && detecting && ++detectorCount >= detectorEvery) {
        detectorCount = 0;
        const int32_t vector[3] = {report.x, report.y, report.z};
        detectOrientation(vector);
    }
    if (!stream[sensor] || ++count[sensor] < every[sensor])
        return;
    count[sensor] = 0;
    statsPosted(sensor);
    if (timedPosts) {
        if (now <= lastPosted[sensor])
            now = lastPosted[sensor] + 1;
        lastPosted[sensor] = now;
        (void)switch_hid_post_at(hid[sensor], &report, sizeof(report), now);
    } else {
        (void)switch_hid_post(hid[sensor], &report, sizeof(report));
    }
}

// Work loop: one trusted sample into the filter; every motionEvery gyroscope samples, one device motion report with the
// last one's time. Nothing leaves before the first accelerometer sample has seeded the attitude.
void SwitchMotion::fuse(Sensor sensor, const SwitchMotionReport &report, uint64_t now)
{
    const int32_t sample[3] = {report.x, report.y, report.z};
    if (sensor == Accel) {
        fusion.addAccel(sample);
        return;
    }
    const uint64_t gapUS = (lastGyro && now > lastGyro) ? switch_abs_to_us(now - lastGyro) : 0;
    lastGyro = now;
    fusion.addGyro(sample, switchGyroGapMicros(gapUS, periodUS));
    if (++motionCount < motionEvery)
        return;
    motionCount = 0;
    if (!fusion.seeded)
        return;
    SwitchDeviceMotionReport motion = {1, {}};
    switchDeviceMotionPayload(fusion, sample, motion.payload, sizeof(motion.payload));
    if (now <= lastMotion)
        now = lastMotion + 1;
    lastMotion = now;
    statsPosted(DeviceMotion);
    if (timedPosts) {
        (void)switch_hid_post_at(motionHid, &motion, sizeof(motion), now);
    } else {
        (void)switch_hid_post(motionHid, &motion, sizeof(motion));
    }
}

// The AOP's device orientation from the gravity vector (micro-g, device frame; kOrientationMilliHz samples), with the
// tilt and hysteresis margins Apple's documentation describes: face up/down within 25 degrees of flat (leaving it past
// 35), portrait against landscape 10 degrees past the diagonal, nothing while the device is accelerating, and 0.4 s of
// agreement. A new orientation is announced at once; an unchanged one again once the console is still after it moved
// (kOrientationMovingMicroG), since a client hears only events sent after it started listening (file comment). The
// first sample after the detector starts (boot, panel on) seeds the filter and is announced as it is, as an AOP knows
// its orientation from the first second: backboardd asks LastOrientation at its start, and an unknown one made it
// lay the interface out in portrait and back for several seconds.
void SwitchMotion::detectOrientation(const int32_t accel[3])
{
    const bool first =
        orientation == Unknown && candidate == Unknown && (gravity[0] == 0) && (gravity[1] == 0) && (gravity[2] == 0);
    if (first) {
        for (unsigned i = 0; i < 3; ++i)
            gravity[i] = accel[i];
    }
    int64_t moved = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const int64_t d = static_cast<int64_t>(accel[i]) - gravity[i];
        moved += d * d;
        gravity[i] += (accel[i] - gravity[i]) / 4;
    }
    if (moved > kOrientationMovingMicroG * kOrientationMovingMicroG) {
        still = 0;
        announced = false;
    } else if (still < kOrientationStable) {
        ++still;
    }
    const int64_t x2 = static_cast<int64_t>(gravity[0]) * gravity[0];
    const int64_t y2 = static_cast<int64_t>(gravity[1]) * gravity[1];
    const int64_t z2 = static_cast<int64_t>(gravity[2]) * gravity[2];
    const int64_t n2 = x2 + y2 + z2;
    if (n2 < 562500000000LL || n2 > 1562500000000LL)
        return;  // |g| outside 0.75 .. 1.25 g
    const bool face = orientation == FaceUp || orientation == FaceDown;
    const bool upright = orientation >= Portrait && orientation <= LandscapeRight;
    uint8_t next = orientation;
    if (z2 * 1000 > n2 * (face ? 671 : 821)) {  // cos^2 35 / cos^2 25
        next = gravity[2] < 0 ? FaceUp : FaceDown;
    } else if (y2 * 100 > x2 * 204) {  // tan^2 55
        next = gravity[1] < 0 ? Portrait : PortraitUpsideDown;
    } else if (x2 * 100 > y2 * 204) {
        next = gravity[0] > 0 ? LandscapeRight : LandscapeLeft;
    } else if (!upright) {
        if (x2 > y2) {
            next = gravity[0] > 0 ? LandscapeRight : LandscapeLeft;
        } else {
            next = gravity[1] < 0 ? Portrait : PortraitUpsideDown;
        }
    }
    if (kOrientationPolicy == OrientationPolicy::LandscapeOnly && (next == Portrait || next == PortraitUpsideDown)) {
        next = orientation;
    }
    if (next == orientation) {
        candidateCount = 0;
        if (orientation != Unknown && !announced && still >= kOrientationStable)
            announce(orientation);
        return;
    }
    if (next != candidate) {
        candidate = next;
        candidateCount = 0;
    }
    if (++candidateCount < kOrientationStable && (!first || next == Unknown))
        return;
    candidateCount = 0;
#if DEVELOPMENT || DEBUG
    static const char *const names[] = {
        "unknown", "portrait", "portrait upside down", "landscape left", "landscape right", "face up", "face down"};
    // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound): both hold one of the seven orientations
    os_log(OS_LOG_DEFAULT, "SwitchMotion: orientation %s (%u), was %s", names[next], next, names[orientation]);
#endif
    orientation = next;
    announce(next);
}

// Work loop: one report, one kIOHIDEventTypeOrientation event with its sample time (SwitchHID.h). The other set is used
// next only once IOHIDFamily took this report (IOHIDDevice refuses reports, kIOReturnNotReady, until it is ready for
// input reports): the set a report uses must read all 0 in the device's element state, which the last report taken
// left so.
// The last announcement for switch_motion_last_orientation: orientation in the top byte, the stamp's low 56 bits (the
// 19.2 MHz timebase needs a century to fill them).
static uint64_t gLastOrientation;

void SwitchMotion::announce(uint8_t which)
{
    uint64_t stamp = mach_absolute_time();
    if (stamp <= orientationStamp)
        stamp = orientationStamp + 1;
    orientationStamp = stamp;
    __atomic_store_n(&gLastOrientation, static_cast<uint64_t>(which) << 56 | (stamp & ((1ULL << 56) - 1)),
                     __ATOMIC_RELEASE);
    SwitchOrientationReport report = {1, {0, 0}, stamp};
    report.orientation[orientationSet] = static_cast<uint8_t>(1u << which);
    const IOReturn taken = timedOrientation ? switch_hid_post_at(orientationHid, &report, sizeof(report), stamp)
                                            : switch_hid_post(orientationHid, &report, sizeof(report));
    if (taken == kIOReturnSuccess)
        orientationSet ^= 1;
    announced = true;
}

// Work loop, PX2 masked while async SPI is in flight: status and data, which releases the latched data-ready.
void SwitchMotion::sample()
{
    uint64_t now = __atomic_load_n(&irqStamp, __ATOMIC_ACQUIRE);
    if (!now)
        now = mach_absolute_time();
    if (fifoOn) {
        drainFifo(now);
        return;
    }
    sampleNow = now;
    sampleStep = 0;
    asyncMode = AsyncMode::Sample;
    switch (part->family) {
    case Family::ST:
        submitAsyncRead(st::Status, st::kBurst);
        break;
    case Family::ICM40607:
        submitAsyncRead(icm40607::AccelData, icm40607::kBurst);
        break;
    case Family::ICM42607:
        // TDK inv_imu_get_data_from_registers: INT_STATUS_DRDY first (the read clears it and drops INT2), then data.
        submitAsyncRead(icm42607::IntStatusDrdy, 1);
        break;
    }
}

void SwitchMotion::handleSampleSpiDone(int status)
{
    if (status) {
        transferFailed("read", spiReg, status);
        asyncMode = AsyncMode::Idle;
        giveUp();
        return;
    }
    int16_t accel[3] = {};
    int16_t gyro[3] = {};
    bool fresh[2] = {};
    switch (part->family) {
    case Family::ST:
        decodeST(spiRxBuf + 1, accel, gyro, fresh);
        break;
    case Family::ICM40607:
        decodeICM(spiRxBuf + 1, (spiRxBuf[1 + 14] & icm40607::DataReady) != 0, accel, gyro, fresh);
        break;
    case Family::ICM42607:
        if (sampleStep == 0) {
            sampleStatus = spiRxBuf[1];
            sampleStep = 1;
            submitAsyncRead(icm42607::AccelData, icm42607::kBurst);
            return;
        }
        decodeICM(spiRxBuf + 1, (sampleStatus & icm42607::DataReady) != 0, accel, gyro, fresh);
        break;
    }
    fresh[Accel] = fresh[Accel] && on[Accel];
    fresh[Gyro] = fresh[Gyro] && on[Gyro];
    if (!fresh[Accel] && !fresh[Gyro]) {
        statsEmpty();
        if (++empty > kStuckLimit) {
            char state[256];
            tegra_gpio_describe(TEGRA_GPIO_IMU_INT, state, sizeof(state));
            IOLog("SwitchMotion: off: %s data-ready (PX2) fired %u times in a row with no new data: %s\n", part->name,
                  empty, state);
            asyncMode = AsyncMode::Idle;
            giveUp();
            return;
        }
        statsInterrupt();
        finishAsyncIdle();
        return;
    }
    empty = 0;
    ++samples;
    // The accelerometer first: device motion fuses each gyroscope sample with its own record's acceleration.
    if (fresh[Accel])
        post(Accel, accel, sampleNow);
    if (fresh[Gyro])
        post(Gyro, gyro, sampleNow);
    statsInterrupt();
    finishAsyncIdle();
}

// Work loop, PX2 masked while async SPI is in flight, FIFO batching: INT_STATUS through FIFO_COUNTL in one burst
// (the read clears FIFO_THS, which drops INT2), then the records in whole-record FIFO_DATA bursts, each sample posted
// with its own time.
void SwitchMotion::drainFifo(uint64_t now)
{
    fifoNow = now;
    fifoTotal = fifoDone = fifoChunk = fifoTaken = 0;
    fifoFirstHeader = 0;
    fifoReadingData = false;
    asyncMode = AsyncMode::FifoDrain;
    submitAsyncRead(icm42607::IntStatus, 5);
}

void SwitchMotion::handleFifoSpiDone(int status)
{
    if (status) {
        transferFailed("read", spiReg, status);
        asyncMode = AsyncMode::Idle;
        giveUp();
        return;
    }
    char why[96];
    if (!fifoReadingData) {
        const uint8_t *st = spiRxBuf + 1;
        fifoReadTime = mach_absolute_time();
        const unsigned n = static_cast<unsigned>(st[3]) << 8 | st[4];
        if (n > icm42607::kFifoRecords) {
            snprintf(why, sizeof(why), "FIFO count %u past its %u records (INT_STATUS %#x)", n, icm42607::kFifoRecords,
                     st[0]);
            fifoFailed(why);
            seqHead = seqTail = 0;
            pushWrite(icm42607::IntSource3, 0);
            enqueueRoute(true, 1);
            startSeq(SeqDone::ReenableIrq);
            return;
        }
        if (st[0] & icm42607::FifoFull) {
#if SWITCH_MOTION_STATS
            ++overflows;
#endif
            if (!overflowLogged) {
                overflowLogged = true;
                IOLog("SwitchMotion: %s FIFO full (%u records, watermark %u): drained late, its oldest records lost\n",
                      part->name, n, watermark);
            }
        }
        if (!n) {
            statsEmpty();
            if (++empty > kStuckLimit) {
                char state[256];
                tegra_gpio_describe(TEGRA_GPIO_IMU_INT, state, sizeof(state));
                IOLog("SwitchMotion: off: %s FIFO threshold (PX2) fired %u times in a row with the FIFO empty: %s\n",
                      part->name, empty, state);
                asyncMode = AsyncMode::Idle;
                giveUp();
                return;
            }
            statsInterrupt();
            finishAsyncIdle();
            return;
        }
        fifoNewest =
            n >= watermark ? fifoNow + static_cast<uint64_t>(n - watermark) * periodAbs : fifoReadTime - periodAbs / 2;
        if (fifoNewest > fifoReadTime)
            fifoNewest = fifoReadTime;
        fifoTotal = n;
        fifoDone = 0;
        fifoTaken = 0;
        fifoReadingData = true;
        fifoChunk = n < icm42607::kFifoRecordsPerRead ? n : icm42607::kFifoRecordsPerRead;
        submitAsyncRead(icm42607::FifoData, fifoChunk * icm42607::kFifoRecord);
        return;
    }

    const uint8_t *b = spiRxBuf + 1;
    bool sawEmptyMarker = false;
    for (unsigned i = 0; i < fifoChunk; ++i) {
        const uint8_t *record = b + i * icm42607::kFifoRecord;
        int16_t accel[3];
        int16_t gyro[3];
        bool fresh[2];
        if (!fifoTaken)
            fifoFirstHeader = record[0];
        if (!decodeFifoRecord(record, accel, gyro, fresh)) {
            if (record[0] == icm42607::FifoHeaderMsg) {
                sawEmptyMarker = true;
                break;
            }
            snprintf(why, sizeof(why), "FIFO record header %#x, not a 16-byte record", record[0]);
            fifoFailed(why);
            seqHead = seqTail = 0;
            pushWrite(icm42607::IntSource3, 0);
            enqueueRoute(true, 1);
            startSeq(SeqDone::ReenableIrq);
            return;
        }
        const uint64_t at = fifoNewest - static_cast<uint64_t>(fifoTotal - 1 - (fifoDone + i)) * periodAbs;
        ++fifoTaken;
        if (fresh[Accel] && on[Accel])
            post(Accel, accel, at);
        if (fresh[Gyro] && on[Gyro])
            post(Gyro, gyro, at);
    }
    fifoDone += fifoChunk;
    if (!sawEmptyMarker && fifoDone < fifoTotal) {
        fifoChunk =
            fifoTotal - fifoDone < icm42607::kFifoRecordsPerRead ? fifoTotal - fifoDone : icm42607::kFifoRecordsPerRead;
        submitAsyncRead(icm42607::FifoData, fifoChunk * icm42607::kFifoRecord);
        return;
    }
    if (!fifoTaken) {
        statsEmpty();
        if (++empty > kStuckLimit) {
            char state[256];
            tegra_gpio_describe(TEGRA_GPIO_IMU_INT, state, sizeof(state));
            IOLog("SwitchMotion: off: %s FIFO threshold (PX2) fired %u times in a row with the FIFO empty: %s\n",
                  part->name, empty, state);
            asyncMode = AsyncMode::Idle;
            giveUp();
            return;
        }
        statsInterrupt();
        finishAsyncIdle();
        return;
    }
    if (!fifoLogged) {
        fifoLogged = true;
        IOLog("SwitchMotion: %s FIFO batching on: watermark %u at %u mHz, first drain %u of %u records (header %#x)\n",
              part->name, watermark, info->rates[rate].milliHz, fifoTaken, fifoTotal, fifoFirstHeader);
    }
    empty = 0;
    ++samples;
#if SWITCH_MOTION_STATS
    ++drains;
    records += fifoTaken;
#endif
    statsInterrupt();
    finishAsyncIdle();
}

// Primary IRQ context: stamp PX2 before work loop scheduling jitter; PX2 stays masked until async sample completes.
bool SwitchMotion::interruptFilter(OSObject *owner, IOFilterInterruptEventSource *)
{
    auto *self = static_cast<SwitchMotion *>(owner);
    __atomic_store_n(&self->irqStamp, mach_absolute_time(), __ATOMIC_RELEASE);
    return true;
}

void SwitchMotion::interruptOccurred(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchMotion, owner);
    if (!self || !self->converting || self->asyncMode != AsyncMode::Idle ||
        __atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE)) {
        return;
    }
    self->irq->disable();
    self->sample();
}

#if SWITCH_MOTION_STATS
// The 10 s line, from the interrupt action that just ran: a window restarts after 2 s without one (converting stopped).
void SwitchMotion::statsInterrupt()
{
    const SwitchMotionState state = {
        info->rates[rate].milliHz,
        {on[Accel], on[Gyro]},
        {activeIntervalUS[Accel], activeIntervalUS[Gyro]},
        {activeBatchUS[Accel], activeBatchUS[Gyro]},
        detecting,
        __atomic_load_n(&displayLit, __ATOMIC_RELAXED),
        fifoOn,
        watermark,
        drains,
        records,
        overflows,
        activeIntervalUS[DeviceMotion],
    };
    const uint64_t now = mach_absolute_time();
    if (!switchMotionInterrupt(stats, now, msToAbs(10000), msToAbs(2000), state))
        return;
    char line[400];
    switchMotionLine(line, sizeof(line), stats, state, (now - stats.start) / msToAbs(1));
    os_log(OS_LOG_DEFAULT, "SwitchMotion stats: %s", line);
    switchMotionRestart(stats, now, state);
}
#endif

void SwitchMotion::kicked(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *self = OSDynamicCast(SwitchMotion, owner);
    if (!self || __atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE))
        return;
    if (__atomic_exchange_n(&self->configDirty, false, __ATOMIC_ACQ_REL))
        self->pendingApply = true;
    bool hasSpiDone = false;
    if (self->spiLock) {
        IOLockLock(self->spiLock);
        hasSpiDone = self->spiDone;
        IOLockUnlock(self->spiLock);
    }
    if (hasSpiDone) {
        self->pumpAsync();
        return;
    }
    if (self->asyncMode == AsyncMode::Idle) {
        self->pendingApply = false;
        self->apply();
    }
}

void SwitchMotion::stepDownFired(OSObject *owner, IOTimerEventSource *)
{
    if (auto *self = OSDynamicCast(SwitchMotion, owner)) {
        self->stepDownPending = false;
        self->apply(true);
    }
}

void SwitchMotion::programTimerFired(OSObject *owner, IOTimerEventSource *)
{
    if (auto *self = OSDynamicCast(SwitchMotion, owner))
        self->pumpAsync();
}

// Armed only while converting. No sample in a whole period: either the latched line is high and its interrupt never
// reached us (tegra_gpio_check_delivery panics and says where it stopped), or the part stopped producing data-ready.
void SwitchMotion::watchdogFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = OSDynamicCast(SwitchMotion, owner);
    if (!self || !self->converting || __atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE))
        return;
    if (!self->samples) {
        tegra_gpio_check_delivery(TEGRA_GPIO_IMU_INT, "SwitchMotion");
        const uint32_t milliHz = self->info->rates[self->rate].milliHz;
        IOLog("SwitchMotion: off: %s raised no data-ready on PX2 in %u ms at %u.%u Hz (accel %d, gyro %d): INT2 not "
              "wired or the part stopped\n",
              self->part->name, kWatchdogMS, milliHz / 1000, milliHz % 1000 / 100, static_cast<int>(self->on[Accel]),
              static_cast<int>(self->on[Gyro]));
        self->giveUp();
        return;
    }
    self->samples = 0;
#if DEVELOPMENT || DEBUG
    switch_check_after_ms(sender, kWatchdogMS);
#else
    (void)sender;
#endif
}

// IOHIDEventDriver's thread, possibly holding its work loop gate (SwitchHID.h): store and kick, never wait.
void SwitchMotion::featureReceived(void *context, const uint8_t *report, size_t length)
{
    const auto *channel = static_cast<Channel *>(context);
    if (!channel || !channel->owner || __atomic_load_n(&channel->owner->stopped, __ATOMIC_ACQUIRE) || length < 8)
        return;
    // Report Interval and Report Latency (BatchInterval) end the report (after the ID, if any): SwitchHIDDevice.cpp.
    const uint8_t *value = report + length - 8;
    const uint32_t interval = static_cast<uint32_t>(value[0]) | static_cast<uint32_t>(value[1]) << 8 |
                              static_cast<uint32_t>(value[2]) << 16 | static_cast<uint32_t>(value[3]) << 24;
    const uint32_t batch = static_cast<uint32_t>(value[4]) | static_cast<uint32_t>(value[5]) << 8 |
                           static_cast<uint32_t>(value[6]) << 16 | static_cast<uint32_t>(value[7]) << 24;
    __atomic_store_n(&channel->owner->channelConfig[channel->sensor], packConfig(interval, batch), __ATOMIC_RELEASE);
    __atomic_store_n(&channel->owner->configDirty, true, __ATOMIC_RELEASE);
    channel->owner->kick->interruptOccurred(nullptr, nullptr, 0);
}

bool SwitchMotion::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    const int err = tegra_spi_init(kBus);
    if (err)
        panic("SwitchMotion: SPI4 init failed (%d)", err);
    if (!identify() || !reset())
        return false;
    configurePart();
    if (busError)
        return false;

    IOService *nub = tegra_gpio_interrupt_nub(TEGRA_GPIO_IMU_INT, TEGRA_GPIO_LEVEL_HIGH);
    if (!nub) {
        char state[256];
        tegra_gpio_describe(TEGRA_GPIO_IMU_INT, state, sizeof(state));
        panic("SwitchMotion: no interrupt nub for the IMU data-ready line (PX2): %s", state);
    }
    loop = IOWorkLoop::workLoop();
    spiLock = IOLockAlloc();
    irq = IOFilterInterruptEventSource::filterInterruptEventSource(this, &SwitchMotion::interruptOccurred,
                                                                   &SwitchMotion::interruptFilter, nub, 0);
    kick = IOInterruptEventSource::interruptEventSource(this, &SwitchMotion::kicked, nullptr, 0);
    stepDownTimer = IOTimerEventSource::timerEventSource(this, &SwitchMotion::stepDownFired);
    programTimer = IOTimerEventSource::timerEventSource(this, &SwitchMotion::programTimerFired);
    watchdog = IOTimerEventSource::timerEventSource(this, &SwitchMotion::watchdogFired);
    if (!loop || !spiLock || !irq || !kick || !stepDownTimer || !programTimer || !watchdog ||
        loop->addEventSource(irq) != kIOReturnSuccess || loop->addEventSource(kick) != kIOReturnSuccess ||
        loop->addEventSource(stepDownTimer) != kIOReturnSuccess ||
        loop->addEventSource(programTimer) != kIOReturnSuccess || loop->addEventSource(watchdog) != kIOReturnSuccess) {
        panic("SwitchMotion: work loop setup failed");
    }
    irq->disable();  // enabled while converting
    kick->enable();

    const Sensor sensors[] = {Accel, Gyro};
    for (const Sensor s : sensors) {
        channels[s] = {this, s};
        hid[s] = switch_hid_create(s == Accel ? kSwitchHIDAccelerometer : kSwitchHIDGyro, loop,
                                   &SwitchMotion::featureReceived, &channels[s]);
    }
    channels[DeviceMotion] = {this, DeviceMotion};
    motionHid =
        switch_hid_create(kSwitchHIDDeviceMotion, loop, &SwitchMotion::featureReceived, &channels[DeviceMotion]);
    if (kOrientationPolicy != OrientationPolicy::Off) {
        orientationHid = switch_hid_create(kSwitchHIDOrientation, loop);
        timedOrientation = switch_hid_supports_timestamps(orientationHid);
    }
    __atomic_store_n(&displayLit, switch_display_is_on(), __ATOMIC_RELEASE);
    // FIFO batching needs every sample's own time on its HID report (SwitchHID.h switch_hid_post_at).
    timedPosts = switch_hid_supports_timestamps(hid[Accel]) && switch_hid_supports_timestamps(hid[Gyro]) &&
                 switch_hid_supports_timestamps(motionHid);
    if (part->family == Family::ICM42607 && !timedPosts) {
        IOLog("SwitchMotion: %s FIFO batching off: HID reports cannot carry sample times here (SwitchHID); data-ready "
              "per sample as before\n",
              part->name);
    }
    setProperty("IMU", part->name);
    registerService();
    kick->interruptOccurred(nullptr, nullptr, 0);  // the orientation detector, with the panel lit
    IOLog("SwitchMotion: started (%s on SPI4, data-ready on PX2)\n", part->name);
    return true;
}

void SwitchMotion::teardown()
{
    SwitchMotion *expected = this;
    __atomic_compare_exchange_n(&gMotion, &expected, static_cast<SwitchMotion *>(nullptr), false, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
    __atomic_store_n(&stopped, true, __ATOMIC_RELEASE);
    // Clear HID feature handlers before tearing down channels[] so no in-flight callback can touch `this`.
    for (IOService *&h : hid) {
        if (h) {
            switch_hid_set_feature_handler(h, nullptr, nullptr);
            h = nullptr;
        }
    }
    if (motionHid) {
        switch_hid_set_feature_handler(motionHid, nullptr, nullptr);
        motionHid = nullptr;
    }
    if (loop) {
        loop->runAction(
            [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto *self = static_cast<SwitchMotion *>(owner);
                if (self->tornDown)
                    return kIOReturnSuccess;
                self->tornDown = true;
                self->converting = false;
                self->on[Accel] = self->on[Gyro] = false;
                if (self->stepDownTimer) {
                    self->stepDownTimer->cancelTimeout();
                    self->stepDownTimer->disable();
                }
                if (self->programTimer) {
                    self->programTimer->cancelTimeout();
                    self->programTimer->disable();
                }
                if (self->watchdog) {
                    self->watchdog->cancelTimeout();
                    self->watchdog->disable();
                }
                if (self->irq)
                    self->irq->disable();
                if (self->kick)
                    self->kick->disable();
                return kIOReturnSuccess;
            },
            this);
    }
    if (spiLock) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
        IOLockLock(spiLock);
        while (spiInFlight) {
            if (IOLockSleepDeadline(spiLock, &spiInFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
                break;
        }
        IOLockUnlock(spiLock);
    }
    if (loop && !sourcesRemoved) {
        sourcesRemoved = true;
        if (irq)
            loop->removeEventSource(irq);
        if (kick)
            loop->removeEventSource(kick);
        if (stepDownTimer)
            loop->removeEventSource(stepDownTimer);
        if (programTimer)
            loop->removeEventSource(programTimer);
        if (watchdog)
            loop->removeEventSource(watchdog);
    }
}

void SwitchMotion::stop(IOService *provider)
{
    teardown();
    IOService::stop(provider);
}

void SwitchMotion::free()
{
    teardown();
    if (spiLock) {
        IOLockFree(spiLock);
        spiLock = nullptr;
    }
    OSSafeReleaseNULL(irq);
    OSSafeReleaseNULL(kick);
    OSSafeReleaseNULL(stepDownTimer);
    OSSafeReleaseNULL(programTimer);
    OSSafeReleaseNULL(watchdog);
    OSSafeReleaseNULL(loop);
    IOService::free();
}

// System sleep (SwitchMotion.h): the part off, no interrupt and no watchdog, then the SPI clock off. The clients'
// intervals are kept, so resume converts again exactly as before.
void SwitchMotion::suspend()
{
    if (!loop || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE))
        return;
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchMotion *>(owner);
            if (self->suspended)
                return kIOReturnSuccess;
            self->stepDownTimer->cancelTimeout();
            self->stepDownPending = false;
            self->pendingApply = false;
            self->watchdog->cancelTimeout();
            self->irq->disable();
            self->suspending = true;
            if (self->asyncMode == AsyncMode::Idle) {
                if (self->converting && !self->busError) {
                    self->converting = false;
                    self->on[Accel] = self->on[Gyro] = false;
                    self->seqHead = self->seqTail = 0;
                    self->enqueueProgram(false, false, 0, 1);
                    self->startSeq(SeqDone::SuspendOff);
                } else {
                    self->converting = false;
                    self->on[Accel] = self->on[Gyro] = false;
                    self->suspending = false;
                    if (self->spiLock) {
                        IOLockLock(self->spiLock);
                        self->suspended = true;
                        IOLockUnlock(self->spiLock);
                    } else {
                        self->suspended = true;
                    }
                }
            }
            return kIOReturnSuccess;
        },
        this);
    if (spiLock) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
        IOLockLock(spiLock);
        while (!suspended || spiInFlight) {
            if (IOLockSleepDeadline(spiLock, &spiInFlight, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
                break;
        }
        suspended = true;
        IOLockUnlock(spiLock);
    }
    tegra_spi_suspend(kBus);
}

void SwitchMotion::resume()
{
    if (!loop || __atomic_load_n(&stopped, __ATOMIC_ACQUIRE))
        return;
    tegra_spi_resume(kBus);
    loop->runAction(
        [](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto *self = static_cast<SwitchMotion *>(owner);
            if (!self->suspended)
                return kIOReturnSuccess;
            self->suspended = false;
            if (self->broken || __atomic_load_n(&self->stopped, __ATOMIC_ACQUIRE))
                return kIOReturnSuccess;
            self->seqHead = self->seqTail = 0;
            self->enqueueConfigurePart();  // the part stays powered through SC7; this only restates the pin setup
            self->startSeq(SeqDone::ResumeApply);
            return kIOReturnSuccess;
        },
        this);
}

// SwitchBacklight's thread (switch_motion_display_power): store and kick, never wait.
void SwitchMotion::displayPower(bool lit)
{
    if (__atomic_load_n(&stopped, __ATOMIC_ACQUIRE) || !kick)
        return;
    __atomic_store_n(&displayLit, lit, __ATOMIC_RELEASE);
    __atomic_store_n(&configDirty, true, __ATOMIC_RELEASE);
    kick->interruptOccurred(nullptr, nullptr, 0);
}

extern "C" int switch_motion_start(void)
{
    if (__atomic_load_n(&gMotion, __ATOMIC_ACQUIRE))
        return 0;
    IOService *resources = IOService::getResourceService();
    SwitchMotion *candidate = OSTypeAlloc(SwitchMotion);
    if (!resources || !candidate || !candidate->init() || !candidate->attach(resources)) {
        panic("SwitchMotion: attach failed");
    }
    if (!candidate->start(resources)) {  // no IMU, no reset or a failed transfer: logged, motion stays off
        candidate->detach(resources);
        candidate->release();
        return 1;
    }
    __atomic_store_n(&gMotion, candidate, __ATOMIC_RELEASE);
    candidate->release();  // the attachment keeps it
    switch_motion_totals_register();
    return 0;
}

#if DEVELOPMENT || DEBUG
extern "C" void switch_motion_totals(uint64_t *reports, uint32_t *gyroIntervalUS)
{
    *reports = 0;
    *gyroIntervalUS = 0;
    if (const SwitchMotion *motion = __atomic_load_n(&gMotion, __ATOMIC_ACQUIRE))
        motion->totals(reports, gyroIntervalUS);
}
#endif

extern "C" void switch_motion_suspend(void)
{
    if (SwitchMotion *motion = __atomic_load_n(&gMotion, __ATOMIC_ACQUIRE))
        motion->suspend();
}

extern "C" void switch_motion_resume(void)
{
    if (SwitchMotion *motion = __atomic_load_n(&gMotion, __ATOMIC_ACQUIRE))
        motion->resume();
}

extern "C" void switch_motion_display_power(bool on)
{
    if (SwitchMotion *motion = __atomic_load_n(&gMotion, __ATOMIC_ACQUIRE))
        motion->displayPower(on);
}

extern "C" void switch_motion_last_orientation(uint8_t *orientation, uint64_t *stamp)
{
    const uint64_t last = __atomic_load_n(&gLastOrientation, __ATOMIC_ACQUIRE);
    *orientation = (uint8_t)(last >> 56);
    *stamp = last & ((1ULL << 56) - 1);
}
