#include "core/log.h"
#include "core/orbis_error.h"
#include "hle/sync.h"
#include "hle/thread.h"
#include "test_check.h"

#include <stdatomic.h>
#include <string.h>

typedef struct WorkerCtx {
    HleMutex *mtx;
    HleSema *sema;
    HleEqueue *eq;
    uint32_t tls_key;
    int shared_counter;
    _Atomic int once_hits;
    HleOnce *once;
    HleThreadHandle *expected_handles[4];
    HleThreadHandle *observed_handles[4];
} WorkerCtx;

typedef struct WorkerArg {
    WorkerCtx *ctx;
    int idx;
} WorkerArg;

static HleOnce g_once = {0};
static _Atomic int g_once_counter = 0;

static PS4_ABI void once_init_fn(void) {
    atomic_fetch_add(&g_once_counter, 1);
}

static PS4_ABI void *worker_entry(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    WorkerCtx *ctx = wa->ctx;
    HleThreadHandle *self = hle_thread_self();
    TEST_CHECK(self != NULL);
    TEST_CHECK(self == ctx->expected_handles[wa->idx]);
    ctx->observed_handles[wa->idx] = self;
    TEST_CHECK(plat_get_mxcsr() == 0x1F80u);
    TEST_CHECK(hle_thread_once(ctx->once, once_init_fn) == ORBIS_OK);
    TEST_CHECK(hle_setspecific(ctx->tls_key, arg) == ORBIS_OK);
    TEST_CHECK(hle_getspecific(ctx->tls_key) == arg);

    for (int i = 0; i < 1000; ++i) {
        TEST_CHECK(hle_mutex_lock(ctx->mtx) == ORBIS_OK);
        ctx->shared_counter++;
        TEST_CHECK(hle_mutex_unlock(ctx->mtx) == ORBIS_OK);
    }
    TEST_CHECK(hle_sema_signal(ctx->sema, 1) == ORBIS_OK);
    return (void *)(uintptr_t)0x1717ULL;
}

static void test_mutex_contracts(void) {
    HleMutex rm, em;
    TEST_CHECK(hle_mutex_init(&rm, HLE_MUTEX_RECURSIVE) == ORBIS_OK);
    TEST_CHECK(hle_mutex_lock(&rm) == ORBIS_OK);
    TEST_CHECK(hle_mutex_lock(&rm) == ORBIS_OK);
    TEST_CHECK(hle_mutex_unlock(&rm) == ORBIS_OK);
    TEST_CHECK(hle_mutex_destroy(&rm) == ORBIS_KERNEL_ERROR_EBUSY);
    TEST_CHECK(hle_mutex_unlock(&rm) == ORBIS_OK);
    TEST_CHECK(hle_mutex_destroy(&rm) == ORBIS_OK);

    TEST_CHECK(hle_mutex_init(&em, HLE_MUTEX_ERRORCHECK) == ORBIS_OK);
    TEST_CHECK(hle_mutex_lock(&em) == ORBIS_OK);
    TEST_CHECK(hle_mutex_lock(&em) == ORBIS_KERNEL_ERROR_EDEADLK);
    TEST_CHECK(hle_mutex_trylock(&em) == ORBIS_KERNEL_ERROR_EBUSY);
    TEST_CHECK(hle_mutex_unlock(&em) == ORBIS_OK);
    TEST_CHECK(hle_mutex_unlock(&em) == ORBIS_KERNEL_ERROR_EPERM);
    TEST_CHECK(hle_mutex_destroy(&em) == ORBIS_OK);
}

static void test_rwlock_sema_equeue_and_threads(void) {
    HleRwLock rw;
    TEST_CHECK(hle_rwlock_init(&rw) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_rdlock(&rw) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_tryrdlock(&rw) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_unlock(&rw, false) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_unlock(&rw, false) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_wrlock(&rw) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_unlock(&rw, true) == ORBIS_OK);
    /* Verify scePthreadRwlockUnlock-style call (is_writer=false) releases an exclusive write lock */
    TEST_CHECK(hle_rwlock_wrlock(&rw) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_unlock(&rw, false) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_tryrdlock(&rw) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_unlock(&rw, false) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_trywrlock(&rw) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_unlock(&rw, false) == ORBIS_OK);
    TEST_CHECK(hle_rwlock_destroy(&rw) == ORBIS_OK);

    HleMutex mtx;
    HleSema sema;
    HleEqueue eq;
    TEST_CHECK(hle_mutex_init(&mtx, HLE_MUTEX_NORMAL) == ORBIS_OK);
    TEST_CHECK(hle_sema_create(&sema, "test_sema", 0, 8) == ORBIS_OK);
    TEST_CHECK(hle_sema_poll(&sema, 1) == ORBIS_KERNEL_ERROR_EBUSY);
    uint32_t tmo = 10000; /* 10 ms */
    TEST_CHECK(hle_sema_wait(&sema, 1, &tmo) == ORBIS_KERNEL_ERROR_ETIMEDOUT);

    TEST_CHECK(hle_equeue_create(&eq, "test_eq") == ORBIS_OK);
    TEST_CHECK(hle_equeue_add_user_event(&eq, 0x42, (void *)(uintptr_t)0x99) == ORBIS_OK);
    TEST_CHECK(hle_equeue_trigger_user_event(&eq, 0x42, (void *)(uintptr_t)0x77) == ORBIS_OK);
    HleKevent ev;
    int got = 0;
    uint32_t eq_tmo = 10000;
    TEST_CHECK(hle_equeue_wait(&eq, &ev, 1, &got, &eq_tmo) == ORBIS_OK);
    TEST_CHECK(got == 1 && ev.ident == 0x42 && ev.udata == (void *)(uintptr_t)0x77);
    TEST_CHECK(hle_equeue_delete(&eq) == ORBIS_OK);

    uint32_t key = 0;
    TEST_CHECK(hle_key_create(&key, NULL) == ORBIS_OK);

    WorkerCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mtx = &mtx;
    ctx.sema = &sema;
    ctx.tls_key = key;
    ctx.once = &g_once;

    HleThreadHandle *main_self = hle_thread_self();
    TEST_CHECK(main_self != NULL);
    TEST_CHECK(hle_thread_self() == main_self);
    TEST_CHECK(hle_thread_join(main_self, NULL) == ORBIS_KERNEL_ERROR_EINVAL);

    HleThreadHandle *threads[4];
    WorkerArg wargs[4];
    for (int i = 0; i < 4; ++i) {
        wargs[i].ctx = &ctx;
        wargs[i].idx = i;
        TEST_CHECK(hle_thread_create(&ctx.expected_handles[i], worker_entry, &wargs[i], "mlb17_worker") == ORBIS_OK);
        threads[i] = ctx.expected_handles[i];
    }
    TEST_CHECK(hle_sema_wait(&sema, 4, NULL) == ORBIS_OK);
    for (int i = 0; i < 4; ++i) {
        void *ret = NULL;
        TEST_CHECK(hle_thread_join(threads[i], &ret) == ORBIS_OK);
        TEST_CHECK(ret == (void *)(uintptr_t)0x1717ULL);
        TEST_CHECK(ctx.observed_handles[i] == ctx.expected_handles[i]);
        TEST_CHECK(ctx.observed_handles[i] != main_self);
    }

    TEST_CHECK(ctx.shared_counter == 4000);
    TEST_CHECK(atomic_load(&g_once_counter) == 1);

    TEST_CHECK(hle_key_delete(key) == ORBIS_OK);
    TEST_CHECK(hle_sema_delete(&sema) == ORBIS_OK);
    TEST_CHECK(hle_mutex_destroy(&mtx) == ORBIS_OK);
}

int main(void) {
    log_init(LOG_INFO, false);
    test_mutex_contracts();
    test_rwlock_sema_equeue_and_threads();
    LOG_INFO_MSG(LOG_CAT_SYNC, "test_sync_thread PASSED");
    return 0;
}
