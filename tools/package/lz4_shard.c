#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "lz4frame.h"

static void die(const char *what, const char *detail)
{
    if (detail) {
        fprintf(stderr, "lz4_shard: %s: %s\n", what, detail);
    } else {
        fprintf(stderr, "lz4_shard: %s\n", what);
    }
    exit(1);
}

static unsigned char *read_all(const char *path, size_t *out_size)
{
    FILE *file = fopen(path, "rb");
    if (!file) {
        die(path, strerror(errno));
    }
    struct stat st;
    if (fstat(fileno(file), &st) != 0) {
        die(path, strerror(errno));
    }
    size_t size = (size_t)st.st_size;
    unsigned char *buf = malloc(size ? size : 1);
    if (!buf) {
        die("malloc", strerror(errno));
    }
    if (size && fread(buf, 1, size, file) != size) {
        die(path, ferror(file) ? strerror(errno) : "short read");
    }
    if (fclose(file) != 0) {
        die(path, strerror(errno));
    }
    *out_size = size;
    return buf;
}

static void write_all(const char *path, const unsigned char *data, size_t size)
{
    FILE *file = fopen(path, "wb");
    if (!file) {
        die(path, strerror(errno));
    }
    if (size && fwrite(data, 1, size, file) != size) {
        die(path, strerror(errno));
    }
    if (fclose(file) != 0) {
        die(path, strerror(errno));
    }
}

static void verify_roundtrip(LZ4F_dctx *dctx, const char *name, const unsigned char *frame, size_t frame_size,
                             const unsigned char *expected, size_t expected_size)
{
    unsigned char *decoded = malloc(expected_size ? expected_size : 1);
    if (!decoded) {
        die("malloc", strerror(errno));
    }
    size_t src_pos = 0;
    size_t dst_pos = 0;
    size_t hint = 1;
    while (hint != 0) {
        if (src_pos >= frame_size) {
            die(name, "truncated lz4 frame during self-check");
        }
        size_t src_len = frame_size - src_pos;
        size_t dst_len = expected_size - dst_pos;
        hint = LZ4F_decompress(dctx, decoded + dst_pos, &dst_len, frame + src_pos, &src_len, NULL);
        if (LZ4F_isError(hint)) {
            die(name, LZ4F_getErrorName(hint));
        }
        src_pos += src_len;
        dst_pos += dst_len;
        if (hint != 0 && src_len == 0 && dst_len == 0) {
            die(name, "decompression made no progress during self-check");
        }
    }
    if (src_pos != frame_size || dst_pos != expected_size ||
        (expected_size && memcmp(decoded, expected, expected_size) != 0)) {
        die(name, "lz4 frame does not decode to its block");
    }
    free(decoded);
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: lz4_shard IN_DIR OUT_DIR\n");
        return 2;
    }
    const char *in_dir = argv[1];
    const char *out_dir = argv[2];

    DIR *dir = opendir(in_dir);
    if (!dir) {
        die(in_dir, strerror(errno));
    }

    // Matches `lz4 -12 -B6 --no-frame-crc` on <= 1 MiB blocks.
    LZ4F_preferences_t prefs = LZ4F_INIT_PREFERENCES;
    prefs.frameInfo.blockSizeID = LZ4F_max1MB;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    prefs.frameInfo.contentChecksumFlag = LZ4F_noContentChecksum;
    prefs.frameInfo.blockChecksumFlag = LZ4F_noBlockChecksum;
    prefs.compressionLevel = 12;
    prefs.autoFlush = 1;

    LZ4F_dctx *dctx = NULL;
    char in_path[PATH_MAX];
    char out_path[PATH_MAX];
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        int in_len = snprintf(in_path, sizeof(in_path), "%s/%s", in_dir, entry->d_name);
        if (in_len < 0 || (size_t)in_len >= sizeof(in_path)) {
            die(entry->d_name, "input path too long");
        }
        struct stat st;
        if (stat(in_path, &st) != 0) {
            die(in_path, strerror(errno));
        }
        if (!S_ISREG(st.st_mode)) {
            continue;
        }

        if (!dctx) {
            LZ4F_errorCode_t err = LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION);
            if (LZ4F_isError(err)) {
                die("LZ4F_createDecompressionContext", LZ4F_getErrorName(err));
            }
        }

        size_t src_size = 0;
        unsigned char *src = read_all(in_path, &src_size);
        size_t dst_cap = LZ4F_compressFrameBound(src_size, &prefs);
        unsigned char *dst = malloc(dst_cap);
        if (!dst) {
            die("malloc", strerror(errno));
        }
        size_t comp_size = LZ4F_compressFrame(dst, dst_cap, src, src_size, &prefs);
        if (LZ4F_isError(comp_size)) {
            die(entry->d_name, LZ4F_getErrorName(comp_size));
        }
        verify_roundtrip(dctx, entry->d_name, dst, comp_size, src, src_size);

        int out_len = snprintf(out_path, sizeof(out_path), "%s/%s.lz4", out_dir, entry->d_name);
        if (out_len < 0 || (size_t)out_len >= sizeof(out_path)) {
            die(entry->d_name, "output path too long");
        }
        write_all(out_path, dst, comp_size);

        free(dst);
        free(src);
    }

    if (dctx) {
        LZ4F_freeDecompressionContext(dctx);
    }
    closedir(dir);
    return 0;
}
