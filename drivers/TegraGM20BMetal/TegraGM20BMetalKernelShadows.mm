// SPDX-License-Identifier: MIT
// The range encode's compute encoders' images and stand-ins around their dispatches (kernel_shadow.h)
#import "TegraGM20BMetalRangeEncode.h"

#include <algorithm>
#include <vector>

// textures a kernel reaches through their images (kernel_shadow.h): filled as their compute encoder begins,
// copied back as it ends, sooner where another resource of a dispatch reaches the same bytes. A load the
// command buffer's native view of a decoder's plane answers (readTexture) reads in place.
void SwitchMetalRangeEncode::localShadows(std::vector<gm20b::KernelUse> &list)
{
    for (gm20b::KernelUse &u : list)
        if (u.shadowed && !u.writes) {
            const gm20b::Texture &x = ((__bridge SwitchMetalTexture *)u.object)->_raw;
            if (const gm20b::Texture *native = rc_->readTexture(&x); native != &x) {
                u.shadowed = false;
                u.object = native;  // another resource over its bytes: an image written before is copied back first
            }
        }
}

void SwitchMetalRangeEncode::shadowCopies(const std::vector<const void *> &back, const std::vector<const void *> &fill)
{
    gm20b::BlitEncoder *copy = rc_->blit();
    for (const void *o : back)
        gm20bMoveShadowImage(*copy, ((__bridge SwitchMetalTexture *)o)->_raw, false);
    for (const void *o : fill)
        gm20bMoveShadowImage(*copy, ((__bridge SwitchMetalTexture *)o)->_raw, true);
    copy->end();
}

void SwitchMetalRangeEncode::clearKernelShadows()
{
    kernelShadows_.reset();
    dispatchUses_.clear();
    encoderUses_.clear();
    encoderShadows_ = false;
    encoderTracked_ = false;
}

void SwitchMetalRangeEncode::beginKernelShadows(size_t encoderAt)
{
    clearKernelShadows();
    if (__builtin_expect(!cb_->_plan.begin(encoderAt).hasSurfaceSlots, 1))
        return;
    for (size_t at = encoderAt; at < cb_->_plan.encoderEnd(encoderAt); ++at) {
        if (cb_->_plan.operation(at).op != OpDispatch || !cb_->_plan.dispatch(at).surfaceSlots)
            continue;
        kernelUses(cb_, at, dispatchUses_);
        localShadows(dispatchUses_);
        encoderUses_.insert(encoderUses_.end(), dispatchUses_.begin(), dispatchUses_.end());
    }
    dispatchUses_.clear();  // a dispatch of an encoder no use is tracked in brings none of these to the planner
    if (__builtin_expect(encoderUses_.empty(), 1))
        return;
    kernelShadows_.begin(encoderUses_.data(), encoderUses_.size());
    encoderShadows_ = true;
    encoderTracked_ = std::any_of(encoderUses_.begin(), encoderUses_.end(),
                                  [](const gm20b::KernelUse &u) {
                                      return u.shadowed;
                                  }) ||
                      standInsGoStale(encoderAt);
    std::vector<const void *> fill;
    for (const gm20b::KernelUse &u : encoderUses_)
        if (u.shadowed && std::find(fill.begin(), fill.end(), u.object) == fill.end())
            fill.push_back(u.object);
    encoderUses_.clear();
    if (!fill.empty())
        shadowCopies({}, fill);
}

bool SwitchMetalRangeEncode::beforeKernelDispatch(size_t at, const SwitchMetalPlanDispatch &dispatch)
{
    if (__builtin_expect(dispatch.surfaceSlots != 0 && !encoderShadows_, 0)) {
        ce_.end();
        ceActive_ = false;
        beginKernelShadows(dispatch.encoderBegin);
        ce_.open(*rc_, *d_);
        ceActive_ = true;
        ce_.setSerial(serialCompute_);
        stateCursor_.reset();
    }
    if (__builtin_expect(!encoderTracked_, 1))
        return true;
    dispatchUses_.clear();
    kernelUses(cb_, at, dispatchUses_);
    localShadows(dispatchUses_);
    if (const auto &steps = kernelShadows_.before(dispatchUses_.data(), dispatchUses_.size()); !steps.empty()) {
        ce_.end();
        ceActive_ = false;
        shadowCopies(steps.copyBack, steps.fill);
        if (!steps.redraw.empty()) {
            std::vector<__unsafe_unretained SwitchMetalTexture *> redrawn;
            for (const void *o : steps.redraw) {
                __unsafe_unretained SwitchMetalTexture *holder = gm20bStandInHolder((__bridge SwitchMetalTexture *)o);
                standInFresh_.erase(holder);
                if (std::find(redrawn.begin(), redrawn.end(), holder) == redrawn.end())
                    redrawn.push_back(holder);
            }
            if (!drawStandIns(redrawn))
                return false;
        }
        ce_.open(*rc_, *d_);
        ceActive_ = true;
        ce_.setSerial(serialCompute_);
        stateCursor_.reset();
    }
    return true;
}

void SwitchMetalRangeEncode::afterKernelDispatch()
{
    if (__builtin_expect(!encoderTracked_, 1))
        return;
    kernelShadows_.after(dispatchUses_.data(), dispatchUses_.size());
    dispatchUses_.clear();
}

// the images written back, and every pool image of a texture a draw samples refreshed again before that draw: a
// kernel may have written its rows through another resource
void SwitchMetalRangeEncode::endKernelShadows()
{
    const std::vector<const void *> back = kernelShadows_.end();
    if (!back.empty())
        shadowCopies(back, {});
    fresh_.clear();
    clearKernelShadows();
}

// Whether a dispatch of the encoder at `encoderAt` writes texels a stand-in it reads is drawn from: only then does a dispatch
// look at what the ones before it wrote (an encoder reading none, or writing none of their bytes, never does)
bool SwitchMetalRangeEncode::standInsGoStale(size_t encoderAt)
{
    std::vector<gm20b::ByteSpan> read;
    for (const gm20b::KernelUse &u : encoderUses_)
        if (u.derived)
            read.push_back(u.span);
    if (read.empty())
        return false;
    std::vector<gm20b::KernelUse> uses;
    for (size_t at = encoderAt; at < cb_->_plan.encoderEnd(encoderAt); ++at) {
        if (cb_->_plan.operation(at).op != OpDispatch)
            continue;
        kernelUses(cb_, at, uses);
        for (const gm20b::KernelUse &u : uses)
            if (u.writes && std::any_of(read.begin(), read.end(), [&](const gm20b::ByteSpan &r) {
                    return r.overlaps(u.span);
                }))
                return true;
    }
    return false;
}
