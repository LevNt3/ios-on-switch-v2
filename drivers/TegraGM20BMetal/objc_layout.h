// SPDX-License-Identifier: MIT
// A struct ivar's fields from its Objective-C type encoding ({Name="field"type...}), laid out as C lays them out: each
// field's offset and size, an object field's kind '@'. The runtime keeps the encoding of every ivar of Metal's own classes,
// so a struct of theirs is read by its field names (TegraGM20BMetalPassCache.mm), not by offsets taken from one SDK.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>
#ifdef __OBJC__
#include <objc/runtime.h>
#endif

namespace gm20b::objc {

struct Field {
    std::string_view name;
    size_t offset, size;
    char kind;  // the encoding's code: '@' an object, '{' a struct, '[' an array, '(' a union, else a scalar's
};

namespace detail {

struct Cursor {
    std::string_view s;
    size_t at = 0;

    char peek() const
    {
        return at < s.size() ? s[at] : '\0';
    }
};

inline size_t alignUp(size_t v, size_t a)
{
    return a ? (v + a - 1) / a * a : v;
}

bool parse(Cursor &c, size_t &size, size_t &align, std::vector<Field> *fields, bool allowBitfieldUnions = false);

// Skip a union sibling whose type encoding contains bitfields, relying on a plain sibling for the union's size.
inline bool skipBitfieldMember(Cursor &c)
{
    while (c.peek() && std::string_view("rnNoORVA").find(c.peek()) != std::string_view::npos)
        c.at++;
    const char ch = c.peek();
    if (ch == 'b') {
        c.at++;
        if (c.peek() < '0' || c.peek() > '9')
            return false;
        while (c.peek() >= '0' && c.peek() <= '9')
            c.at++;
        return true;
    }
    if (ch == '{' || ch == '(') {
        int depth = 0;
        bool sawBitfield = false;
        do {
            const char cur = c.peek();
            if (cur == '"') {
                const size_t end = c.s.find('"', c.at + 1);
                if (end == std::string_view::npos)
                    return false;
                c.at = end + 1;
                continue;
            }
            if (cur == 'b' && c.at + 1 < c.s.size() && c.s[c.at + 1] >= '0' && c.s[c.at + 1] <= '9')
                sawBitfield = true;
            depth += cur == '{' || cur == '(';
            depth -= cur == '}' || cur == ')';
            c.at++;
        } while (depth && c.peek());
        return depth == 0 && sawBitfield;
    }
    return false;
}

// A quoted name at the cursor; false: none there
inline bool quoted(Cursor &c, std::string_view &name)
{
    if (c.peek() != '"')
        return false;
    const size_t end = c.s.find('"', c.at + 1);
    if (end == std::string_view::npos)
        return false;
    name = c.s.substr(c.at + 1, end - c.at - 1);
    c.at = end + 1;
    return true;
}

// The fields of a struct or union body up to `close`, each optionally named
inline bool body(Cursor &c, char close, bool isUnion, size_t &size, size_t &align, std::vector<Field> *fields,
                 bool allowBitfieldUnions = false)
{
    size = 0;
    align = 1;
    bool anyKnown = false;
    while (c.peek() != close) {
        if (!c.peek())
            return false;
        std::string_view name;
        quoted(c, name);
        size_t fieldSize = 0, fieldAlign = 1;
        const char kind = c.peek();
        const size_t memberAt = c.at;
        const bool flattenAnonUnion = fields != nullptr && name.empty() && kind == '(';
        std::vector<Field> sub;
        if (!parse(c, fieldSize, fieldAlign, flattenAnonUnion ? &sub : nullptr, allowBitfieldUnions)) {
            if (!isUnion || !allowBitfieldUnions)
                return false;
            c.at = memberAt;
            if (!skipBitfieldMember(c))
                return false;
            continue;
        }
        anyKnown = true;
        const size_t offset = isUnion ? 0 : alignUp(size, fieldAlign);
        if (fields) {
            fields->push_back({name, offset, fieldSize, kind});
            if (flattenAnonUnion) {
                for (Field &sf : sub) {
                    if (!sf.name.empty()) {
                        sf.offset += offset;
                        fields->push_back(sf);
                    }
                }
            }
        }
        size = isUnion ? (fieldSize > size ? fieldSize : size) : offset + fieldSize;
        align = fieldAlign > align ? fieldAlign : align;
    }
    c.at++;
    if (isUnion && !anyKnown)
        return false;
    size = alignUp(size, align);
    return true;
}

inline bool parse(Cursor &c, size_t &size, size_t &align, std::vector<Field> *fields, bool allowBitfieldUnions)
{
    while (c.peek() && std::string_view("rnNoORVA").find(c.peek()) != std::string_view::npos)
        c.at++;
    const char code = c.peek();
    c.at++;
    switch (code) {
    case 'c':
    case 'C':
    case 'B':
        size = align = 1;
        return true;
    case 's':
    case 'S':
        size = align = 2;
        return true;
    case 'i':
    case 'I':
    case 'l':
    case 'L':
    case 'f':
        size = align = 4;
        return true;
    case 'q':
    case 'Q':
    case 'd':
    case '*':
    case '#':
    case ':':
        size = align = 8;
        return true;
    case '@': {
        size = align = 8;
        if (c.peek() == '?') {  // a block
            c.at++;
            return true;
        }
        // a class or protocol name, where the quoted text after it is no type of its own: the next field's name or the end
        if (c.peek() == '"') {
            const size_t end = c.s.find('"', c.at + 1);
            if (end == std::string_view::npos)
                return false;
            const char after = end + 1 < c.s.size() ? c.s[end + 1] : '\0';
            if (after == '"' || after == '}' || after == ')' || after == ']' || after == '\0')
                c.at = end + 1;
        }
        return true;
    }
    case '^': {
        size = align = 8;
        if (c.peek() == '?' || c.peek() == 'v') {
            c.at++;
            return true;
        }
        // the pointee: a struct named with no body is complete enough here
        if (c.peek() == '{' || c.peek() == '(') {
            int depth = 0;
            do {
                const char ch = c.peek();
                depth += ch == '{' || ch == '(';
                depth -= ch == '}' || ch == ')';
                c.at++;
            } while (depth && c.peek());
            return depth == 0;
        }
        size_t s2, a2;
        return parse(c, s2, a2, nullptr, allowBitfieldUnions);
    }
    case '[': {
        size_t count = 0;
        while (c.peek() >= '0' && c.peek() <= '9')
            count = count * 10 + size_t(c.peek() - '0'), c.at++;
        size_t element, elementAlign;
        if (!parse(c, element, elementAlign, nullptr, allowBitfieldUnions) || c.peek() != ']')
            return false;
        c.at++;
        size = element * count;
        align = elementAlign;
        return true;
    }
    case '{':
    case '(': {
        const char close = code == '{' ? '}' : ')';
        const size_t equals = c.s.find('=', c.at);
        const size_t closing = c.s.find(close, c.at);
        if (equals == std::string_view::npos || (closing != std::string_view::npos && closing < equals))
            return false;  // a struct with no fields here: its size is not in the encoding
        c.at = equals + 1;
        return body(c, close, code == '(', size, align, fields, allowBitfieldUnions);
    }
    default:
        return false;  // a bitfield, void, or a code this reader does not know
    }
}

}  // namespace detail

// The fields of the struct `type` encodes and its size; false where it cannot be laid out from the encoding alone
inline bool structFields(std::string_view type, std::vector<Field> &fields, size_t &size)
{
    detail::Cursor c{type};
    size_t align;
    fields.clear();
    if (c.peek() != '{')
        return false;
    return detail::parse(c, size, align, &fields, false) && c.at == type.size();
}

// Like structFields, allowing unions that pair a bitfield struct with a plain-typed member of the union's size.
// Callers must still verify any bitfield extraction against the runtime's own getters.
inline bool structFieldsAllowBitfieldUnions(std::string_view type, std::vector<Field> &fields, size_t &size)
{
    detail::Cursor c{type};
    size_t align;
    fields.clear();
    if (c.peek() != '{')
        return false;
    return detail::parse(c, size, align, &fields, true) && c.at == type.size();
}

// The field named `name` of kind `kind` ('\0': any), null where there is none
inline const Field *field(const std::vector<Field> &fields, std::string_view name, char kind = '\0')
{
    for (const Field &f : fields)
        if (f.name == name && (!kind || f.kind == kind))
            return &f;
    return nullptr;
}

inline bool fieldOffset(const std::vector<Field> &fields, ptrdiff_t base, const char *name, char kind,
                        size_t expectedSize, ptrdiff_t &at)
{
    const Field *f = field(fields, name, kind);
    if (!f || f->size != expectedSize)
        return false;
    at = base + ptrdiff_t(f->offset);
    return true;
}

#ifdef __OBJC__
inline bool privateFields(Class cls, size_t instance, std::vector<Field> &fields, ptrdiff_t &base,
                          bool allowBitfieldUnions = false)
{
    Ivar ivar = class_getInstanceVariable(cls, "_private");
    const char *type = ivar ? ivar_getTypeEncoding(ivar) : nullptr;
    size_t size = 0;
    const bool parsed = type && (allowBitfieldUnions ? structFieldsAllowBitfieldUnions(type, fields, size)
                                                     : structFields(type, fields, size));
    if (!parsed || size_t(ivar_getOffset(ivar)) + size > instance)
        return false;
    base = ivar_getOffset(ivar);
    return true;
}

inline bool ivarOffset(Class cls, const char *name, ptrdiff_t &at)
{
    Ivar ivar = class_getInstanceVariable(cls, name);
    if (!ivar)
        return false;
    at = ivar_getOffset(ivar);
    return true;
}
#endif

}  // namespace gm20b::objc
