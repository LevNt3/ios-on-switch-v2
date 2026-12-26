// SPDX-License-Identifier: BSD-2-Clause-Patent
#define SWITCH_LINUX_IMPL 1
#include "SwitchLinux.h"
#include <os/log.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread_call.h>
#include "../SwitchTime/SwitchTime.h"

extern "C" {
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
// NOLINTBEGIN(readability-redundant-declaration): not every kernel configuration's headers declare them
boolean_t ml_set_interrupts_enabled(boolean_t enable);
boolean_t ml_get_interrupts_enabled(void);
int get_preemption_level(void);
int cpu_number(void);
void thread_yield_to_preemption(void);
int vsnprintf(char *, size_t, const char *, va_list);
// NOLINTEND(readability-redundant-declaration)
}

namespace {
constexpr uint64_t kMallocLimit = 1ULL << 30;
constexpr uint64_t kNoDeadline = ~0ULL;

// The size and backing heap sit in front of the block, 16 bytes so the block keeps IOMalloc's alignment.
constexpr size_t kHeader = 16;
constexpr uint64_t kHeapDefault = 0;
constexpr uint64_t kHeapData = 1;

lck_grp_t *gGroup;

lck_grp_t *group()
{
    lck_grp_t *have = __atomic_load_n(&gGroup, __ATOMIC_ACQUIRE);
    if (have)
        return have;
    lck_grp_t *fresh = lck_grp_alloc_init("SwitchLinux", LCK_GRP_ATTR_NULL);
    if (!fresh)
        return __atomic_load_n(&gGroup, __ATOMIC_ACQUIRE);
    if (__atomic_compare_exchange_n(&gGroup, &have, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    lck_grp_free(fresh);
    return have;
}

// NOLINTNEXTLINE(misc-const-correctness): the compare-exchange writes *slot
void *lazy(void **slot, void *(*alloc)(), void (*release)(void *))
{
    void *have = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (have)
        return have;
    void *fresh = alloc();
    if (!fresh)
        return __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (__atomic_compare_exchange_n(slot, &have, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return fresh;
    release(fresh);
    return have;
}

event_t eventOf(const void *event)
{
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): an event is only an address to XNU
    return reinterpret_cast<event_t>(const_cast<void *>(event));
}

struct SwitchLinuxCall {
    thread_call_t tc;
    void (*fn)(void *);
    void *arg;
    uint32_t lock;
    uint32_t queued;
    uint32_t waiters;
    bool running;
    uint64_t settled;
};

boolean_t callLock(SwitchLinuxCall *c)
{
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    while (__atomic_exchange_n(&c->lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    return was;
}

void callUnlock(SwitchLinuxCall *c, boolean_t was)
{
    __atomic_store_n(&c->lock, 0u, __ATOMIC_RELEASE);
    ml_set_interrupts_enabled(was);
}

void callTrampoline(thread_call_param_t param0, thread_call_param_t)
{
    auto *c = static_cast<SwitchLinuxCall *>(param0);
    boolean_t was = callLock(c);
    if (c->queued > 0)
        --c->queued;
    c->running = true;
    callUnlock(c, was);

    c->fn(c->arg);

    was = callLock(c);
    c->running = false;
    ++c->settled;
    const bool wake = c->waiters > 0;
    callUnlock(c, was);
    if (wake)
        thread_wakeup(eventOf(c));
}

void *callAlloc(void (*fn)(void *arg), void *arg, thread_call_priority_t priority)
{
    auto *c = static_cast<SwitchLinuxCall *>(IOMallocZero(sizeof(SwitchLinuxCall)));
    if (!c)
        return nullptr;
    c->fn = fn;
    c->arg = arg;
    c->tc = thread_call_allocate_with_options(callTrampoline, c, priority, THREAD_CALL_OPTIONS_ONCE);
    if (!c->tc) {
        IOFree(c, sizeof(*c));
        return nullptr;
    }
    return c;
}
}  // namespace

extern "C" void switch_linux_log_line(const char *line)
{
    if (ml_get_interrupts_enabled() && get_preemption_level() == 0) {
        IOLog("%s", line);
    } else {
        os_log(OS_LOG_DEFAULT, "%s", line);
    }
}

extern "C" void switch_linux_vlog(const char *fmt, va_list ap)
{
    char line[512];
    vsnprintf(line, sizeof(line), fmt, ap);
    switch_linux_log_line(line);
}

extern "C" void switch_linux_log(const char *fmt, ...)
{
    va_list ap;  // NOLINT(cppcoreguidelines-init-variables): va_start initializes it
    va_start(ap, fmt);
    switch_linux_vlog(fmt, ap);
    va_end(ap);
}

extern "C" void *switch_linux_malloc_flags(uint64_t size, int zero, int nowait)
{
    if (size > kMallocLimit)
        return nullptr;
    const vm_size_t bytes = static_cast<vm_size_t>(size) + kHeader;
    const bool nonblocking = nowait != 0 || !ml_get_interrupts_enabled() || get_preemption_level() != 0;
    uint64_t *block = nullptr;
    if (nonblocking) {
        block = static_cast<uint64_t *>(kalloc_data(bytes, zero ? Z_NOWAIT_ZERO : Z_NOWAIT));
    } else {
        block = static_cast<uint64_t *>(zero ? IOMallocZero(bytes) : IOMalloc(bytes));
    }
    if (!block)
        return nullptr;
    block[0] = size;
    block[1] = nonblocking ? kHeapData : kHeapDefault;
    return reinterpret_cast<uint8_t *>(block) + kHeader;
}

extern "C" void *switch_linux_malloc(uint64_t size, int zero)
{
    return switch_linux_malloc_flags(size, zero, 0);
}

extern "C" uint64_t switch_linux_malloc_size(const void *block)
{
    return block ? *reinterpret_cast<const uint64_t *>(static_cast<const uint8_t *>(block) - kHeader) : 0;
}

extern "C" void switch_linux_free(const void *block)
{
    if (!block)
        return;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): kfree takes a const pointer
    auto *start = const_cast<uint8_t *>(static_cast<const uint8_t *>(block) - kHeader);
    const auto *header = reinterpret_cast<const uint64_t *>(start);
    const vm_size_t bytes = static_cast<vm_size_t>(header[0]) + kHeader;
    if (header[1] == kHeapData) {
        kfree_data(start, bytes);
    } else {
        IOFree(start, bytes);
    }
}

extern "C" unsigned long switch_linux_irq_save(void)
{
    return ml_set_interrupts_enabled(FALSE) ? 1UL : 0UL;
}

extern "C" void switch_linux_irq_restore(unsigned long flags)
{
    ml_set_interrupts_enabled(flags ? TRUE : FALSE);
}

extern "C" bool switch_linux_irqs_disabled(void)
{
    return ml_get_interrupts_enabled() == FALSE;
}

extern "C" bool switch_linux_can_sleep(void)
{
    return ml_get_interrupts_enabled() && get_preemption_level() == 0;
}

extern "C" int switch_linux_cpu(void)
{
    return cpu_number();
}

extern "C" uint64_t switch_linux_nanotime(void)
{
    return switch_linux_abstime_to_ns(mach_absolute_time());
}

extern "C" uint64_t switch_linux_abstime_to_ns(uint64_t abstime)
{
    return switch_abs_to_ns(abstime);
}

// Short Linux udelay() hardware settles spin directly without going through XNU's timer/sleep machinery;
// longer delays delegate to delay_for_interval(), which spins when interrupts or preemption are off.
constexpr uint64_t kSpinDelayUs = 20;

extern "C" void switch_linux_udelay(uint64_t us)
{
    if (us > kSpinDelayUs) {
        while (us > 0) {
            const uint32_t step = us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(us);
            delay_for_interval(step, NSEC_PER_USEC);
            us -= step;
        }
        return;
    }
    const uint64_t end = mach_absolute_time() + switch_abs_from_us(us);
    while (mach_absolute_time() < end) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
}

extern "C" void switch_linux_usleep_range(uint64_t min_us, uint64_t max_us)
{
    uint64_t slack = max_us > min_us ? max_us - min_us : 0;
    if (min_us == 0) {
        const uint32_t leeway = slack > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(slack);
        delay_for_interval_with_leeway(0, leeway, NSEC_PER_USEC);
        return;
    }
    while (min_us > 0) {
        const uint32_t step = min_us > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(min_us);
        const uint32_t leeway = slack > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(slack);
        delay_for_interval_with_leeway(step, leeway, NSEC_PER_USEC);
        min_us -= step;
        slack -= leeway;
    }
}

extern "C" void switch_linux_cond_resched(void)
{
    thread_yield_to_preemption();
}

extern "C" void switch_linux_wait_prepare(const void *event, uint64_t deadline_ns)
{
    if (deadline_ns == kNoDeadline) {
        assert_wait(eventOf(event), THREAD_UNINT);
    } else {
        assert_wait_deadline(eventOf(event), THREAD_UNINT, switch_abs_from_ns(deadline_ns));
    }
}

extern "C" bool switch_linux_wait_block(void)
{
    return thread_block(THREAD_CONTINUE_NULL) != THREAD_TIMED_OUT;
}

extern "C" void switch_linux_wakeup(const void *event)
{
    thread_wakeup(eventOf(event));
}

extern "C" void switch_linux_wakeup_one(const void *event)
{
    thread_wakeup_one(eventOf(event));
}

extern "C" void *switch_linux_mutex_alloc(void)
{
    lck_grp_t *grp = group();
    return grp ? lck_mtx_alloc_init(grp, LCK_ATTR_NULL) : nullptr;
}

extern "C" void switch_linux_mutex_free(void *mutex)
{
    if (mutex) {
        if (lck_grp_t *grp = group())
            lck_mtx_free(static_cast<lck_mtx_t *>(mutex), grp);
    }
}

extern "C" void *switch_linux_mutex_of(void **slot)
{
    return lazy(slot, switch_linux_mutex_alloc, switch_linux_mutex_free);
}

extern "C" void switch_linux_mutex_lock(void *mutex)
{
    lck_mtx_lock(static_cast<lck_mtx_t *>(mutex));
}

extern "C" void switch_linux_mutex_unlock(void *mutex)
{
    lck_mtx_unlock(static_cast<lck_mtx_t *>(mutex));
}

extern "C" bool switch_linux_mutex_trylock(void *mutex)
{
    return lck_mtx_try_lock(static_cast<lck_mtx_t *>(mutex)) != FALSE;
}

extern "C" bool switch_linux_mutex_sleep(void *mutex, const void *event, uint64_t deadline_ns)
{
    auto *lock = static_cast<lck_mtx_t *>(mutex);
    const wait_result_t result = deadline_ns == kNoDeadline
                                     ? lck_mtx_sleep(lock, LCK_SLEEP_DEFAULT, eventOf(event), THREAD_UNINT)
                                     : lck_mtx_sleep_deadline(lock, LCK_SLEEP_DEFAULT, eventOf(event), THREAD_UNINT,
                                                              switch_abs_from_ns(deadline_ns));
    return result != THREAD_TIMED_OUT;
}

extern "C" void *switch_linux_rwsem_alloc(void)
{
    lck_grp_t *grp = group();
    return grp ? lck_rw_alloc_init(grp, LCK_ATTR_NULL) : nullptr;
}

extern "C" void switch_linux_rwsem_free(void *rwsem)
{
    if (rwsem) {
        if (lck_grp_t *grp = group())
            lck_rw_free(static_cast<lck_rw_t *>(rwsem), grp);
    }
}

extern "C" void *switch_linux_rwsem_of(void **slot)
{
    return lazy(slot, switch_linux_rwsem_alloc, switch_linux_rwsem_free);
}

extern "C" void switch_linux_down_read(void *rwsem)
{
    lck_rw_lock_shared(static_cast<lck_rw_t *>(rwsem));
}

extern "C" void switch_linux_up_read(void *rwsem)
{
    lck_rw_unlock_shared(static_cast<lck_rw_t *>(rwsem));
}

extern "C" void switch_linux_down_write(void *rwsem)
{
    lck_rw_lock_exclusive(static_cast<lck_rw_t *>(rwsem));
}

extern "C" void switch_linux_up_write(void *rwsem)
{
    lck_rw_unlock_exclusive(static_cast<lck_rw_t *>(rwsem));
}

extern "C" void *switch_linux_call_alloc(void (*fn)(void *arg), void *arg)
{
    return callAlloc(fn, arg, THREAD_CALL_PRIORITY_HIGH);
}

extern "C" void *switch_linux_call_alloc_deferrable(void (*fn)(void *arg), void *arg)
{
    return callAlloc(fn, arg, THREAD_CALL_PRIORITY_KERNEL);
}

extern "C" void *switch_linux_call_alloc_low(void (*fn)(void *arg), void *arg)
{
    return callAlloc(fn, arg, THREAD_CALL_PRIORITY_LOW);
}

extern "C" void switch_linux_call_free(void *call)
{
    auto *c = static_cast<SwitchLinuxCall *>(call);
    if (!c)
        return;
    thread_call_free(c->tc);
    IOFree(c, sizeof(*c));
}

extern "C" bool switch_linux_call_enter(void *call)
{
    auto *c = static_cast<SwitchLinuxCall *>(call);
    if (!c)
        return false;
    const boolean_t wasIrq = callLock(c);
    const bool was = thread_call_enter(c->tc) != FALSE;
    if (!was)
        ++c->queued;
    callUnlock(c, wasIrq);
    return was;
}

extern "C" bool switch_linux_call_enter_after(void *call, uint64_t delay_ns)
{
    if (!delay_ns)
        return switch_linux_call_enter(call);
    auto *c = static_cast<SwitchLinuxCall *>(call);
    if (!c)
        return false;
    const uint64_t deadline = mach_absolute_time() + switch_abs_from_ns(delay_ns);
    const boolean_t wasIrq = callLock(c);
    const bool was = thread_call_enter_delayed(c->tc, deadline) != FALSE;
    if (!was)
        ++c->queued;
    callUnlock(c, wasIrq);
    return was;
}

extern "C" bool switch_linux_call_enter_after_leeway(void *call, uint64_t delay_ns, uint64_t leeway_ns)
{
    if (!delay_ns)
        return switch_linux_call_enter(call);
    auto *c = static_cast<SwitchLinuxCall *>(call);
    if (!c)
        return false;
    const uint64_t deadline = mach_absolute_time() + switch_abs_from_ns(delay_ns);
    const uint64_t leeway = switch_abs_from_ns(leeway_ns);
    const boolean_t wasIrq = callLock(c);
    const bool was =
        thread_call_enter_delayed_with_leeway(c->tc, nullptr, deadline, leeway,
                                              THREAD_CALL_DELAY_LEEWAY | THREAD_CALL_DELAY_SYS_BACKGROUND) != FALSE;
    if (!was)
        ++c->queued;
    callUnlock(c, wasIrq);
    return was;
}

extern "C" bool switch_linux_call_cancel(void *call)
{
    auto *c = static_cast<SwitchLinuxCall *>(call);
    if (!c)
        return false;
    const boolean_t wasIrq = callLock(c);
    const bool was = thread_call_cancel(c->tc) != FALSE;
    bool wake = false;
    if (was) {
        if (c->queued > 0)
            --c->queued;
        ++c->settled;
        wake = c->waiters > 0;
    }
    callUnlock(c, wasIrq);
    if (wake)
        thread_wakeup(eventOf(c));
    return was;
}

// On a THREAD_CALL_OPTIONS_ONCE call XNU's cancel_wait waits for the run under way even when it cancelled a pending one
// (a plain call's does not), so nothing of the call is running when it returns.
extern "C" bool switch_linux_call_cancel_wait(void *call)
{
    auto *c = static_cast<SwitchLinuxCall *>(call);
    if (!c)
        return false;
    const bool was = thread_call_cancel_wait(c->tc) != FALSE;
    if (was) {
        const boolean_t wasIrq = callLock(c);
        if (c->queued > 0)
            --c->queued;
        ++c->settled;
        const bool wake = c->waiters > 0;
        callUnlock(c, wasIrq);
        if (wake)
            thread_wakeup(eventOf(c));
    }
    return was;
}

extern "C" bool switch_linux_call_flush(void *call, void (*fn)(void *arg), void *arg)
{
    (void)fn;
    (void)arg;
    auto *c = static_cast<SwitchLinuxCall *>(call);
    if (!c)
        return false;
    boolean_t wasIrq = callLock(c);
    const uint32_t pending = c->queued + (c->running ? 1u : 0u);
    if (!pending) {
        callUnlock(c, wasIrq);
        return false;
    }
    const uint64_t target = c->settled + pending;
    ++c->waiters;
    while (c->settled < target) {
        assert_wait(eventOf(c), THREAD_UNINT);
        callUnlock(c, wasIrq);
        (void)thread_block(THREAD_CONTINUE_NULL);
        wasIrq = callLock(c);
    }
    --c->waiters;
    callUnlock(c, wasIrq);
    return true;
}

extern "C" volatile void *switch_linux_ioremap(uint64_t pa, uint64_t size, int write_combined)
{
    const vm_offset_t va = write_combined ? ml_io_map_wcomb(static_cast<vm_offset_t>(pa), static_cast<vm_size_t>(size))
                                          : ml_io_map(static_cast<vm_offset_t>(pa), static_cast<vm_size_t>(size));
    return reinterpret_cast<volatile void *>(va);
}
