// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "MachOSignature.h"

#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <cstring>
#include <errno.h>
#include <libkern/OSByteOrder.h>
#include <unistd.h>

static constexpr uint32_t kSwitchCsMagicEmbeddedSignature = 0xfade0cc0u;
static constexpr uint32_t kSwitchCsMagicCodeDirectory = 0xfade0c02u;
static constexpr uint32_t kSwitchCsSlotCodeDirectory = 0u;
static constexpr uint32_t kSwitchCsVersionExecSeg = 0x20400u;
static constexpr uint32_t kSwitchCsAdHoc = 0x2u;
static constexpr uint8_t kSwitchCsHashTypeSha256 = 2u;
static constexpr uint8_t kSwitchCsPageShift = 12u;
static constexpr uint32_t kSwitchCsPageSize = 1u << kSwitchCsPageShift;
static constexpr uint64_t kSwitchCsExecSegMainBinary = 0x1ull;
static constexpr uint64_t kSwitchArm64PageSize = 0x4000ull;
static constexpr uint32_t kSwitchSuperBlobHeaderSize = 20u;
static constexpr uint32_t kSwitchCodeDirectoryHeaderSize = 88u;
static constexpr uint32_t kSwitchMaxLoadCommandsBytes = 256u * 1024u;
static constexpr uint64_t kSwitchMaxSignatureBytes = 64ull * 1024ull * 1024ull;
static constexpr size_t kSwitchStreamChunkSize = 64u * 1024u;

BOOL switch_sign_fail(NSError **error, NSString *reason)
{
    if (error) {
        *error = [NSError errorWithDomain:@"com.brunostjohn.switch.install-policy"
                                     code:2
                                 userInfo:@{NSLocalizedDescriptionKey : reason}];
    }
    return NO;
}

BOOL switch_sign_posix(NSError **error, int code)
{
    if (error)
        *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:code userInfo:nil];
    return NO;
}

void switch_put_be32(uint8_t *dst, uint32_t value)
{
    uint32_t swapped = OSSwapHostToBigInt32(value);
    memcpy(dst, &swapped, sizeof(swapped));
}

void switch_put_be64(uint8_t *dst, uint64_t value)
{
    uint64_t swapped = OSSwapHostToBigInt64(value);
    memcpy(dst, &swapped, sizeof(swapped));
}

uint32_t switch_get_be32(const uint8_t *src)
{
    uint32_t value = 0;
    memcpy(&value, src, sizeof(value));
    return OSSwapBigToHostInt32(value);
}

uint64_t switch_get_be64(const uint8_t *src)
{
    uint64_t value = 0;
    memcpy(&value, src, sizeof(value));
    return OSSwapBigToHostInt64(value);
}

BOOL switch_align_up(uint64_t value, uint64_t alignment, uint64_t *out)
{
    uint64_t mask = alignment - 1;
    if (value > UINT64_MAX - mask)
        return NO;
    *out = (value + mask) & ~mask;
    return YES;
}

BOOL switch_pread_full(int fd, void *buffer, size_t length, uint64_t offset, NSError **error)
{
    uint8_t *cursor = (uint8_t *)buffer;
    size_t remaining = length;
    uint64_t pos = offset;
    while (remaining) {
        ssize_t count = pread(fd, cursor, remaining, (off_t)pos);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return switch_sign_posix(error, count ? errno : EIO);
        cursor += count;
        pos += (uint64_t)count;
        remaining -= (size_t)count;
    }
    return YES;
}

BOOL switch_write_full(int fd, const void *buffer, size_t length, NSError **error)
{
    const uint8_t *cursor = (const uint8_t *)buffer;
    size_t remaining = length;
    while (remaining) {
        ssize_t count = write(fd, cursor, remaining);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return switch_sign_posix(error, count ? errno : EIO);
        cursor += count;
        remaining -= (size_t)count;
    }
    return YES;
}

BOOL switch_pwrite_full(int fd, const void *buffer, size_t length, uint64_t offset, NSError **error)
{
    const uint8_t *cursor = (const uint8_t *)buffer;
    size_t remaining = length;
    uint64_t pos = offset;
    while (remaining) {
        ssize_t count = pwrite(fd, cursor, remaining, (off_t)pos);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return switch_sign_posix(error, count ? errno : EIO);
        cursor += count;
        pos += (uint64_t)count;
        remaining -= (size_t)count;
    }
    return YES;
}

BOOL switch_write_zeros(int fd, uint64_t length, NSError **error)
{
    static const uint8_t zeros[4096] = {};
    while (length) {
        size_t chunk = (size_t)std::min<uint64_t>(length, sizeof(zeros));
        if (!switch_write_full(fd, zeros, chunk, error))
            return NO;
        length -= chunk;
    }
    return YES;
}

BOOL switch_copy_range(int srcFd, uint64_t srcOffset, uint64_t length, int dstFd, NSError **error)
{
    std::vector<uint8_t> chunk(kSwitchStreamChunkSize);
    uint64_t pos = 0;
    while (pos < length) {
        size_t step = (size_t)std::min<uint64_t>(chunk.size(), length - pos);
        if (!switch_pread_full(srcFd, chunk.data(), step, srcOffset + pos, error) ||
            !switch_write_full(dstFd, chunk.data(), step, error))
            return NO;
        pos += step;
    }
    return YES;
}

static void switch_note_offset(uint64_t offset, uint64_t &minOffset)
{
    if (offset > 0 && offset < minOffset)
        minOffset = offset;
}

static void switch_scan_command_offsets(const uint8_t *cmdBytes, uint32_t cmd, uint32_t cmdsize, uint64_t &minOffset)
{
    switch (cmd) {
    case LC_SYMTAB:
        if (cmdsize >= sizeof(symtab_command)) {
            symtab_command sym = {};
            memcpy(&sym, cmdBytes, sizeof(sym));
            if (sym.nsyms > 0)
                switch_note_offset(sym.symoff, minOffset);
            if (sym.strsize > 0)
                switch_note_offset(sym.stroff, minOffset);
        }
        break;
    case LC_DYSYMTAB:
        if (cmdsize >= sizeof(dysymtab_command)) {
            dysymtab_command dsym = {};
            memcpy(&dsym, cmdBytes, sizeof(dsym));
            if (dsym.ntoc > 0)
                switch_note_offset(dsym.tocoff, minOffset);
            if (dsym.nmodtab > 0)
                switch_note_offset(dsym.modtaboff, minOffset);
            if (dsym.nextrefsyms > 0)
                switch_note_offset(dsym.extrefsymoff, minOffset);
            if (dsym.nindirectsyms > 0)
                switch_note_offset(dsym.indirectsymoff, minOffset);
            if (dsym.nextrel > 0)
                switch_note_offset(dsym.extreloff, minOffset);
            if (dsym.nlocrel > 0)
                switch_note_offset(dsym.locreloff, minOffset);
        }
        break;
    case LC_DYLD_INFO:
    case LC_DYLD_INFO_ONLY:
        if (cmdsize >= sizeof(dyld_info_command)) {
            dyld_info_command info = {};
            memcpy(&info, cmdBytes, sizeof(info));
            if (info.rebase_size > 0)
                switch_note_offset(info.rebase_off, minOffset);
            if (info.bind_size > 0)
                switch_note_offset(info.bind_off, minOffset);
            if (info.weak_bind_size > 0)
                switch_note_offset(info.weak_bind_off, minOffset);
            if (info.lazy_bind_size > 0)
                switch_note_offset(info.lazy_bind_off, minOffset);
            if (info.export_size > 0)
                switch_note_offset(info.export_off, minOffset);
        }
        break;
    case LC_FUNCTION_STARTS:
    case LC_DATA_IN_CODE:
    case LC_DYLIB_CODE_SIGN_DRS:
    case LC_LINKER_OPTIMIZATION_HINT:
    case LC_DYLD_EXPORTS_TRIE:
    case LC_DYLD_CHAINED_FIXUPS:
    case LC_SEGMENT_SPLIT_INFO:
        if (cmdsize >= sizeof(linkedit_data_command)) {
            linkedit_data_command data = {};
            memcpy(&data, cmdBytes, sizeof(data));
            if (data.datasize > 0)
                switch_note_offset(data.dataoff, minOffset);
        }
        break;
    case LC_ENCRYPTION_INFO_64:
        if (cmdsize >= sizeof(encryption_info_command_64)) {
            encryption_info_command_64 crypt = {};
            memcpy(&crypt, cmdBytes, sizeof(crypt));
            if (crypt.cryptsize > 0)
                switch_note_offset(crypt.cryptoff, minOffset);
        }
        break;
    default:
        break;
    }
}

static BOOL switch_signable_macho(const mach_header_64 &hdr, uint64_t sliceSize)
{
    if (hdr.magic != MH_MAGIC_64)
        return NO;
    if (hdr.cputype != CPU_TYPE_ARM64 && hdr.cputype != CPU_TYPE_X86_64)
        return NO;
    if (hdr.filetype != MH_EXECUTE && hdr.filetype != MH_DYLIB && hdr.filetype != MH_BUNDLE &&
        hdr.filetype != MH_DYLINKER)
        return NO;
    if (hdr.reserved != 0 || hdr.ncmds == 0 || hdr.sizeofcmds < sizeof(load_command) || (hdr.sizeofcmds & 7u) != 0)
        return NO;
    return hdr.sizeofcmds <= sliceSize - sizeof(mach_header_64) && hdr.sizeofcmds <= kSwitchMaxLoadCommandsBytes;
}

SwitchSliceStatus switch_inspect_slice(int fd, uint64_t sliceOffset, uint64_t sliceSize, SwitchSlicePlan &plan,
                                       NSError **error)
{
    if (sliceSize < sizeof(mach_header_64))
        return SwitchSliceStatus::Skip;
    mach_header_64 hdr = {};
    if (!switch_pread_full(fd, &hdr, sizeof(hdr), sliceOffset, error))
        return SwitchSliceStatus::Failed;
    if (!switch_signable_macho(hdr, sliceSize))
        return SwitchSliceStatus::Skip;

    size_t origHeaderEnd = sizeof(mach_header_64) + (size_t)hdr.sizeofcmds;
    plan.headerBytes.assign(origHeaderEnd + sizeof(linkedit_data_command), 0);
    if (!switch_pread_full(fd, plan.headerBytes.data(), origHeaderEnd, sliceOffset, error))
        return SwitchSliceStatus::Failed;

    bool hasCodeSignature = false;
    bool hasLinkedit = false;
    bool duplicateLinkedit = false;
    size_t linkeditCmdOffset = 0;
    segment_command_64 linkeditSeg = {};
    bool hasText = false;
    uint64_t execSegBase = 0;
    uint64_t execSegLimit = 0;
    bool hasFallbackExec = false;
    uint64_t fallbackExecBase = 0;
    uint64_t fallbackExecLimit = 0;
    uint64_t minDataOffset = sliceSize;
    uint64_t headerSegLimit = UINT64_MAX;
    plan.segments.clear();

    size_t pos = sizeof(mach_header_64);
    for (uint32_t i = 0; i < hdr.ncmds; ++i) {
        if (origHeaderEnd - pos < sizeof(load_command))
            return SwitchSliceStatus::Skip;
        load_command lc = {};
        memcpy(&lc, plan.headerBytes.data() + pos, sizeof(lc));
        if (lc.cmdsize < sizeof(load_command) || (lc.cmdsize & 7u) != 0 || lc.cmdsize > origHeaderEnd - pos)
            return SwitchSliceStatus::Skip;

        if (lc.cmd == LC_CODE_SIGNATURE) {
            hasCodeSignature = true;
        } else if (lc.cmd == LC_SEGMENT_64) {
            if (lc.cmdsize < sizeof(segment_command_64))
                return SwitchSliceStatus::Skip;
            segment_command_64 seg = {};
            memcpy(&seg, plan.headerBytes.data() + pos, sizeof(seg));
            if (seg.nsects > (lc.cmdsize - sizeof(segment_command_64)) / sizeof(section_64))
                return SwitchSliceStatus::Skip;
            if (seg.fileoff > sliceSize || seg.filesize > sliceSize - seg.fileoff)
                return SwitchSliceStatus::Skip;

            plan.segments.push_back(seg);
            if (seg.fileoff > 0)
                switch_note_offset(seg.fileoff, minDataOffset);
            else if (seg.filesize > 0)
                headerSegLimit = std::min(headerSegLimit, seg.filesize);
            size_t sectPos = pos + sizeof(segment_command_64);
            for (uint32_t s = 0; s < seg.nsects; ++s, sectPos += sizeof(section_64)) {
                section_64 sect = {};
                memcpy(&sect, plan.headerBytes.data() + sectPos, sizeof(sect));
                switch_note_offset(sect.offset, minDataOffset);
                if (sect.nreloc > 0)
                    switch_note_offset(sect.reloff, minDataOffset);
            }
            if (strncmp(seg.segname, SEG_LINKEDIT, sizeof(seg.segname)) == 0) {
                if (hasLinkedit)
                    duplicateLinkedit = true;
                hasLinkedit = true;
                linkeditCmdOffset = pos;
                linkeditSeg = seg;
            } else if (strncmp(seg.segname, SEG_TEXT, sizeof(seg.segname)) == 0) {
                hasText = true;
                execSegBase = seg.fileoff;
                execSegLimit = seg.filesize;
            } else if (!hasFallbackExec && (seg.initprot & VM_PROT_EXECUTE) != 0 && seg.filesize > 0) {
                hasFallbackExec = true;
                fallbackExecBase = seg.fileoff;
                fallbackExecLimit = seg.filesize;
            }
        } else {
            switch_scan_command_offsets(plan.headerBytes.data() + pos, lc.cmd, lc.cmdsize, minDataOffset);
        }
        pos += lc.cmdsize;
    }
    if (pos != origHeaderEnd || hasCodeSignature)
        return SwitchSliceStatus::Skip;

    if (!hasLinkedit || duplicateLinkedit) {
        switch_sign_fail(error, duplicateLinkedit ? @"Unsigned Mach-O has duplicate __LINKEDIT segments"
                                                  : @"Unsigned Mach-O has no __LINKEDIT segment");
        return SwitchSliceStatus::Failed;
    }
    if (hdr.ncmds == UINT32_MAX || hdr.sizeofcmds > kSwitchMaxLoadCommandsBytes - sizeof(linkedit_data_command)) {
        switch_sign_fail(error, @"Unsigned Mach-O load commands exceed maximum size");
        return SwitchSliceStatus::Failed;
    }
    uint64_t newHeaderEnd = (uint64_t)origHeaderEnd + sizeof(linkedit_data_command);
    if (newHeaderEnd > minDataOffset || newHeaderEnd > headerSegLimit) {
        switch_sign_fail(error, @"Insufficient Mach-O header padding for LC_CODE_SIGNATURE");
        return SwitchSliceStatus::Failed;
    }
    for (const auto &seg : plan.segments) {
        if (strncmp(seg.segname, SEG_LINKEDIT, sizeof(seg.segname)) == 0)
            continue;
        if (seg.filesize > 0 && seg.fileoff + seg.filesize > linkeditSeg.fileoff) {
            switch_sign_fail(error, @"__LINKEDIT is not the final file-backed segment");
            return SwitchSliceStatus::Failed;
        }
    }

    plan.filetype = hdr.filetype;
    plan.origNcmds = hdr.ncmds;
    plan.origSizeofcmds = hdr.sizeofcmds;
    plan.linkeditCmdOffset = linkeditCmdOffset;
    plan.linkeditSeg = linkeditSeg;
    plan.execSegBase = hasText ? execSegBase : (hasFallbackExec ? fallbackExecBase : 0);
    plan.execSegLimit = hasText ? execSegLimit : (hasFallbackExec ? fallbackExecLimit : 0);
    return SwitchSliceStatus::NeedsSign;
}

BOOL switch_prepare_slice_signature(SwitchSlicePlan &plan, uint64_t sliceSize, const std::string &identifier,
                                    NSError **error)
{
    uint64_t sigOff = 0;
    if (!switch_align_up(sliceSize, 16ull, &sigOff) || sigOff > UINT32_MAX)
        return switch_sign_fail(error, @"Mach-O slice exceeds 32-bit LC_CODE_SIGNATURE range");

    uint64_t nCodeSlots = (sigOff + kSwitchCsPageSize - 1) / kSwitchCsPageSize;
    if (nCodeSlots == 0 || nCodeSlots > UINT32_MAX)
        return switch_sign_fail(error, @"Mach-O code slot count is out of range");

    uint64_t identSize = (uint64_t)identifier.size() + 1;
    uint64_t hashOffset = kSwitchCodeDirectoryHeaderSize + identSize;
    uint64_t cdSize = hashOffset + nCodeSlots * CC_SHA256_DIGEST_LENGTH;
    uint64_t sbSize = kSwitchSuperBlobHeaderSize + cdSize;
    uint64_t sigSize = 0;
    if (!switch_align_up(sbSize, 16ull, &sigSize) || sigSize > kSwitchMaxSignatureBytes || sigSize > UINT32_MAX ||
        sigOff > UINT32_MAX - sigSize)
        return switch_sign_fail(error, @"Mach-O code signature exceeds maximum size");

    uint64_t newSliceSize = sigOff + sigSize;
    if (newSliceSize < plan.linkeditSeg.fileoff)
        return switch_sign_fail(error, @"__LINKEDIT starts past end of Mach-O slice");
    uint64_t newLeFilesize = newSliceSize - plan.linkeditSeg.fileoff;
    uint64_t alignedLeVmsize = 0;
    if (!switch_align_up(newLeFilesize, kSwitchArm64PageSize, &alignedLeVmsize))
        return switch_sign_fail(error, @"__LINKEDIT virtual size overflow");
    uint64_t newLeVmsize = std::max(plan.linkeditSeg.vmsize, alignedLeVmsize);
    if (plan.linkeditSeg.vmaddr > UINT64_MAX - newLeVmsize)
        return switch_sign_fail(error, @"__LINKEDIT virtual address overflow");
    for (const auto &seg : plan.segments) {
        if (strncmp(seg.segname, SEG_LINKEDIT, sizeof(seg.segname)) == 0 || seg.vmsize == 0)
            continue;
        if (seg.vmaddr >= plan.linkeditSeg.vmaddr && newLeVmsize > seg.vmaddr - plan.linkeditSeg.vmaddr)
            return switch_sign_fail(error, @"Expanding __LINKEDIT overlaps another segment");
    }

    mach_header_64 hdr = {};
    memcpy(&hdr, plan.headerBytes.data(), sizeof(hdr));
    hdr.ncmds = plan.origNcmds + 1;
    hdr.sizeofcmds = plan.origSizeofcmds + (uint32_t)sizeof(linkedit_data_command);
    memcpy(plan.headerBytes.data(), &hdr, sizeof(hdr));

    segment_command_64 linkedit = plan.linkeditSeg;
    linkedit.filesize = newLeFilesize;
    linkedit.vmsize = newLeVmsize;
    memcpy(plan.headerBytes.data() + plan.linkeditCmdOffset, &linkedit, sizeof(linkedit));

    linkedit_data_command sigCmd = {};
    sigCmd.cmd = LC_CODE_SIGNATURE;
    sigCmd.cmdsize = sizeof(linkedit_data_command);
    sigCmd.dataoff = (uint32_t)sigOff;
    sigCmd.datasize = (uint32_t)sigSize;
    memcpy(plan.headerBytes.data() + sizeof(mach_header_64) + plan.origSizeofcmds, &sigCmd, sizeof(sigCmd));

    plan.sigOff = sigOff;
    plan.sigSize = sigSize;
    plan.sbSize = sbSize;
    plan.cdSize = cdSize;
    plan.hashOffset = hashOffset;
    plan.nCodeSlots = nCodeSlots;
    plan.newSliceSize = newSliceSize;
    return YES;
}

BOOL switch_write_signed_slice(int srcFd, uint64_t srcOffset, uint64_t srcSize, int dstFd, const SwitchSlicePlan &plan,
                               const std::string &identifier, NSError **error)
{
    std::vector<uint8_t> chunk(kSwitchStreamChunkSize + 16);
    std::vector<uint8_t> hashes((size_t)plan.nCodeSlots * CC_SHA256_DIGEST_LENGTH);
    const size_t patchedLen = plan.headerBytes.size();
    uint64_t pos = 0;
    uint64_t pageIndex = 0;

    while (pos < srcSize) {
        size_t toRead = (size_t)std::min<uint64_t>(kSwitchStreamChunkSize, srcSize - pos);
        if (!switch_pread_full(srcFd, chunk.data(), toRead, srcOffset + pos, error))
            return NO;
        if (pos < patchedLen) {
            size_t copyLen = (size_t)std::min<uint64_t>(toRead, patchedLen - pos);
            memcpy(chunk.data(), plan.headerBytes.data() + pos, copyLen);
        }
        size_t writeLen = toRead;
        if (pos + toRead == srcSize) {
            size_t pad = (size_t)(plan.sigOff - srcSize);
            memset(chunk.data() + writeLen, 0, pad);
            writeLen += pad;
        }
        if (!switch_write_full(dstFd, chunk.data(), writeLen, error))
            return NO;
        for (size_t off = 0; off < writeLen; off += kSwitchCsPageSize) {
            size_t pageLen = std::min<size_t>(kSwitchCsPageSize, writeLen - off);
            CC_SHA256(chunk.data() + off, (CC_LONG)pageLen, hashes.data() + pageIndex * CC_SHA256_DIGEST_LENGTH);
            ++pageIndex;
        }
        pos += toRead;
    }
    if (pageIndex != plan.nCodeSlots)
        return switch_sign_fail(error, @"Mach-O page hash count mismatch");

    size_t identSize = identifier.size() + 1;
    std::vector<uint8_t> prefix(kSwitchSuperBlobHeaderSize + kSwitchCodeDirectoryHeaderSize + identSize, 0);
    switch_put_be32(prefix.data() + 0, kSwitchCsMagicEmbeddedSignature);
    switch_put_be32(prefix.data() + 4, (uint32_t)plan.sbSize);
    switch_put_be32(prefix.data() + 8, 1u);
    switch_put_be32(prefix.data() + 12, kSwitchCsSlotCodeDirectory);
    switch_put_be32(prefix.data() + 16, kSwitchSuperBlobHeaderSize);

    uint8_t *cd = prefix.data() + kSwitchSuperBlobHeaderSize;
    switch_put_be32(cd + 0, kSwitchCsMagicCodeDirectory);
    switch_put_be32(cd + 4, (uint32_t)plan.cdSize);
    switch_put_be32(cd + 8, kSwitchCsVersionExecSeg);
    switch_put_be32(cd + 12, kSwitchCsAdHoc);
    switch_put_be32(cd + 16, (uint32_t)plan.hashOffset);
    switch_put_be32(cd + 20, kSwitchCodeDirectoryHeaderSize);
    switch_put_be32(cd + 24, 0u);
    switch_put_be32(cd + 28, (uint32_t)plan.nCodeSlots);
    switch_put_be32(cd + 32, (uint32_t)plan.sigOff);
    cd[36] = CC_SHA256_DIGEST_LENGTH;
    cd[37] = kSwitchCsHashTypeSha256;
    cd[38] = 0u;
    cd[39] = kSwitchCsPageShift;
    switch_put_be64(cd + 64, plan.execSegBase);
    switch_put_be64(cd + 72, plan.execSegLimit);
    switch_put_be64(cd + 80, plan.filetype == MH_EXECUTE ? kSwitchCsExecSegMainBinary : 0ull);
    memcpy(cd + kSwitchCodeDirectoryHeaderSize, identifier.data(), identifier.size());

    if (!switch_write_full(dstFd, prefix.data(), prefix.size(), error) ||
        !switch_write_full(dstFd, hashes.data(), hashes.size(), error))
        return NO;
    return switch_write_zeros(dstFd, plan.sigSize - plan.sbSize, error);
}
