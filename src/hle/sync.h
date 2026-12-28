#ifndef MLB17_HLE_SYNC_H
#define MLB17_HLE_SYNC_H

#include "core/platform.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum HleMutexType {
    HLE_MUTEX_NORMAL     = 0,
    HLE_MUTEX_RECURSIVE  = 1,
    HLE_MUTEX_ERRORCHECK = 2
} HleMutexType;

typedef struct HleMutex {
    PlatMutex inner;
    HleMutexType type;
    uint64_t owner_tid;
    uint32_t recursion;
    bool initialized;
} HleMutex;

typedef struct HleCond {
    PlatCond inner;
    bool initialized;
} HleCond;

typedef struct HleRwLock {
    PlatRwLock inner;
    uint64_t writer_tid;
    bool initialized;
} HleRwLock;

typedef struct HleSema {
    PlatMutex lock;
    PlatCond cond;
    int32_t count;
    int32_t max_count;
    uint32_t waiters;
    bool canceled;
    bool initialized;
    char name[32];
} HleSema;

typedef struct HleUserEvent {
    uintptr_t ident;
    void *udata;
    int64_t data;
    bool triggered;
    bool active;
} HleUserEvent;

#define HLE_MAX_EQUEUE_EVENTS 32u

typedef struct HleEqueue {
    PlatMutex lock;
    PlatCond cond;
    HleUserEvent events[HLE_MAX_EQUEUE_EVENTS];
    bool initialized;
    char name[32];
} HleEqueue;

typedef struct HleKevent {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    void *udata;
} HleKevent;

/* Mutex */
int32_t hle_mutex_init(HleMutex *m, HleMutexType type);
int32_t hle_mutex_destroy(HleMutex *m);
int32_t hle_mutex_lock(HleMutex *m);
int32_t hle_mutex_trylock(HleMutex *m);
int32_t hle_mutex_unlock(HleMutex *m);

/* Condition variable */
int32_t hle_cond_init(HleCond *c);
int32_t hle_cond_destroy(HleCond *c);
int32_t hle_cond_wait(HleCond *c, HleMutex *m);
int32_t hle_cond_timedwait(HleCond *c, HleMutex *m, uint64_t timeout_us);
int32_t hle_cond_signal(HleCond *c);
int32_t hle_cond_broadcast(HleCond *c);

/* RWLock */
int32_t hle_rwlock_init(HleRwLock *rw);
int32_t hle_rwlock_destroy(HleRwLock *rw);
int32_t hle_rwlock_rdlock(HleRwLock *rw);
int32_t hle_rwlock_tryrdlock(HleRwLock *rw);
int32_t hle_rwlock_wrlock(HleRwLock *rw);
int32_t hle_rwlock_trywrlock(HleRwLock *rw);
int32_t hle_rwlock_unlock(HleRwLock *rw, bool is_writer);

/* Semaphore */
int32_t hle_sema_create(HleSema *s, const char *name, int32_t init_count, int32_t max_count);
int32_t hle_sema_delete(HleSema *s);
int32_t hle_sema_wait(HleSema *s, int32_t need_count, uint32_t *timeout_us);
int32_t hle_sema_poll(HleSema *s, int32_t need_count);
int32_t hle_sema_signal(HleSema *s, int32_t signal_count);
int32_t hle_sema_cancel(HleSema *s, int32_t set_count, int32_t *out_waiters);

/* Kernel event queue (user events) */
int32_t hle_equeue_create(HleEqueue *eq, const char *name);
int32_t hle_equeue_delete(HleEqueue *eq);
int32_t hle_equeue_add_user_event(HleEqueue *eq, uintptr_t id, void *udata);
int32_t hle_equeue_delete_user_event(HleEqueue *eq, uintptr_t id);
int32_t hle_equeue_trigger_user_event(HleEqueue *eq, uintptr_t id, void *udata);
int32_t hle_equeue_wait(HleEqueue *eq, HleKevent *out_ev, int max_events,
                        int *out_count, uint32_t *timeout_us);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_SYNC_H */
