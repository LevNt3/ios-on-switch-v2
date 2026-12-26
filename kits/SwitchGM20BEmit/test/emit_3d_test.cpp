// SPDX-License-Identifier: MIT
// The kit's 3D state sequences and barriers against the driver's, for the same inputs. emit.cpp's blend
// registers are driven directly. The sequences the driver writes inline on its hot paths (draw_prepare.cpp's
// viewport, scissor and fetch barrier, pass_end.cpp's clear, targets and render area) are replayed here through
// gm20b::Push with the driver's constants (driver_constants.h reads them from its text), each expression as the
// driver writes it; the driver is checked to still write it so, and to call the kit where it does.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "bazel/testing/source_text.h"
#include "drivers/TegraGM20BMetal/emit.h"
#include "drivers/TegraGM20BMetal/push.h"
#include "drivers/TegraGM20BMetal/target.h"
#include "kits/SwitchGM20B/test/driver_constants.h"
#include "kits/SwitchGM20BEmit/SwitchGM20BEmit3D.h"
#include "kits/SwitchGM20BEmit/SwitchGM20BEmitBarrier.h"
#include "push_words.h"

namespace {

namespace g = driver::gm20b_gpu_internal_h;
namespace fx = gm20b::fx;
using switch_gm20b_test::Method;
using switch_gm20b_test::Methods;
using switch_gm20b_test::Words;
using testing::HasSubstr;

const std::string &gm20bGpu()
{
    static const std::string text = switch_ios::test::SourceText("../../../drivers/TegraGM20BMetal/draw.cpp") +
                                    switch_ios::test::SourceText("../../../drivers/TegraGM20BMetal/draw_prepare.cpp") +
                                    switch_ios::test::SourceText("../../../drivers/TegraGM20BMetal/pass_end.cpp") +
                                    switch_ios::test::SourceText("../../../drivers/TegraGM20BMetal/draw_bands.h") +
                                    switch_ios::test::SourceText("../../../drivers/TegraGM20BMetal/fetch_free.h");
    return text;
}

void expectRawSays(const char *line)
{
    EXPECT_THAT(gm20bGpu(), HasSubstr(line)) << "the driver changed: replay its new form here";
}

uint32_t bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

template <typename F> std::vector<uint32_t> ours(F emit)
{
    std::vector<uint32_t> words(256);
    nv_push p;
    nv_push_init(&p, words.data(), words.size(), SUBC_MASK_ALL);
    emit(&p);
    words.resize(nv_push_dw_count(&p));
    return words;
}

template <typename F> std::vector<uint32_t> theirs(F emit)
{
    std::vector<uint32_t> words(256);
    gm20b::Push p{words.data(), words.data() + words.size()};
    emit(p);
    words.resize(size_t(p.at - words.data()));
    return words;
}

struct Box {
    uint32_t x0, y0, x1, y1;
};

TEST(Emit3D, ViewportAndScissorAsRawWritesThem)
{
    // An unturned pass writes the viewport's words inline, a turned one through the kit; a band's scissor goes through
    // the kit, a draw's inline
    expectRawSays(
        "if (__builtin_expect(!rot_.turned(), 1)) {\n            p.incArray(VIEWPORT_SCALE_X, viewport_, 6);\n"
        "            p.inc(VIEWPORT_CLIP_H, {viewport_[6], viewport_[7]});");
    expectRawSays("switch_gm20b_viewport_state v = viewportState(viewport_);\n            turnViewport(rot_, v);\n"
                  "            kit(p, switch_gm20b_viewport, 0u, &v);");
    expectRawSays("p.inc(SCISSOR_ENABLE, {1u, uint32_t(uint16_t(s.x0)) | uint32_t(uint16_t(s.x1)) << 16,\n"
                  "                                   uint32_t(uint16_t(s.y0)) | uint32_t(uint16_t(s.y1)) << 16});");
    expectRawSays("kit(p, switch_gm20b_scissor, 0u, uint16_t(s.x0), uint16_t(s.x1), uint16_t(s.y0), uint16_t(s.y1));");
    const switch_gm20b_viewport_state v = {{640.0f, -360.0f, 1.0f}, {640.0f, 360.0f, 0.0f}, 0, 1280, 0, 720};
    const uint32_t viewport_[8] = {bits(640.0f), bits(-360.0f), bits(1.0f),  bits(640.0f),
                                   bits(360.0f), bits(0.0f),    1280u << 16, 720u << 16};
    const Box s = {10, 20, 200, 300};
    EXPECT_EQ(Words(ours([&](nv_push *p) {
                  switch_gm20b_viewport(p, 0, &v);
                  switch_gm20b_scissor(p, 0, uint16_t(s.x0), uint16_t(s.x1), uint16_t(s.y0), uint16_t(s.y1));
              })),
              Words(theirs([&](gm20b::Push &p) {
                  p.incArray(uint32_t(g::c_VIEWPORT_SCALE_X), viewport_, 6);
                  p.inc(uint32_t(g::c_VIEWPORT_CLIP_H), {viewport_[6], viewport_[7]});
                  p.inc(uint32_t(g::c_SCISSOR_ENABLE), {1u, uint32_t(uint16_t(s.x0)) | uint32_t(uint16_t(s.x1)) << 16,
                                                        uint32_t(uint16_t(s.y0)) | uint32_t(uint16_t(s.y1)) << 16});
              })));
}

TEST(Emit3D, ViewportSwizzleAsRawWritesIt)
{
    expectRawSays("kit(p, switch_gm20b_viewport_swizzle, 0u, word);");
    for (const uint32_t word : {0x6420u, 0x6402u})
        EXPECT_EQ(Words(ours([&](nv_push *p) {
                      switch_gm20b_viewport_swizzle(p, 0, word);
                  })),
                  Words(theirs([&](gm20b::Push &p) {
                      p.m(0x0a18, word);
                  })));
}

TEST(Emit3D, BlendConstantAsRawWritesIt)
{
    expectRawSays("p.incArray(BLEND_CONST_RED, blendColor_, 4);");
    const float rgba[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    const uint32_t words[4] = {bits(0.25f), bits(0.5f), bits(0.75f), bits(1.0f)};
    EXPECT_EQ(Words(ours([&](nv_push *p) {
                  switch_gm20b_blend_constant(p, rgba);
              })),
              Words(theirs([&](gm20b::Push &p) {
                  p.incArray(uint32_t(g::c_BLEND_CONST_RED), words, 4);
              })));
}

TEST(Emit3D, ClearAsRawWritesIt)
{
    expectRawSays("    p.incArray(COLOR_CLEAR_VALUE, v, 4);\n"
                  "    p.inc(CLEAR_RECT_H, {uint32_t(uint16_t(x1)) << 16 | uint32_t(uint16_t(x0)),\n"
                  "                         uint32_t(uint16_t(y1)) << 16 | uint32_t(uint16_t(y0))});\n"
                  "    p.m(CLEAR_SURFACE_CONTROL, 0x10);\n"
                  "    p.m(RENDER_ENABLE_OVERRIDE, 1);\n"
                  "    const uint32_t payload = (zsBits & 3u) | 0x3cu | ((target & 0xfu) << 6);\n"
                  "    if (layers > 1)\n"
                  "        mme::clearLayers(p, payload, layers);\n"
                  "    else\n"
                  "        p.m(CLEAR_SURFACE, payload);\n"
                  "    p.m(RENDER_ENABLE_OVERRIDE, 0);");
    expectRawSays("clearRect(p, r.x0, r.y0, r.x1, r.y1, v, c.target, area ? zsBits : 0, layers);");
    for (const bool depth : {false, true}) {
        const switch_gm20b_clear_state c = {
            {0x3f800000, 0, 0x3f000000, 0x3f800000}, 4, 1280, 8, 720, 2, depth, depth, 0, 1, 0};
        const uint32_t v[4] = {c.value[0], c.value[1], c.value[2], c.value[3]};
        const uint32_t x0 = c.xmin, y0 = c.ymin, x1 = c.xmax, y1 = c.ymax, target = c.target;
        const uint32_t zsBits = depth ? 3 : 0;
        EXPECT_EQ(Words(ours([&](nv_push *p) {
                      switch_gm20b_clear(p, &c);
                  })),
                  Words(theirs([&](gm20b::Push &p) {
                      p.incArray(uint32_t(g::c_COLOR_CLEAR_VALUE), v, 4);
                      p.inc(uint32_t(g::c_CLEAR_RECT_H), {uint32_t(uint16_t(x1)) << 16 | uint32_t(uint16_t(x0)),
                                                          uint32_t(uint16_t(y1)) << 16 | uint32_t(uint16_t(y0))});
                      p.m(uint32_t(g::c_CLEAR_SURFACE_CONTROL), 0x10);
                      p.m(uint32_t(g::c_RENDER_ENABLE_OVERRIDE), 1);
                      const uint32_t payload = (zsBits & 3u) | 0x3cu | ((target & 0xfu) << 6);
                      p.m(uint32_t(g::c_CLEAR_SURFACE), payload);
                      p.m(uint32_t(g::c_RENDER_ENABLE_OVERRIDE), 0);
                  })));
    }
}

TEST(Emit3D, LayeredClearCallsTheLayerLoop)
{
    for (const bool depth : {false, true}) {
        const switch_gm20b_clear_state c = {
            {0x3f800000, 0, 0x3f000000, 0x3f800000}, 4, 1280, 8, 720, 2, depth, depth, 0, 6, 9};
        const uint32_t zsBits = depth ? 3 : 0;
        EXPECT_EQ(Methods(ours([&](nv_push *p) {
                      switch_gm20b_clear(p, &c);
                  })),
                  Methods(theirs([&](gm20b::Push &p) {
                      p.inc(uint32_t(g::c_COLOR_CLEAR_VALUE), {c.value[0], c.value[1], c.value[2], c.value[3]});
                      p.inc(uint32_t(g::c_CLEAR_RECT_H),
                            {uint32_t(c.xmax) << 16 | c.xmin, uint32_t(c.ymax) << 16 | c.ymin});
                      p.m(uint32_t(g::c_CLEAR_SURFACE_CONTROL), 0x10);
                      p.m(uint32_t(g::c_RENDER_ENABLE_OVERRIDE), 1);
                      p.m(0x3800 + 8 * 9, 0x3c | c.target << 6 | zsBits);
                      p.m(0x3800 + 8 * 9 + 4, 6);
                      p.m(uint32_t(g::c_RENDER_ENABLE_OVERRIDE), 0);
                  })));
    }
}

// pass_end.cpp's colorTarget for a texture of these fields
struct TargetTexture {
    uint64_t va = 0;
    uint32_t pitch = 0, bpp = 0, type = fx::kTexTwoD;
    bool blockLinear = false, comptags = false;
    uint8_t blockHeight = 0, blockDepth = 0;
    uint64_t layerBytes = 0;
};

void driverColorTarget(gm20b::Push &p, uint32_t index, const TargetTexture &t, uint32_t rows, uint32_t rt,
                       uint32_t layers)
{
    const bool bl = t.blockLinear;
    const uint32_t width = bl ? (t.bpp ? t.pitch / t.bpp : 0u) : t.pitch;
    const uint32_t memory = bl ? ((uint32_t(t.blockHeight & 0xf) << 4) | (uint32_t(t.blockDepth & 0xf) << 8) |
                                  (t.type == fx::kTexThreeD ? (1u << 16) : 0u))
                               : (1u << 12);
    const uint32_t third = bl ? std::max(layers, 1u) : 1u;
    const uint32_t arrayPitch = bl ? uint32_t(t.layerBytes >> 2) : 0u;
    p.inc(NVB197_SET_COLOR_TARGET_A(index),
          {uint32_t(t.va >> 32), uint32_t(t.va), width, rows, rt, memory, third, arrayPitch, 0u});
    p.m(NVB197_SET_COLOR_COMPRESSION(index), t.comptags ? 1u : 0u);
}

// The kit's target for the same texture, as target.h's kitTarget makes it
switch_gm20b_target kitTargetOf(const TargetTexture &t, uint32_t rows, uint32_t rt, uint32_t layers)
{
    gm20b::ColorTargetDesc d;
    d.va = t.va;
    d.pitch = t.pitch;
    d.height = rows;
    d.bpp = t.bpp;
    d.rtFormat = rt;
    d.blockLinear = t.blockLinear;
    d.blockHeight = t.blockHeight;
    d.layerBytes = t.layerBytes;
    d.layers = layers;
    d.depth = t.type == fx::kTexThreeD;
    d.blockDepth = t.blockDepth;
    return gm20b::kitTarget(d);
}

TEST(Emit3D, RenderTargetsAsRawWritesThem)
{
    expectRawSays(
        "    const bool bl = t.blockLinear;\n"
        "    const uint32_t width = bl ? (t.bpp ? t.pitch / t.bpp : 0u) : t.pitch;\n"
        "    const uint32_t memory = bl ? ((uint32_t(t.blockHeight & 0xf) << 4) | (uint32_t(t.blockDepth & 0xf) << 8) "
        "|\n"
        "                                  (t.type == fx::kTexThreeD ? (1u << 16) : 0u))\n"
        "                               : (1u << 12);\n"
        "    const uint32_t third = bl ? std::max(layers, 1u) : 1u;\n"
        "    const uint32_t arrayPitch = bl ? uint32_t(t.layerBytes >> 2) : 0u;\n"
        "    p.inc(NVB197_SET_COLOR_TARGET_A(index), {uint32_t(t.va >> 32), uint32_t(t.va), width, rows,\n"
        "                                             colorTargetRtFormat(t.format), memory, third, arrayPitch, "
        "0u});\n"
        "    p.m(NVB197_SET_COLOR_COMPRESSION(index), t.comptags ? 1u : 0u);");
    expectRawSays("    p.inc(NVB197_SET_COLOR_TARGET_A(index), {0u, 0u, 64u, 0u, 0u, 0u, layers, 0u, 0u});\n"
                  "    p.m(NVB197_SET_COLOR_COMPRESSION(index), 1u);");
    expectRawSays("    p.m(CT_SELECT, targetSelect(count));\n    p.inc(SURFACE_CLIP_H, {width << 16, height << 16});");
    expectRawSays("    uint32_t word = count & 0xf;\n    for (uint32_t j = 0; j < 8; j++)\n"
                  "        word |= j << (4 + 3 * j);\n    return word;");
    expectRawSays("renderArea(p, count, area.x1, area.y1);");
    const uint32_t rt = NVB197_SET_COLOR_TARGET_FORMAT_V_A8R8G8B8;
    TargetTexture pitch;
    pitch.va = 0x1234560000;
    pitch.pitch = 5120;
    pitch.bpp = 4;
    TargetTexture level = pitch;
    level.blockLinear = true;
    level.pitch = 2560;
    level.blockHeight = 3;
    level.layerBytes = 0x500000;
    TargetTexture volume = level;
    volume.type = fx::kTexThreeD;
    volume.blockHeight = 1;
    volume.blockDepth = 2;
    for (uint32_t j : {0u, 3u}) {
        for (const bool compressed : {false, true}) {
            for (const uint32_t layers : {1u, 6u}) {
                for (TargetTexture t : {pitch, level, volume}) {
                    t.comptags = compressed;
                    const switch_gm20b_target k = kitTargetOf(t, 360, rt, layers);
                    EXPECT_EQ(Words(ours([&](nv_push *p) {
                                  switch_gm20b_color_target(p, j, &k, compressed);
                              })),
                              Words(theirs([&](gm20b::Push &p) {
                                  driverColorTarget(p, j, t, 360, rt, layers);
                              })))
                        << "slot " << j << " layers " << layers << " block-linear " << t.blockLinear << " type "
                        << t.type;
                }
            }
        }
        for (const uint32_t layers : {1u, 6u}) {
            switch_gm20b_target off = {};
            off.width = 64;
            off.layers = layers;
            const uint32_t index = j;
            EXPECT_EQ(Words(ours([&](nv_push *p) {
                          switch_gm20b_color_target(p, j, &off, true);
                      })),
                      Words(theirs([&](gm20b::Push &p) {
                          p.inc(NVB197_SET_COLOR_TARGET_A(index), {0u, 0u, 64u, 0u, 0u, 0u, layers, 0u, 0u});
                          p.m(NVB197_SET_COLOR_COMPRESSION(index), 1u);
                      })));
        }
    }
    for (uint32_t count : {0u, 1u, 4u, 8u}) {
        uint32_t word = count & 0xf;
        for (uint32_t j = 0; j < 8; j++)
            word |= j << (4 + 3 * j);
        const uint32_t width = 1280, height = 720;
        EXPECT_EQ(Words(ours([&](nv_push *p) {
                      switch_gm20b_render_area(p, count, width, height);
                  })),
                  Words(theirs([&](gm20b::Push &p) {
                      p.m(uint32_t(g::c_CT_SELECT), word);
                      p.inc(uint32_t(g::c_SURFACE_CLIP_H), {width << 16, height << 16});
                  })));
    }
}

TEST(Emit3D, BarriersAsRawWritesThem)
{
    expectRawSays("kit(p_, switch_gm20b_pass_barrier, tiledCache(dev_->k_.info()));");
    expectRawSays("kit(p, switch_gm20b_pass_drain, false);");
    // fetchBarrier's: SYSMEMBAR in a pass that renders to a volatile colour target, whose ROP writes bypass L2
    expectRawSays("    p.m(PIXEL_SHADER_BARRIER, passHasVolatileColor_ ? 1u : 0u);\n"
                  "    p.m(INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED, 0);\n}");
    for (const bool passHasVolatileColor_ : {false, true}) {
        EXPECT_EQ(Words(ours([&](nv_push *p) {
                      if (passHasVolatileColor_)
                          switch_gm20b_pixel_shader_barrier_sysmem(p);
                      else
                          switch_gm20b_pixel_shader_barrier(p);
                  })),
                  Words(theirs([&](gm20b::Push &p) {
                      p.m(uint32_t(g::c_PIXEL_SHADER_BARRIER), passHasVolatileColor_ ? 1u : 0u);
                      p.m(uint32_t(g::c_INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED), 0);
                  })));
    }
    for (const bool tiled : {false, true}) {
        EXPECT_EQ(Words(ours([&](nv_push *p) {
                      switch_gm20b_pass_barrier(p, tiled);
                  })),
                  Words(theirs([&](gm20b::Push &p) {
                      if (tiled)
                          p.m(uint32_t(driver::tiled_cache_h::c_TILED_CACHE_FLUSH), 0);
                      p.m(uint32_t(g::c_INVALIDATE_SHADER_CACHES),
                          uint32_t(g::c_kFlushData | g::c_kInvalidateData | g::c_kInvalidateConstant));
                      p.m(uint32_t(g::c_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI), 0);
                  })));
    }
    for (const bool constants : {false, true}) {
        EXPECT_EQ(Words(ours([&](nv_push *p) {
                      switch_gm20b_pass_drain(p, constants);
                  })),
                  Words(theirs([&](gm20b::Push &p) {
                      p.m(uint32_t(g::c_WAIT_FOR_IDLE), 0);
                      p.m(uint32_t(g::c_INVALIDATE_SHADER_CACHES_NO_WFI),
                          uint32_t(NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA, TRUE) |
                                   (constants ? NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE) : 0u)));
                      p.m(uint32_t(g::c_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI), 0);
                  })));
    }
    EXPECT_EQ(Words(ours([&](nv_push *p) {
                  switch_gm20b_pixel_shader_barrier(p);
              })),
              Words(theirs([&](gm20b::Push &p) {
                  p.m(uint32_t(g::c_PIXEL_SHADER_BARRIER), 0);
                  p.m(uint32_t(g::c_INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED), 0);
              })));
    EXPECT_EQ(Words(ours([&](nv_push *p) {
                  switch_gm20b_pixel_shader_barrier_sysmem(p);
              })),
              Words(theirs([&](gm20b::Push &p) {
                  p.m(uint32_t(g::c_PIXEL_SHADER_BARRIER), 1);
                  p.m(uint32_t(g::c_INVALIDATE_TEXTURE_DATA_CACHE_PIXEL_ORDERED), 0);
              })));
}

// emit.cpp's blend registers for a key, as (method, value) pairs the hardware reads
std::vector<Method> gm20bBlend(const std::string &key, uint32_t first, uint32_t last)
{
    std::array<uint8_t, 80> header = {};
    header[72] = 0xff;  // the fragment program writes all four components of targets 0 and 1
    gm20b::EmitProgram fs = {header.data(), 16, false, 0};
    std::vector<gm20b::EmitRegister> regs;
    std::string why;
    EXPECT_TRUE(gm20b::emitState(key, {}, fs, regs, why)) << why;
    std::vector<Method> out;
    for (const gm20b::EmitRegister &r : regs)
        if (r.method >= first && r.method < last)
            out.push_back({SUBC_NVB197, r.method, r.value});
    return out;
}

TEST(Emit3D, BlendAsRawEmitsIt)
{
    // Target 1 blends source-over (SRC_ALPHA, ONE_MINUS_SRC_ALPHA; ONE, ONE_MINUS_SRC_ALPHA; ADD), target 0 MAX of
    // ONEs; both write all components
    const std::string key = "samples=1 ds=0/0 c0=80:15:1:1:1:4:1:1:4 c1=80:15:1:4:5:0:1:5:0";
    const switch_gm20b_blend_state over = {NVB197_SET_BLEND_PER_TARGET_COLOR_OP_V_OGL_FUNC_ADD,
                                           NVB197_SET_BLEND_PER_TARGET_COLOR_SOURCE_COEFF_V_OGL_SRC_ALPHA,
                                           NVB197_SET_BLEND_PER_TARGET_COLOR_DEST_COEFF_V_OGL_ONE_MINUS_SRC_ALPHA,
                                           NVB197_SET_BLEND_PER_TARGET_ALPHA_OP_V_OGL_FUNC_ADD,
                                           NVB197_SET_BLEND_PER_TARGET_ALPHA_SOURCE_COEFF_V_OGL_ONE,
                                           NVB197_SET_BLEND_PER_TARGET_ALPHA_DEST_COEFF_V_OGL_ONE_MINUS_SRC_ALPHA};
    const switch_gm20b_blend_state max = {NVB197_SET_BLEND_PER_TARGET_COLOR_OP_V_OGL_MAX,
                                          NVB197_SET_BLEND_PER_TARGET_COLOR_SOURCE_COEFF_V_OGL_ONE,
                                          NVB197_SET_BLEND_PER_TARGET_COLOR_DEST_COEFF_V_OGL_ONE,
                                          NVB197_SET_BLEND_PER_TARGET_ALPHA_OP_V_OGL_MAX,
                                          NVB197_SET_BLEND_PER_TARGET_ALPHA_SOURCE_COEFF_V_OGL_ONE,
                                          NVB197_SET_BLEND_PER_TARGET_ALPHA_DEST_COEFF_V_OGL_ONE};
    const uint32_t perTarget1 = NVB197_SET_BLEND_PER_TARGET_SEPARATE_FOR_ALPHA(1);
    std::vector<Method> raw1 = gm20bBlend(key, NVB197_SET_BLEND(1), NVB197_SET_BLEND(2));
    std::vector<Method> gm20bPer1 = gm20bBlend(key, perTarget1, perTarget1 + 0x20);
    raw1.insert(raw1.end(), gm20bPer1.begin(), gm20bPer1.end());
    EXPECT_EQ(Methods(ours([&](nv_push *p) {
                  switch_gm20b_blend(p, 1, &over);
              })),
              raw1);

    // Target 0: raw leaves SEPARATE_FOR_ALPHA(0) to the context's baseline; the kit writes it, as NVK does
    std::vector<Method> raw0 = gm20bBlend(key, NVB197_SET_BLEND(0), NVB197_SET_BLEND(1));
    std::vector<Method> gm20bPer0 = gm20bBlend(key, NVB197_SET_BLEND_PER_TARGET_COLOR_OP(0), perTarget1);
    raw0.push_back({SUBC_NVB197, NVB197_SET_BLEND_PER_TARGET_SEPARATE_FOR_ALPHA(0), 1});
    raw0.insert(raw0.end(), gm20bPer0.begin(), gm20bPer0.end());
    EXPECT_EQ(Methods(ours([&](nv_push *p) {
                  switch_gm20b_blend(p, 0, &max);
              })),
              raw0);

    EXPECT_EQ(Methods(ours([&](nv_push *p) {
                  switch_gm20b_ct_write(p, 1, 0xf);
              })),
              gm20bBlend(key, NVB197_SET_CT_WRITE(1), NVB197_SET_CT_WRITE(2)));
}

}  // namespace
