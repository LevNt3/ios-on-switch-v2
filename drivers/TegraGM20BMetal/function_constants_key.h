// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "function_tags.h"

namespace gm20b {

// Mirrors corpus/tools/archives/declared.py NAMED_CONSTANTS: QuartzCore archive and pack keys name every declared
// constant by its CNST name, whereas other frameworks' archive entries key constants by index.
inline bool usesNamedConstantKeys(std::string_view framework)
{
    return framework == "QuartzCore";
}

// Constants not declared in CNST are ignored by Metal and omitted from Apple binary archives; constantsText() emits
// indexed entries before named entries, so named overrides indexed when both target the same constant.
inline std::string canonicalizeConstantsText(const std::string &raw, const std::vector<FunctionConstantTag> &declared,
                                             bool nameIndexed)
{
    if (raw.empty())
        return raw;
    std::unordered_map<uint16_t, const FunctionConstantTag *> byIndex;
    std::unordered_map<std::string_view, const FunctionConstantTag *> byName;
    byIndex.reserve(declared.size());
    byName.reserve(declared.size());
    for (const FunctionConstantTag &tag : declared) {
        byIndex.emplace(tag.index, &tag);
        if (!tag.name.empty())
            byName.emplace(tag.name, &tag);
    }

    struct Entry {
        bool named = false;
        uint16_t index = 0;
        std::string key;
        std::string suffix;
    };

    std::unordered_map<uint16_t, Entry> resolved;
    resolved.reserve(declared.size());

    for (size_t at = 0; at < raw.size();) {
        size_t end = raw.find(' ', at);
        if (end == std::string::npos)
            end = raw.size();
        const std::string_view item(raw.data() + at, end - at);
        at = end + 1;
        if (item.empty())
            continue;
        const size_t hexAt = item.rfind(':');
        const size_t typeAt =
            (hexAt == std::string_view::npos || hexAt == 0) ? std::string_view::npos : item.rfind(':', hexAt - 1);
        if (typeAt == std::string_view::npos || typeAt == 0)
            return raw;
        const std::string_view head = item.substr(0, typeAt);
        const std::string_view suffix = item.substr(typeAt);
        const FunctionConstantTag *tag = nullptr;
        bool wasNamed = false;
        if (head[0] == '#') {
            if (head.size() == 1)
                return raw;
            unsigned long idx = 0;
            for (size_t i = 1; i < head.size(); ++i) {
                if (head[i] < '0' || head[i] > '9')
                    return raw;
                if (idx <= 0xffffu)
                    idx = idx * 10u + unsigned(head[i] - '0');
            }
            if (idx <= 0xffffu) {
                if (const auto it = byIndex.find(uint16_t(idx)); it != byIndex.end())
                    tag = it->second;
            }
        } else {
            wasNamed = true;
            if (const auto it = byName.find(head); it != byName.end())
                tag = it->second;
        }
        if (!tag)
            continue;
        const bool emitNamed = (wasNamed || nameIndexed) && !tag->name.empty();
        Entry entry;
        entry.named = emitNamed;
        entry.index = tag->index;
        entry.key = emitNamed ? tag->name : std::string(head);
        entry.suffix.assign(suffix);
        resolved[tag->index] = std::move(entry);
    }

    std::vector<const Entry *> indexed, named;
    indexed.reserve(resolved.size());
    named.reserve(resolved.size());
    for (const auto &kv : resolved)
        (kv.second.named ? named : indexed).push_back(&kv.second);
    std::sort(indexed.begin(), indexed.end(), [](const Entry *a, const Entry *b) {
        return a->index < b->index;
    });
    std::sort(named.begin(), named.end(), [](const Entry *a, const Entry *b) {
        return a->key < b->key;
    });

    std::string out;
    out.reserve(raw.size());
    for (const Entry *e : indexed) {
        if (!out.empty())
            out.push_back(' ');
        out += e->key;
        out += e->suffix;
    }
    for (const Entry *e : named) {
        if (!out.empty())
            out.push_back(' ');
        out += e->key;
        out += e->suffix;
    }
    return out;
}

}  // namespace gm20b
