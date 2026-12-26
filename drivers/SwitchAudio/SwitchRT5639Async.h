// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace switch_audio {

constexpr uint32_t kRt5639LdoSettleMS = 400;
constexpr uint16_t kRt5639VendorId2 = 0x6231;
constexpr uint16_t kRt5639PrivateBase = 0x100;
constexpr uint8_t kRt5639PrivIndex = 0x6a;
constexpr uint8_t kRt5639PrivData = 0x6c;
constexpr uint8_t kRt5639VendorId2Reg = 0xff;

enum class Rt5639OpKind : uint8_t {
    kWrite,
    kUpdate,
    kRead,
    kBarrier,
};

enum class Rt5639ProbePhase : uint8_t {
    kIdle,
    kCheckId,
    kWaitLdo,
    kVerifyId,
    kInitRegs,
    kReady,
    kFailed,
};

struct Rt5639Op {
    Rt5639OpKind kind = Rt5639OpKind::kWrite;
    uint8_t reg = 0;
    uint16_t mask = 0;
    uint16_t value = 0;
};

// Non-blocking FIFO I2C register queue and probe state machine for RT5639.
// All entry points are serialized by a single work loop (codecLoop in the kernel, single thread in host tests).
template <class Host> class SwitchRT5639Queue {
public:
    static constexpr uint32_t kCapacity = 256;
    static constexpr uint16_t kInternalProbeBarrier = 0xffff;

    SwitchRT5639Queue() = default;

    explicit SwitchRT5639Queue(const Host &host) : host_(host)
    {}

    void init(const Host &host)
    {
        host_ = host;
    }

    Host &host()
    {
        return host_;
    }

    const Host &host() const
    {
        return host_;
    }

    bool lost() const
    {
        return lost_;
    }

    bool busy() const
    {
        return inFlight_ || count_ != 0 || isProbing();
    }

    bool isProbing() const
    {
        return probePhase_ == Rt5639ProbePhase::kCheckId || probePhase_ == Rt5639ProbePhase::kWaitLdo ||
               probePhase_ == Rt5639ProbePhase::kVerifyId || probePhase_ == Rt5639ProbePhase::kInitRegs;
    }

    bool probeTimerPending() const
    {
        return probePhase_ == Rt5639ProbePhase::kWaitLdo;
    }

    Rt5639ProbePhase probePhase() const
    {
        return probePhase_;
    }

    uint32_t queuedCount() const
    {
        return count_;
    }

    void beginProbe(bool ldoOn, bool capture)
    {
        if (lost_) {
            host_.onProbeComplete(false);
            return;
        }
        probeCapture_ = capture;
        host_.cancelProbeTimer();
        if (ldoOn) {
            probePhase_ = Rt5639ProbePhase::kCheckId;
            if (!inFlight_)
                submitProbeIdRead();
            return;
        }
        host_.driveLdo(true);
        probePhase_ = Rt5639ProbePhase::kWaitLdo;
        host_.armProbeTimer(kRt5639LdoSettleMS);
    }

    void probeTimerFired()
    {
        if (probePhase_ != Rt5639ProbePhase::kWaitLdo)
            return;
        probePhase_ = Rt5639ProbePhase::kVerifyId;
        if (!inFlight_)
            submitProbeIdRead();
    }

    bool enqueueWrite(uint16_t reg, uint16_t value)
    {
        if (lost_)
            return false;
        if (reg >= kRt5639PrivateBase) {
            if (count_ + 2 > kCapacity)
                return false;
            push({Rt5639OpKind::kWrite, kRt5639PrivIndex, 0, static_cast<uint16_t>(reg - kRt5639PrivateBase)});
            push({Rt5639OpKind::kWrite, kRt5639PrivData, 0, value});
        } else {
            if (count_ >= kCapacity)
                return false;
            push({Rt5639OpKind::kWrite, static_cast<uint8_t>(reg), 0, value});
        }
        pump();
        return true;
    }

    bool enqueueUpdate(uint8_t reg, uint16_t mask, uint16_t value)
    {
        if (lost_ || count_ >= kCapacity)
            return false;
        push({Rt5639OpKind::kUpdate, reg, mask, value});
        pump();
        return true;
    }

    bool enqueueRead(uint8_t reg, uint16_t tag)
    {
        if (lost_ || count_ >= kCapacity)
            return false;
        push({Rt5639OpKind::kRead, reg, tag, 0});
        pump();
        return true;
    }

    bool enqueueBarrier(uint16_t tag)
    {
        if (lost_ || count_ >= kCapacity)
            return false;
        push({Rt5639OpKind::kBarrier, 0, tag, 0});
        pump();
        return true;
    }

    void cancelPending()
    {
        host_.cancelProbeTimer();
        if (isProbing())
            probePhase_ = Rt5639ProbePhase::kIdle;
        head_ = 0;
        tail_ = 0;
        count_ = 0;
        updateWritePhase_ = false;
        retryCount_ = 0;
        if (inFlight_)
            abortedInFlight_ = true;
    }

    void onI2cComplete(int status, uint16_t readValue)
    {
        inFlight_ = false;
        if (abortedInFlight_) {
            abortedInFlight_ = false;
            resumeAfterAbort();
            return;
        }
        if (probePhase_ == Rt5639ProbePhase::kCheckId || probePhase_ == Rt5639ProbePhase::kVerifyId) {
            handleProbeIdResult(status, readValue);
            return;
        }
        if (count_ == 0) {
            host_.onQueueDrained();
            return;
        }
        handleOpResult(status, readValue);
    }

private:
    static constexpr uint32_t kMask = kCapacity - 1;

    bool awaitingProbeId() const
    {
        return probePhase_ == Rt5639ProbePhase::kCheckId || probePhase_ == Rt5639ProbePhase::kWaitLdo ||
               probePhase_ == Rt5639ProbePhase::kVerifyId;
    }

    void push(const Rt5639Op &op)
    {
        queue_[tail_] = op;
        tail_ = (tail_ + 1) & kMask;
        ++count_;
    }

    void pop()
    {
        head_ = (head_ + 1) & kMask;
        --count_;
        updateWritePhase_ = false;
        retryCount_ = 0;
    }

    void resumeAfterAbort()
    {
        if (probePhase_ == Rt5639ProbePhase::kCheckId || probePhase_ == Rt5639ProbePhase::kVerifyId) {
            submitProbeIdRead();
            return;
        }
        pump();
    }

    void submitProbeIdRead()
    {
        inFlight_ = true;
        if (host_.submitRead(kRt5639VendorId2Reg))
            return;
        inFlight_ = false;
        handleProbeIdFailure(-1, 0);
    }

    void handleProbeIdFailure(int status, uint16_t value)
    {
        if (probePhase_ == Rt5639ProbePhase::kCheckId) {
            host_.driveLdo(true);
            probePhase_ = Rt5639ProbePhase::kWaitLdo;
            host_.armProbeTimer(kRt5639LdoSettleMS);
            return;
        }
        lost_ = true;
        probePhase_ = Rt5639ProbePhase::kFailed;
        host_.driveLdo(false);
        host_.onProbeFailed(value, status);
        failAllQueued();
        host_.onProbeComplete(false);
        host_.onQueueDrained();
    }

    void handleProbeIdResult(int status, uint16_t value)
    {
        if (status == 0 && value == kRt5639VendorId2) {
            probePhase_ = Rt5639ProbePhase::kInitRegs;
            batching_ = true;
            host_.enqueueProbeRegs(probeCapture_);
            (void)enqueueBarrier(kInternalProbeBarrier);
            batching_ = false;
            pump();
            return;
        }
        handleProbeIdFailure(status, value);
    }

    bool submitWireOnce(const Rt5639Op &op)
    {
        inFlight_ = true;
        const bool ok = (op.kind == Rt5639OpKind::kWrite || updateWritePhase_)
                            ? host_.submitWrite(op.reg, activeWriteVal_)
                            : host_.submitRead(op.reg);
        if (!ok)
            inFlight_ = false;
        return ok;
    }

    bool submitWireWithRetry(const Rt5639Op &op)
    {
        for (; retryCount_ < 2; ++retryCount_) {
            if (submitWireOnce(op))
                return true;
        }
        return false;
    }

    void handleOpResult(int status, uint16_t readValue)
    {
        const Rt5639Op op = queue_[head_];
        if (status != 0) {
            if (retryCount_ == 0) {
                retryCount_ = 1;
                if (submitWireOnce(op))
                    return;
            }
            failLost(op, status);
            return;
        }
        retryCount_ = 0;
        if (op.kind == Rt5639OpKind::kUpdate && !updateWritePhase_) {
            const uint16_t next = static_cast<uint16_t>((readValue & ~op.mask) | (op.value & op.mask));
            if (next != readValue) {
                updateWritePhase_ = true;
                activeWriteVal_ = next;
                if (!submitWireWithRetry(op))
                    failLost(op, -1);
                return;
            }
        }
        pop();
        if (op.kind == Rt5639OpKind::kRead)
            host_.onReadComplete(op.mask, readValue, true);
        pump();
    }

    void failLost(const Rt5639Op &op, int status)
    {
        lost_ = true;
        const char *const what = (op.kind == Rt5639OpKind::kWrite || updateWritePhase_) ? "write" : "read";
        host_.onLost(what, op.reg, status);
        const bool wasProbing = probePhase_ == Rt5639ProbePhase::kInitRegs;
        if (wasProbing)
            probePhase_ = Rt5639ProbePhase::kFailed;
        failAllQueued();
        if (wasProbing)
            host_.onProbeComplete(false);
        host_.onQueueDrained();
    }

    void failAllQueued()
    {
        while (count_ > 0) {
            const Rt5639Op op = queue_[head_];
            pop();
            if (op.kind == Rt5639OpKind::kRead)
                host_.onReadComplete(op.mask, 0, false);
            else if (op.kind == Rt5639OpKind::kBarrier && op.mask != kInternalProbeBarrier)
                host_.onBarrier(op.mask, false);
        }
    }

    void pump()
    {
        if (pumping_ || batching_ || inFlight_ || awaitingProbeId())
            return;
        pumping_ = true;
        while (count_ > 0) {
            const Rt5639Op op = queue_[head_];
            if (op.kind == Rt5639OpKind::kBarrier) {
                pop();
                if (op.mask == kInternalProbeBarrier) {
                    probePhase_ = Rt5639ProbePhase::kReady;
                    host_.onProbeComplete(true);
                } else {
                    host_.onBarrier(op.mask, true);
                }
                if (batching_ || inFlight_ || awaitingProbeId()) {
                    pumping_ = false;
                    return;
                }
                continue;
            }
            if (lost_) {
                failAllQueued();
                pumping_ = false;
                host_.onQueueDrained();
                return;
            }
            retryCount_ = 0;
            updateWritePhase_ = false;
            activeWriteVal_ = op.value;
            if (!submitWireWithRetry(op)) {
                pumping_ = false;
                failLost(op, -1);
                return;
            }
            pumping_ = false;
            return;
        }
        pumping_ = false;
        host_.onQueueDrained();
    }

    Host host_{};
    Rt5639Op queue_[kCapacity] = {};
    uint32_t head_ = 0;
    uint32_t tail_ = 0;
    uint32_t count_ = 0;
    uint16_t activeWriteVal_ = 0;
    uint8_t retryCount_ = 0;
    Rt5639ProbePhase probePhase_ = Rt5639ProbePhase::kIdle;
    bool inFlight_ = false;
    bool abortedInFlight_ = false;
    bool updateWritePhase_ = false;
    bool probeCapture_ = false;
    bool lost_ = false;
    bool batching_ = false;
    bool pumping_ = false;
};

}  // namespace switch_audio
