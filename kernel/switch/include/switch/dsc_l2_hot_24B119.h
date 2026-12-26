// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdint.h>

// Profiled unslid hot RX VAs in 24B119's main dyld shared cache (96 MiB RX L2-2M soft budget covers ~95-98% of UI
// execution, vs ~60% for sequential lowest-VA wiring which cuts off at 0x188000000 before libobjcMsgSend, SwiftUI,
// AttributeGraph, libdispatch, libsystem_kernel, and the 128 MiB stub islands).
static const uint64_t switch_dsc_l2_hot_24B119_rx[] = {
    UINT64_C(0x180400000), /* libobjc, libdyld, libsystem_pthread, libsystem_malloc */
    UINT64_C(0x187e00000), /* 0x188M stub island, ImageIO, libsystem_c */
    UINT64_C(0x184200000), /* CoreGraphics, QuartzCore */
    UINT64_C(0x23c800000), /* libsystem_kernel */
    UINT64_C(0x23fe00000), /* 0x240M stub island */
    UINT64_C(0x188000000), /* libobjcMsgSend */
    UINT64_C(0x181c00000), /* libswiftCore, libswift_Concurrency */
    UINT64_C(0x180600000), /* CoreFoundation */
    UINT64_C(0x18fe00000), /* 0x190M stub island, BaseBoard, BoardServices */
    UINT64_C(0x188400000), /* SwiftUICore */
    UINT64_C(0x180a00000), /* CoreFoundation, Foundation */
    UINT64_C(0x184600000), /* QuartzCore, UIKitCore */
    UINT64_C(0x18a800000), /* AttributeGraph, SwiftUI */
    UINT64_C(0x1afe00000), /* 0x1b0M stub island */
    UINT64_C(0x190000000), /* libobjcMsgSend1 */
    UINT64_C(0x184400000), /* QuartzCore */
    UINT64_C(0x1af200000), /* libdispatch */
    UINT64_C(0x184800000), /* UIKitCore */
    UINT64_C(0x2cf000000), /* libsystem/runtime cluster */
    UINT64_C(0x18fc00000), /* libicucore, libswiftDispatch */
    UINT64_C(0x228000000), /* libobjcMsgSend16, ControlCenterUIKit */
    UINT64_C(0x2c9600000), /* liblaunch, libmacho, libcorecrypto_trace */
    UINT64_C(0x18a000000), /* Gestures, UIKit */
    UINT64_C(0x184a00000), /* UIKitCore */
    UINT64_C(0x1b0000000), /* libobjcMsgSend5 */
    UINT64_C(0x2c6e00000), /* system libs */
    UINT64_C(0x18c800000), /* libsystem_platform, RunningBoardServices */
    UINT64_C(0x18f400000), /* IOKit, CoreMedia */
    UINT64_C(0x1a8c00000), /* FrontBoardServices */
    UINT64_C(0x19f600000), /* AnimationKit */
    UINT64_C(0x184c00000), /* UIKitCore */
    UINT64_C(0x183a00000), /* CoreGraphics */
    UINT64_C(0x18e000000), /* AppIntents */
    UINT64_C(0x1b6800000), /* UI/System cluster */
    UINT64_C(0x1af000000), /* Accessibility */
    UINT64_C(0x207e00000), /* 0x208M stub island */
    UINT64_C(0x1c8000000), /* libobjcMsgSend8 */
    UINT64_C(0x19a800000), /* CoreText */
    UINT64_C(0x1b6a00000), /* UI/System cluster */
    UINT64_C(0x198000000), /* libobjcMsgSend2 */
    UINT64_C(0x2cf200000), /* system libs */
    UINT64_C(0x1b3a00000), /* RenderBox */
    UINT64_C(0x180c00000), /* Foundation */
    UINT64_C(0x1c3400000), /* SwiftSQLite */
    UINT64_C(0x208000000), /* libobjcMsgSend12 */
    UINT64_C(0x188600000), /* SwiftUICore */
    UINT64_C(0x1bc000000), /* CoreUI */
    UINT64_C(0x18ec00000), /* system services */
    UINT64_C(0x1c5e00000), /* SpringBoardHome */
    UINT64_C(0x1c6000000), /* SpringBoardHome */
    UINT64_C(0x227000000), /* SpringBoard */
    UINT64_C(0x227200000), /* SpringBoard */
    UINT64_C(0x1a5a00000), /* Metal */
    UINT64_C(0x188200000), /* libobjcMsgSend tail */
    UINT64_C(0x18aa00000), /* SwiftUI */
    UINT64_C(0x184e00000), /* UIKitCore */
};

static const struct switch_dsc_l2_hot_table switch_dsc_l2_hot_24B119[] = {
    {
        /* A2DCA908-9684-3507-B87F-FE22B886697A (24B119 main dyld_shared_cache_arm64e) */
        .uuid = {0xa2, 0xdc, 0xa9, 0x08, 0x96, 0x84, 0x35, 0x07, 0xb8, 0x7f, 0xfe, 0x22, 0xb8, 0x86, 0x69, 0x7a},
        .unslid_vas = switch_dsc_l2_hot_24B119_rx,
        .count = (uint32_t)(sizeof(switch_dsc_l2_hot_24B119_rx) / sizeof(switch_dsc_l2_hot_24B119_rx[0])),
    },
};
