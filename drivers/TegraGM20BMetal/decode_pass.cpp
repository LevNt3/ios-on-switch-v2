// SPDX-License-Identifier: MIT
// See decode_pass.h.
#include "decode_pass.h"

#include "attachment_target.h"
#include "compute.h"
#include "gpu.h"
#include "pack.h"

#include <cstring>

namespace gm20b {

namespace {

// The part of `image` a pass draws level `level`, layer or plane `layer` of: a one-layer pitch image as it is (through
// its block-linear shadow where GM20B renders none of its rows), else its block-linear part
bool decodeTarget(const Texture &image, uint32_t level, uint32_t layer, Texture &to)
{
    if (!image.blockLinear && image.layers <= 1 && !level && !layer) {
        to = image;
        to.tic = 0;
        to.chain = nullptr;
        to.sampled = to.standIn = nullptr;
        pitchTargetForm(to);
        return true;
    }
    return attachmentTarget(image, level, layer, to);
}

bool decodeComputeTarget(Device &d, const Texture &image, uint32_t level, uint32_t layer, uint32_t targetFormat,
                         Texture &to)
{
    const FormatInfo *v = formatInfo(targetFormat);
    if (!v || !image.blockLinear)
        return false;
    if (!image.chain && !level && !layer && image.layers <= 1) {
        if (!image.tic)
            return false;
        to = image;
        to.sampled = to.standIn = nullptr;
        to.tic = d.viewTic(image, v->tic0);
        to.format = targetFormat;
        return to.tic != 0;
    }
    if (!attachmentTarget(image, level, layer, to))
        return false;
    to.format = image.format;
    to.tic = d.attachmentTic(image, to, level, layer);
    if (!to.tic)
        return false;
    to.format = targetFormat;
    to.sampled = to.standIn = nullptr;
    to.tic = d.viewTic(to, v->tic0);
    return to.tic != 0;
}

}  // namespace

bool decodePass(Device &d, CommandBuffer &rc, const Texture &image, const DecodedFormat &f, uint32_t level,
                uint32_t layer, uint32_t x, uint32_t y, uint32_t width, uint32_t height, const DecodeSource &source,
                const char **why)
{
    if (!source.buffer) {
        *why = "a decoded format's upload with no source buffer";
        return false;
    }
    const uint32_t targetFmt = decodeTargetFormat(f.state);
    if (const char *compName = decodeComputeName(f.state)) {
        if (const ComputeState *cs = computeState(d, Pack::fnv(compName, strlen(compName)))) {
            Texture to;
            if (decodeComputeTarget(d, image, level, layer, targetFmt, to) && x < to.width && y < to.height) {
                const uint32_t regionW = std::min(width, to.width - x);
                const uint32_t regionH = std::min(height, to.height - y);
                const uint64_t bound = source.offset & ~uint64_t(255);
                const DecodeComputeStep cstep = {
                    decodeStep(f, x, y, to.width, to.height, source.rowBytes, uint32_t(source.offset - bound)), regionW,
                    regionH};
                const uint32_t blocksAcross = decodedBlocks(regionW, f.blockW);
                const uint32_t blocksDown = decodedBlocks(regionH, f.blockH);
                const uint32_t groups[3] = {(blocksAcross + 7u) / 8u, (blocksDown + 7u) / 8u, 1u};
                const uint32_t threads[3] = {8u, 8u, 1u};
                ComputeEncoder ce(rc, d);
                ce.setState(cs);
                ce.setTexture(0, &to);
                ce.setBytes(0, &cstep, sizeof cstep);
                ce.setBuffer(1, source.buffer, bound);
                if (!ce.dispatch(groups, threads, why))
                    return false;
                ce.end();
                return true;
            }
        }
    }
    Pipeline *state = d.ownPipeline(decodeStateName(f.state));
    Texture to;
    if (!state || !decodeTarget(image, level, layer, to) || x >= to.width || y >= to.height) {
        *why = "a decoded format's upload with no decode state in the pack, or into no part of its image a pass draws";
        return false;
    }
    to.format = targetFmt;
    PassDesc p;
    p.color[0].texture = &to;
    p.color[0].load = ColorAttachment::Load;
    p.color[0].store = true;
    p.count = 1;
    RenderEncoder *e = rc.render(p, why);
    if (!e)
        return false;
    // the buffer is bound at a 256-byte boundary, the blocks' place past it carried in the step
    const uint64_t bound = source.offset & ~uint64_t(255);
    const DecodeStep step = decodeStep(f, x, y, to.width, to.height, source.rowBytes, uint32_t(source.offset - bound));
    e->setPipeline(state);
    e->setBytes(2, 0, &step, sizeof step);
    e->setBuffer(2, 1, source.buffer, bound);
    e->setViewport(0, 0, to.width, to.height, 0, 1);
    e->setScissor(x, y, std::min(width, to.width - x), std::min(height, to.height - y));
    if (!e->draw(4 /* MTLPrimitiveTypeTriangleStrip */, 0, 4, 1, 0, why))
        return false;
    e->end();
    return true;
}

}  // namespace gm20b
