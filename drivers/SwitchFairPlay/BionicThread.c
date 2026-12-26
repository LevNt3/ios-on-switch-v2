#include "BionicInternal.h"

#include <os/lock.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>

struct switch_bionic_state {
    uint64_t reserved[5];
    uint64_t stack_guard;
    uint64_t reserved2[2];
};

static pthread_key_t switch_bionic_state_key;

static void switch_bionic_state_destroy(void *state)
{
    free(state);
}

static void switch_bionic_state_init(void)
{
    pthread_key_create(&switch_bionic_state_key, switch_bionic_state_destroy);
}

SWITCH_BIONIC_EXPORT uint64_t switch_bionic_stack_guard(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, switch_bionic_state_init);
    struct switch_bionic_state *state = pthread_getspecific(switch_bionic_state_key);
    if (!state) {
        state = calloc(1, sizeof(*state));
        if (state) {
            state->stack_guard = (uint64_t)arc4random() << 32 | arc4random();
            pthread_setspecific(switch_bionic_state_key, state);
        }
    }
    return state ? state->stack_guard : 0;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_once(int *control, void (*initializer)(void))
{
    _Atomic int *state = (_Atomic int *)control;
    if (atomic_load_explicit(state, memory_order_acquire) == 2)
        return 0;
    int expected = 0;
    if (atomic_compare_exchange_strong(state, &expected, 1)) {
        if (initializer)
            initializer();
        atomic_store_explicit(state, 2, memory_order_release);
    } else {
        while (atomic_load_explicit(state, memory_order_acquire) != 2)
            sched_yield();
    }
    return 0;
}

static os_unfair_lock rwlock_init_lock = OS_UNFAIR_LOCK_INIT;

static struct {
    const void *address;
    pthread_rwlock_t lock;
} rwlocks[64];

static pthread_rwlock_t *darwin_rwlock(const void *bionic)
{
    for (size_t i = 0; i < sizeof(rwlocks) / sizeof(rwlocks[0]); ++i) {
        if (rwlocks[i].address == bionic)
            return &rwlocks[i].lock;
    }
    return NULL;
}

static int switch_bionic_rwlock_alloc(const void *bionic)
{
    os_unfair_lock_lock(&rwlock_init_lock);
    if (darwin_rwlock(bionic)) {
        os_unfair_lock_unlock(&rwlock_init_lock);
        return EBUSY;
    }
    int result = ENOMEM;
    for (size_t i = 0; i < sizeof(rwlocks) / sizeof(rwlocks[0]); ++i) {
        if (rwlocks[i].address)
            continue;
        result = pthread_rwlock_init(&rwlocks[i].lock, NULL);
        if (!result)
            rwlocks[i].address = bionic;
        break;
    }
    os_unfair_lock_unlock(&rwlock_init_lock);
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_rwlock_init(void *bionic, const void *attributes)
{
    (void)attributes;
    return switch_bionic_rwlock_alloc(bionic);
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_rwlock_destroy(void *bionic)
{
    os_unfair_lock_lock(&rwlock_init_lock);
    for (size_t i = 0; i < sizeof(rwlocks) / sizeof(rwlocks[0]); ++i) {
        if (rwlocks[i].address != bionic)
            continue;
        int result = pthread_rwlock_destroy(&rwlocks[i].lock);
        rwlocks[i].address = NULL;
        os_unfair_lock_unlock(&rwlock_init_lock);
        return result;
    }
    os_unfair_lock_unlock(&rwlock_init_lock);
    return 0;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_rwlock_rdlock(void *bionic)
{
    pthread_rwlock_t *lock = darwin_rwlock(bionic);
    return lock ? pthread_rwlock_rdlock(lock) : ENOMEM;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_rwlock_wrlock(void *bionic)
{
    pthread_rwlock_t *lock = darwin_rwlock(bionic);
    return lock ? pthread_rwlock_wrlock(lock) : ENOMEM;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_rwlock_unlock(void *bionic)
{
    pthread_rwlock_t *lock = darwin_rwlock(bionic);
    return lock ? pthread_rwlock_unlock(lock) : EINVAL;
}

static os_unfair_lock mutex_init_lock = OS_UNFAIR_LOCK_INIT;

static struct {
    const void *address;
    pthread_mutex_t lock;
} mutexes[64];

static pthread_mutex_t *darwin_mutex(const void *bionic)
{
    for (size_t i = 0; i < sizeof(mutexes) / sizeof(mutexes[0]); ++i) {
        if (mutexes[i].address == bionic)
            return &mutexes[i].lock;
    }
    return NULL;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_mutex_init(void *bionic, const void *attributes)
{
    (void)attributes;
    os_unfair_lock_lock(&mutex_init_lock);
    if (darwin_mutex(bionic)) {
        os_unfair_lock_unlock(&mutex_init_lock);
        return EBUSY;
    }
    int result = ENOMEM;
    for (size_t i = 0; i < sizeof(mutexes) / sizeof(mutexes[0]); ++i) {
        if (mutexes[i].address)
            continue;
        result = pthread_mutex_init(&mutexes[i].lock, NULL);
        if (!result)
            mutexes[i].address = bionic;
        break;
    }
    os_unfair_lock_unlock(&mutex_init_lock);
    return result;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_mutex_destroy(void *bionic)
{
    os_unfair_lock_lock(&mutex_init_lock);
    for (size_t i = 0; i < sizeof(mutexes) / sizeof(mutexes[0]); ++i) {
        if (mutexes[i].address != bionic)
            continue;
        int result = pthread_mutex_destroy(&mutexes[i].lock);
        mutexes[i].address = NULL;
        os_unfair_lock_unlock(&mutex_init_lock);
        return result;
    }
    os_unfair_lock_unlock(&mutex_init_lock);
    return 0;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_mutex_lock(void *bionic)
{
    pthread_mutex_t *mutex = darwin_mutex(bionic);
    return mutex ? pthread_mutex_lock(mutex) : ENOMEM;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_mutex_unlock(void *bionic)
{
    pthread_mutex_t *mutex = darwin_mutex(bionic);
    return mutex ? pthread_mutex_unlock(mutex) : EINVAL;
}

SWITCH_BIONIC_EXPORT int switch_bionic_pthread_create(pthread_t *thread, const void *attributes, void *(*start)(void *),
                                                      void *argument)
{
    (void)attributes;
    return pthread_create(thread, NULL, start, argument);
}

SWITCH_BIONIC_EXPORT pthread_t switch_bionic_pthread_self(void)
{
    return pthread_self();
}
