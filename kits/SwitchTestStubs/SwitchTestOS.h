// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef SWITCH_TEST_STUBS_OS_H
#define SWITCH_TEST_STUBS_OS_H

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

class OSObject {
    mutable std::atomic<int> refs_{1};

public:
#ifdef SWITCH_TEST_STACK_OS_OBJECTS
    bool heapOwned_ = false;
#else
    bool heapOwned_ = true;
#endif

    OSObject() = default;

    OSObject(const OSObject &) : refs_(1), heapOwned_(false)
    {}

    OSObject &operator=(const OSObject &)
    {
        return *this;
    }

    virtual ~OSObject() = default;

    virtual void free()
    {}

    void retain() const
    {
        refs_.fetch_add(1, std::memory_order_relaxed);
    }

    void release() const
    {
        if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            auto *self = const_cast<OSObject *>(this);
            self->free();
            if (heapOwned_)
                delete self;
        }
    }

    int refCount() const
    {
        return refs_.load(std::memory_order_acquire);
    }
};

class OSSerialize : public OSObject {};

class OSNumber : public OSObject {
public:
    unsigned long long value = 0;
    unsigned bits = 64;

    OSNumber() = default;

    explicit OSNumber(unsigned long long v, unsigned b = 64) : value(v), bits(b)
    {}

    static OSNumber *withNumber(unsigned long long v, unsigned b)
    {
        return new OSNumber(v, b);
    }

    uint32_t unsigned32BitValue() const
    {
        return static_cast<uint32_t>(value);
    }

    unsigned long long unsigned64BitValue() const
    {
        return value;
    }

    unsigned numberOfBits() const
    {
        return bits;
    }
};

class OSString : public OSObject {
public:
    std::string text;

    OSString() = default;

    explicit OSString(const char *s) : text(s ? s : "")
    {}

    static OSString *withCString(const char *s)
    {
        return new OSString(s);
    }

    const char *getCStringNoCopy() const
    {
        return text.c_str();
    }
};

class OSSymbol : public OSString {
public:
    static const OSSymbol *withCString(const char *s)
    {
        auto *o = new OSSymbol;
        o->text = s ? s : "";
        return o;
    }
};

class OSBoolean : public OSObject {
public:
    bool value = false;

    OSBoolean() = default;

    explicit OSBoolean(bool v) : value(v)
    {}

    bool getValue() const
    {
        return value;
    }

    bool isTrue() const
    {
        return value;
    }
};

inline OSBoolean *const kOSBooleanTrue = [] {
    auto *b = new OSBoolean(true);
    b->heapOwned_ = false;
    return b;
}();

inline OSBoolean *const kOSBooleanFalse = [] {
    auto *b = new OSBoolean(false);
    b->heapOwned_ = false;
    return b;
}();

class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;

    OSData() = default;

    OSData(const void *src, size_t length)
        : bytes(static_cast<const uint8_t *>(src), static_cast<const uint8_t *>(src) + length)
    {}

    static OSData *withBytes(const void *src, size_t length)
    {
        return new OSData(src, length);
    }

    static OSData *withBytesNoCopy(const void *src, size_t length)
    {
        return new OSData(src, length);
    }

    unsigned getLength() const
    {
        return static_cast<unsigned>(bytes.size());
    }

    const void *getBytesNoCopy() const
    {
        return bytes.data();
    }
};

class OSArray : public OSObject {
public:
    std::vector<OSObject *> objects;

    static OSArray *withCapacity(unsigned)
    {
        return new OSArray;
    }

    ~OSArray() override
    {
        for (auto *object : objects)
            object->release();
    }

    bool setObject(const OSObject *object)
    {
        if (!object)
            return false;
        object->retain();
        objects.push_back(const_cast<OSObject *>(object));
        return true;
    }

    OSObject *getObject(unsigned index) const
    {
        return objects.at(index);
    }

    unsigned getCount() const
    {
        return static_cast<unsigned>(objects.size());
    }
};

class OSDictionary : public OSObject {
public:
    std::map<std::string, long long> numbers;
    std::map<std::string, std::string> strings;
    std::map<std::string, bool> booleans;
    std::map<std::string, OSObject *> objects;

    static OSDictionary *withCapacity(unsigned)
    {
        return new OSDictionary;
    }

    static OSDictionary *withDictionary(const OSDictionary *other, unsigned = 0)
    {
        auto *d = new OSDictionary;
        if (other) {
            for (const auto &[k, v] : other->objects)
                d->setObject(k.c_str(), v);
        }
        return d;
    }

    OSDictionary() = default;

    OSDictionary(const OSDictionary &other)
        : OSObject(other),
          numbers(other.numbers),
          strings(other.strings),
          booleans(other.booleans),
          objects(other.objects)
    {
        for (auto &[key, obj] : objects) {
            if (obj)
                obj->retain();
        }
    }

    OSDictionary &operator=(const OSDictionary &other)
    {
        if (this == &other)
            return *this;
        for (auto &[key, obj] : objects) {
            if (obj)
                obj->release();
        }
        numbers = other.numbers;
        strings = other.strings;
        booleans = other.booleans;
        objects = other.objects;
        for (auto &[key, obj] : objects) {
            if (obj)
                obj->retain();
        }
        return *this;
    }

    ~OSDictionary() override
    {
        for (auto &[key, obj] : objects) {
            if (obj)
                obj->release();
        }
    }

    bool setObject(const char *key, const OSObject *value)
    {
        if (!key || !value)
            return false;
        if (auto *n = dynamic_cast<const OSNumber *>(value))
            numbers[key] = static_cast<long long>(static_cast<int32_t>(n->value));
        if (auto *s = dynamic_cast<const OSString *>(value))
            strings[key] = s->text;
        if (auto *b = dynamic_cast<const OSBoolean *>(value)) {
            numbers[key] = b->value;
            booleans[key] = b->value;
        }
        value->retain();
        auto it = objects.find(key);
        if (it != objects.end() && it->second)
            it->second->release();
        objects[key] = const_cast<OSObject *>(value);
        return true;
    }

    virtual OSObject *getObject(const char *key) const
    {
        auto it = objects.find(key);
        return it == objects.end() ? nullptr : it->second;
    }

    void removeObject(const char *key)
    {
        auto it = objects.find(key);
        if (it != objects.end()) {
            if (it->second)
                it->second->release();
            objects.erase(it);
        }
        numbers.erase(key);
        strings.erase(key);
        booleans.erase(key);
    }

    virtual unsigned getCount() const
    {
        return static_cast<unsigned>(objects.size());
    }

    bool serialize(OSSerialize *) const
    {
        return true;
    }

    bool iterateObjects(void *refcon, bool (*callback)(void *refcon, const OSSymbol *key, OSObject *object)) const
    {
        for (const auto &[name, object] : objects) {
            const OSSymbol *key = OSSymbol::withCString(name.c_str());
            const bool done = callback(refcon, key, object);
            key->release();
            if (done)
                break;
        }
        return true;
    }
};

#endif  // SWITCH_TEST_STUBS_OS_H
