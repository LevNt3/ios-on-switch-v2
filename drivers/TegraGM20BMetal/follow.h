// SPDX-License-Identifier: MIT
// The driver's own threads (submit, completion, the pool's grower) do work that a committing thread waits for, so they
// run at the class of the threads that commit to them. Core Animation's render server commits from fixed-priority threads
// (QuartzCore's CA::Render::Server::set_thread_priority: SCHED_FIFO 55 for the render server, 54 for the display), and
// XNU clamps a daemon's user-interactive QoS to user-initiated (37), so a QoS class alone put them below the thread
// waiting on them, level with every busy daemon. Committers at a QoS class (an app's threads) leave them at their own.
#pragma once
#include "lock.h"
#include <dispatch/dispatch.h>
#include <algorithm>
#include <mutex>
#include <pthread.h>
#include <vector>

// libdispatch SPI (dispatch/private/queue_private.h): a root queue over threads of its own, `configure` run on each as it
// starts
extern "C" dispatch_queue_global_t dispatch_pthread_root_queue_create(const char *label, unsigned long flags,
                                                                      const pthread_attr_t *attr,
                                                                      dispatch_block_t configure);

namespace gm20b {

// On Darwin/XNU, USER_INTERACTIVE QoS sets priority + latency/throughput tier 0 together; calling Mach
// thread_policy_set(THREAD_LATENCY_QOS_POLICY) directly clears the pthread QoS class back to UNSPECIFIED.
inline void promoteFollowerSelf()
{
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
}

class Followers {
public:
    // On the follower itself, as it starts: it takes the class committers have shown so far, and leaves the list as its
    // thread ends.
    void join()
    {
        struct Member {
            Followers *of;

            ~Member()
            {
                of->leave(pthread_self());
            }
        };

        static thread_local Member member{this};
        int policy = SCHED_OTHER;
        sched_param param{};
        {
            std::lock_guard<gm20b::UnfairMutex> l(lock_);
            threads_.push_back(pthread_self());
            policy = policy_;
            param = param_;
        }
        if (policy != SCHED_OTHER)
            pthread_setschedparam(pthread_self(), policy, &param);
        else
            promoteFollowerSelf();
    }

    // On a committing thread. libpthread keeps a thread's policy in its pthread (pthread_getschedparam makes no call).
    // A fixed-priority committer is read once; a timeshare one at each commit, since Core Animation sets its threads'
    // priority from the thread that created them, which can come after the new thread's first commit.
    void committing()
    {
        static thread_local bool fixed;
        if (fixed)
            return;
        int policy;
        sched_param param;
        if (pthread_getschedparam(pthread_self(), &policy, &param) != 0 || policy == SCHED_OTHER)
            return;
        fixed = true;
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        if (policy_ != SCHED_OTHER && param.sched_priority <= param_.sched_priority)
            return;
        policy_ = policy;
        param_ = param;
        for (pthread_t t : threads_)
            pthread_setschedparam(t, policy_, &param_);
    }

    bool isFixed()
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        return policy_ != SCHED_OTHER;
    }

    void initAttr(pthread_attr_t *attr)
    {
        pthread_attr_init(attr);
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        if (policy_ != SCHED_OTHER) {
            pthread_attr_setinheritsched(attr, PTHREAD_EXPLICIT_SCHED);
            pthread_attr_setschedpolicy(attr, policy_);
            pthread_attr_setschedparam(attr, &param_);
        } else {
            pthread_attr_set_qos_class_np(attr, QOS_CLASS_USER_INTERACTIVE, 0);
        }
    }

private:
    void leave(pthread_t self)
    {
        std::lock_guard<gm20b::UnfairMutex> l(lock_);
        threads_.erase(std::remove(threads_.begin(), threads_.end(), self), threads_.end());
    }

    gm20b::UnfairMutex lock_;
    std::vector<pthread_t> threads_;
    int policy_ = SCHED_OTHER;
    sched_param param_{};
};

// Never destroyed: the submit and completion threads are detached and may join or leave while the process exits, after
// its static destructors ran (a destroyed mutex throws, and the process aborts)
inline Followers &followers()
{
    static Followers &f = *new Followers;
    return f;
}

// The process's one root queue whose threads follow the committers: work a frame waits for that runs on a queue (scheduled
// handlers, which Core Animation's render thread waits for in waitUntilScheduled; shared event notifications, which wake
// the submit worker) is not left to a QoS queue's workers, which XNU clamps to 37 in a daemon, below the fixed-priority
// render thread
inline dispatch_queue_global_t followingRoot()
{
    static const dispatch_queue_global_t root = [] {
        pthread_attr_t attr;
        followers().initAttr(&attr);
        const dispatch_queue_global_t q =
            dispatch_pthread_root_queue_create("com.brunostjohn.switch.gm20b.following", 0, &attr, ^{
                pthread_setname_np("com.brunostjohn.switch.gm20b.following");
                if (!followers().isFixed())
                    promoteFollowerSelf();
                followers().join();
            });
        pthread_attr_destroy(&attr);
        return q;
    }();
    return root;
}

inline dispatch_queue_t followingSerial(const char *label)
{
    const dispatch_queue_t queue =
        dispatch_queue_create(label, dispatch_queue_attr_make_initially_inactive(DISPATCH_QUEUE_SERIAL));
    dispatch_set_target_queue(queue, followingRoot());
    dispatch_activate(queue);
    return queue;
}

}  // namespace gm20b
