// SPDX-License-Identifier: MIT
// See TegraGM20BMetalComplete.h.
#import "TegraGM20BMetalComplete.h"

#include <algorithm>
#include <cstring>
#include "TegraGM20BMetalInternal.h"
#include "TegraGM20BMetalRenderKey.h"
#include "answer_class.h"
#include "ca_catch_all.h"
#include "compute.h"
#include "gpu.h"

namespace gm20b {
namespace {

// TegraGM20BMetalDirect.mm Direct::kernel's reason for a translation the bridge fails
const std::string kTranslationFails = "m2v refused its translation: fails: ";

constexpr uint64_t kCacheCap = 8u << 20;

// A compute key (compute_key.h) with its function constants moved last: a log line cut short keeps its shape and bindings
std::string constantsLast(const std::string &key)
{
    const size_t constants = key.find(" | "), shape = key.find(" | max=");
    if (constants == std::string::npos || shape == std::string::npos || shape < constants)
        return key;
    return key.substr(0, constants) + key.substr(shape) + " | constants" +
           key.substr(constants + 2, shape - constants - 2);
}

uint32_t asyncCreationQos(qos_class_t qos)
{
    if (qos == QOS_CLASS_UNSPECIFIED || qos > QOS_CLASS_USER_INITIATED)
        return uint32_t(QOS_CLASS_USER_INITIATED);
    if (qos < QOS_CLASS_UTILITY)
        return uint32_t(QOS_CLASS_UTILITY);
    return uint32_t(qos);
}

}  // namespace

#if SWITCH_METAL_STATS
void logHarvestParts(uint64_t name, NSString *label, const std::string &key)
{
    std::string text = std::string("label=") + (label.length ? label.UTF8String : "-");
    std::replace(text.begin(), text.end(), ' ', '_');
    text += " " + key;
    constexpr size_t kPart = 700;
    const size_t parts = (text.size() + kPart - 1) / kPart;
    for (size_t i = 0; i < parts; i++)
        os_log(gm20bLog(), "SwitchMetal: harvest %016llx %zu/%zu %{public}s", (unsigned long long)name, i + 1, parts,
               text.substr(i * kPart, kPart).c_str());
}
#endif

#if SWITCH_METAL_DIAGNOSTICS
void Completion::logInProcessCa(const Ask &a, const CacheKey &k, RecordCache::Found found)
{
    NSString *label = a.descriptor.label ?: a.facade.label;
    const char *utf8 = label.length ? label.UTF8String : nullptr;
    if (!caLabelSpec(utf8))
        return;
    {
        std::lock_guard<gm20b::UnfairMutex> hold(inProcessCaLock_);
        if (!inProcessCaSeen_.insert(utf8).second)
            return;
    }
    gInProcessCaLogged.fetch_add(1, std::memory_order_relaxed);
#if SWITCH_METAL_STATS
    os_log(gm20bLog(), "SwitchMetal: in-process state the pack lacks %016llx (%{public}s): label=%{public}s",
           (unsigned long long)k.name(), found == RecordCache::Found::Record ? "record" : "refusal", utf8);
#else
    (void)k;
    (void)found;
#endif
}
#endif

Completion::Completion(Device &device, const char *cacheDir, uint64_t stack, const char *seedDir,
                       std::function<std::string()> resolveCacheDir)
    : device_(device), stack_(stack), queue_(answerQueue("com.brunostjohn.switch.gm20b.complete")),
      persistenceQueue_(
          dispatch_queue_create("com.brunostjohn.switch.gm20b.kernel-cache",
                                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0))),
      pending_(dispatch_group_create()), forms_(dispatch_group_create())
{
    const bool writable = !resolveCacheDir && cacheDir && *cacheDir && cache_.attach(cacheDir, stack_, kCacheCap, true);
    if (seedDir && *seedDir)
        cache_.attachSeed(seedDir, stack_);
    compiler_ = std::make_unique<Compiler>(&cache_, [](const CacheKey &, RuntimeRecord &, std::string &why) {
        why = "a client makes no state";
        return Compiler::Outcome::Failed;
    });
    const gm20b::Kernel &kernel = device_.kernel();
    remote_ = std::make_shared<Remote>(
        KernelTransport{kernel.connection(), kernel.tunnelled(), kernel.tunnelSelector()}, stack_);
    Remote *remote = remote_.get();
    const RecordCache *cache = &cache_;
    device_.runSlotsFrom([remote, cache](const uint8_t *slot, uint32_t size, const uint8_t *&mapping, uint64_t &bytes) {
        const uint8_t *found = remote->findSlot(slot, size, mapping, bytes);
        return found ? found : cache->findSeedSlot(slot, size, mapping, bytes);
    });
    if (!remote_->serving())
        os_log_error(
            gm20bLog(),
            "SwitchMetal: %{public}s has no shader compiler this boot: a state its pack, seed and store lack fails "
            "its creation",
            getprogname());
    if (resolveCacheDir) {
        auto resolver = std::make_shared<std::function<std::string()>>(std::move(resolveCacheDir));
        dispatch_async(persistenceQueue_, ^{
            if (stopping_.load(std::memory_order_acquire))
                return;
            const std::string resolved = (*resolver)();
            if (resolved.empty())
                return;
            if (cache_.attach(resolved, stack_, kCacheCap, true))
                cache_.tidy();
            else
                NSLog(@"TegraGM20BMetal: raw records kept in memory only: %s takes no entry", resolved.c_str());
        });
    } else if (writable) {
        dispatch_async(persistenceQueue_, ^{
            cache_.tidy();
        });
    } else if (cacheDir && *cacheDir) {
        NSLog(@"TegraGM20BMetal: raw records kept in memory only: %s takes no entry", cacheDir);
    }
}

Completion::~Completion()
{
    device_.runSlotsFrom(nullptr);
    stopping_.store(true, std::memory_order_release);
    compiler_->drain();
    dispatch_group_wait(pending_, DISPATCH_TIME_FOREVER);
    dispatch_group_wait(forms_, DISPATCH_TIME_FOREVER);
    dispatch_sync(persistenceQueue_, ^{
                  });
    compiler_.reset();
}

// The state's key: the build, both functions' AIR (their entries' HASH tags in the metallibs they were made from) and
// the pack key, which a state of no framework's library gets both AIR hashes appended to, and a state linking functions
// each linked one's. False: a function the driver cannot name the AIR of (made from no metallib's bytes, or not one
// of them)
bool Completion::keyOf(Ask &a, CacheKey &k)
{
    if (!renderCacheKey(a.facade, a.key, a.own, stack_, k, gm20bFunctionSource))
        return false;
    a.key = k.key;
    return true;
}

struct Completion::Pending {
    Pending(dispatch_group_t group, Ready ready, bool creation)
        : group(group), ready(std::move(ready)), creation(creation)
    {
        dispatch_group_enter(group);
    }

    ~Pending()
    {
        dispatch_group_leave(group);
    }

    dispatch_group_t group;
    Ready ready;
    // a state's creation, which a failure ends (Metal's error) where a variant's ask tries again
    const bool creation;
};

void Completion::ask(Ask asked, std::function<void(Pipeline *)> ready)
{
    asked.qos = uint32_t(qos_class_self());
    request(std::move(asked), std::make_shared<Pending>(
                                  pending_,
                                  [ready = std::move(ready)](Pipeline *made, const std::string &) {
                                      ready(made);
                                  },
                                  false));
}

void Completion::askVariant(Ask asked, Ready ready)
{
    if (!asked.qos)
        asked.qos = uint32_t(qos_class_self());
    request(std::move(asked), std::make_shared<Pending>(pending_, std::move(ready), false));
}

void Completion::create(Ask asked, Ready ready)
{
    asked.qos = asyncCreationQos(qos_class_self());
    asked.waited = true;
    request(std::move(asked), std::make_shared<Pending>(pending_, std::move(ready), true));
}

// Why an ask of `k` that came to nothing failed, "" where it was refused
std::string Completion::failureOf(const CacheKey &k, bool creation)
{
    if (remote_->declined())
        return kNoCompilerComes;
    RuntimeRecord record;
    std::string why;
    if (compiler_->lookup(k, record, why) != RecordCache::Found::Refusal)
        return "the state's compile could not run";
    return creation ? "the shader compiler refused the state" + (why.empty() ? std::string() : ": " + why) : "";
}

void Completion::request(Ask asked, std::shared_ptr<Pending> pending)
{
    asyncAt(queue_, asked.qos, ^{
        if (stopping_.load(std::memory_order_acquire)) {
            pending->ready(nullptr, pending->creation ? "the shader compiler's client is stopping" : "");
            return;
        }
        Ask a = asked;
        CacheKey k;
        if (!keyOf(a, k)) {
            pending->ready(nullptr, pending->creation ? kInexpressible : "");
            return;
        }
        // the installed seed's, this process's or the disk's answer, kept in the process table
        RuntimeRecord known;
        std::string why;
        bool seeded = false;
        if (const RecordCache::Found found = compiler_->lookup(k, known, why, &seeded);
            found != RecordCache::Found::None) {
            SWITCH_METAL_DIAGNOSTIC(logInProcessCa(a, k, found));
            if (found == RecordCache::Found::Record)
                place(a, k, std::make_shared<const RuntimeRecord>(std::move(known)), a.qos, pending, !seeded);
            else
                pending->ready(nullptr, failureOf(k, pending->creation));
            return;
        }
        if (!remote_->serving()) {
            pending->ready(nullptr, kNoCompilerComes);
            return;
        }
        remoteLater(a, k, [this, a, k, qos = a.qos, pending](std::shared_ptr<const RuntimeRecord> record) {
            if (record)
                place(a, k, std::move(record), qos, pending);
            else
                pending->ready(nullptr, failureOf(k, pending->creation));
        });
    });
}

void Completion::place(const Ask &a, const CacheKey &key, std::shared_ptr<const RuntimeRecord> record, uint32_t qos,
                       std::shared_ptr<Pending> pending, bool askFull)
{
    const CacheKey keptKey = key;
    const Ask asked = a;
    asyncAt(queue_, qos, ^{
        if (stopping_.load(std::memory_order_acquire)) {
            pending->ready(nullptr, pending->creation ? "the shader compiler's client is stopping" : "");
            return;
        }
        std::string why;
        bool full = false;
        Pipeline *made = device_.addRecord(*record, asked.caTransform, why, &full);
        askForms(asked, keptKey, made, *record, askFull);
        if (!made && full)
            os_log_error(gm20bLog(), "SwitchMetal: %{public}s: the state that needs %016llx fails", why.c_str(),
                         (unsigned long long)keptKey.name());
        if (!made && !full && pending->creation)
            why = why.empty() ? "the state's record could not be placed" : why;
        pending->ready(made, full || (!made && pending->creation) ? why : std::string());
    });
}

Pipeline *Completion::makeNow(Ask a, std::string &failure)
{
    failure.clear();
    CacheKey k;
    if (!keyOf(a, k)) {
        failure = kInexpressible;
        return nullptr;
    }
    RuntimeRecord record;
    std::string why;
    Compiler::State state = Compiler::State::Refused;
    bool seeded = false;
    SWITCH_METAL_DIAGNOSTIC(noteObtained({"table", 0, uint32_t(qos_class_self()), 0}));
    const RecordCache::Found found = compiler_->lookup(k, record, why, &seeded);
    switch (found) {
    case RecordCache::Found::Record:
        SWITCH_METAL_DIAGNOSTIC(logInProcessCa(a, k, found));
        state = Compiler::State::Ready;
        break;
    case RecordCache::Found::Refusal:
        SWITCH_METAL_DIAGNOSTIC(logInProcessCa(a, k, found));
        state = Compiler::State::Refused;
        break;
    case RecordCache::Found::None:
        if (!remote_->serving()) {
            failure = kNoCompilerComes;
            return nullptr;
        }
        if (!remoteNow(a, k, state, record, failure))
            return nullptr;
        break;
    }
    if (state == Compiler::State::Failed) {
        failure = "the state's compile could not run" + (why.empty() ? std::string() : ": " + why);
        return nullptr;
    }
    if (state != Compiler::State::Ready) {
        const std::string refusal = why.empty() ? failure : why;
        failure = "the shader compiler refused the state" + (refusal.empty() ? std::string() : ": " + refusal);
        return nullptr;
    }
    bool heapFull = false;
    Pipeline *made = device_.addRecord(record, a.caTransform, why, &heapFull);
    askForms(a, k, made, record, !seeded);
    if (!made)
        failure = why.empty() ? "the state's record could not be placed" : why;
    return made;
}

bool Completion::settleTwins(uint64_t ns)
{
    return !dispatch_group_wait(forms_, dispatch_time(DISPATCH_TIME_NOW, int64_t(ns)));
}

void Completion::backgroundKernel(std::function<void()> work)
{
    compiler_->enqueue([work = std::move(work)] {
        @autoreleasepool {
            work();
        }
    });
}

const ComputeState *Completion::kernel(MTLComputePipelineDescriptor *descriptor, const NmbDirectDispatch &dispatch,
                                       const std::string &key, bool *retry, id facadeFunction, bool *gone)
{
    CacheKey k;
    k.stack = stack_;
    k.key = "kernel | " + key;
    std::shared_ptr<Kernel> job;
    {
        std::lock_guard<gm20b::UnfairMutex> mapLock(kernelLock_);
        auto &entry = kernels_[k.name()];
        if (!entry)
            entry = std::make_shared<Kernel>();
        job = entry;
    }
    std::lock_guard<gm20b::UnfairMutex> hold(job->lock);
    using Build = ComputeKernelBuild<ComputeRecord, ComputeState>;
    std::string why;
    bool attempted = false;
    const auto result = job->build.make(
        [&](ComputeRecord &record) {
            attempted = true;
            Compiler::Outcome outcome = Compiler::Outcome::Failed;
            switch (cache_.loadKernel(k, record, why)) {
            case RecordCache::Found::Record:
                outcome = Compiler::Outcome::Made;
                break;
            case RecordCache::Found::Refusal:
                outcome = Compiler::Outcome::Refused;
                break;
            case RecordCache::Found::None: {
                bool taken = false;
                if (!remote_->serving())
                    return Build::Outcome::Gone;
                outcome = remoteKernel(facadeFunction, descriptor, dispatch, k, record, why, taken);
                if (!taken)
                    return Build::Outcome::Gone;
                break;
            }
            }
            // a translation the bridge fails ("fails: ", NativeMetalDirectComputeBinds.rs mapped_samplers) fails the
            // same at every try: its dispatches fail, and nothing asks again
            if (outcome == Compiler::Outcome::Failed && !why.compare(0, kTranslationFails.size(), kTranslationFails))
                return Build::Outcome::Gone;
            return outcome == Compiler::Outcome::Made      ? Build::Outcome::Made
                   : outcome == Compiler::Outcome::Refused ? Build::Outcome::Refused
                                                           : Build::Outcome::Failed;
        },
        [&](const ComputeRecord &record) {
            attempted = true;
            const auto *state = placeCompute(device_, record);
            if (!state)
                why = "no room for its program or samplers";
            return state;
        });
    if (retry)
        *retry = result.retry;
    if (gone)
        *gone = result.gone;
    if (!result.state && attempted)
        once([NSString stringWithFormat:@"a kernel the pack lacks %s at %u,%u,%u threads: %s | %s %s",
                                        result.retry ? "was not made" : "is refused", dispatch.threads[0],
                                        dispatch.threads[1], dispatch.threads[2], why.c_str(),
                                        descriptor.computeFunction.name.UTF8String ?: "-", constantsLast(key).c_str()]);
    return result.state;
}

void Completion::trim()
{
    if (compiler_)
        compiler_->trim();
}

Compiler::Stats Completion::stats() const
{
    return compiler_->stats();
}

}  // namespace gm20b
