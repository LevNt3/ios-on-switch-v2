// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <string.h>
#include <sys/errno.h>
#include "SwitchWLANCore.h"
#include "SwitchWLANA3Wire.h"

namespace {

using swlan::core::WLC_GET_VAR;
using swlan::core::WLC_SET_VAR;

struct A3ControlCtx {
    switch_a3_control_done_fn done;
    void *ctx;
};

struct AwdlOpenCtx {
    swlan_awdl_open_done_fn done;
    void *ctx;
    swlan_awdl_caps caps;
};

struct AwdlVarCtx {
    swlan_awdl_var_done_fn done;
    void *ctx;
    bool set;
    uint8_t ifidx;
    char name[32];
};

void armDeadlineTimer(IOTimerEventSource *timer, uint64_t deadlineNs)
{
    if (!timer)
        return;
    const uint64_t now = swlan::nowNs();
    if (deadlineNs <= now) {
        timer->wakeAtTime(mach_absolute_time());
        return;
    }
    timer->wakeAtTime(switch_abs_from_ns(deadlineNs));
}

}  // namespace

void SwitchWLAN::runOnRadioLoop(swlan_radio_work_fn fn, void *ctx)
{
    if (!fn)
        return;
    locked([&] {
        fn(ctx);
    });
}

void SwitchWLAN::registerAwdlHandlers(swlan_radio_work_fn workFn, swlan_radio_work_fn timerFn, void *ctx)
{
    locked([&] {
        awdlHandlerCtx_ = ctx;
        awdlWorkFn_ = workFn;
        awdlTimerFn_ = timerFn;
    });
}

void SwitchWLAN::signalAwdlRadio()
{
    if (signal_)
        signal_->trigger(kSigAwdlWork);
}

void SwitchWLAN::armAwdlTimer(uint64_t deadlineNs)
{
    armDeadlineTimer(awdlTimer_, deadlineNs);
}

void SwitchWLAN::cancelAwdlTimer()
{
    if (awdlTimer_)
        awdlTimer_->cancelTimeout();
}

void SwitchWLAN::scheduleA3Work()
{
    if (signal_)
        signal_->trigger(kSigA3Work);
}

void SwitchWLAN::armA3Timer(uint64_t deadlineNs)
{
    armDeadlineTimer(a3ExpiryTimer_, deadlineNs);
}

void SwitchWLAN::cancelA3Timer()
{
    if (a3ExpiryTimer_)
        a3ExpiryTimer_->cancelTimeout();
}

void SwitchWLAN::onA3ExpiryTimer(OSObject *owner, IOTimerEventSource *)
{
    if (!OSDynamicCast(SwitchWLAN, owner))
        return;
    switch_wlan_a3_radio_expire_tx();
}

void SwitchWLAN::onAwdlTimer(OSObject *owner, IOTimerEventSource *)
{
    auto *self = OSDynamicCast(SwitchWLAN, owner);
    if (!self || !self->awdlTimerFn_)
        return;
    self->awdlTimerFn_(self->awdlHandlerCtx_);
}

void SwitchWLAN::a3ControlAsync(const void *request, size_t length, size_t replyCapacity,
                                switch_a3_control_done_fn done, void *ctx)
{
    const size_t nameLength = sizeof(SWITCH_A3_CONTROL_IOVAR);
    uint8_t buf[1518];
    if (nameLength + length > sizeof(buf)) {
        if (done) {
            const uint64_t now = swlan::nowNs();
            done(-EMSGSIZE, nullptr, 0, now, now, ctx);
        }
        return;
    }
    memcpy(buf, SWITCH_A3_CONTROL_IOVAR, nameLength);
    if (length && request)
        memcpy(buf + nameLength, request, length);
    auto *wrap = static_cast<A3ControlCtx *>(IOMallocZeroData(sizeof(A3ControlCtx)));
    if (!wrap) {
        if (done) {
            const uint64_t now = swlan::nowNs();
            done(-ENOMEM, nullptr, 0, now, now, ctx);
        }
        return;
    }
    wrap->done = done;
    wrap->ctx = ctx;
    locked([&] {
        ioctlAsync(
            0, WLC_GET_VAR, buf, nameLength + length, replyCapacity,
            [](SwitchWLAN *, bool ok, int16_t fw, const uint8_t *reply, size_t replyLen, uint64_t beforeNs,
               uint64_t afterNs, void *arg) {
                auto *c = static_cast<A3ControlCtx *>(arg);
                const auto cb = c->done;
                void *userCtx = c->ctx;
                IOFreeData(c, sizeof(*c));
                if (!cb)
                    return;
                const int err = ok ? 0 : (fw ? SWLAN_FWERR(fw) : -EIO);
                cb(err, ok ? reply : nullptr, ok ? replyLen : 0, beforeNs, afterNs, userCtx);
            },
            wrap);
    });
}

int SwitchWLAN::awdlQuery(const swlan_awdl_caps **caps)
{
    static swlan_awdl_caps c;
    int result = 0;
    const swlan_awdl_caps *out = nullptr;
    locked([&] {
        swlan_awdl_caps snap = {};
        snap.abi_version = SWLAN_AWDL_ABI_VERSION;
        if (switch_wlan_a3_radio_caps(&snap)) {
            c = snap;
            out = &c;
            result = 0;
            return;
        }
        if (!__atomic_load_n(&capRead_, __ATOMIC_ACQUIRE)) {
            result = -EAGAIN;
            return;
        }
        if (!capAwdl_) {
            result = -ENODEV;
            return;
        }
        if (!__atomic_load_n(&gSwitchWlanAwdlProbe.done, __ATOMIC_ACQUIRE)) {
            result = -EAGAIN;
            return;
        }
        if (!mb_.awdlAvailable()) {
            result = -ENOSPC;
            return;
        }
        snap.has_native_awdl = 1;
        memcpy(snap.self_mac, permMac_, 6);
        snap.probe = &gSwitchWlanAwdlProbe;
        c = snap;
        out = &c;
        result = 0;
    });
    if (caps)
        *caps = out;
    return result;
}

void SwitchWLAN::setAwdlActive(bool active)
{
    bool notifyBt = false;
    locked([&] {
        const uint8_t next = active ? 1u : 0u;
        const uint8_t prev = __atomic_exchange_n(&gSwitchWlanAwdlActive, next, __ATOMIC_ACQ_REL);
        if (awdlActive_ != active) {
            awdlActive_ = active;
            awdlMpcChanged_ = true;
            triggerDispatch();
        }
        notifyBt = prev != next;
    });
    if (notifyBt)
        switch_bluetooth_awdl_changed();
}

void SwitchWLAN::awdlOpenAsync(swlan_awdl_open_done_fn done, void *ctx)
{
    swlan_awdl_caps immediateCapsStorage = {};
    int immediateErr = 0;
    const swlan_awdl_caps *immediateCaps = nullptr;
    bool deferred = false;

    locked([&] {
        if (!up_ || !powerOn_) {
            IOLog("SwitchWLAN: AWDL: not opened: the radio is not up\n");
            immediateErr = -ENXIO;
            return;
        }
        if (sleepPhase_ != SleepPhase::kAwake) {
            immediateErr = -EBUSY;
            return;
        }
        swlan_awdl_caps snap = {};
        snap.abi_version = SWLAN_AWDL_ABI_VERSION;
        if (switch_wlan_a3_radio_caps(&snap)) {
            if (!recovery_.canSubmit(up_, gone_, halted_)) {
                immediateErr = -EBUSY;
                return;
            }
            awdlOpen_ = true;
            static const uint8_t kMarkerDa[6] = SWITCH_A3_TX_MARKER_BYTES;
            if (mb_.awdlAvailable())
                (void)mb_.awdlOpenMarkerFlow(0, kMarkerDa, permMac_);
            immediateCapsStorage = snap;
            immediateCaps = &immediateCapsStorage;
            return;
        }
        if (!capAwdl_) {
            IOLog("SwitchWLAN: AWDL: not opened: the firmware's capabilities do not list awdl\n");
            immediateErr = -ENODEV;
            return;
        }
        if (!mb_.awdlAvailable()) {
            IOLog("SwitchWLAN: AWDL: not opened: no flow rings for an AWDL interface (DMA area or firmware limit)\n");
            immediateErr = -ENOSPC;
            return;
        }
        snap.has_native_awdl = 1;
        memcpy(snap.self_mac, permMac_, 6);
        snap.probe = gSwitchWlanAwdlProbe.done ? &gSwitchWlanAwdlProbe : nullptr;
        if (awdlOpen_) {
            immediateCapsStorage = snap;
            immediateCaps = &immediateCapsStorage;
            return;
        }
        if (!recovery_.canSubmit(up_, gone_, halted_)) {
            immediateErr = -EBUSY;
            return;
        }
        auto *wrap = static_cast<AwdlOpenCtx *>(IOMallocZeroData(sizeof(AwdlOpenCtx)));
        if (!wrap) {
            immediateErr = -ENOMEM;
            return;
        }
        wrap->done = done;
        wrap->ctx = ctx;
        wrap->caps = snap;
        awdlOpen_ = true;
        deferred = true;
        setEventMaskAsync(
            true,
            [](SwitchWLAN *s, bool ok, int16_t, const uint8_t *, size_t, uint64_t, uint64_t, void *arg) {
                auto *o = static_cast<AwdlOpenCtx *>(arg);
                const auto cb = o->done;
                void *userCtx = o->ctx;
                const swlan_awdl_caps capsCopy = o->caps;
                IOFreeData(o, sizeof(*o));
                if (!ok) {
                    IOLog("SwitchWLAN: AWDL: not opened: the AWDL events were refused: %s\n", s->why_);
                    s->awdlOpen_ = false;
                    s->setAwdlActive(false);
                    if (cb)
                        cb(-EIO, nullptr, userCtx);
                    return;
                }
                IOLog("SwitchWLAN: AWDL: firmware AWDL opened (AWDL events on, %u AWDL flow rings)\n",
                      s->mb_.awdlRingCount());
                if (cb)
                    cb(0, &capsCopy, userCtx);
            },
            wrap);
    });

    if (!deferred && done)
        done(immediateErr, immediateCaps, ctx);
}

void SwitchWLAN::awdlVarAsync(bool set, uint8_t ifidx, const char *name, const void *in, size_t inLength,
                              size_t outLength, swlan_awdl_var_done_fn done, void *ctx)
{
    if (strlen(name) + 1 + inLength > 1518) {
        if (done)
            done(-EMSGSIZE, nullptr, 0, ctx);
        return;
    }
    auto *wrap = static_cast<AwdlVarCtx *>(IOMallocZeroData(sizeof(AwdlVarCtx)));
    if (!wrap) {
        if (done)
            done(-ENOMEM, nullptr, 0, ctx);
        return;
    }
    wrap->done = done;
    wrap->ctx = ctx;
    wrap->set = set;
    wrap->ifidx = ifidx;
    strlcpy(wrap->name, name, sizeof(wrap->name));
    locked([&] {
        varAsync(
            ifidx, set ? WLC_SET_VAR : WLC_GET_VAR, name, in, inLength, set ? 0 : outLength,
            [](SwitchWLAN *s, bool ok, int16_t fw, const uint8_t *reply, size_t replyLen, uint64_t, uint64_t,
               void *arg) {
                auto *c = static_cast<AwdlVarCtx *>(arg);
                const auto cb = c->done;
                void *userCtx = c->ctx;
                int err = 0;
                if (!ok) {
                    if (fw) {
                        err = SWLAN_FWERR(fw);
                    } else {
                        static unsigned said;
                        if (__atomic_fetch_add(&said, 1u, __ATOMIC_RELAXED) < 8u)
                            IOLog("SwitchWLAN: AWDL: %s %s (ifidx %u): %s\n", c->set ? "set" : "get", c->name, c->ifidx,
                                  s->why_);
                        err = -EIO;
                    }
                }
                IOFreeData(c, sizeof(*c));
                if (cb)
                    cb(err, ok ? reply : nullptr, ok ? replyLen : 0, userCtx);
            },
            wrap);
    });
}

int SwitchWLAN::awdlTransmit(const uint8_t *eth, size_t length)
{
    int r = -1;
    locked([&] {
        if (sleepPhase_ == SleepPhase::kAwake && recovery_.canSubmit(up_, gone_, halted_) && awdlOpen_ &&
            awdlIfidx_ >= 0)
            r = mb_.awdlSend(static_cast<uint8_t>(awdlIfidx_), eth, length);
    });
    return r < 0 ? -1 : 0;
}

int SwitchWLAN::awdlRawTransmit(const uint8_t *frame, size_t length)
{
    int result = -ENXIO;
    locked([&] {
        swlan_awdl_state state = {};
        if (sleepPhase_ != SleepPhase::kAwake || !recovery_.canSubmit(up_, gone_, halted_) || !powerOn_ || !awdlOpen_ ||
            switch_wlan_a3_radio_state(&state) || !state.ready)
            return;
        switch_a3_tx_header header = {};
        if (!switch_a3_tx_decode(frame, length, state.generation, state.clock.epoch, &header) ||
            !switch_wlan_a3_radio_tx_allowed(frame, length)) {
            result = -ESTALE;
            return;
        }
        result = mb_.awdlSend(0, frame, length, permMac_) < 0 ? -ENOBUFS : 0;
    });
    return result;
}

unsigned SwitchWLAN::awdlDirectTransmitBatch(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx,
                                             unsigned max, int *lastError)
{
    static const uint8_t kMarkerDa[6] = SWITCH_A3_TX_MARKER_BYTES;
    unsigned sent = 0;
    int error = -ENXIO;
    locked([&] {
        if (sleepPhase_ != SleepPhase::kAwake || !recovery_.canSubmit(up_, gone_, halted_) || !powerOn_ || !awdlOpen_)
            return;
        error = 0;
        sent = mb_.awdlPostDirectBatch(0, kMarkerDa, permMac_, fill, ctx, max, &error);
    });
    if (lastError)
        *lastError = error;
    return sent;
}

int SwitchWLAN::awdlDirectTransmit(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx)
{
    int error = 0;
    const unsigned sent = awdlDirectTransmitBatch(fill, ctx, 1, &error);
    return sent ? 0 : (error ? error : -EAGAIN);
}

int SwitchWLAN::awdlTransportIdle()
{
    int result = -ENXIO;
    locked([&] {
        swlan_awdl_state state = {};
        if (recovery_.canSubmit(up_, gone_, halted_) && !switch_wlan_a3_radio_state(&state) && state.generation)
            result = mb_.awdlFailed() ? -EIO : mb_.awdlOutstanding() == 0;
    });
    return result;
}

void SwitchWLAN::awdlNotify(const swlan_awdl_event *event)
{
    if (!event)
        return;
    swlan_evt_fn callback = nullptr;
    void *context = nullptr;
    locked([&] {
        if (event->type == SWLAN_AWDL_RECOVERY_REQUIRED) {
            swlan_awdl_state state = {};
            if (!switch_wlan_a3_radio_state(&state) && state.generation == event->generation && !state.ready) {
                recovery_.request();
                triggerDispatch();
            }
        }
        callback = awdlLossFn_;
        context = awdlLossCtx_;
    });
    if (callback)
        callback(context, event);
}

void SwitchWLAN::awdlCallbacks(swlan_fw_event_fn events, void *eventsContext, swlan_eth_rx_fn rx, void *rxContext,
                               swlan_evt_fn loss, void *lossContext)
{
    locked([&] {
        if (events) {
            awdlEventCtx_ = eventsContext;
            awdlEventFn_ = events;
        }
        if (rx) {
            awdlRxCtx_ = rxContext;
            awdlRxFn_ = rx;
        }
        if (loss) {
            awdlLossCtx_ = lossContext;
            awdlLossFn_ = loss;
        }
    });
}

void switch_wlan_a3_schedule_work(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->scheduleA3Work();
}

void switch_wlan_a3_arm_timer(uint64_t deadline_ns)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->armA3Timer(deadline_ns);
}

void switch_wlan_a3_cancel_timer(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->cancelA3Timer();
}

void switch_wlan_a3_control_async(const void *request, size_t length, size_t reply_capacity,
                                  switch_a3_control_done_fn done, void *ctx)
{
    if (gSwitchWlanDriver) {
        gSwitchWlanDriver->a3ControlAsync(request, length, reply_capacity, done, ctx);
    } else if (done) {
        const uint64_t now = swlan::nowNs();
        done(-ENXIO, nullptr, 0, now, now, ctx);
    }
}

int switch_wlan_a3_dma_tx(const uint8_t *envelope, size_t length)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->awdlRawTransmit(envelope, length) : -ENXIO;
}

int switch_wlan_a3_dma_tx_direct(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->awdlDirectTransmit(fill, ctx) : -ENXIO;
}

unsigned switch_wlan_a3_dma_tx_direct_batch(size_t (*fill)(void *ctx, uint8_t *dst, size_t room), void *ctx,
                                            unsigned max, int *lastError)
{
    if (!gSwitchWlanDriver) {
        if (lastError)
            *lastError = -ENXIO;
        return 0;
    }
    return gSwitchWlanDriver->awdlDirectTransmitBatch(fill, ctx, max, lastError);
}

int switch_wlan_a3_transport_idle(void)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->awdlTransportIdle() : -ENXIO;
}

void switch_wlan_a3_notify(const swlan_awdl_event *event)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->awdlNotify(event);
}

extern "C" uint16_t swlan_awdl_infra_freq(void)
{
    return static_cast<uint16_t>(__atomic_load_n(&gSwitchWlanInfraFreq, __ATOMIC_ACQUIRE));
}

extern "C" int swlan_awdl_active(void)
{
    return __atomic_load_n(&gSwitchWlanAwdlActive, __ATOMIC_ACQUIRE) != 0;
}

extern "C" void swlan_awdl_set_active(int active)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->setAwdlActive(active != 0);
}

extern "C" void switch_wlan_set_events(const struct swlan_events *events)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->setEvents(events);
}

extern "C" int switch_wlan_scan_ex(const uint8_t *ssid, size_t ssid_len, const uint16_t *channels, size_t channel_count,
                                   uint32_t dwell_ms)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->requestScan(ssid, ssid_len, channels, channel_count, dwell_ms) : -1;
}

extern "C" int switch_wlan_bss_count(void)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->bssCount() : 0;
}

extern "C" int switch_wlan_bss_get(int index, struct swlan_bss *out)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->bssGet(index, out) : -1;
}

extern "C" int switch_wlan_current_bss(struct swlan_bss *out)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->currentBss(out) : -1;
}

extern "C" int switch_wlan_connect(const struct swlan_connect_params *params)
{
    return gSwitchWlanDriver && params ? gSwitchWlanDriver->requestJoin(*params) : -1;
}

extern "C" int switch_wlan_set_mac(const uint8_t mac[6])
{
    return gSwitchWlanDriver && mac ? gSwitchWlanDriver->requestSetMac(mac) : EINVAL;
}

extern "C" void switch_wlan_supplicant_info(struct swlan_supplicant_info *out)
{
    if (!out)
        return;
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->supplicantInfo(out);
    else
        memset(out, 0, sizeof(*out));
}

extern "C" void switch_wlan_clear_pmksa(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->requestClearPmksa();
}

extern "C" void switch_wlan_disconnect(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->requestLeave();
}

extern "C" int switch_wlan_power(int on)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->requestPower(on != 0) : -1;
}

extern "C" unsigned switch_wlan_tx_room(void)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->txRoom() : 0;
}

extern "C" unsigned switch_wlan_tx_frames(swlan_tx_fill_fn fill, void *context, unsigned max)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->transmitFrames(fill, context, max) : 0;
}

extern "C" void switch_wlan_status_get(struct swlan_status *out)
{
    if (gSwitchWlanDriver) {
        gSwitchWlanDriver->status(out);
    } else if (out) {
        memset(out, 0, sizeof(*out));
    }
}

extern "C" void switch_wlan_telemetry_get(struct swlan_telemetry *out)
{
    if (gSwitchWlanDriver) {
        gSwitchWlanDriver->telemetry(out);
    } else if (out) {
        memset(out, 0, sizeof(*out));
        out->noise_dbm = -95;
    }
}

extern "C" void switch_wlan_bt_links(unsigned links)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->btLinks(links);
}

extern "C" void switch_wlan_bt_state(uint32_t flags, int power)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->btState(flags, power != 0);
}

extern "C" void switch_wlan_power_save(uint32_t mode)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->setPowerSave(mode);
}

extern "C" void switch_wlan_multicast(const uint8_t (*groups)[6], unsigned count, int all)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->multicast(groups, count, all != 0);
}

extern "C" void switch_wlan_host_ipv4(const uint32_t *ips_be, unsigned count)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->hostIpv4(ips_be, count);
}

extern "C" void switch_wlan_host_ipv6(const uint8_t (*ips)[16], unsigned count)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->setHostIpv6(ips, count);
}

extern "C" void swlan_radio_run(swlan_radio_work_fn fn, void *ctx)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->runOnRadioLoop(fn, ctx);
    else if (fn)
        fn(ctx);
}

extern "C" void swlan_awdl_register_radio_handlers(swlan_radio_work_fn work_fn, swlan_radio_work_fn timer_fn, void *ctx)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->registerAwdlHandlers(work_fn, timer_fn, ctx);
}

extern "C" void swlan_awdl_signal_radio(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->signalAwdlRadio();
}

extern "C" void swlan_awdl_arm_timer(uint64_t deadline_ns)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->armAwdlTimer(deadline_ns);
}

extern "C" void swlan_awdl_cancel_timer(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->cancelAwdlTimer();
}

extern "C" void swlan_awdl_open_async(swlan_awdl_open_done_fn done, void *ctx)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->awdlOpenAsync(done, ctx);
    else if (done)
        done(-ENXIO, nullptr, ctx);
}

extern "C" void swlan_awdl_var_async(int set, uint8_t ifidx, const char *name, const void *in, size_t in_len,
                                     size_t out_len, swlan_awdl_var_done_fn done, void *ctx)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->awdlVarAsync(set != 0, ifidx, name, in, in_len, out_len, done, ctx);
    else if (done)
        done(-ENXIO, nullptr, 0, ctx);
}

extern "C" void swlan_awdl_fullmac_cfg_async(const void *cfg, size_t len, swlan_awdl_var_done_fn done, void *ctx)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->awdlVarAsync(true, 0, SWITCH_A3_AWDL_IOVAR, cfg, len, 0, done, ctx);
    else if (done)
        done(-ENXIO, nullptr, 0, ctx);
}

#if DEVELOPMENT || DEBUG
extern "C" void swlan_awdl_fullmac_status_async(swlan_awdl_var_done_fn done, void *ctx)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->awdlVarAsync(false, 0, SWITCH_A3_AWDL_IOVAR, nullptr, 0, sizeof(switch_a3_awdl_status), done,
                                        ctx);
    else if (done)
        done(-ENXIO, nullptr, 0, ctx);
}
#endif

extern "C" int swlan_awdl_rx_start(swlan_rx_fn fn, void *ctx)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_rx(fn, ctx) : -ENXIO;
}

extern "C" int swlan_awdl_rx_stop(void)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_rx(nullptr, nullptr) : 0;
}

extern "C" int swlan_awdl_rx_filter(const uint8_t *address, const uint8_t *bssid, uint16_t ethertype)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_filter(address, bssid, ethertype) : -EOPNOTSUPP;
}

extern "C" int swlan_awdl_tx(const struct swlan_tx_req *req)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_tx(req) : -EOPNOTSUPP;
}

extern "C" unsigned swlan_awdl_tx_eth_batch(swlan_tx_batch_next_fn next, void *ctx, unsigned max)
{
    return switch_wlan_a3_radio_tx_eth_batch(next, ctx, max);
}

extern "C" int swlan_awdl_tx_ready(swlan_tx_ready_fn fn, void *ctx)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_tx_ready(fn, ctx) : (fn ? -ENXIO : 0);
}

extern "C" int swlan_awdl_eth_rx_loan(swlan_eth_rx_fn copy_fn, swlan_rx_loan_fn loan_fn, void *ctx)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_eth_rx(copy_fn, loan_fn, ctx)
                                          : ((copy_fn || loan_fn) ? -ENXIO : 0);
}

extern "C" int swlan_awdl_chanseq_set(const struct swlan_chan_seq *sequence)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_schedule(sequence) : -EOPNOTSUPP;
}

extern "C" int swlan_awdl_chanseq_clear(void)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_close() : -EOPNOTSUPP;
}

extern "C" int swlan_awdl_get_state(struct swlan_awdl_state *state)
{
    return switch_wlan_a3_radio_state(state);
}

extern "C" int swlan_awdl_clock_request(void)
{
    return switch_wlan_a3_radio_clock();
}

extern "C" int swlan_awdl_fullmac_events(swlan_awdl_fm_evt_fn fn, void *ctx)
{
    return switch_wlan_a3_radio_present() ? switch_wlan_a3_radio_fullmac_events(fn, ctx) : 0;
}

extern "C" int swlan_awdl_query(const struct swlan_awdl_caps **caps_out)
{
    if (caps_out)
        *caps_out = nullptr;
    return gSwitchWlanDriver ? gSwitchWlanDriver->awdlQuery(caps_out) : -EAGAIN;
}

extern "C" int swlan_awdl_fw_events(swlan_fw_event_fn fn, void *ctx)
{
    if (!gSwitchWlanDriver || !fn)
        return -ENXIO;
    gSwitchWlanDriver->awdlCallbacks(fn, ctx, nullptr, nullptr, nullptr, nullptr);
    return 0;
}

extern "C" int swlan_awdl_eth_rx(swlan_eth_rx_fn fn, void *ctx)
{
    if (!gSwitchWlanDriver || !fn)
        return -ENXIO;
    gSwitchWlanDriver->awdlCallbacks(nullptr, nullptr, fn, ctx, nullptr, nullptr);
    return 0;
}

extern "C" int swlan_awdl_events(swlan_evt_fn fn, void *ctx)
{
    if (!gSwitchWlanDriver || !fn)
        return -ENXIO;
    gSwitchWlanDriver->awdlCallbacks(nullptr, nullptr, nullptr, nullptr, fn, ctx);
    return 0;
}

extern "C" int swlan_awdl_eth_tx(const uint8_t *eth, size_t len)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->awdlTransmit(eth, len) : -ENXIO;
}

extern "C" void switch_wlan_wow_set(int enabled, uint32_t wake_flags)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->setWow(enabled != 0, wake_flags);
}

extern "C" void switch_wlan_wow_patterns_set(const struct swlan_wow_pattern *patterns, unsigned count)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->setWowPatterns(patterns, count);
}

extern "C" bool switch_wlan_suspend(void)
{
    return gSwitchWlanDriver ? gSwitchWlanDriver->systemSleep() : false;
}

extern "C" void switch_wlan_resume(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->systemWake();
}

extern "C" void switch_wlan_shutdown(void)
{
    if (gSwitchWlanDriver)
        gSwitchWlanDriver->systemShutdown();
}
