// SPDX-License-Identifier: MIT
// See compiler_request.h.
#import "compiler_request.h"

#include <limits.h>
#include <stdlib.h>
#include "compiler_key_difference.h"
#include "../TegraGM20BMetalCompileRequest.h"
#include "../buffer_encoders.h"
#include "../codegen_request.h"
#include "../compute_key.h"
#include "../function_attributes.h"
#include "../render_key.h"
#include "../store_key.h"

namespace switch_compiler {
namespace {

constexpr size_t kSystemLibraries = 256;
constexpr size_t kSystemFacts = 4096;
constexpr char kKernelPrefix[] = "kernel | ";

bool airOf(const gm20b::CompileRequest &r, const std::vector<std::map<std::string, gm20b::AirHash>> &air,
           const gm20b::RequestStage &s, gm20b::AirHash &hash, std::string &why)
{
    const auto &hashes = air[s.library];
    const auto found = hashes.find(s.function);
    if (found == hashes.end()) {
        const std::string &path = r.libraries[s.library].path;
        return why = "no AIR for " + s.function + " in " + (path.empty() ? "its library's data" : path), false;
    }
    hash = found->second;
    return true;
}

bool renderKey(Prepared &p, const std::vector<std::map<std::string, gm20b::AirHash>> &air, uint64_t stack,
               std::string &why)
{
    const gm20b::CompileRequest &r = p.request;
    gm20b::AirHash vertex, fragment{};
    const size_t f = gm20b::fragmentStage(r);
    if (!airOf(r, air, r.stages[0], vertex, why) ||
        (f != gm20b::kNoStage && !airOf(r, air, r.stages[f], fragment, why)))
        return false;
    std::vector<gm20b::LinkedStageAir> linked;
    for (size_t i = gm20b::firstLinked(r); i < r.stages.size(); ++i) {
        gm20b::LinkedStageAir stage{r.stages[i].tag[0], {}};
        if (!airOf(r, air, r.stages[i], stage.air, why))
            return false;
        linked.push_back(stage);
    }
    bool own = false;
    @autoreleasepool {
        p.packKey = gm20b::requestPackKey(r, own);
    }
    p.key = gm20b::renderCacheKey(stack, p.packKey, vertex, fragment, linked, own);
    return true;
}

// A compute request's state key (compute_key.h computeStateKey): its kernel's AIR and constants, its stage input, then
// its linked stages' (computeLinkedText), and its limits
bool stateKeyOf(const gm20b::CompileRequest &r, const std::vector<std::map<std::string, gm20b::AirHash>> &air,
                std::string &key, std::string &why)
{
    gm20b::AirHash hash;
    if (!airOf(r, air, r.stages[0], hash, why))
        return false;
    std::vector<gm20b::LinkedComputeFunction> linked;
    for (size_t i = 1; i < r.stages.size(); ++i) {
        gm20b::LinkedComputeFunction f;
        f.hidden = r.stages[i].tag == "kp";
        f.binary = r.stages[i].tag == "kb";
        if (r.stages[i].tag == "kg")
            f.group = r.stages[i].group;
        f.symbol = r.stages[i].function;
        f.name = r.stages[i].name;
        f.constants = r.stages[i].constants;
        if (!airOf(r, air, r.stages[i], f.air, why))
            return false;
        linked.push_back(std::move(f));
    }
    const std::string constants =
        r.stages[0].constants + gm20b::stageInText(r.kernel.stageIn) + gm20b::computeLinkedText(linked);
    key = gm20b::computeStateKey(hash, constants, r.kernel.maxThreads, r.kernel.multipleOfWidth);
    return true;
}

// The compute key's own part (its function's AIR, constants, stage input, linked functions, limits and shape) is the
// compiler's; the bound textures', samplers' and memory's text past it is the client's, and the store name binds the
// dispatch they describe
bool kernelKey(Prepared &p, const std::vector<std::map<std::string, gm20b::AirHash>> &air, uint64_t stack,
               std::string &why)
{
    const gm20b::CompileRequest &r = p.request;
    std::string state;
    if (!stateKeyOf(r, air, state, why))
        return false;
    const gm20b::KernelRequest &k = r.kernel;
    char shape[64];
    snprintf(shape, sizeof shape, " | tg=%u,%u,%u | tgmem=", k.threads[0], k.threads[1], k.threads[2]);
    const std::string own = kKernelPrefix + state + shape;
    if (r.key.compare(0, own.size(), own))
        return why = "a kernel request whose key is not its function's: " + keyDifference(r.key, own), false;
    const auto endsWith = [&](const std::string &suffix) {
        return r.key.size() > suffix.size() && !r.key.compare(r.key.size() - suffix.size(), suffix.size(), suffix);
    };
    const uint8_t regionKey = endsWith(" | region=2")   ? gm20b::kComputeRegionMasked
                              : endsWith(" | region=1") ? gm20b::kComputeRegionSplit
                                                        : gm20b::kComputeRegionNone;
    if (k.regionMode != regionKey) {
        const char *modeName = k.regionMode == gm20b::kComputeRegionMasked  ? "masked"
                               : k.regionMode == gm20b::kComputeRegionSplit ? "regions"
                                                                            : "one grid";
        return why = std::string("a kernel request whose key names another dispatch mode than its dispatch's (") +
                     modeName + "): its key " + key_difference::excerpt(r.key, 0),
               false;
    }
    uint32_t imageblock[2];
    if (!gm20b::parseComputeImageblock(r.key, imageblock) || memcmp(imageblock, k.imageblock, sizeof imageblock))
        return why = "a kernel request whose key names another imageblock size than its dispatch's (" +
                     std::to_string(k.imageblock[0]) + " by " + std::to_string(k.imageblock[1]) + "): its key " +
                     key_difference::excerpt(r.key, 0),
               false;
    p.packKey = r.key.substr(sizeof kKernelPrefix - 1);
    p.key = gm20b::kernelCacheKey(stack, p.packKey);
    return true;
}

// A compute state's reflection is keyed by its function's AIR, constants and limits alone (compute_key.h
// computeStateKey), as the pack keys it
bool computeReflectionKey(Prepared &p, const std::vector<std::map<std::string, gm20b::AirHash>> &air, uint64_t stack,
                          std::string &why)
{
    if (!stateKeyOf(p.request, air, p.packKey, why))
        return false;
    p.key = gm20b::computeReflectionKey(stack, p.packKey);
    return true;
}

// A compute state's facts: its function's AIR, constants and limits, as the pack keys its PackComputeFacts
bool factsKey(Prepared &p, const std::vector<std::map<std::string, gm20b::AirHash>> &air, uint64_t stack,
              std::string &why)
{
    if (!stateKeyOf(p.request, air, p.packKey, why))
        return false;
    p.key = gm20b::factsCacheKey(stack, p.packKey);
    return true;
}

// One function's attributes: its AIR, constants and the name it was made under (function_attributes.h)
bool attributesKey(Prepared &p, const std::vector<std::map<std::string, gm20b::AirHash>> &air, uint64_t stack,
                   std::string &why)
{
    const gm20b::RequestStage &s = p.request.stages[0];
    gm20b::AirHash hash;
    if (!airOf(p.request, air, s, hash, why))
        return false;
    p.packKey = gm20b::functionAttributesKey(hash, s.constants, s.name);
    p.key = gm20b::functionAttributesCacheKey(stack, p.packKey);
    return true;
}

// One function's buffer encoders: its AIR, constants and whether it was made with them (buffer_encoders.h)
bool bufferEncodersKey(Prepared &p, const std::vector<std::map<std::string, gm20b::AirHash>> &air, uint64_t stack,
                       std::string &why)
{
    const gm20b::RequestStage &s = p.request.stages[0];
    gm20b::AirHash hash;
    if (!airOf(p.request, air, s, hash, why))
        return false;
    p.packKey = gm20b::bufferEncodersKey(hash, s.constants, s.specialized);
    p.key = gm20b::bufferEncodersCacheKey(stack, p.packKey);
    return true;
}

// A library the front end makes: keyed by its code generation request's bytes, which must be what a client's builder
// makes (codegen_request.h)
bool libraryKey(Prepared &p, uint64_t stack, std::string &why)
{
    const gm20b::CompileRequest &r = p.request;
    if (!gm20b::codegen::requestOk(r.codeGenType, r.codeGen))
        return why = "a library request of type " + std::to_string(r.codeGenType) + " no client's builder makes", false;
    p.key = gm20b::libraryCacheKey(stack, r.codeGenType, r.codeGen);
    if (p.key.key != r.key)
        return why = "a library request whose bytes give another key than its own", false;
    gm20b::StoreKey store = gm20b::storeKeyOf(p.key, r, {}, {});
    p.content = std::move(store.content);
    p.name = store.name;
    return true;
}

}  // namespace

bool SystemLibraries::resolve(const std::string &root, const std::string &path, std::string &real, std::string &why)
{
    char resolved[PATH_MAX];
    if (!gm20b::systemLibraryPath(path) || !realpath((root + path).c_str(), resolved))
        return why = "not a system library: " + path, false;
    real = resolved;
    const std::string onVolume = real.compare(0, root.size(), root) ? std::string() : real.substr(root.size());
    // an OS cryptex's library resolves into its read-only volume under /private/preboot
    static const std::string cryptexes = "/private/preboot/Cryptexes/";
    if (!gm20b::systemLibraryPath(onVolume) &&
        !(onVolume.rfind(cryptexes, 0) == 0 && onVolume.find("/../") == std::string::npos))
        return why = path + " leaves the system volumes: " + real, false;
    return true;
}

bool SystemLibraries::air(const std::string &path, std::map<std::string, gm20b::AirHash> &out, std::string &why)
{
    {
        std::lock_guard<std::mutex> l(lock_);
        const auto found = read_.find(path);
        if (found != read_.end()) {
            out = found->second;
            return true;
        }
    }
    std::string real;
    if (!resolve(root_, path, real, why))
        return false;
    if (!gm20b::metallibAirHashes(real, out))
        return why = "not a metallib: " + path, false;
    std::lock_guard<std::mutex> l(lock_);
    if (read_.size() < kSystemLibraries) {
        read_[path] = out;
        resolved_[path] = std::move(real);
    }
    return true;
}

std::string SystemLibraries::facts(const std::string &path, const std::string &function)
{
    const auto key = std::make_pair(path, function);
    std::string real;
    {
        std::lock_guard<std::mutex> l(lock_);
        const auto found = facts_.find(key);
        if (found != facts_.end())
            return found->second;
        const auto res = resolved_.find(path);
        if (res != resolved_.end())
            real = res->second;
    }
    std::string why;
    if (real.empty() && !resolve(root_, path, real, why))
        return std::string();
    std::string out = gm20b::metallibListedFacts(real, function);
    std::lock_guard<std::mutex> l(lock_);
    if (resolved_.size() < kSystemLibraries)
        resolved_.emplace(path, std::move(real));
    if (facts_.size() < kSystemFacts)
        facts_.emplace(key, out);
    return out;
}

std::string restacked(const std::string &bytes, uint64_t stack)
{
    gm20b::CompileRequest r;
    if (!gm20b::decodeRequest(bytes, r))
        return bytes;
    r.stack = stack;
    return gm20b::encodeRequest(r);
}

bool prepare(const std::string &bytes, uint64_t stack, SystemLibraries &system, Prepared &out, std::string &why,
             uint64_t client, ClientLibraries *clientLibraries, const gm20b::StoreScope &scope)
{
    Prepared p;
    if (!gm20b::decodeRequest(bytes, p.request))
        return why = "an unreadable request", false;
    if (p.request.stack != stack)
        return why = "a request of another stack", false;
    if (p.request.kind == gm20b::RequestKind::Library) {
        if (!libraryKey(p, stack, why))
            return false;
        out = std::move(p);
        return true;
    }
    if (!gm20b::canonicalize(p.request.fields))
        return why = "a vertex stride no descriptor holds", false;
    std::vector<std::map<std::string, gm20b::AirHash>> air(p.request.libraries.size());
    p.clientLibraries.resize(p.request.libraries.size());
    for (size_t i = 0; i < p.request.libraries.size(); ++i) {
        const gm20b::RequestLibrary &library = p.request.libraries[i];
        bool read = false;
        if (library.system) {
            read = system.air(library.path, air[i], why);
        } else if (library.libraryId) {
            if (!client || !clientLibraries)
                return why = "a library handle with no client mapping", false;
            std::shared_ptr<const MappedClientLibrary> mapped;
            if (!clientLibraries->resolve(client, library.libraryId, {}, mapped, why))
                return false;
            air[i] = mapped->air;
            p.clientLibraries[i] = std::move(mapped);
            read = true;
        } else {
            read = gm20b::metallibAirHashes(reinterpret_cast<const uint8_t *>(library.bytes.data()),
                                            library.bytes.size(), air[i]);
        }
        if (!read)
            return why = why.empty() ? "a library that is not a metallib" : why, false;
    }
    const gm20b::RequestKind kind = p.request.kind;
    const bool keyed = gm20b::functionAttributes(p.request)  ? attributesKey(p, air, stack, why)
                       : gm20b::bufferEncoders(p.request)    ? bufferEncodersKey(p, air, stack, why)
                       : gm20b::computeReflection(p.request) ? computeReflectionKey(p, air, stack, why)
                       : kind == gm20b::RequestKind::Kernel  ? kernelKey(p, air, stack, why)
                       : kind == gm20b::RequestKind::Facts   ? factsKey(p, air, stack, why)
                                                             : renderKey(p, air, stack, why);
    if (!keyed)
        return false;
    if (p.key.key != p.request.key)
        return why = "a request whose fields give another key than its own: " + keyDifference(p.request.key, p.key.key),
               false;
    std::vector<gm20b::StageContent> stages(p.request.stages.size());
    for (size_t i = 0; i < stages.size(); ++i) {
        const gm20b::RequestStage &s = p.request.stages[i];
        const gm20b::RequestLibrary &l = p.request.libraries[s.library];
        if (!airOf(p.request, air, s, stages[i].air, why))
            return false;
        const MappedClientLibrary *mapped = p.clientLibraries[s.library].get();
        stages[i].facts = l.system ? system.facts(l.path, s.function)
                          : mapped ? gm20b::metallibListedFacts(mapped->data, mapped->size, s.function)
                                   : gm20b::metallibListedFacts(reinterpret_cast<const uint8_t *>(l.bytes.data()),
                                                                l.bytes.size(), s.function);
    }
    gm20b::StoreKey store = gm20b::storeKeyOf(p.key, p.request, stages, scope);
    p.content = std::move(store.content);
    p.name = store.name;
    if (gm20b::fullForm(p.request.form)) {
        gm20b::CompileRequest primary = p.request;
        primary.form = gm20b::withoutFull(p.request.form);
        gm20b::StoreKey filed = gm20b::storeKeyOf(p.key, primary, stages, scope);
        p.primaryContent = std::move(filed.content);
        p.primaryName = filed.name;
    }
    out = std::move(p);
    return true;
}

bool failsForGood(const std::string &why)
{
    static const std::string fails = "m2v refused its translation: fails: ";
    return !why.compare(0, fails.size(), fails);
}

RefusalLine refusalLine(const gm20b::CompileRequest &r, int32_t pid, const std::string &why)
{
    const auto named = [&](size_t i) {
        const gm20b::RequestStage &s = r.stages[i];
        return s.name.empty() || s.name == s.function ? s.function : s.name + " (" + s.function + ")";
    };
    const bool render = r.kind == gm20b::RequestKind::Render ||
                        (r.kind == gm20b::RequestKind::Reflection && !gm20b::computeReflection(r));
    RefusalLine line{"state", ""};
    std::string what;
    if (r.kind == gm20b::RequestKind::Library) {
        line.reason = "library";
        what = "library of front end request type " + std::to_string(r.codeGenType);
    } else if (r.stages.empty()) {
        what = "request of no function";
    } else if (gm20b::functionAttributes(r)) {
        line.reason = "attributes";
        what = "attributes of " + named(0);
    } else if (gm20b::bufferEncoders(r)) {
        line.reason = "encoders";
        what = "buffer encoders of " + named(0);
    } else {
        line.reason = r.kind == gm20b::RequestKind::Reflection ? "reflection"
                      : r.kind == gm20b::RequestKind::Kernel   ? "kernel"
                      : r.kind == gm20b::RequestKind::Facts    ? "facts"
                                                               : "state";
        what = r.kind == gm20b::RequestKind::Reflection ? "reflection of "
               : render                                 ? "render state of "
               : r.kind == gm20b::RequestKind::Kernel   ? "kernel "
                                                        : "compute state of ";
        what += named(0);
        if (const size_t f = render ? gm20b::fragmentStage(r) : gm20b::kNoStage; f != gm20b::kNoStage)
            what += " and " + named(f);
        if (r.kind == gm20b::RequestKind::Kernel)
            what += " at " + std::to_string(r.kernel.threads[0]) + "," + std::to_string(r.kernel.threads[1]) + "," +
                    std::to_string(r.kernel.threads[2]) + " threads";
        if (!render && r.stages.size() > 1)
            what += " with " + std::to_string(r.stages.size() - 1) + " linked functions";
    }
    line.text = "pid " + std::to_string(pid) + "'s " + what + " refused: " + why;
    return line;
}

}  // namespace switch_compiler
