// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#import <Foundation/Foundation.h>

#include <cstdint>
#include <mach-o/loader.h>
#include <string>
#include <vector>

enum class SwitchSliceStatus {
    Failed,
    Skip,
    NeedsSign,
};

struct SwitchSlicePlan {
    uint32_t filetype = 0;
    uint32_t origNcmds = 0;
    uint32_t origSizeofcmds = 0;
    size_t linkeditCmdOffset = 0;
    segment_command_64 linkeditSeg = {};
    uint64_t execSegBase = 0;
    uint64_t execSegLimit = 0;
    uint64_t sigOff = 0;
    uint64_t sigSize = 0;
    uint64_t sbSize = 0;
    uint64_t cdSize = 0;
    uint64_t hashOffset = 0;
    uint64_t nCodeSlots = 0;
    uint64_t newSliceSize = 0;
    std::vector<uint8_t> headerBytes;
    std::vector<segment_command_64> segments;
};

BOOL switch_sign_fail(NSError **error, NSString *reason);
BOOL switch_sign_posix(NSError **error, int code);
void switch_put_be32(uint8_t *dst, uint32_t value);
void switch_put_be64(uint8_t *dst, uint64_t value);
uint32_t switch_get_be32(const uint8_t *src);
uint64_t switch_get_be64(const uint8_t *src);
BOOL switch_align_up(uint64_t value, uint64_t alignment, uint64_t *out);
BOOL switch_pread_full(int fd, void *buffer, size_t length, uint64_t offset, NSError **error);
BOOL switch_write_full(int fd, const void *buffer, size_t length, NSError **error);
BOOL switch_pwrite_full(int fd, const void *buffer, size_t length, uint64_t offset, NSError **error);
BOOL switch_write_zeros(int fd, uint64_t length, NSError **error);
BOOL switch_copy_range(int srcFd, uint64_t srcOffset, uint64_t length, int dstFd, NSError **error);

SwitchSliceStatus switch_inspect_slice(int fd, uint64_t sliceOffset, uint64_t sliceSize, SwitchSlicePlan &plan,
                                       NSError **error);
BOOL switch_prepare_slice_signature(SwitchSlicePlan &plan, uint64_t sliceSize, const std::string &identifier,
                                    NSError **error);
BOOL switch_write_signed_slice(int srcFd, uint64_t srcOffset, uint64_t srcSize, int dstFd, const SwitchSlicePlan &plan,
                               const std::string &identifier, NSError **error);
