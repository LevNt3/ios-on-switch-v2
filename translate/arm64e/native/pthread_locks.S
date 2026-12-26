/* Native ARMv8.0 leaf LL/SC fast paths for libsystem_pthread.dylib mutexes (24B119). */
#include "pthread_mutex_fast.h"

.text

SWITCH_PM_LOCK_FN _switch_pthread_mutex_lock, 0, 1, _dsc_pthread_mutex_lock_slow
SWITCH_PM_UNLOCK_FN _switch_pthread_mutex_unlock, 0, 1, _dsc_pthread_mutex_unlock_slow, _dsc_pthread_mutex_unlock_prologue
SWITCH_PM_TRYLOCK_FN _switch_pthread_mutex_trylock, 0, 0, 16, L_pmt_badsig, L_pmt_rec

L_pmt_badsig:
    mov     w1, #1
    b       _dsc_pthread_mutex_trylock_badsig
L_pmt_rec:
    mov     w1, #1
    b       _dsc_pthread_mutex_trylock_rec
