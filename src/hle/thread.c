#include "hle/thread.h"
#include "core/diag.h"
#include "core/orbis_error.h"
#include "core/tracy_bridge.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

typedef struct KeySlot {
    void (PS4_ABI *destructor)(void *);
    bool used;
} KeySlot;

static KeySlot g_keys[HLE_MAX_TLS_KEYS];
static _Atomic int g_key_lock = 0;
static _Thread_local void *tl_key_vals[HLE_MAX_TLS_KEYS];
static _Thread_local HleThreadHandle *tl_self_thread = NULL;
static HleThreadLifecycleFn g_on_thread_init = NULL;
static HleThreadLifecycleFn g_on_thread_exit = NULL;

void hle_thread_set_lifecycle_hooks(HleThreadLifecycleFn on_init, HleThreadLifecycleFn on_exit) {
    g_on_thread_init = on_init;
    g_on_thread_exit = on_exit;
}

static void key_spin_lock(void) {
    while (atomic_exchange_explicit(&g_key_lock, 1, memory_order_acquire) != 0) {
        plat_thread_yield();
    }
}

static void key_spin_unlock(void) {
    atomic_store_explicit(&g_key_lock, 0, memory_order_release);
}

static void *guest_thread_trampoline(void *param) {
    HleThreadHandle *h = (HleThreadHandle *)param;
    tl_self_thread = h;
    plat_init_guest_fpu();
    if (g_on_thread_init) g_on_thread_init();
    if (h->name[0]) plat_thread_set_name(h->name);
    diag_thread_register(DIAG_THREAD_GUEST,
                         h->name[0] ? h->name : "guest_unnamed",
                         (uint64_t)(uintptr_t)h->guest_entry);
    MLB17_TRACY_THREAD_NAME(h->name[0] ? h->name : "guest_unnamed");
    void *ret = h->guest_entry(h->guest_arg);
    hle_thread_keys_cleanup();
    diag_thread_unregister();
    if (g_on_thread_exit) g_on_thread_exit();
    return ret;
}

int32_t hle_thread_create(HleThreadHandle **out_thread,
                          HleGuestThreadEntry entry,
                          void *arg,
                          const char *name) {
    if (!out_thread || !entry) return ORBIS_KERNEL_ERROR_EINVAL;
    HleThreadHandle *h = (HleThreadHandle *)calloc(1, sizeof(HleThreadHandle));
    if (!h) return ORBIS_KERNEL_ERROR_ENOMEM;
    h->guest_entry = entry;
    h->guest_arg = arg;
    if (name) strncpy(h->name, name, sizeof(h->name) - 1);
    h->active = true;

    *out_thread = h;
    if (!plat_thread_create(&h->native, guest_thread_trampoline, h)) {
        *out_thread = NULL;
        free(h);
        return ORBIS_KERNEL_ERROR_EAGAIN;
    }
    return ORBIS_OK;
}

int32_t hle_thread_join(HleThreadHandle *thread, void **out_ret) {
    if (!thread || !thread->active || thread->detached || thread->is_main) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    bool ok = plat_thread_join(&thread->native, out_ret);
    thread->active = false;
    free(thread);
    return ok ? ORBIS_OK : ORBIS_KERNEL_ERROR_ESRCH;
}

int32_t hle_thread_detach(HleThreadHandle *thread) {
    if (!thread || !thread->active || thread->detached) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    thread->detached = true;
    plat_thread_detach(&thread->native);
    return ORBIS_OK;
}

void hle_thread_exit(void *ret) {
    hle_thread_keys_cleanup();
    diag_thread_unregister();
    if (g_on_thread_exit) g_on_thread_exit();
#ifdef _WIN32
    (void)ret;
    ExitThread(0);
#else
    pthread_exit(ret);
#endif
}

void hle_thread_yield(void) {
    diag_thread_record_yield();
    plat_thread_yield();
}

uint64_t hle_thread_self_id(void) {
    return plat_thread_current_id();
}

HleThreadHandle *hle_thread_self(void) {
    if (tl_self_thread) return tl_self_thread;
    HleThreadHandle *h = (HleThreadHandle *)calloc(1, sizeof(HleThreadHandle));
    if (!h) return NULL;
    h->active = true;
    h->detached = true;
    h->is_main = true;
    strncpy(h->name, "main", sizeof(h->name) - 1);
    tl_self_thread = h;
    return h;
}

int32_t hle_thread_once(HleOnce *once, void (PS4_ABI *init_fn)(void)) {
    if (!once || !init_fn) return ORBIS_KERNEL_ERROR_EINVAL;
    _Atomic int32_t *st = (_Atomic int32_t *)&once->state;
    for (;;) {
        int32_t cur = atomic_load_explicit(st, memory_order_acquire);
        if (cur == 2) return ORBIS_OK;
        int32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(st, &expected, 1,
                                                    memory_order_acq_rel,
                                                    memory_order_acquire)) {
            init_fn();
            atomic_store_explicit(st, 2, memory_order_release);
            return ORBIS_OK;
        }
        plat_thread_yield();
    }
}

int32_t hle_key_create(uint32_t *out_key, void (PS4_ABI *destructor)(void *)) {
    if (!out_key) return ORBIS_KERNEL_ERROR_EINVAL;
    key_spin_lock();
    for (uint32_t i = 0; i < HLE_MAX_TLS_KEYS; ++i) {
        if (!g_keys[i].used) {
            g_keys[i].used = true;
            g_keys[i].destructor = destructor;
            *out_key = i;
            key_spin_unlock();
            return ORBIS_OK;
        }
    }
    key_spin_unlock();
    return ORBIS_KERNEL_ERROR_EAGAIN;
}

int32_t hle_key_delete(uint32_t key) {
    if (key >= HLE_MAX_TLS_KEYS) return ORBIS_KERNEL_ERROR_EINVAL;
    key_spin_lock();
    if (!g_keys[key].used) {
        key_spin_unlock();
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    g_keys[key].used = false;
    g_keys[key].destructor = NULL;
    key_spin_unlock();
    return ORBIS_OK;
}

int32_t hle_setspecific(uint32_t key, const void *value) {
    if (key >= HLE_MAX_TLS_KEYS) return ORBIS_KERNEL_ERROR_EINVAL;
    tl_key_vals[key] = (void *)value;
    return ORBIS_OK;
}

void *hle_getspecific(uint32_t key) {
    if (key >= HLE_MAX_TLS_KEYS) return NULL;
    return tl_key_vals[key];
}

void hle_thread_keys_cleanup(void) {
    for (int pass = 0; pass < 4; ++pass) {
        bool any = false;
        for (uint32_t i = 0; i < HLE_MAX_TLS_KEYS; ++i) {
            void *val = tl_key_vals[i];
            if (!val) continue;
            key_spin_lock();
            void (PS4_ABI *dtor)(void *) = g_keys[i].used ? g_keys[i].destructor : NULL;
            key_spin_unlock();
            if (dtor) {
                tl_key_vals[i] = NULL;
                dtor(val);
                any = true;
            }
        }
        if (!any) break;
    }
}
