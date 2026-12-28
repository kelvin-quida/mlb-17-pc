#ifndef MLB17_HLE_THREAD_H
#define MLB17_HLE_THREAD_H

#include "core/platform.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void *(PS4_ABI *HleGuestThreadEntry)(void *arg);
typedef void (*HleThreadLifecycleFn)(void);

typedef struct HleThreadHandle {
    PlatThread native;
    HleGuestThreadEntry guest_entry;
    void *guest_arg;
    char name[32];
    bool detached;
    bool active;
    bool is_main;
} HleThreadHandle;

typedef struct HleOnce {
    volatile int32_t state; /* 0 = uninit, 1 = running, 2 = done */
} HleOnce;

#define HLE_MAX_TLS_KEYS 64u

int32_t hle_thread_create(HleThreadHandle **out_thread,
                          HleGuestThreadEntry entry,
                          void *arg,
                          const char *name);
int32_t hle_thread_join(HleThreadHandle *thread, void **out_ret);
int32_t hle_thread_detach(HleThreadHandle *thread);
void hle_thread_exit(void *ret);
void hle_thread_yield(void);
uint64_t hle_thread_self_id(void);
HleThreadHandle *hle_thread_self(void);
int32_t hle_thread_once(HleOnce *once, void (PS4_ABI *init_fn)(void));

/* Per-thread key storage (POSIX pthread_key_* contract) */
int32_t hle_key_create(uint32_t *out_key, void (PS4_ABI *destructor)(void *));
int32_t hle_key_delete(uint32_t key);
int32_t hle_setspecific(uint32_t key, const void *value);
void *hle_getspecific(uint32_t key);
void hle_thread_keys_cleanup(void);
void hle_thread_set_lifecycle_hooks(HleThreadLifecycleFn on_init, HleThreadLifecycleFn on_exit);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_THREAD_H */
