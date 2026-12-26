// SPDX-License-Identifier: MIT
#pragma once
#import <Metal/Metal.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "probe_states.h"

namespace probe {

namespace reflection_detail {

inline void appendU64(std::string &out, uint64_t v)
{
    char bytes[sizeof v];
    memcpy(bytes, &v, sizeof v);
    out.append(bytes, sizeof bytes);
}

inline void appendString(std::string &out, const std::string &s)
{
    appendU64(out, s.size());
    out.append(s.data(), s.size());
}

inline std::string normalizeTokens(const std::string &segment)
{
    const std::vector<std::string> tokens = split(segment);
    std::string out;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i)
            out.push_back(' ');
        out += tokens[i];
    }
    return out;
}

}  // namespace reflection_detail

// Exact key over every input RenderPipelineDescriptor::reflection reads: library identity, call-stack
// depths, all 31 vertex attributes and 31 buffer layouts, and the vertex, fragment, and linked-function
// segments of `line` (stripping only non-reflection variant tags cubic/xrs/wtex).
inline std::string renderReflectionKey(const State &s, const std::string &line, bool ours)
{
    using namespace reflection_detail;
    std::string key;
    key.reserve(64 + line.size());
    appendU64(key, ours ? 1u : 0u);
    appendU64(key, static_cast<uint64_t>(reinterpret_cast<uintptr_t>((__bridge const void *)s.library)));
    appendString(key, s.libraryPath);
    appendU64(key, uint64_t(s.d.maxVertexCallStackDepth));
    appendU64(key, uint64_t(s.d.maxFragmentCallStackDepth));
    MTLVertexDescriptor *v = s.d.vertexDescriptor;
    appendU64(key, v ? 1u : 0u);
    if (v) {
        MTLVertexAttributeDescriptorArray *attributes = v.attributes;
        MTLVertexBufferLayoutDescriptorArray *layouts = v.layouts;
        for (unsigned i = 0; i < 31; ++i) {
            MTLVertexAttributeDescriptor *a = attributes[i];
            appendU64(key, uint64_t(a.format));
            appendU64(key, uint64_t(a.offset));
            appendU64(key, uint64_t(a.bufferIndex));
        }
        for (unsigned i = 0; i < 31; ++i) {
            MTLVertexBufferLayoutDescriptor *l = layouts[i];
            appendU64(key, uint64_t(l.stride));
            appendU64(key, uint64_t(l.stepFunction));
            appendU64(key, uint64_t(l.stepRate));
        }
    }
    const size_t bar1 = line.find(" | v ");
    const size_t bar2 = line.find(" | f ");
    if (bar1 == std::string::npos || bar2 == std::string::npos) {
        appendU64(key, 0u);
        appendString(key, line);
        return key;
    }
    const size_t bar3 = line.find(" | ", bar2 + 5);
    appendU64(key, 1u);
    appendString(key, normalizeTokens(line.substr(bar1 + 5, bar2 - bar1 - 5)));
    appendString(key,
                 normalizeTokens(line.substr(bar2 + 5, (bar3 == std::string::npos ? line.size() : bar3) - bar2 - 5)));
    for (size_t at = bar3; at != std::string::npos && at + 3 < line.size();) {
        const size_t next = line.find(" | ", at + 3);
        const std::string segment = line.substr(at + 3, (next == std::string::npos ? line.size() : next) - at - 3);
        if (segment.rfind("cubic ", 0) != 0 && segment.rfind("xrs=", 0) != 0 && segment.rfind("wtex=", 0) != 0) {
            const std::string normalized = normalizeTokens(segment);
            if (!normalized.empty())
                appendString(key, normalized);
        }
        at = next;
    }
    return key;
}

struct RenderReflectionResult {
    bool made = false;
    std::string blob;
    std::string why;
};

class RenderReflectionMemo {
public:
    template <typename Make>
    bool reflect(const State &s, const std::string &line, bool ours, std::string &blob, std::string &why, Make make)
    {
        const std::string key = renderReflectionKey(s, line, ours);
        if (const auto found = cache_.find(key); found != cache_.end()) {
            blob = found->second.blob;
            why = found->second.why;
            return found->second.made;
        }
        RenderReflectionResult result;
        result.made = make(s.d, result.blob, result.why);
        const auto [it, _] = cache_.emplace(key, std::move(result));
        blob = it->second.blob;
        why = it->second.why;
        return it->second.made;
    }

    size_t entries() const
    {
        return cache_.size();
    }

private:
    std::unordered_map<std::string, RenderReflectionResult> cache_;
};

}  // namespace probe
