/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef SWITCH_A3_ABI_H
#define SWITCH_A3_ABI_H

#define SWITCH_A3_CAPS_MAGIC   0x33415753
#define SWITCH_A3_CAPS_VERSION 1
#define SWITCH_A3_CAPS_BYTES   64
#define SWITCH_A3_MODULE_NAME  "switch_awdl_a3"
#define SWITCH_A3_CAPS_IOVAR   "switch_awdl_caps"

#define SWITCH_A3_COLD            0
#define SWITCH_A3_HEAP_READY      1
#define SWITCH_A3_ATTACHED        2
#define SWITCH_A3_REGISTER_FAILED 3
#define SWITCH_A3_BOUNDS_FAILED   4
#define SWITCH_A3_ROM_MISMATCH    5

#define SWITCH_A3_STATUS_OFFSET              12
#define SWITCH_A3_HEAP_BEGIN_OFFSET          44
#define SWITCH_A3_HEAP_END_OFFSET            48
#define SWITCH_A3_ORIGINAL_HEAP_BEGIN        0x20e670
#define SWITCH_A3_ORIGINAL_HEAP_END          0x23df6c
#define SWITCH_A3_BOOTSTRAP_MAX_BYTES        8192
#define SWITCH_A3_CANDIDATE_MAX_BYTES        45056
#define SWITCH_A3_RECLAIM_NSC_CODE_ADDR      0x18bbec
#define SWITCH_A3_RECLAIM_NSC_CODE_BYTES     2080
#define SWITCH_A3_RECLAIM_NSC_DATA_ADDR      0x1d975c
#define SWITCH_A3_RECLAIM_NSC_DATA_BYTES     560
#define SWITCH_A3_RECLAIM_NSC_GUARD_ADDR     0x18ebc0
#define SWITCH_A3_RECLAIM_TRF_CODE_ADDR      0x1d3a40
#define SWITCH_A3_RECLAIM_TRF_CODE_BYTES     5088
#define SWITCH_A3_RECLAIM_TRF_DATA_ADDR      0x1de0f0
#define SWITCH_A3_RECLAIM_TRF_DATA_BYTES     352
#define SWITCH_A3_RECLAIM_TRF_GUARD_ADDR     0x18ea6e
#define SWITCH_A3_RECLAIM_AP_CODE_ADDR       0x1a1b78
#define SWITCH_A3_RECLAIM_AP_CODE_BYTES      6232
#define SWITCH_A3_RECLAIM_AP_DATA_ADDR       0x1da5a4
#define SWITCH_A3_RECLAIM_AP_DATA_BYTES      268
#define SWITCH_A3_RECLAIM_AP_GUARD_ADDR      0x1ead7c
#define SWITCH_A3_RECLAIM_AP_GUARD_INSN      0xb888f000u
#define SWITCH_A3_RECLAIM_11U_CODE_ADDR      0x19d84c
#define SWITCH_A3_RECLAIM_11U_CODE_BYTES     872
#define SWITCH_A3_RECLAIM_11U_DATA_ADDR      0x1da404
#define SWITCH_A3_RECLAIM_11U_DATA_BYTES     28
#define SWITCH_A3_RECLAIM_11U_GUARD_ADDR     0x1e8e24
#define SWITCH_A3_RECLAIM_STA_MON_CODE_ADDR  0x1d1e40
#define SWITCH_A3_RECLAIM_STA_MON_CODE_BYTES 656
#define SWITCH_A3_RECLAIM_STA_MON_GUARD_ADDR 0x1e8efc
#define SWITCH_A3_RECLAIM_ZERO_INSN          0xbf002000u
#define SWITCH_A3_MPU_RAM_RO_REGION          3u
#define SWITCH_A3_MPU_RAM_RO_BASE            0x1a0000u
#define SWITCH_A3_MPU_RAM_RO_DRSR_SRD0       0x0120u
#define SWITCH_A3_MPU_RAM_RO_DRACR           0x0632u
#if defined(SWITCH_A3_INIT_RECLAIM) && SWITCH_A3_INIT_RECLAIM
#define SWITCH_A3_INIT_TEXT   __attribute__((section(".switch_init.text")))
#define SWITCH_A3_INIT_RODATA __attribute__((section(".switch_init.rodata")))
#else
#define SWITCH_A3_INIT_TEXT
#define SWITCH_A3_INIT_RODATA
#endif
#if defined(SWITCH_A3_CANDIDATE) && SWITCH_A3_CANDIDATE
#define SWITCH_A3_HEAP_MIN_BYTES    149392
#define SWITCH_A3_MAX_PAYLOAD_BYTES SWITCH_A3_CANDIDATE_MAX_BYTES
#else
#define SWITCH_A3_HEAP_MIN_BYTES    186256
#define SWITCH_A3_MAX_PAYLOAD_BYTES SWITCH_A3_BOOTSTRAP_MAX_BYTES
#endif

#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>

struct switch_a3_caps {
    uint32_t magic, version, size, status;
    int32_t register_status;
    uint32_t features, initialized, wlc, context;
    uint32_t island_begin, island_end, heap_begin, heap_end;
    uint32_t reserved[3];
};

#ifdef __cplusplus
#define SWITCH_A3_STATIC_ASSERT static_assert
#else
#define SWITCH_A3_STATIC_ASSERT _Static_assert
#endif
SWITCH_A3_STATIC_ASSERT(sizeof(struct switch_a3_caps) == SWITCH_A3_CAPS_BYTES, "A3 caps wire size");
SWITCH_A3_STATIC_ASSERT(offsetof(struct switch_a3_caps, status) == SWITCH_A3_STATUS_OFFSET, "A3 status offset");
SWITCH_A3_STATIC_ASSERT(offsetof(struct switch_a3_caps, heap_begin) == SWITCH_A3_HEAP_BEGIN_OFFSET,
                        "A3 heap begin offset");
SWITCH_A3_STATIC_ASSERT(offsetof(struct switch_a3_caps, heap_end) == SWITCH_A3_HEAP_END_OFFSET, "A3 heap end offset");
#undef SWITCH_A3_STATIC_ASSERT
#endif
#endif
