// SPDX-License-Identifier: MIT
// See compiler_codegen.h.
#import "compiler_codegen.h"

#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <os/log.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/stat.h>
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
#include <sys/sysctl.h>
#endif
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include "MetalABI.h"
#include "SwitchCompileReply.h"
#include "TegraGM20BCompilerABI.h"
#include "compiler_large_stack.h"
#include "../codegen_request.h"
#include "../library_entry.h"

namespace switch_compiler {
namespace {

using Reply = void (^)(int32_t status, const void *reply, size_t length, const char *message);
using Create = void *(*)(const char *);
using Build = void (*)(void *, void *, uint32_t, const void *, size_t, Reply);

os_log_t logger()
{
    static os_log_t l = os_log_create("com.brunostjohn.switch.TegraGM20BMetal", "compiler");
    return l;
}

// A kept reply (m2v's frontend NBCompileReplyHeader, which the seed ships and tools/gpu/shaders/replies.py reads): "NSC1",
// the warnings' and the metallib's sizes and the SHA-256 of both, then both. The device leaves the digest zero and reads
// none: a reply it reads came from its own writer (synced, renamed in) or the seed's.
struct ReplyHeader {
    uint32_t magic, warningBytes;
    uint64_t metallibBytes;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
};

static_assert(sizeof(ReplyHeader) == 48, "the reply file's header");
constexpr uint32_t kReplyMagic = 0x3143534e;

bool machHeaderUuid(const mach_header_64 *header, size_t maxBytes, uint8_t uuid[16])
{
    if (!header || maxBytes < sizeof(mach_header_64) || header->magic != MH_MAGIC_64)
        return false;
    if (header->sizeofcmds > maxBytes - sizeof(mach_header_64))
        return false;
    const uint8_t *command = reinterpret_cast<const uint8_t *>(header + 1);
    const uint8_t *const end = command + header->sizeofcmds;
    for (uint32_t i = 0; i < header->ncmds; i++) {
        if (size_t(end - command) < sizeof(load_command))
            return false;
        const auto *lc = reinterpret_cast<const load_command *>(command);
        if (lc->cmdsize < sizeof(load_command) || lc->cmdsize > size_t(end - command))
            return false;
        if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(uuid_command)) {
            memcpy(uuid, reinterpret_cast<const uuid_command *>(command)->uuid, 16);
            return std::any_of(uuid, uuid + 16, [](uint8_t b) {
                return b != 0;
            });
        }
        command += lc->cmdsize;
    }
    return false;
}

bool compilerUuid(const void *symbol, uint8_t uuid[16])
{
    Dl_info info = {};
    if (!dladdr(symbol, &info) || !info.dli_fbase)
        return false;
    const auto *header = static_cast<const mach_header_64 *>(info.dli_fbase);
    if (header->magic != MH_MAGIC_64)
        return false;
    return machHeaderUuid(header, sizeof(mach_header_64) + size_t(header->sizeofcmds), uuid);
}

// Read LC_UUID of `imagePath` from the process's already-mapped dyld shared cache without dlopen()ing it.
bool sharedCacheImageUuid(const char *imagePath, uint8_t uuid[16])
{
    using GetCacheRange = const void *(*)(size_t *);
    const auto getCacheRange = reinterpret_cast<GetCacheRange>(dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range"));
    if (!getCacheRange)
        return false;
    size_t cacheLen = 0;
    const auto *cache = static_cast<const uint8_t *>(getCacheRange(&cacheLen));
    if (!cache || cacheLen < 0x1D0 || memcmp(cache, "dyld_v1", 7) != 0)
        return false;
    uint32_t mappingOffset = 0;
    memcpy(&mappingOffset, cache + 0x10, sizeof mappingOffset);
    if (mappingOffset > cacheLen - 8)
        return false;
    uint64_t firstAddress = 0;
    memcpy(&firstAddress, cache + mappingOffset, sizeof firstAddress);
    const uintptr_t slide = uintptr_t(cache) - uintptr_t(firstAddress);
    uint32_t imagesOffset = 0, imagesCount = 0;
    if (mappingOffset > 0x1C0) {
        memcpy(&imagesOffset, cache + 0x1C0, sizeof imagesOffset);
        memcpy(&imagesCount, cache + 0x1C4, sizeof imagesCount);
    }
    if (!imagesCount) {
        memcpy(&imagesOffset, cache + 0x18, sizeof imagesOffset);
        memcpy(&imagesCount, cache + 0x1C, sizeof imagesCount);
    }
    if (!imagesCount || imagesOffset > cacheLen || uint64_t(imagesCount) * 32 > cacheLen - imagesOffset)
        return false;
    const size_t wantLen = strlen(imagePath);
    for (uint32_t i = 0; i < imagesCount; ++i) {
        const uint8_t *info = cache + imagesOffset + size_t(i) * 32;
        uint64_t address = 0;
        uint32_t pathOffset = 0;
        memcpy(&address, info, sizeof address);
        memcpy(&pathOffset, info + 24, sizeof pathOffset);
        if (pathOffset >= cacheLen)
            continue;
        const char *path = reinterpret_cast<const char *>(cache + pathOffset);
        const size_t avail = cacheLen - pathOffset;
        if (strnlen(path, avail) != wantLen || memcmp(path, imagePath, wantLen) != 0)
            continue;
        const uintptr_t mhAddr = uintptr_t(address) + slide;
        const uintptr_t baseAddr = uintptr_t(cache);
        if (mhAddr < baseAddr || mhAddr - baseAddr > cacheLen)
            return false;
        return machHeaderUuid(reinterpret_cast<const mach_header_64 *>(mhAddr), cacheLen - (mhAddr - baseAddr), uuid);
    }
    return false;
}

std::string replyName(const uint8_t uuid[16], uint32_t type, const std::string &request)
{
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    CC_SHA256_Update(&c, uuid, 16);
    CC_SHA256_Update(&c, &type, sizeof type);
    CC_SHA256_Update(&c, request.data(), CC_LONG(request.size()));
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &c);
    return switch_compile_reply::hex(digest, sizeof digest) + ".reply";
}

bool readReply(const std::string &dir, const std::string &name, gm20b::MadeLibrary &out)
{
    if (dir.empty())
        return false;
    NSData *file = [NSData dataWithContentsOfFile:@((dir + "/" + name).c_str())
                                          options:NSDataReadingMappedIfSafe
                                            error:nil];
    ReplyHeader h;
    if (file.length < sizeof h)
        return false;
    memcpy(&h, file.bytes, sizeof h);
    if (h.magic != kReplyMagic || !h.metallibBytes ||
        sizeof h + uint64_t(h.warningBytes) + h.metallibBytes != file.length)
        return false;
    const auto *payload = static_cast<const char *>(file.bytes) + sizeof h;
    out.warnings.assign(payload, h.warningBytes);
    out.metallib.assign(payload + h.warningBytes, size_t(h.metallibBytes));
    return true;
}

#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
std::string osBuild()
{
    char value[128] = {};
    size_t bytes = sizeof value;
    return sysctlbyname("kern.osversion", value, &bytes, nullptr, 0) == 0 && bytes && bytes <= sizeof value &&
                   value[bytes - 1] == 0
               ? std::string(value)
               : std::string();
}
#endif

bool writeSynced(const std::string &path, NSData *bytes)
{
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0)
        return false;
    const auto *at = static_cast<const uint8_t *>(bytes.bytes);
    size_t left = bytes.length;
    while (left) {
        const ssize_t wrote = write(fd, at, left);
        if (wrote <= 0)
            break;
        at += wrote;
        left -= size_t(wrote);
    }
    const bool written = left == 0 && fsync(fd) == 0;
    close(fd);
    return written;
}

// Written beside its name, synced and renamed in, then its request and provenance (SwitchCompileReply.h) as the harvest
// reads them
void keepReply(const std::string &dir, const std::string &name, const uint8_t uuid[16], uint32_t type,
               const std::string &request, const gm20b::MadeLibrary &made)
{
    ReplyHeader h = {kReplyMagic, uint32_t(made.warnings.size()), made.metallib.size(), {}};
    NSMutableData *file = [NSMutableData dataWithCapacity:sizeof h + made.warnings.size() + made.metallib.size()];
    [file appendBytes:&h length:sizeof h];
    [file appendBytes:made.warnings.data() length:made.warnings.size()];
    [file appendBytes:made.metallib.data() length:made.metallib.size()];
    static std::atomic<uint64_t> tempSeq{0};
    const std::string path = dir + "/" + name,
                      temporary = path + "." + std::to_string(getpid()) + "." +
                                  std::to_string(tempSeq.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    if (!writeSynced(temporary, file) || rename(temporary.c_str(), path.c_str())) {
        unlink(temporary.c_str());
        return;
    }
#if !defined(SWITCH_DEBUG) || SWITCH_DEBUG
    NSData *metallib = [NSData dataWithBytesNoCopy:const_cast<char *>(made.metallib.data())
                                            length:made.metallib.size()
                                      freeWhenDone:NO];
    static const std::string build = osBuild();
    switch_compile_reply::write(dir, name, uuid, type, request.data(), request.size(), file, metallib, build,
                                SWITCH_METAL_KIND);
#else
    (void)uuid;
    (void)type;
    (void)request;
#endif
}

struct PendingReply {
    std::string dir, name, request;
    uint8_t uuid[16];
    uint32_t type;
    gm20b::MadeLibrary made;
};

struct Answer {
    bool called = false, refused = false;
    std::string log;
    gm20b::MadeLibrary made;
};

// The reply, to a block called before the request returns: a header whose u32s at 8 and 12 are its own size and that of
// the warnings after it, then the metallib
void answered(Answer &a, int32_t status, const uint8_t *reply, size_t length, const char *message)
{
    a.called = true;
    uint32_t header = 0, warnings = 0;
    if (reply && length >= 16) {
        memcpy(&header, reply + 8, 4);
        memcpy(&warnings, reply + 12, 4);
    }
    if (status || !reply || length < 16 || uint64_t(header) + warnings >= length) {
        a.refused = true;
        a.log = message && *message ? message : "the Metal compiler failed (status " + std::to_string(status) + ")";
        return;
    }
    a.made.warnings.assign(reinterpret_cast<const char *>(reply) + header, warnings);
    a.made.metallib.assign(reinterpret_cast<const char *>(reply) + header + warnings, length - header - warnings);
}

}  // namespace

struct CodeGen::State {
    CodeGenPaths paths;
    std::mutex loadLock;
    LargeStackWorker worker;
    dispatch_queue_t replyQueue = nullptr;
    std::atomic<bool> loaded{false};
    std::atomic<bool> uuidChecked{false};
    bool hasPreloadedUuid = false;
    uint8_t preloadedUuid[16] = {};
    std::string refusal;
    Create create = nullptr;
    Build build = nullptr;
    void *service = nullptr;
    uint8_t uuid[16] = {};

    ~State()
    {
        if (replyQueue)
            dispatch_sync(replyQueue, ^{
                          });
    }

    bool resolveUuid(uint8_t out[16]);
    bool load(std::string &why);
};

bool CodeGen::State::resolveUuid(uint8_t out[16])
{
    if (loaded.load(std::memory_order_acquire) && build) {
        memcpy(out, uuid, sizeof uuid);
        return true;
    }
    if (!uuidChecked.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> guard(loadLock);
        if (!uuidChecked.load(std::memory_order_relaxed)) {
            hasPreloadedUuid = sharedCacheImageUuid(SWITCH_METAL_COMPILER, preloadedUuid);
            uuidChecked.store(true, std::memory_order_release);
        }
    }
    if (!hasPreloadedUuid)
        return false;
    memcpy(out, preloadedUuid, sizeof preloadedUuid);
    return true;
}

bool CodeGen::State::load(std::string &why)
{
    if (loaded.load(std::memory_order_acquire))
        return build ? true : (why = refusal, false);
    std::lock_guard<std::mutex> guard(loadLock);
    if (loaded.load(std::memory_order_relaxed))
        return build ? true : (why = refusal, false);
#if SWITCH_DEBUG
    const uint64_t began = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#endif
    void *library = dlopen(SWITCH_METAL_COMPILER, RTLD_LAZY | RTLD_LOCAL);
    create = library ? reinterpret_cast<Create>(dlsym(library, "MTLCodeGenServiceCreate")) : nullptr;
    Build found = library ? reinterpret_cast<Build>(dlsym(library, "MTLCodeGenServiceBuildRequest")) : nullptr;
    if (!create || !found || !compilerUuid(reinterpret_cast<const void *>(found), uuid)) {
        refusal = std::string("the system's Metal compiler did not load from " SWITCH_METAL_COMPILER ": ") +
                  (library ? "no code generation service" : dlerror());
        os_log_error(logger(), "SwitchShaderCompiler: %{public}s", refusal.c_str());
        loaded.store(true, std::memory_order_release);
        return why = refusal, false;
    }
    build = found;
    for (const std::string *dir : {&paths.modules, &paths.replies})
        mkdir(dir->c_str(), 0700);
#if SWITCH_DEBUG
    os_log(logger(), "SwitchShaderCompiler: the system's Metal compiler loaded for its first library in %llu ms",
           (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - began) / 1000000));
#endif
    loaded.store(true, std::memory_order_release);
    return true;
}

CodeGen::CodeGen(CodeGenPaths paths) : state_(std::make_unique<State>())
{
    state_->paths = std::move(paths);
    dispatch_queue_attr_t attr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_BACKGROUND, 0);
    state_->replyQueue = dispatch_queue_create("com.brunostjohn.switch.shadercompiler.replies", attr);
}

CodeGen::~CodeGen() = default;

int32_t CodeGen::make(const Prepared &p, std::string &entry, std::string &why)
{
    State &s = *state_;
    const gm20b::CompileRequest &r = p.request;
    const std::string request = r.codeGenType == gm20b::kCodeGenSource
                                    ? gm20b::codegen::withModuleCache(r.codeGen, s.paths.modules)
                                    : r.codeGen;
    if (request.empty())
        return why = "a library request the front end cannot read", TegraGM20BCompileUnavailable;
    uint8_t preUuid[16] = {};
    const bool hadPreUuid = s.resolveUuid(preUuid);
    gm20b::MadeLibrary kept;
    if (hadPreUuid) {
        const std::string preName = replyName(preUuid, r.codeGenType, request);
        if (readReply(s.paths.replies, preName, kept) || readReply(s.paths.seed, preName, kept)) {
            entry = gm20b::encodeLibraryEntry(p.content, &kept, "");
            return TegraGM20BCompileMade;
        }
    }
    if (!s.load(why))
        return TegraGM20BCompileUnavailable;
    const std::string name = replyName(s.uuid, r.codeGenType, request);
    if ((!hadPreUuid || memcmp(preUuid, s.uuid, sizeof s.uuid) != 0) &&
        (readReply(s.paths.replies, name, kept) || readReply(s.paths.seed, name, kept))) {
        entry = gm20b::encodeLibraryEntry(p.content, &kept, "");
        return TegraGM20BCompileMade;
    }
    Answer a;
    bool serviceOk = true;
    Answer *answer = &a;
    // LargeStackWorker serializes front-end access and propagates waiter QoS overrides across queued calls.
    const bool ran = s.worker.run([&] {
        @autoreleasepool {
            if (!s.service && !(s.service = s.create("SwitchShaderCompiler"))) {
                serviceOk = false;
                return;
            }
            s.build(s.service, nullptr, r.codeGenType, request.data(), request.size(),
                    ^(int32_t status, const void *reply, size_t length, const char *message) {
                        answered(*answer, status, static_cast<const uint8_t *>(reply), length, message);
                    });
        }
    });
    if (!serviceOk)
        return why = "the system's Metal compiler made no code generation service", TegraGM20BCompileUnavailable;
    if (!ran)
        return why = "no thread for the system's Metal compiler", TegraGM20BCompileFailed;
    if (!a.called)
        return why = "the system's Metal compiler did not answer", TegraGM20BCompileFailed;
    if (a.refused) {
        why = a.log;
        entry = gm20b::encodeLibraryEntry(p.content, nullptr, a.log);
        return TegraGM20BCompileRefused;
    }
    entry = gm20b::encodeLibraryEntry(p.content, &a.made, "");
    if (s.replyQueue) {
        auto pending = std::make_shared<PendingReply>();
        pending->dir = s.paths.replies;
        pending->name = name;
        memcpy(pending->uuid, s.uuid, sizeof pending->uuid);
        pending->type = r.codeGenType;
        pending->request = request;
        pending->made = std::move(a.made);
        dispatch_async(s.replyQueue, ^{
            @autoreleasepool {
                keepReply(pending->dir, pending->name, pending->uuid, pending->type, pending->request, pending->made);
            }
        });
    } else {
        keepReply(s.paths.replies, name, s.uuid, r.codeGenType, request, a.made);
    }
    return TegraGM20BCompileMade;
}

uint64_t CodeGen::raiseWorker(pthread_t caller, uint32_t qos)
{
    return state_->worker.raise(caller, qos_class_t(qos));
}

void CodeGen::lowerWorker(uint64_t token)
{
    state_->worker.lower(token);
}

}  // namespace switch_compiler
