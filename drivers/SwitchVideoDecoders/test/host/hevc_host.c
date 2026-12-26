// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of HEVCSyntax.c and HEVCNVDEC.c against FFmpeg (test/HEVCTrace.h, test/HEVCClip.h from test/hevcgen):
//   * every slice segment of clips A, V, T, K parses to FFmpeg's NAL type, slice type, POC LSBs and sw_hdr_skip_length;
//   * the scaling list defaults equal FFmpeg's raster tables;
//   * HEVCNVDEC decodes every clip over a fake engine: each submit passes the kernel's own checker
//     (TegraNVDECCheck.h), pictures come out in FFmpeg's output order, every reference slot names a picture still
//     in the DPB, and refused submits (encryption, histogram, ecdma, v1-v3, sizes, output modes) are refused.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../AVD/HEVCNVDEC.h"
#include "../../AVD/HEVCSyntax.h"
#include "../../../TegraNVDEC/TegraNVDECCheck.h"
#include "fake_engine.h"
#include "../HEVCClip.h"
#include "../HEVCTrace.h"

static int gFailures;
#define CHECK(cond, ...)                               \
    do {                                               \
        if (!(cond)) {                                 \
            printf("FAIL %s:%d ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                       \
            printf("\n");                              \
            gFailures++;                               \
        }                                              \
    } while (0)

typedef struct {
    const uint8_t *data;
    size_t size;
} Span;

// Annex-B NAL units of a clip, in order.
static int nalUnits(const uint8_t *data, size_t size, Span *out, int max)
{
    int n = 0;
    for (size_t i = 0; i + 3 <= size;) {
        if (data[i] || data[i + 1] || data[i + 2] != 1) {
            i++;
            continue;
        }
        if (n) {
            size_t e = i;
            while (e && !data[e - 1])
                e--;
            out[n - 1].size = (size_t)(data + e - out[n - 1].data);
        }
        if (n == max)
            return -1;
        out[n++].data = data + i + 3;
        i += 3;
    }
    if (n)
        out[n - 1].size = (size_t)(data + size - out[n - 1].data);
    return n;
}

static void testSyntax(void)
{
    const uint8_t *data[4] = {kHEVCClips[0].data, kHEVCClips[1].data, kHEVCClips[2].data, kHEVCClipKData};
    const size_t sizes[4] = {kHEVCClips[0].size, kHEVCClips[1].size, kHEVCClips[2].size, sizeof(kHEVCClipKData)};
    static Span nal[512];
    static HEVCParams params;
    size_t t = 0, explicitRps = 0, nonzero = 0;
    for (int c = 0; c < 4; c++) {
        memset(&params, 0, sizeof(params));
        const int n = nalUnits(data[c], sizes[c], nal, 512);
        int au = -1;
        for (int i = 0; i < n; i++) {
            const int type = (nal[i].data[0] >> 1) & 0x3f;
            if (type == HEVC_NAL_SPS)
                CHECK(!hevc_parse_sps(&params, nal[i].data, nal[i].size), "clip %d SPS", c);
            if (type == HEVC_NAL_PPS)
                CHECK(!hevc_parse_pps(&params, nal[i].data, nal[i].size), "clip %d PPS", c);
            if (type >= 32)
                continue;
            HEVCSliceHeader h;
            const int ret = hevc_parse_slice_header(&params, nal[i].data, nal[i].size, &h);
            if (h.first_slice)
                au++;
            CHECK(t < sizeof(kHEVCSlices) / sizeof(kHEVCSlices[0]), "more slices than FFmpeg saw");
            if (t >= sizeof(kHEVCSlices) / sizeof(kHEVCSlices[0]))
                return;
            const HEVCSliceTruth *e = &kHEVCSlices[t++];
            CHECK(!ret, "clip %d au %d slice parse", c, au);
            CHECK(e->clip == c && e->au == au && e->nal_type == h.nal_type && e->first == h.first_slice &&
                      e->dependent == h.dependent,
                  "clip %d au %d: nal %d/%d first %d/%d", c, au, h.nal_type, e->nal_type, h.first_slice, e->first);
            if (h.dependent)
                continue;
            CHECK(e->slice_type == h.slice_type && e->poc_lsb == h.poc_lsb && e->skip == h.skip_bits,
                  "clip %d au %d: slice_type %d/%d poc_lsb %d/%d skip %d/%d (FFmpeg's second)", c, au, h.slice_type,
                  e->slice_type, h.poc_lsb, e->poc_lsb, h.skip_bits, e->skip);
            explicitRps += !h.st_rps_from_sps && h.st_rps_bits;
            nonzero += h.skip_bits != 0;
        }
    }
    CHECK(t == sizeof(kHEVCSlices) / sizeof(kHEVCSlices[0]), "%zu of %zu slices parsed", t,
          sizeof(kHEVCSlices) / sizeof(kHEVCSlices[0]));
    printf("syntax: %zu slice segments match FFmpeg (%zu with their own RPS, %zu with a non-zero skip length)\n", t,
           explicitRps, nonzero);
    HEVCScalingList sl;
    hevc_default_scaling_list(&sl);
    static const uint8_t kRow0Intra[8] = {16, 16, 16, 16, 17, 18, 21, 24}, kLastInter = 91;
    CHECK(!memcmp(sl.sl[1][0], kRow0Intra, 8) && sl.sl[3][3][63] == kLastInter && sl.dc[1][3] == 16,
          "default scaling lists");
}

typedef struct {
    FakeEngine engine;
    int out[64], outCount, discarded, jobs;
    uint32_t handles[64];
    int handleCount;
    uint32_t pitch;  // the last picture handed out: bytes a row, as present and the CPU copy read it
    TegraNVDECSubmit last;
} Fake;

static int fakeSubmit(void *ctx, const TegraNVDECSubmit *s, uint32_t *fence)
{
    Fake *f = ctx;
    const char *why = fake_engine_check(&f->engine, s, NULL);
    CHECK(!why, "job %d refused by the kernel checker: %s", f->jobs, why ? why : "");
    f->last = *s;
    f->jobs++;
    *fence = fake_engine_submit(&f->engine, s);
    return why ? -1 : 0;
}

static void *fakeDecoded(void *ctx, const H264Picture *p)
{
    Fake *f = ctx;
    CHECK(p->luma == f->engine.va[p->handle], "recycled picture retains old CPU address");
    f->pitch = p->pitch;
    if (f->handleCount < 64)
        f->handles[f->handleCount++] = p->handle;
    return (void *)(intptr_t)((intptr_t)p->token + 1);
}

static void fakeEmit(void *ctx, void *item)
{
    Fake *f = ctx;
    if (f->outCount < 64)
        f->out[f->outCount++] = (int)(intptr_t)item - 1;
}

static void fakeDiscard(void *ctx, void *item)
{
    (void)item;
    ((Fake *)ctx)->discarded++;
}

static H264Backend hevcBackend(Fake *f, bool recycle)
{
    return (H264Backend){.ctx = f,
                         .alloc = fake_engine_alloc_cb,
                         .free = fake_engine_free_cb,
                         .submit = fakeSubmit,
                         .wait = fake_engine_wait_cb,
                         .decoded = fakeDecoded,
                         .emit = fakeEmit,
                         .discard = fakeDiscard,
                         .recycle = recycle ? fake_engine_recycle_cb : NULL,
                         .inputs = FAKE_ENGINE_DEPTH + 1};
}

// An Annex-B clip's access units as 4-byte length-prefixed samples.
static int samples(const uint8_t *data, size_t size, uint8_t *buffer, uint8_t **sample, size_t *sizes, int max)
{
    static Span nal[1024];
    const int n = nalUnits(data, size, nal, 1024);
    int count = 0;
    size_t used = 0;
    bool pendingStart = true;
    for (int i = 0; i < n; i++) {
        const int type = (nal[i].data[0] >> 1) & 0x3f;
        const bool vcl = type < 32, starts = vcl && (nal[i].data[2] & 0x80);
        if ((starts && !pendingStart) || !count) {
            if (count == max)
                return -1;
            sample[count] = buffer + used;
            sizes[count++] = 0;
        }
        pendingStart = !vcl && (pendingStart || starts);
        if (vcl)
            pendingStart = false;
        uint8_t *p = buffer + used;
        p[0] = (uint8_t)(nal[i].size >> 24), p[1] = (uint8_t)(nal[i].size >> 16), p[2] = (uint8_t)(nal[i].size >> 8);
        p[3] = (uint8_t)nal[i].size;
        memcpy(p + 4, nal[i].data, nal[i].size);
        used += nal[i].size + 4;
        sizes[count - 1] += nal[i].size + 4;
    }
    return count;
}

static HEVCDecoder *decodeClip(Fake *f, const uint8_t *data, size_t size, int *aus, bool tenBit)
{
    static uint8_t buffer[64 * 1024];
    uint8_t *sample[64];
    size_t sizes[64];
    const H264Backend backend = hevcBackend(f, true);
    HEVCDecoder *d = hevc_decoder_create(&backend);
    hevc_decoder_allow_10bit(d, tenBit);
    *aus = samples(data, size, buffer, sample, sizes, 64);
    for (int i = 0; i < *aus; i++) {
        const int ret = hevc_decoder_decode(d, sample[i], sizes[i], 4, (void *)(intptr_t)i, true);
        CHECK(ret == 1, "access unit %d: hevc_decoder_decode %d", i, ret);
    }
    hevc_decoder_flush(d);
    CHECK(f->engine.recycled != 0, "output allocations never recycled");
    return d;
}

static void testDecode(void)
{
    for (int c = 0; c < 3; c++) {
        const HEVCClip *clip = &kHEVCClips[c];
        Fake f;
        memset(&f, 0, sizeof(f));
        int aus = 0;
        HEVCDecoder *d = decodeClip(&f, clip->data, clip->size, &aus, clip->depth == 10);
        CHECK(aus == clip->aus && f.jobs == clip->aus, "clip %c: %d access units, %d jobs", clip->name, aus, f.jobs);
        CHECK(f.outCount == clip->shown && !f.discarded, "clip %c: %d out, %d discarded", clip->name, f.outCount,
              f.discarded);
        bool order = true;
        for (int k = 0; k < f.outCount; k++)
            order &= clip->display[f.out[k]] == k;
        CHECK(order, "clip %c: output order differs from FFmpeg's", clip->name);
        CHECK(!hevc_decoder_missing_refs(d), "clip %c: %u references missing", clip->name,
              hevc_decoder_missing_refs(d));
        CHECK(!f.engine.waits && !f.engine.busyWrites, "clip %c: %u waits, %u CPU writes into a buffer a job uses",
              clip->name, f.engine.waits, f.engine.busyWrites);
        // framestride counts samples and mode 1 writes two bytes each (averne's nvtegra_hevc.c): the engine's rows
        // must be the rows the picture is read with.
        const nvdec_hevc_pic_s *setup = (const nvdec_hevc_pic_s *)f.last.setup;
        const uint32_t engineRow = setup->framestride[0] * (setup->disp_output_mode == 1 ? 2u : 1u);
        CHECK(engineRow == f.pitch, "clip %c: the engine writes %u-byte rows, the picture is read at %u", clip->name,
              engineRow, f.pitch);
        // A Main 10 clip is refused while Main 10 is not proven.
        if (clip->depth == 10) {
            Fake g;
            memset(&g, 0, sizeof(g));
            const H264Backend backend = hevcBackend(&g, true);
            HEVCDecoder *e = hevc_decoder_create(&backend);
            static uint8_t buffer[64 * 1024];
            uint8_t *sample[64];
            size_t sizes[64];
            samples(clip->data, clip->size, buffer, sample, sizes, 64);
            CHECK(hevc_decoder_decode(e, sample[0], sizes[0], 4, NULL, true) == -1 && !g.jobs,
                  "Main 10 taken while off");
            hevc_decoder_destroy(e);
        }
        printf("decode: clip %c %dx%d %d-bit, %d access units, every job accepted by the kernel checker, %d pictures "
               "out in FFmpeg's order\n",
               clip->name, clip->width, clip->height, clip->depth, aus, f.outCount);
        if (c == 0) {  // the kernel checker refuses each kind of bad HEVC submit
            const TegraNVDECSubmit good = f.last;
            CHECK(!fake_engine_check(&f.engine, &good, NULL), "the last submit");
            static const char *const kBad[] = {"encryption", "histogram", "ecdma",  "v3",     "16-bit output",
                                               "pitch",      "rows",      "motion", "filter", "stream",
                                               "slot",       "timer",     "size",   "surface"};
            const size_t kinds = sizeof(kBad) / sizeof(kBad[0]);
            for (size_t i = 0; i < kinds; i++) {
                TegraNVDECSubmit s = good;
                nvdec_hevc_pic_s *p = (nvdec_hevc_pic_s *)s.setup;
                switch (i) {
                case 0:
                    p->enable_encryption = 1;
                    break;
                case 1:
                    p->enable_histogram = 1;
                    break;
                case 2:
                    p->ecdma_cfg.ecdma_enable = 1;
                    break;
                case 3:
                    p->v3.slice_decoding_enable = 1;
                    break;
                case 4:
                    p->disp_output_mode = 1;
                    break;
                case 5:
                    p->framestride[0] = p->framestride[1] = 256;
                    break;
                case 6:
                    p->pic_height_in_luma_samples = 4000;
                    break;
                case 7:
                    p->colMvBuffersize /= 2;
                    break;
                case 8:
                    p->HevcBsdCtrlOffset *= 4;
                    break;
                case 9:
                    p->stream_len = 0x7fffffff;
                    break;
                case 10:
                    p->curr_pic_idx = 16;
                    break;
                case 11:
                    p->gptimer_timeout_value = 1u << 28;
                    break;
                case 12:
                    p->pic_width_in_luma_samples = 64;
                    break;
                default:  // slot 3's chroma 256 bytes before its surface's end
                    for (uint32_t k = 0; k < s.entry_count; k++)
                        if (s.entries[k].method == NVC5B0_SET_PICTURE_CHROMA_OFFSET0 + 12)
                            s.entries[k].offset = (uint32_t)(f.engine.size[s.entries[k].value] - 256);
                }
                CHECK(fake_engine_check(&f.engine, &s, NULL), "the checker took a bad HEVC submit (%s)", kBad[i]);
            }
            printf("checker: %zu kinds of bad HEVC submit refused\n", kinds);
        }
        if (clip->depth == 10) {  // Main 10: 16-bit samples, so 8-bit-sized surfaces and the 10-to-8 modes are refused
            const TegraNVDECSubmit good = f.last;
            const nvdec_hevc_pic_s *q = (const nvdec_hevc_pic_s *)good.setup;
            const uint32_t columns = (clip->width + 63u) & ~63u, rows = (clip->height + 63u) & ~63u;
            CHECK(q->disp_output_mode == 1 && q->framestride[0] == columns && f.pitch == 2 * columns,
                  "clip %c: mode %u, framestride %u, picture pitch %u", clip->name, q->disp_output_mode,
                  q->framestride[0], f.pitch);
            CHECK(!fake_engine_check(&f.engine, &good, NULL), "clip %c: the last submit", clip->name);
            TegraNVDECSubmit narrow = good, bytes = good, small = good, eight = good, deblock = good;
            nvdec_hevc_pic_s *p = (nvdec_hevc_pic_s *)narrow.setup;
            p->framestride[0] = p->framestride[1] = columns / 2;
            p = (nvdec_hevc_pic_s *)bytes.setup;  // a byte pitch: the engine would write rows twice the surface's
            p->framestride[0] = p->framestride[1] = 2 * columns;
            for (uint32_t k = 0; k < small.entry_count; k++)  // the current slot's chroma plane sized for 8 bits
                if (small.entries[k].method == NVC5B0_SET_PICTURE_CHROMA_OFFSET0 + 4 * q->curr_pic_idx)
                    small.entries[k].offset = (uint32_t)(f.engine.size[small.entries[k].value] - columns * rows / 2);
            TegraNVDECSubmit converted = good;
            ((nvdec_hevc_pic_s *)eight.setup)->disp_output_mode = 2;
            ((nvdec_hevc_pic_s *)converted.setup)->disp_output_mode = 3;
            ((nvdec_hevc_pic_s *)deblock.setup)->HevcSaoBufferOffset = 480 * rows / 256;
            CHECK(fake_engine_check(&f.engine, &narrow, NULL) && fake_engine_check(&f.engine, &bytes, NULL) &&
                      fake_engine_check(&f.engine, &small, NULL) && fake_engine_check(&f.engine, &deblock, NULL),
                  "clip %c: the checker took a Main 10 submit the engine would write past", clip->name);
            CHECK(!fake_engine_check(&f.engine, &eight, NULL), "clip %c: mode 2 into 16-bit-sized pictures refused",
                  clip->name);
            CHECK(!fake_engine_check(&f.engine, &converted, NULL), "clip %c: mode 3 into 16-bit-sized pictures refused",
                  clip->name);
            printf("checker: Main 10 at %u samples a row (%u bytes); byte strides, 8-bit-sized planes and filter rows "
                   "refused\n",
                   columns, 2 * columns);
        }
        hevc_decoder_destroy(d);
        for (int h = 1; h < FAKE_ENGINE_HANDLES; h++)
            CHECK(!f.engine.va[h], "clip %c: buffer %d not freed", clip->name, h);
    }
}

static size_t gobOffset(uint32_t x, uint32_t y, uint32_t pitch)
{
    return (size_t)(y / 16) * (pitch / 64) * 1024 + (x / 64) * 1024 + ((y % 16) / 8) * 512 + ((x % 64) / 32) * 256 +
           ((y % 8) / 2) * 64 + ((x % 32) / 16) * 32 + (y % 2) * 16 + x % 16;
}

// Without reordering every picture goes out before its decode call returns, as Apple's HEVC decoders do on a clip with
// B pictures: none is held for display order.
static void testDecodeOrder(void)
{
    const HEVCClip *clip = &kHEVCClips[0];
    Fake f;
    memset(&f, 0, sizeof(f));
    const H264Backend backend = hevcBackend(&f, true);
    HEVCDecoder *d = hevc_decoder_create(&backend);
    static uint8_t buffer[64 * 1024];
    uint8_t *sample[64];
    size_t sizes[64];
    const int aus = samples(clip->data, clip->size, buffer, sample, sizes, 64);
    bool held = false, reordered = false;
    for (int i = 0; i < aus; i++) {
        CHECK(hevc_decoder_decode(d, sample[i], sizes[i], 4, (void *)(intptr_t)i, false) == 1,
              "decode order: access unit %d", i);
        held |= f.outCount != i + 1;
        reordered |= clip->display[i] != i;
    }
    hevc_decoder_flush(d);
    bool order = f.outCount == aus;
    for (int k = 0; order && k < f.outCount; k++)
        order = f.out[k] == k;
    CHECK(reordered, "decode order: clip %c has no B pictures to hold", clip->name);
    CHECK(!held && order, "decode order: clip %c held a picture past its decode (%d out of %d)", clip->name, f.outCount,
          aus);
    CHECK(!hevc_decoder_missing_refs(d), "decode order: %u references missing", hevc_decoder_missing_refs(d));
    hevc_decoder_destroy(d);
    printf("decode order: clip %c, %d pictures each out before its decode call returned\n", clip->name, aus);
}

// HEVCDisplayProbe's reading: a display buffer written as pitch-linear 8-bit truncation of a block-linear P010 picture
// is found as that layout, exact; a buffer left poisoned is "not written".
static void testDisplayProbeCompare(void)
{
    enum {
        W = 64,
        H = 32,
        PITCH16 = 128
    };

    static uint8_t ref[PITCH16 * H], chroma[PITCH16 * H / 2], display[PITCH16 * H * 3 / 2];
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            const uint16_t sample = (uint16_t)(((x * 7 + y * 13) % 1024) << 6);
            ref[gobOffset(2 * x, y, PITCH16)] = (uint8_t)sample;
            ref[gobOffset(2 * x + 1, y, PITCH16)] = (uint8_t)(sample >> 8);
        }
    // Saturated chroma: Cb rising across, Cr falling down (10-bit, 16 bits a sample, Cb first).
    for (uint32_t y = 0; y < H / 2; y++)
        for (uint32_t x = 0; x < W / 2; x++) {
            const uint16_t cb = (uint16_t)((64 + x * 896 / (W / 2)) << 6);
            const uint16_t cr = (uint16_t)((960 - y * 896 / (H / 2)) << 6);
            chroma[gobOffset(4 * x, y, PITCH16)] = (uint8_t)cb;
            chroma[gobOffset(4 * x + 1, y, PITCH16)] = (uint8_t)(cb >> 8);
            chroma[gobOffset(4 * x + 2, y, PITCH16)] = (uint8_t)cr;
            chroma[gobOffset(4 * x + 3, y, PITCH16)] = (uint8_t)(cr >> 8);
        }
    HEVCDisplayProbeResult r = {0};
    memset(display, HEVC_DISPLAY_POISON, sizeof(display));
    hevc_display_probe_compare(display, sizeof(display), ref, chroma, PITCH16, H, W, H, &r);
    CHECK(r.layout == HEVC_DISPLAY_NOT_WRITTEN, "display probe: a poisoned buffer read as layout %u", r.layout);
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            display[y * (PITCH16 / 2) + x] = (uint8_t)(((x * 7 + y * 13) % 1024) >> 2);
    hevc_display_probe_compare(display, sizeof(display), ref, chroma, PITCH16, H, W, H, &r);
    CHECK(r.layout == HEVC_DISPLAY_PITCH_8 && r.max_diff == 0 && r.trunc_milli == 1000,
          "display probe: layout %u max %u trunc %u", r.layout, r.max_diff, r.trunc_milli);
    // A buffer written as one of the Rec.2020 -> Rec.709 models (mode 3's reading) scores exact against that model
    // alone, with the chroma taken at each luma sample's 4:2:0 site.
    for (uint32_t model = 0; model < HEVC_DISPLAY_MODELS; model++) {
        for (uint32_t y = 0; y < H; y++)
            for (uint32_t x = 0; x < W; x++) {
                const uint32_t cb = 64 + (x / 2) * 896 / (W / 2), cr = 960 - (y / 2) * 896 / (H / 2);
                display[y * (PITCH16 / 2) + x] = hevc_display_model_luma(model, (x * 7 + y * 13) % 1024, cb, cr);
            }
        hevc_display_probe_compare(display, sizeof(display), ref, chroma, PITCH16, H, W, H, &r);
        CHECK(r.layout == HEVC_DISPLAY_PITCH_8 && r.model_max[model] == 0 && r.max_diff > 1,
              "display probe: model %u read as layout %u, its max %u, truncation's %u", model, r.layout,
              r.model_max[model], r.max_diff);
        for (uint32_t other = 0; other < HEVC_DISPLAY_MODELS; other++)
            CHECK(other == model || r.model_max[other] > 0, "display probe: model %u also exact as model %u", model,
                  other);
    }
    // Neutral chroma: every model leaves grey alone (one white point), within a code of the 8-bit luma.
    for (uint32_t model = 0; model < HEVC_DISPLAY_MODELS; model++) {
        const uint32_t grey[] = {64, 300, 502, 940};
        for (uint32_t i = 0; i < 4; i++) {
            const int got = hevc_display_model_luma(model, grey[i], 512, 512);
            const int want = (int)((grey[i] + 2) >> 2);
            CHECK(got - want <= 1 && want - got <= 1, "display model %u: grey %u to %d, want %d", model, grey[i], got,
                  want);
        }
    }
}

// Which display buffer a 10-bit stream gets: Rec.2020 SDR through mode 3 (NVDEC's Rec.2020 -> Rec.709), other SDR
// through mode 2, PQ/HLG and 16-bit clients none.
static void testDisplayModeChoice(void)
{
    CHECK(hevc_display_mode_for(10, true, false, true) == 3, "Rec.2020 SDR into 8 bits: mode %u",
          hevc_display_mode_for(10, true, false, true));
    CHECK(hevc_display_mode_for(10, false, false, true) == 2, "Rec.709 SDR into 8 bits: mode %u",
          hevc_display_mode_for(10, false, false, true));
    CHECK(hevc_display_mode_for(10, true, true, true) == 0 && hevc_display_mode_for(10, false, true, true) == 0,
          "PQ/HLG stay 16-bit");
    CHECK(hevc_display_mode_for(10, true, false, false) == 0 && hevc_display_mode_for(8, true, false, true) == 0,
          "a 16-bit client, or an 8-bit stream, has no display buffer");
}

static void testTileRing(void)
{
    const HEVCClip *clip = &kHEVCClips[0];
    static uint8_t buffer[64 * 1024];
    uint8_t *sample[64];
    size_t sizes[64];
    const int aus = samples(clip->data, clip->size, buffer, sample, sizes, 64);
    CHECK(aus > 0, "tile ring: no access units");
    Fake f;
    memset(&f, 0, sizeof(f));
    const H264Backend backend = hevcBackend(&f, false);
    HEVCDecoder *d = hevc_decoder_create(&backend);
    static Span nal[1024];
    const int n = nalUnits(clip->data, clip->size, nal, 1024);
    for (int i = 0; i < n; i++) {
        const int type = (nal[i].data[0] >> 1) & 0x3f;
        if (type == HEVC_NAL_SPS || type == HEVC_NAL_PPS)
            CHECK(!hevc_decoder_parameter_set(d, nal[i].data, nal[i].size), "tile ring: param set");
    }
    hevc_decoder_set_tile_ring(d, 4);
    CHECK(!hevc_decoder_configure(d), "tile ring: configure failed");
    const unsigned allocsAfterConfigure = f.engine.allocs;
    for (int i = 0; i < 12; i++) {
        const int ret = hevc_decoder_decode(d, sample[0], sizes[0], 4, (void *)(intptr_t)i, false);
        CHECK(ret == 1, "tile ring: tile %d decode %d", i, ret);
    }
    CHECK(f.engine.allocs == allocsAfterConfigure, "tile ring: unexpected post-configure allocs (%u vs %u)",
          f.engine.allocs, allocsAfterConfigure);
    CHECK(f.handleCount == 12 && f.outCount == 12, "tile ring: %d handles, %d outputs", f.handleCount, f.outCount);
    for (int a = 0; a < 4; a++)
        for (int b = a + 1; b < 4; b++)
            CHECK(f.handles[a] != f.handles[b], "tile ring: slots %d and %d reused handle %u", a, b, f.handles[a]);
    for (int i = 4; i < 12; i++)
        CHECK(f.handles[i] == f.handles[i % 4], "tile ring: tile %d handle %u != slot %d handle %u", i, f.handles[i],
              i % 4, f.handles[i % 4]);
    CHECK(!f.engine.waits && !f.engine.busyWrites, "tile ring: %u waits, %u busy writes", f.engine.waits,
          f.engine.busyWrites);
    hevc_decoder_destroy(d);

    // Tight memory caps the extra tile ring slots gracefully without failing the session.
    Fake tight;
    memset(&tight, 0, sizeof(tight));
    const H264Backend tightBackend = hevcBackend(&tight, false);
    HEVCDecoder *td = hevc_decoder_create(&tightBackend);
    for (int i = 0; i < n; i++) {
        const int type = (nal[i].data[0] >> 1) & 0x3f;
        if (type == HEVC_NAL_SPS || type == HEVC_NAL_PPS)
            CHECK(!hevc_decoder_parameter_set(td, nal[i].data, nal[i].size), "tight tile ring: param set");
    }
    // aux (1) + input ring (FAKE_ENGINE_DEPTH + 1) + SPS max_dec_pic_buffering + 1 extra slot; reject further extras
    const unsigned required = hevc_decoder_sps(td)->max_dec_pic_buffering;
    const unsigned capped = required + 1;
    tight.engine.allocLimit = 1 + (FAKE_ENGINE_DEPTH + 1) + capped;
    hevc_decoder_set_tile_ring(td, required + 3);
    CHECK(!hevc_decoder_configure(td), "tight tile ring: configure must succeed with capped ring");
    for (unsigned i = 0; i < capped + 2; i++)
        CHECK(hevc_decoder_decode(td, sample[0], sizes[0], 4, (void *)(intptr_t)i, false) == 1,
              "tight tile ring: tile %u", i);
    CHECK(tight.handleCount == (int)(capped + 2) && tight.handles[0] != tight.handles[1] &&
              tight.handles[capped] == tight.handles[0] && tight.handles[capped + 1] == tight.handles[1],
          "tight tile ring: expected rotation over %u slots", capped);
    hevc_decoder_destroy(td);
    printf("tile ring: 4 pre-allocated DPB slots rotated across 12 tiles with 0 post-configure allocs\n");
}

int main(int argc, char **argv)
{
    (void)argc, (void)argv;
    testDisplayModeChoice();
    testSyntax();
    testDecode();
    testDecodeOrder();
    testDisplayProbeCompare();
    testTileRing();
    if (gFailures) {
        printf("FAIL hevc: %d failures\n", gFailures);
        return 1;
    }
    printf("PASS hevc\n");
    return 0;
}
