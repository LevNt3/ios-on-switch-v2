// SPDX-License-Identifier: GPL-2.0-only
/*
 * XNU interfaces whose shape differs between the trees we build, and shared kernel helpers for kernel/switch's code.
 */
#ifndef SWITCH_XNU_H
#define SWITCH_XNU_H

#include <kern/clock.h>
#include <string.h>

#ifdef MACH_KERNEL_PRIVATE
#include <kern/task.h>
#include <kern/thread.h>

static inline void switch_task_name(task_t task, char *buf, size_t size)
{
#if XNU_12377_121_6
    strlcpy(buf, task_best_name(task), size);
#else
    task_best_name(task, buf, size);
#endif
}

/* The task's first thread, its main thread, with a reference (THREAD_NULL when it has none). */
static inline thread_t switch_task_main_thread(task_t task)
{
    thread_t thread = THREAD_NULL;

    task_lock(task);
    if (!queue_empty(&task->threads)) {
        thread = (thread_t)queue_first(&task->threads);
        thread_reference(thread);
    }
    task_unlock(task);
    return thread;
}
#endif

static inline uint64_t switch_abs_to_ns(uint64_t ticks)
{
    uint64_t ns = 0;

    absolutetime_to_nanoseconds(ticks, &ns);
    return ns;
}

static inline uint64_t switch_abs_to_us(uint64_t ticks)
{
    return switch_abs_to_ns(ticks) / NSEC_PER_USEC;
}

static inline uint64_t switch_abs_to_ms(uint64_t ticks)
{
    return switch_abs_to_ns(ticks) / NSEC_PER_MSEC;
}

#endif
