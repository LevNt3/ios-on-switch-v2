// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "../AdHocSign.h"

#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <cstring>
#include <dlfcn.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

static uint32_t read_be32(const uint8_t *p)
{
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return OSSwapBigToHostInt32(v);
}

static uint64_t read_be64(const uint8_t *p)
{
    uint64_t v = 0;
    memcpy(&v, p, sizeof(v));
    return OSSwapBigToHostInt64(v);
}

static void write_be32(uint8_t *p, uint32_t v)
{
    uint32_t swapped = OSSwapHostToBigInt32(v);
    memcpy(p, &swapped, sizeof(swapped));
}

static void write_be64(uint8_t *p, uint64_t v)
{
    uint64_t swapped = OSSwapHostToBigInt64(v);
    memcpy(p, &swapped, sizeof(swapped));
}

struct TestMachOOptions {
    cpu_type_t cputype = CPU_TYPE_ARM64;
    cpu_subtype_t cpusubtype = CPU_SUBTYPE_ARM64_ALL;
    uint32_t filetype = MH_EXECUTE;
    uint64_t textSize = 0x4000;
    uint32_t textSectionOffset = 0x400;
    uint64_t linkeditFilesize = 0x100;
    uint64_t linkeditVmsize = 0x4000;
    bool includeLinkedit = true;
    bool extraSegmentAfterLinkedit = false;
    bool includeCodeSignature = false;
};

static NSData *build_test_macho(const TestMachOOptions &opt)
{
    const bool hasPagezero = (opt.filetype == MH_EXECUTE);
    uint32_t ncmds = (hasPagezero ? 1u : 0u) + 1u + (opt.includeLinkedit ? 1u : 0u) +
                     (opt.extraSegmentAfterLinkedit ? 1u : 0u) + (opt.includeCodeSignature ? 1u : 0u);
    uint32_t sizeofcmds = (hasPagezero ? (uint32_t)sizeof(segment_command_64) : 0u) +
                          (uint32_t)(sizeof(segment_command_64) + sizeof(section_64)) +
                          (opt.includeLinkedit ? (uint32_t)sizeof(segment_command_64) : 0u) +
                          (opt.extraSegmentAfterLinkedit ? (uint32_t)sizeof(segment_command_64) : 0u) +
                          (opt.includeCodeSignature ? (uint32_t)sizeof(linkedit_data_command) : 0u);
    uint64_t fileSize = opt.textSize + (opt.includeLinkedit ? opt.linkeditFilesize : 0) +
                        (opt.extraSegmentAfterLinkedit ? 0x100 : 0) + (opt.includeCodeSignature ? 0x40 : 0);
    NSMutableData *data = [NSMutableData dataWithLength:(NSUInteger)fileSize];
    uint8_t *bytes = (uint8_t *)data.mutableBytes;

    mach_header_64 hdr = {};
    hdr.magic = MH_MAGIC_64;
    hdr.cputype = opt.cputype;
    hdr.cpusubtype = opt.cpusubtype;
    hdr.filetype = opt.filetype;
    hdr.ncmds = ncmds;
    hdr.sizeofcmds = sizeofcmds;
    hdr.flags = (opt.filetype == MH_EXECUTE) ? (MH_DYLDLINK | MH_PIE) : MH_DYLDLINK;
    memcpy(bytes, &hdr, sizeof(hdr));

    size_t pos = sizeof(hdr);
    uint64_t vmBase = (opt.filetype == MH_EXECUTE) ? UINT64_C(0x100000000) : 0;
    if (hasPagezero) {
        segment_command_64 pz = {};
        pz.cmd = LC_SEGMENT_64;
        pz.cmdsize = sizeof(pz);
        memcpy(pz.segname, "__PAGEZERO", 10);
        pz.vmaddr = 0;
        pz.vmsize = vmBase;
        memcpy(bytes + pos, &pz, sizeof(pz));
        pos += sizeof(pz);
    }

    segment_command_64 text = {};
    text.cmd = LC_SEGMENT_64;
    text.cmdsize = sizeof(segment_command_64) + sizeof(section_64);
    memcpy(text.segname, "__TEXT", 6);
    text.vmaddr = vmBase;
    text.vmsize = opt.textSize;
    text.fileoff = 0;
    text.filesize = opt.textSize;
    text.maxprot = VM_PROT_READ | VM_PROT_EXECUTE;
    text.initprot = VM_PROT_READ | VM_PROT_EXECUTE;
    text.nsects = 1;
    memcpy(bytes + pos, &text, sizeof(text));
    pos += sizeof(text);

    section_64 sect = {};
    memcpy(sect.sectname, "__text", 6);
    memcpy(sect.segname, "__TEXT", 6);
    sect.addr = vmBase + opt.textSectionOffset;
    sect.size = 16;
    sect.offset = opt.textSectionOffset;
    sect.align = 2;
    sect.flags = S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS;
    memcpy(bytes + pos, &sect, sizeof(sect));
    pos += sizeof(sect);

    if (opt.includeLinkedit) {
        segment_command_64 le = {};
        le.cmd = LC_SEGMENT_64;
        le.cmdsize = sizeof(le);
        memcpy(le.segname, "__LINKEDIT", 10);
        le.vmaddr = vmBase + opt.textSize;
        le.vmsize = opt.linkeditVmsize;
        le.fileoff = opt.textSize;
        le.filesize = opt.linkeditFilesize + (opt.includeCodeSignature ? 0x40 : 0);
        le.maxprot = VM_PROT_READ;
        le.initprot = VM_PROT_READ;
        memcpy(bytes + pos, &le, sizeof(le));
        pos += sizeof(le);
    }

    if (opt.extraSegmentAfterLinkedit) {
        segment_command_64 extra = {};
        extra.cmd = LC_SEGMENT_64;
        extra.cmdsize = sizeof(extra);
        memcpy(extra.segname, "__EXTRA", 7);
        extra.vmaddr = vmBase + opt.textSize + opt.linkeditVmsize;
        extra.vmsize = 0x4000;
        extra.fileoff = opt.textSize + (opt.includeLinkedit ? opt.linkeditFilesize : 0);
        extra.filesize = 0x100;
        extra.maxprot = VM_PROT_READ;
        extra.initprot = VM_PROT_READ;
        memcpy(bytes + pos, &extra, sizeof(extra));
        pos += sizeof(extra);
    }

    if (opt.includeCodeSignature) {
        linkedit_data_command cs = {};
        cs.cmd = LC_CODE_SIGNATURE;
        cs.cmdsize = sizeof(cs);
        cs.dataoff = (uint32_t)(fileSize - 0x40);
        cs.datasize = 0x40;
        memcpy(bytes + pos, &cs, sizeof(cs));
        pos += sizeof(cs);
    }
    assert(pos == sizeof(hdr) + sizeofcmds);

    for (uint64_t i = opt.textSectionOffset; i < fileSize; ++i)
        bytes[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
    return data;
}

static NSData *build_fat_binary(const std::vector<std::pair<NSData *, uint32_t>> &slices, bool wide)
{
    uint32_t count = (uint32_t)slices.size();
    size_t stride = wide ? sizeof(fat_arch_64) : sizeof(fat_arch);
    uint64_t hdrSize = 8 + count * stride;
    NSMutableData *out = [NSMutableData dataWithLength:(NSUInteger)hdrSize];
    uint8_t *hdr = (uint8_t *)out.mutableBytes;
    write_be32(hdr + 0, wide ? FAT_MAGIC_64 : FAT_MAGIC);
    write_be32(hdr + 4, count);

    for (uint32_t i = 0; i < count; ++i) {
        NSData *sliceData = slices[i].first;
        uint32_t align = slices[i].second;
        uint64_t step = 1ull << align;
        uint64_t offset = (out.length + step - 1) & ~(step - 1);
        [out increaseLengthBy:(NSUInteger)(offset - out.length)];
        [out appendData:sliceData];

        uint32_t magic = 0;
        cpu_type_t cputype = CPU_TYPE_ARM64;
        cpu_subtype_t cpusubtype = CPU_SUBTYPE_ARM64_ALL;
        memcpy(&magic, sliceData.bytes, sizeof(magic));
        if (magic == MH_MAGIC_64 || magic == MH_MAGIC) {
            memcpy(&cputype, (const uint8_t *)sliceData.bytes + 4, sizeof(cputype));
            memcpy(&cpusubtype, (const uint8_t *)sliceData.bytes + 8, sizeof(cpusubtype));
        }

        uint8_t *entry = (uint8_t *)out.mutableBytes + 8 + i * stride;
        write_be32(entry + 0, (uint32_t)cputype);
        write_be32(entry + 4, (uint32_t)cpusubtype);
        if (wide) {
            write_be64(entry + 8, offset);
            write_be64(entry + 16, sliceData.length);
            write_be32(entry + 24, align);
            write_be32(entry + 28, 0);
        } else {
            write_be32(entry + 8, (uint32_t)offset);
            write_be32(entry + 12, (uint32_t)sliceData.length);
            write_be32(entry + 16, align);
        }
    }
    return out;
}

static void verify_slice_signature(const uint8_t *slice, size_t sliceSize, NSString *expectedIdentifier,
                                   uint64_t expectedExecFlags, uint64_t expectedMinLinkeditVmsize)
{
    assert(sliceSize >= sizeof(mach_header_64));
    mach_header_64 hdr = {};
    memcpy(&hdr, slice, sizeof(hdr));
    assert(hdr.magic == MH_MAGIC_64);

    bool foundSig = false;
    bool foundLinkedit = false;
    bool foundText = false;
    linkedit_data_command sigCmd = {};
    segment_command_64 linkedit = {};
    segment_command_64 text = {};

    size_t pos = sizeof(hdr);
    for (uint32_t i = 0; i < hdr.ncmds; ++i) {
        load_command lc = {};
        memcpy(&lc, slice + pos, sizeof(lc));
        if (lc.cmd == LC_CODE_SIGNATURE) {
            assert(!foundSig && lc.cmdsize == sizeof(linkedit_data_command));
            memcpy(&sigCmd, slice + pos, sizeof(sigCmd));
            foundSig = true;
        } else if (lc.cmd == LC_SEGMENT_64) {
            segment_command_64 seg = {};
            memcpy(&seg, slice + pos, sizeof(seg));
            if (strncmp(seg.segname, SEG_LINKEDIT, 16) == 0) {
                linkedit = seg;
                foundLinkedit = true;
            } else if (strncmp(seg.segname, SEG_TEXT, 16) == 0) {
                text = seg;
                foundText = true;
            }
        }
        pos += lc.cmdsize;
    }
    assert(pos == sizeof(hdr) + hdr.sizeofcmds);
    assert(foundSig && foundLinkedit && foundText);
    assert((sigCmd.dataoff & 15u) == 0);
    assert((sigCmd.datasize & 15u) == 0);
    assert((uint64_t)sigCmd.dataoff + sigCmd.datasize == sliceSize);
    assert(linkedit.fileoff + linkedit.filesize == sliceSize);
    assert((linkedit.vmsize & 0x3fffu) == 0);
    assert(linkedit.vmsize >= linkedit.filesize);
    assert(linkedit.vmsize >= expectedMinLinkeditVmsize);

    const uint8_t *sb = slice + sigCmd.dataoff;
    assert(read_be32(sb + 0) == 0xfade0cc0u);
    uint32_t sbLen = read_be32(sb + 4);
    assert(sbLen <= sigCmd.datasize && sigCmd.datasize - sbLen < 16);
    assert(read_be32(sb + 8) == 1u);
    assert(read_be32(sb + 12) == 0u);
    uint32_t cdOff = read_be32(sb + 16);
    assert(cdOff == 20u);

    const uint8_t *cd = sb + cdOff;
    assert(read_be32(cd + 0) == 0xfade0c02u);
    uint32_t cdLen = read_be32(cd + 4);
    assert(cdOff + cdLen == sbLen);
    assert(read_be32(cd + 8) == 0x20400u);
    assert(read_be32(cd + 12) == 0x2u);
    uint32_t hashOff = read_be32(cd + 16);
    uint32_t identOff = read_be32(cd + 20);
    assert(identOff == 88u);
    assert(read_be32(cd + 24) == 0u);
    uint32_t nCode = read_be32(cd + 28);
    uint32_t codeLimit = read_be32(cd + 32);
    assert(codeLimit == sigCmd.dataoff);
    assert(nCode == (codeLimit + 4095u) / 4096u);
    assert(cd[36] == 32u && cd[37] == 2u && cd[38] == 0u && cd[39] == 12u);
    assert(read_be64(cd + 56) == 0u);
    assert(read_be64(cd + 64) == text.fileoff);
    assert(read_be64(cd + 72) == text.filesize);
    assert(read_be64(cd + 80) == expectedExecFlags);

    NSString *actualIdent = [NSString stringWithUTF8String:(const char *)(cd + identOff)];
    assert([actualIdent isEqualToString:expectedIdentifier]);
    assert(hashOff == identOff + expectedIdentifier.length + 1);
    assert(hashOff + nCode * 32u == cdLen);

    for (uint32_t page = 0; page < nCode; ++page) {
        uint32_t lo = page * 4096u;
        uint32_t hi = lo + 4096u < codeLimit ? lo + 4096u : codeLimit;
        uint8_t digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(slice + lo, hi - lo, digest);
        assert(memcmp(digest, cd + hashOff + page * 32u, CC_SHA256_DIGEST_LENGTH) == 0);
    }
}

static int32_t check_security_framework_status(NSURL *url, uint32_t flags)
{
    static void *security = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY);
    using CreateFn = int32_t (*)(CFURLRef, uint32_t, CFTypeRef *);
    using ValidateFn = int32_t (*)(CFTypeRef, uint32_t, CFTypeRef);
    static auto create = security ? (CreateFn)dlsym(security, "SecStaticCodeCreateWithPath") : nullptr;
    static auto validate = security ? (ValidateFn)dlsym(security, "SecStaticCodeCheckValidity") : nullptr;
    assert(create && validate);
    CFTypeRef code = nullptr;
    int32_t created = create((__bridge CFURLRef)url, 0, &code);
    if (created != 0 || !code)
        return created ? created : -1;
    int32_t status = validate(code, flags, nullptr);
    CFRelease(code);
    return status;
}

static void verify_security_framework_valid(NSURL *url, uint32_t flags = 1u)
{
    assert(check_security_framework_status(url, flags) == 0);
}

static void test_thin_executables_and_dylibs(NSURL *root)
{
    NSError *error = nil;
    TestMachOOptions exeOpt;
    exeOpt.filetype = MH_EXECUTE;
    NSURL *exeURL = [root URLByAppendingPathComponent:@"AppExec"];
    assert([build_test_macho(exeOpt) writeToURL:exeURL atomically:YES]);
    assert(chmod(exeURL.fileSystemRepresentation, 0755) == 0);
    assert(switch_ad_hoc_sign_file(exeURL, @"com.example.app", &error) == SwitchAdHocSignSigned && !error);

    struct stat st = {};
    assert(lstat(exeURL.fileSystemRepresentation, &st) == 0 && (st.st_mode & 0777) == 0755);
    NSData *signedExe = [NSData dataWithContentsOfURL:exeURL];
    verify_slice_signature((const uint8_t *)signedExe.bytes, signedExe.length, @"com.example.app", 0x1, 0x4000);
    verify_security_framework_valid(exeURL);

    ino_t signedIno = st.st_ino;
    assert(switch_ad_hoc_sign_file(exeURL, @"com.example.other", &error) == SwitchAdHocSignSkipped);
    assert(lstat(exeURL.fileSystemRepresentation, &st) == 0 && st.st_ino == signedIno);
    assert([[NSData dataWithContentsOfURL:exeURL] isEqual:signedExe]);

    TestMachOOptions dylibOpt;
    dylibOpt.filetype = MH_DYLIB;
    dylibOpt.textSize = 0x10000;
    dylibOpt.linkeditFilesize = 0x3fd3;
    dylibOpt.linkeditVmsize = 0x4000;
    NSURL *dylibURL = [root URLByAppendingPathComponent:@"React"];
    assert([build_test_macho(dylibOpt) writeToURL:dylibURL atomically:YES]);
    assert(chmod(dylibURL.fileSystemRepresentation, 0555) == 0);
    assert(switch_ad_hoc_sign_file(dylibURL, @"org.cocoapods.React", &error) == SwitchAdHocSignSigned && !error);
    assert(lstat(dylibURL.fileSystemRepresentation, &st) == 0 && (st.st_mode & 0777) == 0555);
    NSData *signedDylib = [NSData dataWithContentsOfURL:dylibURL];
    verify_slice_signature((const uint8_t *)signedDylib.bytes, signedDylib.length, @"org.cocoapods.React", 0x0, 0x8000);
    verify_security_framework_valid(dylibURL);

    NSMutableData *tampered = [signedExe mutableCopy];
    ((uint8_t *)tampered.mutableBytes)[0x400] ^= 0xffu;
    NSURL *tamperedURL = [root URLByAppendingPathComponent:@"TamperedExec"];
    assert([tampered writeToURL:tamperedURL atomically:YES]);
    assert(check_security_framework_status(tamperedURL, 1u) != 0);

    for (uint32_t nonDynamic : {MH_OBJECT, MH_DSYM}) {
        TestMachOOptions skipOpt;
        skipOpt.filetype = nonDynamic;
        skipOpt.includeLinkedit = false;
        NSData *raw = build_test_macho(skipOpt);
        NSURL *skipURL = [root URLByAppendingPathComponent:[NSString stringWithFormat:@"Skip_%u", nonDynamic]];
        assert([raw writeToURL:skipURL atomically:YES]);
        assert(switch_ad_hoc_sign_file(skipURL, @"skip", &error) == SwitchAdHocSignSkipped);
        assert([[NSData dataWithContentsOfURL:skipURL] isEqual:raw]);
    }
}

static void test_already_signed_untouched(NSURL *root)
{
    TestMachOOptions opt;
    opt.filetype = MH_DYLIB;
    opt.includeCodeSignature = true;
    NSData *original = build_test_macho(opt);
    NSURL *url = [root URLByAppendingPathComponent:@"PreSigned.dylib"];
    assert([original writeToURL:url atomically:YES]);
    struct stat before = {}, after = {};
    assert(lstat(url.fileSystemRepresentation, &before) == 0);

    NSError *error = nil;
    assert(switch_ad_hoc_sign_file(url, @"com.example.presigned", &error) == SwitchAdHocSignSkipped);
    assert(lstat(url.fileSystemRepresentation, &after) == 0 && after.st_ino == before.st_ino);
    assert([[NSData dataWithContentsOfURL:url] isEqual:original]);
}

static void test_failure_modes_preserve_file(NSURL *root)
{
    TestMachOOptions tightOpt;
    tightOpt.filetype = MH_DYLIB;
    tightOpt.textSectionOffset = 264;
    NSData *tight = build_test_macho(tightOpt);
    NSURL *tightURL = [root URLByAppendingPathComponent:@"NoPadding.dylib"];
    assert([tight writeToURL:tightURL atomically:YES]);
    struct stat before = {}, after = {};
    assert(lstat(tightURL.fileSystemRepresentation, &before) == 0);

    NSError *error = nil;
    assert(switch_ad_hoc_sign_file(tightURL, @"com.example.tight", &error) == SwitchAdHocSignFailed && error != nil);
    assert(lstat(tightURL.fileSystemRepresentation, &after) == 0 && after.st_ino == before.st_ino);
    assert([[NSData dataWithContentsOfURL:tightURL] isEqual:tight]);

    TestMachOOptions noLinkeditOpt;
    noLinkeditOpt.filetype = MH_DYLIB;
    noLinkeditOpt.includeLinkedit = false;
    NSData *noLe = build_test_macho(noLinkeditOpt);
    NSURL *noLeURL = [root URLByAppendingPathComponent:@"NoLinkedit.dylib"];
    assert([noLe writeToURL:noLeURL atomically:YES]);
    error = nil;
    assert(switch_ad_hoc_sign_file(noLeURL, @"com.example.nole", &error) == SwitchAdHocSignFailed && error != nil);
    assert([[NSData dataWithContentsOfURL:noLeURL] isEqual:noLe]);

    TestMachOOptions orderOpt;
    orderOpt.filetype = MH_DYLIB;
    orderOpt.extraSegmentAfterLinkedit = true;
    NSData *badOrder = build_test_macho(orderOpt);
    NSURL *badOrderURL = [root URLByAppendingPathComponent:@"BadOrder.dylib"];
    assert([badOrder writeToURL:badOrderURL atomically:YES]);
    error = nil;
    assert(switch_ad_hoc_sign_file(badOrderURL, @"com.example.order", &error) == SwitchAdHocSignFailed && error != nil);
    assert([[NSData dataWithContentsOfURL:badOrderURL] isEqual:badOrder]);
}

static void test_fat_binaries(NSURL *root)
{
    TestMachOOptions arm64Opt;
    arm64Opt.cputype = CPU_TYPE_ARM64;
    arm64Opt.cpusubtype = CPU_SUBTYPE_ARM64_ALL;
    arm64Opt.filetype = MH_DYLIB;

    TestMachOOptions arm64eOpt;
    arm64eOpt.cputype = CPU_TYPE_ARM64;
    arm64eOpt.cpusubtype = CPU_SUBTYPE_ARM64E;
    arm64eOpt.filetype = MH_DYLIB;
    arm64eOpt.linkeditFilesize = 0x123;

    NSData *fat32 = build_fat_binary({{build_test_macho(arm64Opt), 14}, {build_test_macho(arm64eOpt), 14}}, false);
    NSURL *fatURL = [root URLByAppendingPathComponent:@"Universal.dylib"];
    assert([fat32 writeToURL:fatURL atomically:YES]);

    NSError *error = nil;
    assert(switch_ad_hoc_sign_file(fatURL, @"com.example.universal", &error) == SwitchAdHocSignSigned && !error);
    NSData *signedFat = [NSData dataWithContentsOfURL:fatURL];
    const uint8_t *bytes = (const uint8_t *)signedFat.bytes;
    assert(read_be32(bytes) == FAT_MAGIC && read_be32(bytes + 4) == 2u);
    uint32_t off0 = read_be32(bytes + 8 + 8), sz0 = read_be32(bytes + 8 + 12);
    uint32_t off1 = read_be32(bytes + 28 + 8), sz1 = read_be32(bytes + 28 + 12);
    assert((off0 & 0x3fffu) == 0 && (off1 & 0x3fffu) == 0 && off0 + sz0 <= off1 && off1 + sz1 == signedFat.length);
    verify_slice_signature(bytes + off0, sz0, @"com.example.universal", 0x0, 0x4000);
    verify_slice_signature(bytes + off1, sz1, @"com.example.universal", 0x0, 0x4000);
    verify_security_framework_valid(fatURL);
    assert(switch_ad_hoc_sign_file(fatURL, @"com.example.universal", &error) == SwitchAdHocSignSkipped);

    TestMachOOptions signedArm64Opt = arm64Opt;
    signedArm64Opt.includeCodeSignature = true;
    NSData *preSignedSlice = build_test_macho(signedArm64Opt);
    NSData *partialFat = build_fat_binary({{preSignedSlice, 14}, {build_test_macho(arm64eOpt), 14}}, false);
    NSURL *partialURL = [root URLByAppendingPathComponent:@"PartialFat.dylib"];
    assert([partialFat writeToURL:partialURL atomically:YES]);
    assert(switch_ad_hoc_sign_file(partialURL, @"com.example.partial", &error) == SwitchAdHocSignSigned && !error);
    NSData *signedPartial = [NSData dataWithContentsOfURL:partialURL];
    const uint8_t *pbytes = (const uint8_t *)signedPartial.bytes;
    uint32_t poff0 = read_be32(pbytes + 8 + 8), psz0 = read_be32(pbytes + 8 + 12);
    uint32_t poff1 = read_be32(pbytes + 28 + 8), psz1 = read_be32(pbytes + 28 + 12);
    assert(psz0 == preSignedSlice.length && memcmp(pbytes + poff0, preSignedSlice.bytes, preSignedSlice.length) == 0);
    verify_slice_signature(pbytes + poff1, psz1, @"com.example.partial", 0x0, 0x4000);

    TestMachOOptions x64Opt;
    x64Opt.cputype = CPU_TYPE_X86_64;
    x64Opt.cpusubtype = CPU_SUBTYPE_X86_64_ALL;
    x64Opt.filetype = MH_DYLIB;
    NSData *fatUniversal = build_fat_binary({{build_test_macho(arm64Opt), 14}, {build_test_macho(x64Opt), 12}}, false);
    NSURL *universalURL = [root URLByAppendingPathComponent:@"ArmX64.dylib"];
    assert([fatUniversal writeToURL:universalURL atomically:YES]);
    assert(switch_ad_hoc_sign_file(universalURL, @"com.example.armx64", &error) == SwitchAdHocSignSigned && !error);
    verify_security_framework_valid(universalURL);

    NSMutableData *arm32 = [NSMutableData dataWithLength:0x100];
    uint32_t mh32[] = {MH_MAGIC, (uint32_t)CPU_TYPE_ARM, (uint32_t)CPU_SUBTYPE_ARM_V7, MH_DYLIB, 0, 0, 0};
    memcpy(arm32.mutableBytes, mh32, sizeof(mh32));
    NSData *mixedFat = build_fat_binary({{arm32, 12}, {build_test_macho(arm64Opt), 14}}, true);
    NSURL *mixedURL = [root URLByAppendingPathComponent:@"Mixed64.dylib"];
    assert([mixedFat writeToURL:mixedURL atomically:YES]);
    assert(switch_ad_hoc_sign_file(mixedURL, @"com.example.mixed", &error) == SwitchAdHocSignSigned && !error);
    NSData *signedMixed = [NSData dataWithContentsOfURL:mixedURL];
    const uint8_t *mbytes = (const uint8_t *)signedMixed.bytes;
    assert(read_be32(mbytes) == FAT_MAGIC_64 && read_be32(mbytes + 4) == 2u);
    uint64_t moff0 = read_be64(mbytes + 8 + 8), msz0 = read_be64(mbytes + 8 + 16);
    uint64_t moff1 = read_be64(mbytes + 40 + 8), msz1 = read_be64(mbytes + 40 + 16);
    assert(msz0 == arm32.length && memcmp(mbytes + moff0, arm32.bytes, arm32.length) == 0);
    verify_slice_signature(mbytes + moff1, (size_t)msz1, @"com.example.mixed", 0x0, 0x4000);

    const uint8_t javaClass[] = {0xca, 0xfe, 0xba, 0xbe, 0x00, 0x00, 0x00, 0x3d, 0x00, 0x10, 0x0a, 0x00};
    NSData *javaData = [NSData dataWithBytes:javaClass length:sizeof(javaClass)];
    NSURL *javaURL = [root URLByAppendingPathComponent:@"Sample.class"];
    assert([javaData writeToURL:javaURL atomically:YES]);
    assert(switch_ad_hoc_sign_file(javaURL, @"Sample.class", &error) == SwitchAdHocSignSkipped);
    assert([[NSData dataWithContentsOfURL:javaURL] isEqual:javaData]);
}

static void write_plist(NSURL *dir, NSDictionary *dict)
{
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:dict
                                                              format:NSPropertyListXMLFormat_v1_0
                                                             options:0
                                                               error:nil];
    assert(data && [data writeToURL:[dir URLByAppendingPathComponent:@"Info.plist"] atomically:YES]);
}

static void test_bundle_walk_and_symlinks(NSURL *root)
{
    NSFileManager *fm = [NSFileManager defaultManager];
    NSURL *outsideDir = [root URLByAppendingPathComponent:@"Outside"];
    NSURL *appDir = [root URLByAppendingPathComponent:@"Warp.app"];
    NSURL *reactDir = [appDir URLByAppendingPathComponent:@"Frameworks/React.framework"];
    NSURL *signedDir = [appDir URLByAppendingPathComponent:@"Frameworks/Signed.framework"];
    NSURL *widgetDir = [appDir URLByAppendingPathComponent:@"PlugIns/ShiftWidget.appex"];
    for (NSURL *dir in @[ outsideDir, appDir, reactDir, signedDir, widgetDir ])
        assert([fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil]);

    write_plist(appDir, @{@"CFBundleIdentifier" : @"com.example.warp", @"CFBundleExecutable" : @"Warp"});
    write_plist(reactDir, @{@"CFBundleIdentifier" : @"org.cocoapods.React", @"CFBundleExecutable" : @"React"});
    write_plist(widgetDir,
                @{@"CFBundleIdentifier" : @"com.example.warp.widget", @"CFBundleExecutable" : @"ShiftWidget"});

    TestMachOOptions exeOpt;
    exeOpt.filetype = MH_EXECUTE;
    TestMachOOptions dylibOpt;
    dylibOpt.filetype = MH_DYLIB;
    TestMachOOptions signedOpt = dylibOpt;
    signedOpt.includeCodeSignature = true;

    NSURL *mainURL = [appDir URLByAppendingPathComponent:@"Warp"];
    NSURL *reactURL = [reactDir URLByAppendingPathComponent:@"React"];
    NSURL *extraDylibURL = [appDir URLByAppendingPathComponent:@"Frameworks/libextra.dylib"];
    NSURL *widgetURL = [widgetDir URLByAppendingPathComponent:@"ShiftWidget"];
    NSURL *preSignedURL = [signedDir URLByAppendingPathComponent:@"Signed"];
    NSURL *outsideMachO = [outsideDir URLByAppendingPathComponent:@"UntouchedOutside"];
    NSURL *plainAsset = [appDir URLByAppendingPathComponent:@"README"];
    NSURL *stubMachO = [appDir URLByAppendingPathComponent:@"Truncated"];

    NSData *preSignedData = build_test_macho(signedOpt);
    NSData *outsideData = build_test_macho(dylibOpt);
    NSData *plainData = [@"hello world" dataUsingEncoding:NSUTF8StringEncoding];
    uint32_t rawMagic = MH_MAGIC_64;
    NSData *stubData = [NSData dataWithBytes:&rawMagic length:sizeof(rawMagic)];

    assert([build_test_macho(exeOpt) writeToURL:mainURL atomically:YES]);
    assert([build_test_macho(dylibOpt) writeToURL:reactURL atomically:YES]);
    assert([build_test_macho(dylibOpt) writeToURL:extraDylibURL atomically:YES]);
    assert([build_test_macho(exeOpt) writeToURL:widgetURL atomically:YES]);
    assert([preSignedData writeToURL:preSignedURL atomically:YES]);
    assert([outsideData writeToURL:outsideMachO atomically:YES]);
    assert([plainData writeToURL:plainAsset atomically:YES]);
    assert([stubData writeToURL:stubMachO atomically:YES]);

    assert(symlink(outsideMachO.fileSystemRepresentation,
                   [appDir URLByAppendingPathComponent:@"Frameworks/Linked.dylib"].fileSystemRepresentation) == 0);
    assert(symlink(outsideDir.fileSystemRepresentation,
                   [appDir URLByAppendingPathComponent:@"LinkedOutsideDir"].fileSystemRepresentation) == 0);

    NSError *error = nil;
    assert(switch_ad_hoc_sign_bundle(appDir, @"Warp", @"com.example.warp", &error) && !error);

    NSData *mainSigned = [NSData dataWithContentsOfURL:mainURL];
    NSData *reactSigned = [NSData dataWithContentsOfURL:reactURL];
    NSData *extraSigned = [NSData dataWithContentsOfURL:extraDylibURL];
    NSData *widgetSigned = [NSData dataWithContentsOfURL:widgetURL];
    verify_slice_signature((const uint8_t *)mainSigned.bytes, mainSigned.length, @"com.example.warp", 0x1, 0x4000);
    verify_slice_signature((const uint8_t *)reactSigned.bytes, reactSigned.length, @"org.cocoapods.React", 0x0, 0x4000);
    verify_slice_signature((const uint8_t *)extraSigned.bytes, extraSigned.length, @"libextra.dylib", 0x0, 0x4000);
    verify_slice_signature((const uint8_t *)widgetSigned.bytes, widgetSigned.length, @"com.example.warp.widget", 0x1,
                           0x4000);
    // kSecCSCheckAllArchitectures (1) | kSecCSDoNotValidateResources (4): these bundles have no CodeResources seal.
    for (NSURL *signedURL in @[ mainURL, reactURL, extraDylibURL, widgetURL ])
        verify_security_framework_valid(signedURL, 1u | 4u);

    assert([[NSData dataWithContentsOfURL:preSignedURL] isEqual:preSignedData]);
    assert([[NSData dataWithContentsOfURL:outsideMachO] isEqual:outsideData]);
    assert([[NSData dataWithContentsOfURL:plainAsset] isEqual:plainData]);
    assert([[NSData dataWithContentsOfURL:stubMachO] isEqual:stubData]);

    NSURL *directLink = [appDir URLByAppendingPathComponent:@"Frameworks/Linked.dylib"];
    assert(switch_ad_hoc_sign_file(directLink, @"linked", &error) == SwitchAdHocSignSkipped);
    assert([[NSData dataWithContentsOfURL:outsideMachO] isEqual:outsideData]);

    NSDirectoryEnumerator *enumerator = [fm enumeratorAtURL:appDir
                                 includingPropertiesForKeys:nil
                                                    options:0
                                               errorHandler:nil];
    for (NSURL *item in enumerator)
        assert(![item.lastPathComponent hasPrefix:@".SwitchSign."]);

    NSURL *badBundle = [root URLByAppendingPathComponent:@"BadPadding.app"];
    assert([fm createDirectoryAtURL:badBundle withIntermediateDirectories:YES attributes:nil error:nil]);
    TestMachOOptions tightOpt;
    tightOpt.filetype = MH_DYLIB;
    tightOpt.textSectionOffset = 264;
    NSData *tightData = build_test_macho(tightOpt);
    NSURL *tightURL = [badBundle URLByAppendingPathComponent:@"libtight.dylib"];
    assert([tightData writeToURL:tightURL atomically:YES]);
    error = nil;
    assert(!switch_ad_hoc_sign_bundle(badBundle, nil, nil, &error) && error != nil);
    assert([[NSData dataWithContentsOfURL:tightURL] isEqual:tightData]);
}

int main(void)
{
    @autoreleasepool {
        char temporary[] = "/private/tmp/switch-adhoc-sign.XXXXXX";
        assert(mkdtemp(temporary));
        NSURL *root = [NSURL fileURLWithPath:@(temporary) isDirectory:YES];
        test_thin_executables_and_dylibs(root);
        test_already_signed_untouched(root);
        test_failure_modes_preserve_file(root);
        test_fat_binaries(root);
        test_bundle_walk_and_symlinks(root);
        assert([[NSFileManager defaultManager] removeItemAtURL:root error:nil]);
    }
    return 0;
}
