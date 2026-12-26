// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared kernel async completion worker and per-connection notification port machinery.
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread_call.h>
#include <string.h>

struct SwitchEngineCompletionPort {
    IOReturn (*send)(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *arguments, UInt32 count);
    void (*refer)(OSAsyncReference64 reference, mach_port_t port, task_t task);
};

template <class Record, uint32_t CleanupCap = 0> class SwitchEngineCompletionWorker {
    struct CleanupItem {
        void (*fn)(void *, void *);
        void *a;
        void *b;
    };

    static constexpr uint32_t kCleanupStorage = CleanupCap ? CleanupCap : 1;

    IOLock *lock_ = nullptr;
    thread_call_t worker_ = nullptr;
    Record *head_ = nullptr;
    Record *tail_ = nullptr;
    CleanupItem cleanups_[kCleanupStorage] = {};
    uint32_t cleanupHead_ = 0;
    uint32_t cleanupCount_ = 0;
    uint32_t pending_ = 0;
    uint32_t drainWaiters_ = 0;
    bool running_ = false;
    void (*deliver_)(Record *) = nullptr;

    static void run(thread_call_param_t self, thread_call_param_t)
    {
        static_cast<SwitchEngineCompletionWorker *>(self)->loop();
    }

    void loop()
    {
        IOLockLock(lock_);
        running_ = true;
        for (;;) {
            if (CleanupCap && cleanupCount_) {
                const CleanupItem item = cleanups_[cleanupHead_];
                cleanupHead_ = (cleanupHead_ + 1) % kCleanupStorage;
                --cleanupCount_;
                IOLockUnlock(lock_);
                item.fn(item.a, item.b);
                IOLockLock(lock_);
                continue;
            }
            Record *record = head_;
            if (!record)
                break;
            head_ = record->next;
            if (!head_)
                tail_ = nullptr;
            record->next = nullptr;
            IOLockUnlock(lock_);
            deliver_(record);
            IOLockLock(lock_);
            --pending_;
        }
        running_ = false;
        if (drainWaiters_)
            IOLockWakeup(lock_, &pending_, false);
        IOLockUnlock(lock_);
    }

public:
    bool started() const
    {
        return worker_ != nullptr;
    }

    bool start(void (*deliverFn)(Record *))
    {
        if (worker_)
            return true;
        lock_ = IOLockAlloc();
        if (!lock_)
            return false;
        deliver_ = deliverFn;
        worker_ = thread_call_allocate_with_options(run, this, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
        if (!worker_) {
            IOLockFree(lock_);
            lock_ = nullptr;
            deliver_ = nullptr;
            return false;
        }
        head_ = tail_ = nullptr;
        cleanupHead_ = cleanupCount_ = pending_ = drainWaiters_ = 0;
        running_ = false;
        return true;
    }

    void drain()
    {
        if (!lock_)
            return;
        IOLockLock(lock_);
        while (pending_ || cleanupCount_ || running_) {
            ++drainWaiters_;
            IOLockSleep(lock_, &pending_, THREAD_UNINT);
            --drainWaiters_;
        }
        IOLockUnlock(lock_);
    }

    void stop()
    {
        drain();
        if (worker_) {
            thread_call_cancel_wait(worker_);
            thread_call_free(worker_);
            worker_ = nullptr;
        }
        if (lock_) {
            IOLockFree(lock_);
            lock_ = nullptr;
        }
        head_ = tail_ = nullptr;
        cleanupHead_ = cleanupCount_ = pending_ = drainWaiters_ = 0;
        running_ = false;
        deliver_ = nullptr;
    }

    void submit(Record *record)
    {
        record->next = nullptr;
        if (!lock_ || !worker_) {
            deliver_(record);
            return;
        }
        IOLockLock(lock_);
        if (tail_)
            tail_->next = record;
        else
            head_ = record;
        tail_ = record;
        ++pending_;
        IOLockUnlock(lock_);
        thread_call_enter(worker_);
    }

    void enqueueCleanup(void (*fn)(void *, void *), void *a, void *b)
    {
        if (!fn)
            return;
        if (!CleanupCap || !lock_ || !worker_) {
            fn(a, b);
            return;
        }
        IOLockLock(lock_);
        if (cleanupCount_ < CleanupCap) {
            const uint32_t tail = (cleanupHead_ + cleanupCount_) % kCleanupStorage;
            cleanups_[tail] = {fn, a, b};
            ++cleanupCount_;
            IOLockUnlock(lock_);
            thread_call_enter(worker_);
            return;
        }
        IOLockUnlock(lock_);
        fn(a, b);
    }
};

template <class Derived, class Record, uint32_t Capacity, uint32_t NumArgs> struct SwitchEngineCompletionSet {
    IOLock *lock;
    SwitchEngineCompletionPort ops;
    uint32_t references;
    uint32_t sending;
    uint32_t portWaiters;
    mach_port_t port;
    OSAsyncReference64 reference;
    bool closed;
    Record records[Capacity];

    static Derived *create(const SwitchEngineCompletionPort &ops)
    {
        auto *set = IONewZero(Derived, 1);
        if (!set)
            return nullptr;
        set->lock = IOLockAlloc();
        if (!set->lock) {
            IODelete(set, Derived, 1);
            return nullptr;
        }
        set->ops = ops;
        set->references = 1;
        for (auto &record : set->records)
            record.owner = set;
        return set;
    }

    bool listeningFast() const
    {
        return __atomic_load_n(&port, __ATOMIC_ACQUIRE) != MACH_PORT_NULL;
    }

    void retain()
    {
        __atomic_fetch_add(&references, 1u, __ATOMIC_RELAXED);
    }

    void drop()
    {
        if (__atomic_sub_fetch(&references, 1u, __ATOMIC_ACQ_REL))
            return;
        IOLockFree(lock);
        auto *self = static_cast<Derived *>(this);
        IODelete(self, Derived, 1);
    }

    void waitSendersLocked()
    {
        while (sending) {
            ++portWaiters;
            IOLockSleep(lock, &sending, THREAD_UNINT);
            --portWaiters;
        }
    }

    IOReturn listen(mach_port_t newPort, task_t task)
    {
        if (newPort == MACH_PORT_NULL)
            return kIOReturnBadArgument;
        IOLockLock(lock);
        if (closed) {
            IOLockUnlock(lock);
            return kIOReturnNotOpen;
        }
        const mach_port_t old = port;
        __atomic_store_n(&port, newPort, __ATOMIC_RELEASE);
        ops.refer(reference, newPort, task);
        if (old != MACH_PORT_NULL)
            waitSendersLocked();
        IOLockUnlock(lock);
        if (old != MACH_PORT_NULL)
            IOUserClient::releaseNotificationPort(old);
        return kIOReturnSuccess;
    }

    void close()
    {
        IOLockLock(lock);
        closed = true;
        const mach_port_t old = port;
        __atomic_store_n(&port, MACH_PORT_NULL, __ATOMIC_RELEASE);
        memset(reference, 0, sizeof(reference));
        if (old != MACH_PORT_NULL)
            waitSendersLocked();
        IOLockUnlock(lock);
        if (old != MACH_PORT_NULL)
            IOUserClient::releaseNotificationPort(old);
    }

    void release()
    {
        close();
        drop();
    }

    template <class IsFreeFn, class FillFn> int arm(IsFreeFn &&isFree, FillFn &&fillLocked, Record **outRecord)
    {
        *outRecord = nullptr;
        if (!listeningFast())
            return 0;
        IOLockLock(lock);
        const bool listening = !closed && port != MACH_PORT_NULL;
        Record *slot = nullptr;
        for (uint32_t i = 0; listening && !slot && i < Capacity; ++i) {
            if (isFree(records[i]))
                slot = &records[i];
        }
        if (slot) {
            fillLocked(*slot);
            retain();
        }
        IOLockUnlock(lock);
        *outRecord = slot;
        return listening && !slot ? -12 : 0;
    }

    template <class ClearFn> void disarm(ClearFn &&clearLocked)
    {
        IOLockLock(lock);
        clearLocked();
        IOLockUnlock(lock);
        drop();
    }

    template <class ClearFn>
    void sendUnlocked(IOReturn result, io_user_reference_t (&arguments)[NumArgs], ClearFn &&clearLocked)
    {
        OSAsyncReference64 ref;
        bool hasPort = false;
        IOLockLock(lock);
        clearLocked();
        if (port != MACH_PORT_NULL) {
            memcpy(ref, reference, sizeof(ref));
            ++sending;
            hasPort = true;
        }
        IOLockUnlock(lock);

        if (hasPort) {
            ops.send(ref, result, arguments, NumArgs);
            IOLockLock(lock);
            if (!--sending && portWaiters)
                IOLockWakeup(lock, &sending, false);
            IOLockUnlock(lock);
        }
    }
};
