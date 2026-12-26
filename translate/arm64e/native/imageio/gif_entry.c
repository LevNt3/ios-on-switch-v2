#include <stddef.h>
#include <stdint.h>

/* Verified 24B119 ImageIO giflib layout and constants:
 *   GifFileType: Error @ +0x60, Private @ +0x70
 *   GifFilePrivateType: BitsPerPixel @ +0x08 .. CrntShiftState @ +0x2c,
 *     CrntShiftDWord @ +0x30 (unsigned long), PixelCount @ +0x38 (long),
 *     Buf[256] @ +0x58, Stack[4095] @ +0x158, Suffix[4096] @ +0x1157,
 *     Prefix[4096] (uint16_t) @ +0x2158, HashTable @ +0x4158.
 *   ImageIO uses NO_SUCH_CODE == 0x1010 (so memset(..., 0x10, 0x2000) clears Prefix). */

#define SWITCH_GIF_LZ_MAX_CODE  4095
#define SWITCH_GIF_LZ_BITS      12
#define SWITCH_GIF_FLUSH_OUTPUT 4096
#define SWITCH_GIF_FIRST_CODE   4097
#define SWITCH_GIF_NO_SUCH_CODE 0x1010
#define SWITCH_GIF_HT_SIZE      8192
#define SWITCH_GIF_HT_KEY_MASK  0x1fffu
#define SWITCH_GIF_HT_EMPTY_KEY 0xfffffu

#define SWITCH_GIF_ERR_READ_FAILED  102
#define SWITCH_GIF_ERR_IMAGE_DEFECT 112
#define SWITCH_GIF_ERR_EOF_TOO_SOON 113
#define SWITCH_GIF_ERR_WRITE_FAILED 208

typedef struct {
    uint32_t HTable[SWITCH_GIF_HT_SIZE];
} SwitchGifHashTable;

typedef struct {
    int FileState;
    int FileHandle;
    int BitsPerPixel;
    int ClearCode;
    int EOFCode;
    int RunningCode;
    int RunningBits;
    int MaxCode1;
    int LastCode;
    int CrntCode;
    int StackPtr;
    int CrntShiftState;
    unsigned long CrntShiftDWord;
    unsigned long PixelCount;
    void *File;
    void *Read;
    void *Write;
    uint8_t Buf[256];
    uint8_t Stack[SWITCH_GIF_LZ_MAX_CODE];
    uint8_t Suffix[SWITCH_GIF_LZ_MAX_CODE + 1];
    uint16_t Prefix[SWITCH_GIF_LZ_MAX_CODE + 1];
    SwitchGifHashTable *HashTable;
} SwitchGifPrivate;

typedef struct {
    uint8_t pad0[0x60];
    int Error;
    uint8_t pad1[0x0c];
    SwitchGifPrivate *Private;
} SwitchGifFile;

_Static_assert(offsetof(SwitchGifFile, Error) == 0x60, "GifFile.Error");
_Static_assert(offsetof(SwitchGifFile, Private) == 0x70, "GifFile.Private");
_Static_assert(offsetof(SwitchGifPrivate, BitsPerPixel) == 0x08, "Private.BitsPerPixel");
_Static_assert(offsetof(SwitchGifPrivate, ClearCode) == 0x0c, "Private.ClearCode");
_Static_assert(offsetof(SwitchGifPrivate, EOFCode) == 0x10, "Private.EOFCode");
_Static_assert(offsetof(SwitchGifPrivate, RunningCode) == 0x14, "Private.RunningCode");
_Static_assert(offsetof(SwitchGifPrivate, RunningBits) == 0x18, "Private.RunningBits");
_Static_assert(offsetof(SwitchGifPrivate, MaxCode1) == 0x1c, "Private.MaxCode1");
_Static_assert(offsetof(SwitchGifPrivate, LastCode) == 0x20, "Private.LastCode");
_Static_assert(offsetof(SwitchGifPrivate, CrntCode) == 0x24, "Private.CrntCode");
_Static_assert(offsetof(SwitchGifPrivate, StackPtr) == 0x28, "Private.StackPtr");
_Static_assert(offsetof(SwitchGifPrivate, CrntShiftState) == 0x2c, "Private.CrntShiftState");
_Static_assert(offsetof(SwitchGifPrivate, CrntShiftDWord) == 0x30, "Private.CrntShiftDWord");
_Static_assert(offsetof(SwitchGifPrivate, PixelCount) == 0x38, "Private.PixelCount");
_Static_assert(offsetof(SwitchGifPrivate, Buf) == 0x58, "Private.Buf");
_Static_assert(offsetof(SwitchGifPrivate, Stack) == 0x158, "Private.Stack");
_Static_assert(offsetof(SwitchGifPrivate, Suffix) == 0x1157, "Private.Suffix");
_Static_assert(offsetof(SwitchGifPrivate, Prefix) == 0x2158, "Private.Prefix");
_Static_assert(offsetof(SwitchGifPrivate, HashTable) == 0x4158, "Private.HashTable");

#ifdef SWITCH_HOST_TEST
extern int switch_gif_internal_read(SwitchGifFile *gif, uint8_t *buf, int len);
extern int switch_gif_buffered_output(SwitchGifFile *gif, uint8_t *buf, int c);
#else
__attribute__((visibility("hidden"))) extern int switch_gif_internal_read(SwitchGifFile *gif, uint8_t *buf, int len);
__attribute__((visibility("hidden"))) extern int switch_gif_buffered_output(SwitchGifFile *gif, uint8_t *buf, int c);
#endif

static inline uint32_t gif_hash_index(uint32_t key)
{
    return (key ^ (key >> 12)) & SWITCH_GIF_HT_KEY_MASK;
}

void switch_gif_clear_hash_table(SwitchGifHashTable *ht)
{
    for (int i = 0; i < SWITCH_GIF_HT_SIZE; i++)
        ht->HTable[i] = 0xffffffffu;
}

void switch_gif_insert_hash_table(SwitchGifHashTable *ht, uint32_t key, int code)
{
    uint32_t idx = gif_hash_index(key);
    while ((ht->HTable[idx] >> 12) != SWITCH_GIF_HT_EMPTY_KEY) {
        idx = (idx + 1u) & SWITCH_GIF_HT_KEY_MASK;
    }
    ht->HTable[idx] = (key << 12) | ((uint32_t)code & 0xfffu);
}

int switch_gif_exists_hash_table(SwitchGifHashTable *ht, uint32_t key)
{
    uint32_t idx = gif_hash_index(key);
    for (;;) {
        uint32_t entry = ht->HTable[idx];
        uint32_t entry_key = entry >> 12;
        if (entry_key == SWITCH_GIF_HT_EMPTY_KEY)
            return -1;
        if (entry_key == key)
            return (int)(entry & 0xfffu);
        idx = (idx + 1u) & SWITCH_GIF_HT_KEY_MASK;
    }
}

static inline int gif_get_prefix_char(const uint16_t *prefix, int code, int clear_code)
{
    int i = 0;
    while (code > clear_code && i++ <= SWITCH_GIF_LZ_MAX_CODE) {
        if (code > SWITCH_GIF_LZ_MAX_CODE)
            return SWITCH_GIF_NO_SUCH_CODE;
        code = prefix[code];
    }
    return code;
}

int switch_gif_decompress_input(SwitchGifFile *gif, int *code_out)
{
    SwitchGifPrivate *priv = gif->Private;
    if (priv->RunningBits > SWITCH_GIF_LZ_BITS) {
        gif->Error = SWITCH_GIF_ERR_IMAGE_DEFECT;
        return 0;
    }

    while (priv->CrntShiftState < priv->RunningBits) {
        uint8_t next_byte;
        if (priv->Buf[0] == 0) {
            if (switch_gif_internal_read(gif, &priv->Buf[0], 1) != 1) {
                gif->Error = SWITCH_GIF_ERR_READ_FAILED;
                return 0;
            }
            if (priv->Buf[0] == 0) {
                gif->Error = SWITCH_GIF_ERR_IMAGE_DEFECT;
                return 0;
            }
            if (switch_gif_internal_read(gif, &priv->Buf[1], priv->Buf[0]) != priv->Buf[0]) {
                gif->Error = SWITCH_GIF_ERR_READ_FAILED;
                return 0;
            }
            next_byte = priv->Buf[1];
            priv->Buf[1] = 2;
            priv->Buf[0]--;
        } else {
            uint8_t pos = priv->Buf[1];
            priv->Buf[1] = (uint8_t)(pos + 1);
            next_byte = priv->Buf[pos];
            priv->Buf[0]--;
        }
        priv->CrntShiftDWord |= ((unsigned long)next_byte) << priv->CrntShiftState;
        priv->CrntShiftState += 8;
    }

    uint32_t mask = (1u << (unsigned)priv->RunningBits) - 1u;
    *code_out = (int)(priv->CrntShiftDWord & mask);
    priv->CrntShiftDWord >>= priv->RunningBits;
    priv->CrntShiftState -= priv->RunningBits;

    if (priv->RunningCode <= SWITCH_GIF_LZ_MAX_CODE + 1) {
        if (++priv->RunningCode > priv->MaxCode1 && priv->RunningBits < SWITCH_GIF_LZ_BITS) {
            priv->MaxCode1 <<= 1;
            priv->RunningBits++;
        }
    }
    return 1;
}

int switch_gif_decompress_line(SwitchGifFile *gif, uint8_t *line, int line_len)
{
    SwitchGifPrivate *priv = gif->Private;
    int stack_ptr = priv->StackPtr;
    if (stack_ptr > SWITCH_GIF_LZ_MAX_CODE - 1)
        return 0;

    uint8_t *stack = priv->Stack;
    uint8_t *suffix = priv->Suffix;
    uint16_t *prefix = priv->Prefix;
    int clear_code = priv->ClearCode;
    int eof_code = priv->EOFCode;
    int last_code = priv->LastCode;

    int i = 0;
    while (stack_ptr != 0 && i < line_len) {
        line[i++] = stack[--stack_ptr];
    }

    while (i < line_len) {
        int crnt_code = 0;
        if (!switch_gif_decompress_input(gif, &crnt_code))
            return 0;
        if (crnt_code == eof_code) {
            gif->Error = SWITCH_GIF_ERR_EOF_TOO_SOON;
            return 0;
        }
        if (crnt_code == clear_code) {
            for (int j = 0; j <= SWITCH_GIF_LZ_MAX_CODE; j++)
                prefix[j] = SWITCH_GIF_NO_SUCH_CODE;
            priv->RunningCode = priv->EOFCode + 1;
            priv->RunningBits = priv->BitsPerPixel + 1;
            priv->MaxCode1 = 1 << priv->RunningBits;
            last_code = priv->LastCode = SWITCH_GIF_NO_SUCH_CODE;
        } else {
            if (crnt_code < clear_code) {
                line[i++] = (uint8_t)crnt_code;
            } else {
                int code;
                if (prefix[crnt_code] == SWITCH_GIF_NO_SUCH_CODE) {
                    code = last_code;
                    int ridx = priv->RunningCode - 2;
                    int first = (crnt_code == ridx) ? gif_get_prefix_char(prefix, last_code, clear_code)
                                                    : gif_get_prefix_char(prefix, crnt_code, clear_code);
                    stack[stack_ptr++] = (uint8_t)first;
                    if (ridx >= 0 && ridx <= SWITCH_GIF_LZ_MAX_CODE)
                        suffix[ridx] = (uint8_t)first;
                } else {
                    code = crnt_code;
                }
                int c = 0;
                while (code > clear_code && code <= SWITCH_GIF_LZ_MAX_CODE) {
                    if (stack_ptr >= SWITCH_GIF_LZ_MAX_CODE - 1 || ++c > SWITCH_GIF_LZ_MAX_CODE) {
                        gif->Error = SWITCH_GIF_ERR_IMAGE_DEFECT;
                        return 0;
                    }
                    stack[stack_ptr++] = suffix[code];
                    code = prefix[code];
                }
                if (code > SWITCH_GIF_LZ_MAX_CODE || stack_ptr >= SWITCH_GIF_LZ_MAX_CODE) {
                    gif->Error = SWITCH_GIF_ERR_IMAGE_DEFECT;
                    return 0;
                }
                stack[stack_ptr++] = (uint8_t)code;
                while (stack_ptr != 0 && i < line_len) {
                    line[i++] = stack[--stack_ptr];
                }
            }
            if (last_code != SWITCH_GIF_NO_SUCH_CODE && priv->RunningCode >= 2 &&
                priv->RunningCode <= SWITCH_GIF_LZ_MAX_CODE + 2) {
                int idx = priv->RunningCode - 2;
                if (prefix[idx] == SWITCH_GIF_NO_SUCH_CODE) {
                    prefix[idx] = (uint16_t)last_code;
                    int ref = (crnt_code == idx) ? last_code : crnt_code;
                    suffix[idx] = (uint8_t)gif_get_prefix_char(prefix, ref, clear_code);
                }
            }
            last_code = crnt_code;
        }
    }

    priv->LastCode = last_code;
    priv->StackPtr = stack_ptr;
    return 1;
}

int switch_gif_compress_output(SwitchGifFile *gif, int code)
{
    SwitchGifPrivate *priv = gif->Private;
    int retval = 1;

    if (code == SWITCH_GIF_FLUSH_OUTPUT) {
        while (priv->CrntShiftState > 0) {
            if (switch_gif_buffered_output(gif, priv->Buf, (int)(priv->CrntShiftDWord & 0xffu)) == 0) {
                retval = 0;
            }
            priv->CrntShiftDWord >>= 8;
            priv->CrntShiftState -= 8;
        }
        priv->CrntShiftState = 0;
        if (switch_gif_buffered_output(gif, priv->Buf, SWITCH_GIF_FLUSH_OUTPUT) == 0) {
            retval = 0;
        }
        return retval;
    }

    priv->CrntShiftDWord |= ((unsigned long)(long)code) << priv->CrntShiftState;
    priv->CrntShiftState += priv->RunningBits;
    while (priv->CrntShiftState >= 8) {
        if (switch_gif_buffered_output(gif, priv->Buf, (int)(priv->CrntShiftDWord & 0xffu)) == 0) {
            retval = 0;
        }
        priv->CrntShiftDWord >>= 8;
        priv->CrntShiftState -= 8;
    }

    if (priv->RunningCode >= priv->MaxCode1 && code <= SWITCH_GIF_LZ_MAX_CODE) {
        priv->MaxCode1 = 1 << (++priv->RunningBits);
    }
    return retval;
}

int switch_gif_compress_line(SwitchGifFile *gif, const uint8_t *line, int line_len)
{
    SwitchGifPrivate *priv = gif->Private;
    SwitchGifHashTable *ht = priv->HashTable;
    int crnt_code = priv->CrntCode;
    int i = 0;

    if (crnt_code == SWITCH_GIF_FIRST_CODE) {
        if (line_len == 0)
            __builtin_trap();
        crnt_code = line[0];
        i = 1;
    }

    for (; i < line_len; i++) {
        uint8_t pix = line[i];
        uint32_t key = (((uint32_t)crnt_code) << 8) | pix;
        int found = switch_gif_exists_hash_table(ht, key);
        if (found >= 0) {
            crnt_code = found;
        } else {
            if (!switch_gif_compress_output(gif, crnt_code)) {
                gif->Error = SWITCH_GIF_ERR_WRITE_FAILED;
                return 0;
            }
            crnt_code = pix;
            if (priv->RunningCode >= SWITCH_GIF_LZ_MAX_CODE) {
                if (!switch_gif_compress_output(gif, priv->ClearCode)) {
                    gif->Error = SWITCH_GIF_ERR_WRITE_FAILED;
                    return 0;
                }
                priv->RunningCode = priv->EOFCode + 1;
                priv->RunningBits = priv->BitsPerPixel + 1;
                priv->MaxCode1 = 1 << priv->RunningBits;
                switch_gif_clear_hash_table(ht);
            } else {
                switch_gif_insert_hash_table(ht, key, priv->RunningCode++);
            }
        }
    }

    priv->CrntCode = crnt_code;
    if (priv->PixelCount == 0) {
        if (!switch_gif_compress_output(gif, crnt_code) || !switch_gif_compress_output(gif, priv->EOFCode) ||
            !switch_gif_compress_output(gif, SWITCH_GIF_FLUSH_OUTPUT)) {
            gif->Error = SWITCH_GIF_ERR_WRITE_FAILED;
            return 0;
        }
    }
    return 1;
}
