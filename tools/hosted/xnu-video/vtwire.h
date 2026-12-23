// SPDX-License-Identifier: BSD-2-Clause-Patent
// Derived from UniXNU-droidvm-piano / onepluspad-2pro-macos (drivers/soc/video/vt/Sm8750VideoVTWire.h,
// Sm8750VideoVTContract.h, Sm8750VideoVTEncoder.h) for macOS 27.3 (26C62) VideoToolbox paravirtualization.
#pragma once
#include <stdint.h>
#include <string.h>
#include <limits.h>
#include <vector>

namespace vtwire {

constexpr uint32_t cc(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) << 24 | uint32_t(uint8_t(s[1])) << 16 |
           uint32_t(uint8_t(s[2])) << 8 | uint32_t(uint8_t(s[3]));
}
inline uint32_t be16(const uint8_t *p) { return uint32_t(p[0]) << 8 | p[1]; }
inline uint32_t be32(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
inline uint64_t be64(const uint8_t *p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
inline uint32_t le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
inline void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v);
}
inline void put64(uint8_t *p, uint64_t v) { put32(p, uint32_t(v >> 32)); put32(p + 4, uint32_t(v)); }

enum : uint32_t {
    FlagRequest     = 1,
    FlagHostRequest = 2,
    FlagReply       = 4,
    FlagGuestReply  = 8,
    FlagFragment    = 0x10,
};
constexpr uint32_t HeaderBytes = 48;
constexpr uint32_t MaxMessageBytes = 16u << 20;
constexpr uint32_t EemtChunkLimit = 0x4000u; // 16 KiB host->guest fragment ceiling (macOS 27.3)

struct Time {
    int64_t value = 0;
    int32_t timescale = 0;
    uint32_t flags = 0;
    int64_t epoch = 0;
};

struct Atom {
    uint32_t type = 0;
    const uint8_t *body = nullptr;
    uint32_t size = 0;
};

inline bool next(const uint8_t *&at, const uint8_t *end, Atom &atom) {
    if (end - at < 8) return false;
    const uint32_t size = be32(at);
    if (size < 8 || size > uint64_t(end - at)) return false;
    atom.type = be32(at + 4);
    atom.body = at + 8;
    atom.size = size - 8;
    at += size;
    return true;
}

inline bool find(const uint8_t *body, uint32_t size, uint32_t type, Atom &out) {
    const uint8_t *at = body, *end = body + size;
    Atom atom;
    while (next(at, end, atom))
        if (atom.type == type) { out = atom; return true; }
    return false;
}

inline bool atomsValid(const uint8_t *p, uint32_t n) {
    const uint8_t *at = p, *end = p + n;
    Atom a;
    unsigned count = 0;
    while (at != end) if (++count > 256 || !next(at, end, a)) return false;
    return true;
}

inline bool uniqueAtom(const uint8_t *p, uint32_t n, uint32_t type, Atom &result) {
    if (!atomsValid(p, n)) return false;
    const uint8_t *at = p, *end = p + n;
    Atom a;
    bool found = false;
    while (next(at, end, a)) {
        if (a.type == type) {
            if (found) return false;
            found = true;
            result = a;
        }
    }
    return found;
}

struct Header {
    uint32_t type = 0, flags = 0;
    uint8_t uuid[16] = {};
    uint64_t request = 0;
};

inline bool header(const uint8_t *message, uint32_t size, Header &h) {
    if (!message || size < HeaderBytes || be32(message) != HeaderBytes || be32(message + 4) != cc("vtpv"))
        return false;
    h.type = be32(message + 8);
    h.flags = be32(message + 12);
    memcpy(h.uuid, message + 16, 16);
    h.request = be64(message + 32);
    return true;
}

inline bool validMessage(const uint8_t *p, uint32_t n) {
    if (!p || n < HeaderBytes || n > MaxMessageBytes || !atomsValid(p, n)) return false;
    const uint8_t *at = p + HeaderBytes, *end = p + n;
    Atom a;
    while (next(at, end, a)) {
        if (a.type != cc("para") || a.size < 8) return false;
    }
    return true;
}

struct Param {
    uint32_t type = 0;
    const uint8_t *value = nullptr;
    uint32_t size = 0;
};

inline bool param(const uint8_t *message, uint32_t size, uint32_t key, Param &out) {
    const uint8_t *at = message, *end = message + size;
    Atom atom;
    while (next(at, end, atom)) {
        if (atom.type != cc("para") || atom.size < 8 || be32(atom.body) != key) continue;
        out.type = be32(atom.body + 4);
        out.value = atom.body + 8;
        out.size = atom.size - 8;
        return true;
    }
    return false;
}

inline bool paramS64(const uint8_t *m, uint32_t n, uint32_t key, int64_t &v) {
    Param p;
    if (!param(m, n, key, p) || p.type != cc("=s64") || p.size < 8) return false;
    v = int64_t(be64(p.value));
    return true;
}
inline bool paramS32(const uint8_t *m, uint32_t n, uint32_t key, int32_t &v) {
    Param p;
    if (!param(m, n, key, p) || (p.type != cc("=s32") && p.type != cc("=u32")) || p.size < 4) return false;
    v = int32_t(be32(p.value));
    return true;
}
inline bool paramWxh(const uint8_t *m, uint32_t n, uint32_t key, int32_t &w, int32_t &h) {
    Param p;
    if (!param(m, n, key, p) || p.type != cc("=wxh") || p.size != 8) return false;
    w = int32_t(be32(p.value));
    h = int32_t(be32(p.value + 4));
    return true;
}
inline bool paramPair(const uint8_t *m, uint32_t n, uint32_t key, uint32_t type, uint32_t &a, uint32_t &b) {
    Param p;
    if (!param(m, n, key, p) || p.type != type || p.size != 8 || (p.value[0] & 0x80) || (p.value[4] & 0x80))
        return false;
    a = be32(p.value);
    b = be32(p.value + 4);
    return true;
}
inline bool paramTime(const uint8_t *m, uint32_t n, uint32_t key, Time &t) {
    Param p;
    if (!param(m, n, key, p) || p.type != cc("=tim") || p.size != 24) return false;
    t.value = int64_t(be64(p.value));
    t.timescale = int32_t(be32(p.value + 8));
    t.flags = be32(p.value + 12);
    t.epoch = int64_t(be64(p.value + 16));
    return true;
}

inline bool plistString(const uint8_t *p, uint32_t n, char *out, uint32_t outSize) {
    if (!p || n < 40 || memcmp(p, "bplist00", 8) || !outSize) return false;
    const uint8_t *trailer = p + n - 32;
    const uint32_t offsetSize = trailer[6];
    const uint64_t objects = be64(trailer + 8), top = be64(trailer + 16), table = be64(trailer + 24);
    if (!offsetSize || offsetSize > 8 || top >= objects || table > n - 32 ||
        objects > (n - 32 - table) / offsetSize) return false;
    uint64_t offset = 0;
    for (uint32_t i = 0; i < offsetSize; ++i) offset = (offset << 8) | p[table + top * offsetSize + i];
    if (offset >= n - 32) return false;
    const uint8_t marker = p[offset];
    if ((marker & 0xf0) != 0x50) return false;
    uint64_t length = marker & 0x0f, at = offset + 1;
    if (length == 0x0f) {
        if (at >= n || (p[at] & 0xf0) != 0x10) return false;
        const uint32_t power = p[at] & 0x0f;
        if (power > 3) return false;
        const uint32_t bytes = 1u << power;
        if (at + 1 > n - 32 || bytes > n - 32 - at - 1) return false;
        length = 0;
        for (uint32_t i = 0; i < bytes; ++i) length = (length << 8) | p[at + 1 + i];
        at += 1 + bytes;
    }
    if (at > n - 32 || length > n - 32 - at || length >= outSize) return false;
    memcpy(out, p + at, size_t(length));
    out[length] = 0;
    return true;
}

inline bool plistData(const uint8_t *p, uint32_t n, const uint8_t *&bytes, uint32_t &count) {
    if (!p || n < 41 || memcmp(p, "bplist00", 8)) return false;
    const uint8_t *t = p + n - 32;
    const unsigned os = t[6];
    if (!os || os > 8 || t[7] != 1 || be64(t + 8) != 1 || be64(t + 16) != 0) return false;
    const uint64_t table = be64(t + 24);
    if (table < 9 || table > n - 32 || os > n - 32 - table) return false;
    uint64_t at = 0;
    for (unsigned i = 0; i < os; ++i) at = (at << 8) | p[table + i];
    if (at < 8 || at >= table || (p[at] & 0xf0) != 0x40) return false;
    uint64_t length = p[at++] & 15;
    if (length == 15) {
        if (at >= table || (p[at] & 0xf0) != 0x10 || (p[at] & 15) > 3) return false;
        const unsigned size = 1u << (p[at++] & 15);
        if (size > table - at) return false;
        length = 0;
        for (unsigned i = 0; i < size; ++i) length = (length << 8) | p[at++];
    }
    if (length > UINT32_MAX || length != table - at) return false;
    bytes = p + at;
    count = uint32_t(length);
    return true;
}

class PlistView {
public:
    const uint8_t *data = nullptr;
    uint32_t size = 0, offsetSize = 0, refSize = 0;
    uint64_t numObjects = 0, topObject = 0, offsetTable = 0;
    bool valid = false;

    bool parse(const uint8_t *p, uint32_t n) {
        *this = PlistView{};
        if (!p || n < 40 || memcmp(p, "bplist00", 8) != 0) return false;
        const uint8_t *t = p + n - 32;
        offsetSize = t[6];
        refSize = t[7];
        numObjects = be64(t + 8);
        topObject = be64(t + 16);
        offsetTable = be64(t + 24);
        if (!offsetSize || offsetSize > 8 || !refSize || refSize > 8 || !numObjects ||
            topObject >= numObjects || offsetTable < 8 || offsetTable > n - 32 ||
            numObjects > (n - 32 - offsetTable) / offsetSize)
            return false;
        data = p; size = n; valid = true;
        return true;
    }

    bool objectOffset(uint64_t idx, uint64_t &off) const {
        if (!valid || idx >= numObjects) return false;
        off = 0;
        const uint64_t base = offsetTable + idx * offsetSize;
        for (uint32_t i = 0; i < offsetSize; ++i) off = (off << 8) | data[base + i];
        return off >= 8 && off < offsetTable;
    }

    bool readCount(uint64_t &at, uint8_t lowNibble, uint64_t &outCount) const {
        if (lowNibble < 0x0f) { outCount = lowNibble; return true; }
        if (at >= offsetTable) return false;
        const uint8_t m = data[at++];
        if ((m & 0xf0) != 0x10) return false;
        const uint32_t pow2 = m & 0x0f;
        if (pow2 > 3) return false;
        const uint32_t bytes = 1u << pow2;
        if (bytes > offsetTable - at) return false;
        outCount = 0;
        for (uint32_t i = 0; i < bytes; ++i) outCount = (outCount << 8) | data[at++];
        return true;
    }

    bool readRef(uint64_t pos, uint64_t &ref) const {
        if (refSize > offsetTable - pos) return false;
        ref = 0;
        for (uint32_t i = 0; i < refSize; ++i) ref = (ref << 8) | data[pos + i];
        return ref < numObjects;
    }

    bool asBool(uint64_t idx, bool &out) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        if (data[off] == 0x08) { out = false; return true; }
        if (data[off] == 0x09) { out = true; return true; }
        return false;
    }

    bool asInt(uint64_t idx, int64_t &out) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = data[off];
        if ((m & 0xf0) != 0x10) return false;
        const uint32_t pow2 = m & 0x0f;
        if (pow2 > 3) return false;
        const uint32_t bytes = 1u << pow2;
        if (off + 1 > offsetTable || bytes > offsetTable - off - 1) return false;
        uint64_t v = 0;
        for (uint32_t i = 0; i < bytes; ++i) v = (v << 8) | data[off + 1 + i];
        out = int64_t(v);
        return true;
    }

    bool asDouble(uint64_t idx, double &out) const {
        int64_t iv = 0;
        if (asInt(idx, iv)) { out = double(iv); return true; }
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = data[off];
        if ((m & 0xf0) != 0x20) return false;
        const uint32_t pow2 = m & 0x0f;
        if (pow2 != 2 && pow2 != 3) return false;
        const uint32_t bytes = 1u << pow2;
        if (off + 1 > offsetTable || bytes > offsetTable - off - 1) return false;
        uint64_t bits = 0;
        for (uint32_t i = 0; i < bytes; ++i) bits = (bits << 8) | data[off + 1 + i];
        if (pow2 == 2) {
            uint32_t b32 = uint32_t(bits);
            float f = 0;
            memcpy(&f, &b32, 4);
            out = double(f);
        } else {
            double d = 0;
            memcpy(&d, &bits, 8);
            out = d;
        }
        return true;
    }

    bool asString(uint64_t idx, char *out, uint32_t cap) const {
        uint64_t off = 0;
        if (!cap || !objectOffset(idx, off)) return false;
        const uint8_t m = data[off];
        const uint8_t hi = m & 0xf0;
        if (hi != 0x50 && hi != 0x60) return false;
        uint64_t at = off + 1, count = 0;
        if (!readCount(at, m & 0x0f, count) || count >= cap) return false;
        if (hi == 0x50) {
            if (count > offsetTable - at) return false;
            memcpy(out, data + at, size_t(count));
            out[count] = 0;
            return true;
        }
        if (count > (offsetTable - at) / 2) return false;
        for (uint64_t i = 0; i < count; ++i) {
            const uint16_t ch = uint16_t(be16(data + at + 2 * i));
            if (ch > 0x7fu) return false;
            out[i] = char(ch);
        }
        out[count] = 0;
        return true;
    }

    template <class Fn>
    bool forEachDict(uint64_t idx, Fn fn) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = data[off];
        if ((m & 0xf0) != 0xd0) return false;
        uint64_t at = off + 1, count = 0;
        if (!readCount(at, m & 0x0f, count) || count > 128) return false;
        if (count * 2 > (offsetTable - at) / refSize) return false;
        for (uint64_t i = 0; i < count; ++i) {
            uint64_t kRef = 0, vRef = 0;
            if (!readRef(at + i * refSize, kRef) || !readRef(at + (count + i) * refSize, vRef)) return false;
            char key[128];
            if (!asString(kRef, key, sizeof key)) return false;
            if (!fn(key, vRef)) return false;
        }
        return true;
    }

    bool arrayItems(uint64_t idx, uint64_t *refs, uint32_t maxRefs, uint32_t &outCount) const {
        uint64_t off = 0;
        if (!objectOffset(idx, off)) return false;
        const uint8_t m = data[off];
        if ((m & 0xf0) != 0xa0) return false;
        uint64_t at = off + 1, count = 0;
        if (!readCount(at, m & 0x0f, count) || count > maxRefs) return false;
        if (count > (offsetTable - at) / refSize) return false;
        for (uint32_t i = 0; i < count; ++i)
            if (!readRef(at + i * refSize, refs[i])) return false;
        outCount = uint32_t(count);
        return true;
    }
};

class Plist {
public:
    enum Kind : uint8_t { False, True, Integer, Real, String, Data, Array, Dict };
    static constexpr int MaxNodes = 255, MaxKids = 512;

    int boolean(bool v) { return add(v ? True : False); }
    int integer(int64_t v) { int n = add(Integer); if (n >= 0) nodes[n].value = v; return n; }
    int real(double d) {
        uint64_t bits = 0;
        memcpy(&bits, &d, 8);
        int n = add(Real);
        if (n >= 0) nodes[n].value = int64_t(bits);
        return n;
    }
    int string(const char *s) {
        int n = add(String);
        if (n >= 0) { nodes[n].bytes = reinterpret_cast<const uint8_t *>(s); nodes[n].length = uint32_t(strlen(s)); }
        return n;
    }
    int data(const uint8_t *d, uint32_t length) {
        int n = add(Data);
        if (n >= 0) { nodes[n].bytes = d; nodes[n].length = length; }
        return n;
    }
    int array(const int *items, uint32_t count) {
        int n = add(Array);
        if (n < 0 || kidCount + count > MaxKids) return fail();
        nodes[n].first = uint16_t(kidCount); nodes[n].count = uint16_t(count);
        for (uint32_t i = 0; i < count; ++i) kids[kidCount++] = int16_t(items[i]);
        return n;
    }
    int dict(const int *keys, const int *values, uint32_t count) {
        int n = add(Dict);
        if (n < 0 || kidCount + 2 * count > MaxKids) return fail();
        nodes[n].first = uint16_t(kidCount); nodes[n].count = uint16_t(count);
        for (uint32_t i = 0; i < count; ++i) kids[kidCount++] = int16_t(keys[i]);
        for (uint32_t i = 0; i < count; ++i) kids[kidCount++] = int16_t(values[i]);
        return n;
    }
    bool ok() const { return !failed && nodeCount > 0; }

    uint32_t write(int top, uint8_t *out, uint32_t capacity) const {
        if (failed || top < 0 || top >= nodeCount || nodeCount > 255) return 0;
        uint32_t at = 0, offsets[MaxNodes];
        auto put = [&](const void *src, uint32_t n) { if (at + n <= capacity) memcpy(out + at, src, n); at += n; };
        auto byte = [&](uint8_t b) { put(&b, 1); };
        auto marker = [&](uint8_t high, uint32_t count) {
            if (count < 15) { byte(uint8_t(high | count)); return; }
            byte(uint8_t(high | 0x0f));
            if (count < 256) { byte(0x10); byte(uint8_t(count)); }
            else { byte(0x11); byte(uint8_t(count >> 8)); byte(uint8_t(count)); }
        };
        put("bplist00", 8);
        for (int i = 0; i < nodeCount; ++i) {
            offsets[i] = at;
            const Node &node = nodes[i];
            switch (node.kind) {
            case False: byte(0x08); break;
            case True: byte(0x09); break;
            case Integer: { uint8_t v[8]; put64(v, uint64_t(node.value)); byte(0x13); put(v, 8); break; }
            case Real: { uint8_t v[8]; put64(v, uint64_t(node.value)); byte(0x23); put(v, 8); break; }
            case String: marker(0x50, node.length); put(node.bytes, node.length); break;
            case Data: marker(0x40, node.length); put(node.bytes, node.length); break;
            case Array:
                marker(0xa0, node.count);
                for (uint32_t k = 0; k < node.count; ++k) byte(uint8_t(kids[node.first + k]));
                break;
            case Dict:
                marker(0xd0, node.count);
                for (uint32_t k = 0; k < 2u * node.count; ++k) byte(uint8_t(kids[node.first + k]));
                break;
            }
        }
        const uint32_t table = at;
        if (table > 0xffff) return 0;
        for (int i = 0; i < nodeCount; ++i) { byte(uint8_t(offsets[i] >> 8)); byte(uint8_t(offsets[i])); }
        uint8_t trailer[32] = {};
        trailer[6] = 2; trailer[7] = 1;
        put64(trailer + 8, uint64_t(nodeCount));
        put64(trailer + 16, uint64_t(top));
        put64(trailer + 24, table);
        put(trailer, 32);
        return at <= capacity ? at : 0;
    }

private:
    struct Node { Kind kind; uint16_t first, count; uint32_t length; int64_t value; const uint8_t *bytes; };
    Node nodes[MaxNodes];
    int16_t kids[MaxKids];
    int nodeCount = 0;
    uint32_t kidCount = 0;
    bool failed = false;
    int add(Kind kind) {
        if (nodeCount >= MaxNodes) return fail();
        nodes[nodeCount] = Node{kind, 0, 0, 0, 0, nullptr};
        return nodeCount++;
    }
    int fail() { failed = true; return -1; }
};

class Writer {
public:
    Writer(uint8_t *buffer, uint32_t capacity) : out(buffer), cap(capacity) {}
    void header(uint32_t type, uint32_t flags, const uint8_t *uuid, uint64_t request) {
        uint8_t h[HeaderBytes] = {};
        put32(h, HeaderBytes);
        put32(h + 4, cc("vtpv"));
        put32(h + 8, type);
        put32(h + 12, flags);
        memcpy(h + 16, uuid, 16);
        put64(h + 32, request);
        bytes(h, HeaderBytes);
    }
    void s32(uint32_t key, int32_t v) { uint8_t b[4]; put32(b, uint32_t(v)); para(key, cc("=s32"), b, 4); }
    void u32(uint32_t key, uint32_t v) { uint8_t b[4]; put32(b, v); para(key, cc("=u32"), b, 4); }
    void s64(uint32_t key, int64_t v) { uint8_t b[8]; put64(b, uint64_t(v)); para(key, cc("=s64"), b, 8); }
    void uuid(uint32_t key, const uint8_t *u) { para(key, cc("=uui"), u, 16); }
    void raw(uint32_t key, uint32_t type, const uint8_t *value, uint32_t n) { para(key, type, value, n); }
    void plist(uint32_t key, const Plist &p, int top) {
        uint8_t prefix[16];
        const uint32_t start = len;
        put32(prefix + 4, cc("para"));
        put32(prefix + 8, key);
        put32(prefix + 12, cc("=pls"));
        bytes(prefix, 16);
        if (!good) return;
        const uint32_t written = p.write(top, out + len, cap - len);
        if (!written) { good = false; return; }
        len += written;
        put32(out + start, len - start);
    }
    bool ok() const { return good; }
    uint32_t size() const { return len; }

private:
    uint8_t *out;
    uint32_t cap, len = 0;
    bool good = true;
    void bytes(const void *src, uint32_t n) {
        if (!good || n > cap - len) { good = false; return; }
        memcpy(out + len, src, n);
        len += n;
    }
    void para(uint32_t key, uint32_t type, const uint8_t *value, uint32_t n) {
        uint8_t prefix[16];
        put32(prefix, 16 + n);
        put32(prefix + 4, cc("para"));
        put32(prefix + 8, key);
        put32(prefix + 12, type);
        bytes(prefix, 16);
        bytes(value, n);
    }
};

struct ImageDescription {
    uint32_t codec = 0, width = 0, height = 0;
    const uint8_t *extensions = nullptr;
    uint32_t extensionsSize = 0;
};

inline bool imageDescription(const uint8_t *p, uint32_t n, ImageDescription &d) {
    if (!p || n < 86) return false;
    const uint32_t size = be32(p);
    if (size < 86 || size > n) return false;
    d.codec = be32(p + 4);
    d.width = be16(p + 32);
    d.height = be16(p + 34);
    d.extensions = p + 86;
    d.extensionsSize = size - 86;
    return true;
}

inline bool imageExtensions(const uint8_t *p, uint32_t n, uint32_t &atomBytes) {
    atomBytes = 0;
    if (!p) return false;
    const uint8_t *at = p, *end = p + n;
    Atom a;
    unsigned count = 0;
    while (at != end) {
        if (end - at == 4 && !be32(at)) { atomBytes = n - 4; return true; }
        if (++count > 256 || !next(at, end, a)) return false;
    }
    atomBytes = n;
    return true;
}

// Reassembles macOS 27.3 FlagFragment (0x10) guest dfrm/dtil messages exceeding 2 MiB.
struct FragmentAssembler {
    static constexpr uint32_t kMaxMetaBytes = 64u << 10;
    static constexpr uint32_t kMaxChunks = 16u;
    std::vector<uint8_t> buf;
    uint32_t sbfParaOff = 0, sbfLen = 0, chunks = 0, type = 0;
    uint8_t uuid[16] = {};
    bool inProgress = false;

    bool active() const { return inProgress; }
    uint32_t totalBytes() const { return inProgress ? (sbfParaOff + 16u + sbfLen) : 0u; }
    const uint8_t *data() const { return buf.data(); }

    void reset() {
        buf.clear();
        sbfParaOff = sbfLen = chunks = type = 0;
        memset(uuid, 0, sizeof uuid);
        inProgress = false;
    }

    int push(const uint8_t *m, uint32_t n, bool isFinal) {
        Header hdr;
        if (!m || n < HeaderBytes || n > MaxMessageBytes || !validMessage(m, n) ||
            !header(m, n, hdr) || (hdr.type != cc("dfrm") && hdr.type != cc("dtil")) ||
            (inProgress && hdr.type != type)) {
            reset();
            return -12909;
        }
        if (!inProgress) {
            if (isFinal) return -12909;
            const uint8_t *at = m + HeaderBytes, *end = m + n;
            Atom a;
            uint32_t metaBytes = 0;
            const uint8_t *sbfPtr = nullptr;
            uint32_t sbfSlice = 0;
            while (next(at, end, a)) {
                const uint32_t key = be32(a.body);
                const uint32_t valType = be32(a.body + 4);
                if (key == cc(",sbf")) {
                    if (valType != cc("=sbf") || a.size <= 8u) { reset(); return -12909; }
                    sbfPtr = a.body + 8;
                    sbfSlice = a.size - 8u;
                } else {
                    const uint32_t atomTotal = a.size + 8u;
                    if (atomTotal > kMaxMetaBytes - metaBytes) { reset(); return -12909; }
                    metaBytes += atomTotal;
                }
            }
            if (!metaBytes && !sbfSlice) { reset(); return -12909; }
            const uint32_t paraOff = HeaderBytes + metaBytes;
            if (sbfSlice > MaxMessageBytes - paraOff - 16u) { reset(); return -12909; }
            buf.resize(paraOff + 16u + sbfSlice);
            memcpy(buf.data(), m, HeaderBytes);
            uint32_t dstOff = HeaderBytes;
            at = m + HeaderBytes;
            while (next(at, end, a)) {
                if (be32(a.body) == cc(",sbf")) continue;
                const uint32_t atomTotal = a.size + 8u;
                memcpy(buf.data() + dstOff, a.body - 8, atomTotal);
                dstOff += atomTotal;
            }
            sbfParaOff = paraOff;
            memset(buf.data() + sbfParaOff, 0, 16u);
            if (sbfPtr && sbfSlice) memcpy(buf.data() + sbfParaOff + 16u, sbfPtr, sbfSlice);
            sbfLen = sbfSlice;
            memcpy(uuid, hdr.uuid, 16u);
            type = hdr.type;
            chunks = 1;
            inProgress = true;
            return 0;
        }
        if (chunks >= kMaxChunks || memcmp(uuid, hdr.uuid, 16u) != 0) { reset(); return -12909; }
        const uint8_t *at = m + HeaderBytes, *end = m + n;
        Atom a;
        const uint8_t *sbfPtr = nullptr;
        uint32_t sbfSlice = 0;
        while (next(at, end, a)) {
            if (be32(a.body) != cc(",sbf") || be32(a.body + 4) != cc("=sbf") || a.size <= 8u) {
                reset(); return -12909;
            }
            sbfPtr = a.body + 8;
            sbfSlice = a.size - 8u;
        }
        if ((!sbfPtr || !sbfSlice) && (!isFinal || !sbfLen)) { reset(); return -12909; }
        const uint32_t prefix = sbfParaOff + 16u;
        if (sbfSlice) {
            if (sbfSlice > MaxMessageBytes - prefix - sbfLen) { reset(); return -12909; }
            buf.resize(prefix + sbfLen + sbfSlice);
            memcpy(buf.data() + prefix + sbfLen, sbfPtr, sbfSlice);
            sbfLen += sbfSlice;
        }
        ++chunks;
        if (isFinal) {
            if (!sbfLen) { reset(); return -12909; }
            memcpy(buf.data(), m, HeaderBytes);
            put32(buf.data() + sbfParaOff + 0u, 16u + sbfLen);
            put32(buf.data() + sbfParaOff + 4u, cc("para"));
            put32(buf.data() + sbfParaOff + 8u, cc(",sbf"));
            put32(buf.data() + sbfParaOff + 12u, cc("=sbf"));
            if (!validMessage(buf.data(), prefix + sbfLen)) { reset(); return -12909; }
        }
        return 0;
    }
};

struct AtomBuf {
    uint8_t *buf = nullptr;
    uint32_t cap = 0, len = 0;
    bool good = true;

    void bytes(const void *src, uint32_t n) {
        if (!good || n > cap - len) { good = false; return; }
        if (n) memcpy(buf + len, src, n);
        len += n;
    }
    uint32_t beginAtom(uint32_t type) {
        const uint32_t s = len;
        uint8_t h[8]; put32(h, 8); put32(h + 4, type);
        bytes(h, 8);
        return s;
    }
    void endAtom(uint32_t s) { if (good) put32(buf + s, len - s); }
    void atom(uint32_t type, const void *src, uint32_t n) {
        const uint32_t s = beginAtom(type); bytes(src, n); endAtom(s);
    }
    void idxKey(uint16_t idx) {
        const uint8_t b[2] = {uint8_t(idx & 0xffu), uint8_t(idx >> 8)};
        atom(cc("idxk"), b, 2);
    }
    void writeScalarBplistTrailer(uint32_t bplistStart) {
        if (!good) return;
        const uint32_t table = len - bplistStart;
        if (table > 0xffffu) { good = false; return; }
        const uint8_t off[2] = {0x00, 0x08};
        bytes(off, 2);
        uint8_t trailer[32] = {};
        trailer[6] = 2; trailer[7] = 1;
        put64(trailer + 8, 1); put64(trailer + 16, 0); put64(trailer + 24, table);
        bytes(trailer, 32);
    }
    void writeBplistMarker(uint8_t high, uint32_t count) {
        if (count < 15u) { uint8_t m = uint8_t(high | count); bytes(&m, 1); }
        else if (count < 256u) { uint8_t m[3] = {uint8_t(high | 0x0fu), 0x10u, uint8_t(count)}; bytes(m, 3); }
        else if (count <= 0xffffu) { uint8_t m[4] = {uint8_t(high | 0x0fu), 0x11u, uint8_t(count >> 8), uint8_t(count)}; bytes(m, 4); }
        else good = false;
    }
    void boolPlistAtom(uint32_t type, bool val) {
        const uint32_t s = beginAtom(type), bp = len;
        const uint8_t hdr[9] = {'b','p','l','i','s','t','0','0', uint8_t(val ? 0x09u : 0x08u)};
        bytes(hdr, 9); writeScalarBplistTrailer(bp); endAtom(s);
    }
    void stringPlistAtom(uint32_t type, const char *str) {
        if (!str) { good = false; return; }
        const uint32_t n = uint32_t(strlen(str)), s = beginAtom(type), bp = len;
        bytes("bplist00", 8); writeBplistMarker(0x50u, n); bytes(str, n);
        writeScalarBplistTrailer(bp); endAtom(s);
    }
    void dataPlistAtom(uint32_t type, const uint8_t *src, uint32_t n) {
        if (!src && n) { good = false; return; }
        const uint32_t s = beginAtom(type), bp = len;
        bytes("bplist00", 8); writeBplistMarker(0x40u, n); bytes(src, n);
        writeScalarBplistTrailer(bp); endAtom(s);
    }
};

} // namespace vtwire
