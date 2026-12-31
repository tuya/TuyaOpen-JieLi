/**
 * @file jieli_wakeup_internal.h
 * @brief Internal wakeup state shared between tkl_wakeup.c and tkl_sleep.c.
 * @copyright Copyright (c) 2026 Tuya Inc. All Rights Reserved.
 */

#ifndef JIELI_WAKEUP_INTERNAL_H
#define JIELI_WAKEUP_INTERNAL_H

#include "tuya_cloud_types.h"

#include "tkl_mutex.h"
#include "tuya_error_code.h"

/* Concurrent first callers must all lock the same object. */
static inline OPERATE_RET jieli_pm_lock(TKL_MUTEX_HANDLE *slot)
{
    TKL_MUTEX_HANDLE mutex = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (mutex == NULL) {
        OPERATE_RET rt = tkl_mutex_create_init(&mutex);
        if (rt != OPRT_OK) {
            return rt;
        }
        if (!__sync_bool_compare_and_swap(slot, NULL, mutex)) {
            tkl_mutex_release(mutex);
            mutex = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
        }
    }
    return tkl_mutex_lock(mutex);
}

OPERATE_RET jieli_wakeup_poweroff(void (*prepare)(void));

#endif /* JIELI_WAKEUP_INTERNAL_H */
