/*
 * Cortex-A57 ARMv8.0 pure-C hot core routines for libsqlite3.dylib (24B119 / SQLite 3.54.0).
 *
 * Compiled with -O3 -mcpu=cortex-a57 -fno-stack-protector (zero PAC, zero writable globals).
 */

#include <stddef.h>
#include <stdint.h>

extern void dsc_sqlite3_misuse_log(int line);

static const uint8_t kUpperToLower[256] = {
    0,   1,   2,   3,   4,   5,   6,   7,   8,   9,   10,  11,  12,  13,  14,  15,  16,  17,  18,  19,  20,  21,
    22,  23,  24,  25,  26,  27,  28,  29,  30,  31,  32,  33,  34,  35,  36,  37,  38,  39,  40,  41,  42,  43,
    44,  45,  46,  47,  48,  49,  50,  51,  52,  53,  54,  55,  56,  57,  58,  59,  60,  61,  62,  63,  64,  97,
    98,  99,  100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 116, 117, 118, 119,
    120, 121, 122, 91,  92,  93,  94,  95,  96,  97,  98,  99,  100, 101, 102, 103, 104, 105, 106, 107, 108, 109,
    110, 111, 112, 113, 114, 115, 116, 117, 118, 119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131,
    132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 149, 150, 151, 152, 153,
    154, 155, 156, 157, 158, 159, 160, 161, 162, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172, 173, 174, 175,
    176, 177, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197,
    198, 199, 200, 201, 202, 203, 204, 205, 206, 207, 208, 209, 210, 211, 212, 213, 214, 215, 216, 217, 218, 219,
    220, 221, 222, 223, 224, 225, 226, 227, 228, 229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 239, 240, 241,
    242, 243, 244, 245, 246, 247, 248, 249, 250, 251, 252, 253, 254, 255,
};

static const uint8_t kUtf8Trans1[64] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x00, 0x01, 0x02, 0x03, 0x00, 0x01, 0x00, 0x00,
};

static inline int isAsciiSpace(unsigned char c)
{
    return c == ' ' || (unsigned)(c - '\t') <= ('\r' - '\t');
}

uint8_t switch_sqlite3_get_varint(const unsigned char *p, uint64_t *v)
{
    uint64_t a = p[0];
    if (a < 0x80u) {
        *v = a;
        return 1;
    }
    uint64_t b = p[1];
    if (b < 0x80u) {
        *v = ((a & 0x7fu) << 7) | b;
        return 2;
    }
    uint64_t val = ((a & 0x7fu) << 7) | (b & 0x7fu);
    for (uint8_t i = 2; i < 8; i++) {
        uint64_t c = p[i];
        val = (val << 7) | (c & 0x7fu);
        if (c < 0x80u) {
            *v = val;
            return (uint8_t)(i + 1u);
        }
    }
    *v = (val << 8) | p[8];
    return 9;
}

int switch_sqlite3_put_varint64(unsigned char *p, uint64_t v)
{
    if (v & 0xff00000000000000ull) {
        p[8] = (unsigned char)v;
        v >>= 8;
        for (int i = 7; i >= 0; i--) {
            p[i] = (unsigned char)((v & 0x7fu) | 0x80u);
            v >>= 7;
        }
        return 9;
    }
    unsigned char buf[9];
    int n = 0;
    do {
        buf[n++] = (unsigned char)((v & 0x7fu) | 0x80u);
        v >>= 7;
    } while (v != 0);
    buf[0] &= 0x7fu;
    for (int i = 0, j = n - 1; j >= 0; j--, i++)
        p[i] = buf[j];
    return n;
}

int switch_sqlite3_put_varint(unsigned char *p, uint64_t v)
{
    if (v <= 0x7fu) {
        p[0] = (unsigned char)v;
        return 1;
    }
    if (v <= 0x3fffu) {
        p[0] = (unsigned char)(((v >> 7) & 0x7fu) | 0x80u);
        p[1] = (unsigned char)(v & 0x7fu);
        return 2;
    }
    return switch_sqlite3_put_varint64(p, v);
}

unsigned int switch_sqlite3_utf8_read(const unsigned char **pz)
{
    const unsigned char *z = *pz;
    unsigned int c = *z++;
    if (c >= 0xc0u) {
        c = kUtf8Trans1[c - 0xc0u];
        while ((*z & 0xc0u) == 0x80u)
            c = (c << 6) | (*z++ & 0x3fu);
        if (c < 0x80u || (c & 0xfffff800u) == 0xd800u || (c & 0xfffffffeu) == 0xfffeu)
            c = 0xfffdu;
    }
    *pz = z;
    return c;
}

int switch_sqlite3_stricmp(const char *zLeft, const char *zRight)
{
    if (zLeft == NULL)
        return zRight ? -1 : 0;
    if (zRight == NULL)
        return 1;
    const unsigned char *a = (const unsigned char *)zLeft;
    const unsigned char *b = (const unsigned char *)zRight;
    for (;;) {
        unsigned char ca = *a;
        unsigned char cb = *b;
        if (ca != cb) {
            int diff = (int)kUpperToLower[ca] - (int)kUpperToLower[cb];
            if (diff != 0)
                return diff;
        } else if (ca == 0) {
            return 0;
        }
        a++;
        b++;
    }
}

static inline int strnicmpNonNeg(const char *zLeft, const char *zRight, int N)
{
    if (zLeft == NULL)
        return zRight ? -1 : 0;
    if (zRight == NULL)
        return 1;
    const unsigned char *a = (const unsigned char *)zLeft;
    const unsigned char *b = (const unsigned char *)zRight;
    while (N-- > 0) {
        unsigned char ca = *a;
        if (ca == 0)
            return -(int)kUpperToLower[*b];
        unsigned char la = kUpperToLower[ca];
        unsigned char lb = kUpperToLower[*b];
        if (la != lb)
            return (int)la - (int)lb;
        a++;
        b++;
    }
    return 0;
}

int switch_sqlite3_strnicmp(const char *zLeft, const char *zRight, int N)
{
    if (N < 0) {
        dsc_sqlite3_misuse_log(0x979a);
        return 0;
    }
    return strnicmpNonNeg(zLeft, zRight, N);
}

int switch_sqlite3_nocase_collating(void *unused, int nKey1, const void *pKey1, int nKey2, const void *pKey2)
{
    (void)unused;
    int n = nKey1 < nKey2 ? nKey1 : nKey2;
    int r;
    if (n < 0) {
        dsc_sqlite3_misuse_log(0x979a);
        r = 0;
    } else {
        r = strnicmpNonNeg((const char *)pKey1, (const char *)pKey2, n);
    }
    return r == 0 ? nKey1 - nKey2 : r;
}

static int compare2pow63(const char *zNum, int incr)
{
    static const char kPow63[19] = "922337203685477580";
    int c = 0;
    for (int i = 0; c == 0 && i < 18; i++)
        c = ((int)(unsigned char)zNum[i * incr] - (int)(unsigned char)kPow63[i]) * 10;
    if (c == 0)
        c = (int)(unsigned char)zNum[18 * incr] - '8';
    return c;
}

int switch_sqlite3_atoi64(const char *zNum, int64_t *pNum, int length, uint8_t enc)
{
    int incr;
    uint64_t u = 0;
    int neg = 0;
    int non_num = 0;
    const char *zEnd = zNum + length;

    if (enc == 1) {
        incr = 1;
    } else {
        incr = 2;
        length &= ~1;
        int i;
        for (i = 3 - (int)enc; i < length && zNum[i] == 0; i += 2) {
        }
        non_num = i < length;
        zEnd = &zNum[i ^ 1];
        zNum += (enc & 1u);
    }

    while (zNum < zEnd && isAsciiSpace((unsigned char)*zNum))
        zNum += incr;
    if (zNum < zEnd) {
        if (*zNum == '-') {
            neg = 1;
            zNum += incr;
        } else if (*zNum == '+') {
            zNum += incr;
        }
    }

    const char *zStart = zNum;
    while (zNum < zEnd && zNum[0] == '0')
        zNum += incr;

    int i;
    int c;
    for (i = 0; &zNum[i] < zEnd && (c = (unsigned char)zNum[i]) >= '0' && c <= '9'; i += incr)
        u = u * 10u + (uint64_t)(c - '0');

    const uint64_t kMaxI64 = 0x7fffffffffffffffull;
    const int64_t kMinI64 = (int64_t)0x8000000000000000ull;
    if (u > kMaxI64)
        *pNum = neg ? kMinI64 : (int64_t)kMaxI64;
    else if (neg)
        *pNum = -(int64_t)u;
    else
        *pNum = (int64_t)u;

    int rc = 0;
    if (i == 0 && zStart == zNum) {
        rc = -1;
    } else if (non_num) {
        rc = 1;
    } else if (&zNum[i] < zEnd) {
        int jj = i;
        do {
            if (!isAsciiSpace((unsigned char)zNum[jj])) {
                rc = 1;
                break;
            }
            jj += incr;
        } while (&zNum[jj] < zEnd);
    }

    if (i < 19 * incr)
        return rc;

    c = i > 19 * incr ? 1 : compare2pow63(zNum, incr);
    if (c < 0)
        return rc;
    *pNum = neg ? kMinI64 : (int64_t)kMaxI64;
    if (c > 0)
        return 2;
    return neg ? rc : 3;
}

struct sqlite_hash_elem {
    struct sqlite_hash_elem *next;
    struct sqlite_hash_elem *prev;
    void *data;
    const char *pKey;
    unsigned int h;
};

struct sqlite_hash_bucket {
    unsigned int count;
    struct sqlite_hash_elem *chain;
};

struct sqlite_hash {
    unsigned int htsize;
    unsigned int count;
    struct sqlite_hash_elem *first;
    struct sqlite_hash_bucket *ht;
};

void *switch_sqlite3_hash_find(const struct sqlite_hash *pH, const char *pKey)
{
    unsigned int h = 0;
    for (const unsigned char *z = (const unsigned char *)pKey; *z; z++)
        h = (h + (*z & 0xdfu)) * 0x9e3779b1u;

    struct sqlite_hash_elem *elem;
    unsigned int count;
    if (pH->ht) {
        struct sqlite_hash_bucket *entry = &pH->ht[h % pH->htsize];
        elem = entry->chain;
        count = entry->count;
    } else {
        elem = pH->first;
        count = pH->count;
    }

    while (count) {
        if (h == elem->h && switch_sqlite3_stricmp(elem->pKey, pKey) == 0)
            return elem->data;
        elem = elem->next;
        count--;
    }
    return NULL;
}

void switch_sqlite3_wal_checksum(int native_cksum, uint8_t *a, int nByte, const uint32_t *aIn, uint32_t *aOut)
{
    uint32_t s1 = aIn ? aIn[0] : 0;
    uint32_t s2 = aIn ? aIn[1] : 0;
    const uint32_t *data = (const uint32_t *)a;
    const uint32_t *end = (const uint32_t *)(a + nByte);

    if (!native_cksum) {
        do {
            s1 += __builtin_bswap32(data[0]) + s2;
            s2 += __builtin_bswap32(data[1]) + s1;
            data += 2;
        } while (data < end);
    } else if ((nByte & 63) == 0) {
        do {
            s1 += data[0] + s2;
            s2 += data[1] + s1;
            s1 += data[2] + s2;
            s2 += data[3] + s1;
            s1 += data[4] + s2;
            s2 += data[5] + s1;
            s1 += data[6] + s2;
            s2 += data[7] + s1;
            s1 += data[8] + s2;
            s2 += data[9] + s1;
            s1 += data[10] + s2;
            s2 += data[11] + s1;
            s1 += data[12] + s2;
            s2 += data[13] + s1;
            s1 += data[14] + s2;
            s2 += data[15] + s1;
            data += 16;
        } while (data < end);
    } else {
        do {
            s1 += data[0] + s2;
            s2 += data[1] + s1;
            data += 2;
        } while (data < end);
    }

    aOut[0] = s1;
    aOut[1] = s2;
}
