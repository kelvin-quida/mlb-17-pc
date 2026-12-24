#include "hle/sync.h"
#include "core/orbis_error.h"
#include "core/profiler.h"

#include <string.h>

/* ---- Mutex ---- */
int32_t hle_mutex_init(HleMutex *m, HleMutexType type) {
    if (!m) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(m, 0, sizeof(*m));
    if (!plat_mutex_init(&m->inner)) return ORBIS_KERNEL_ERROR_ENOMEM;
    m->type = type;
    m->initialized = true;
    return ORBIS_OK;
}

int32_t hle_mutex_destroy(HleMutex *m) {
    if (!m || !m->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    if (m->owner_tid != 0) return ORBIS_KERNEL_ERROR_EBUSY;
    plat_mutex_destroy(&m->inner);
    m->initialized = false;
    return ORBIS_OK;
}

int32_t hle_mutex_lock(HleMutex *m) {
    if (!m || !m->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    uint64_t tid = plat_thread_current_id();

    if (m->owner_tid == tid) {
        if (m->type == HLE_MUTEX_RECURSIVE) {
            m->recursion++;
            PROF_ADD_MUTEX(false, 0);
            return ORBIS_OK;
        }
        if (m->type == HLE_MUTEX_ERRORCHECK) {
            return ORBIS_KERNEL_ERROR_EDEADLK;
        }
    }

    if (plat_mutex_trylock(&m->inner)) {
        PROF_ADD_MUTEX(false, 0);
    } else {
        uint64_t t0 = PROF_TIME_NOW();
        (void)t0;
        plat_mutex_lock(&m->inner);
        PROF_ADD_MUTEX(true, PROF_TIME_NOW() - t0);
    }
    m->owner_tid = tid;
    m->recursion = 1;
    return ORBIS_OK;
}

int32_t hle_mutex_trylock(HleMutex *m) {
    if (!m || !m->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    uint64_t tid = plat_thread_current_id();

    if (m->owner_tid == tid) {
        if (m->type == HLE_MUTEX_RECURSIVE) {
            m->recursion++;
            PROF_ADD_MUTEX(false, 0);
            return ORBIS_OK;
        }
        return ORBIS_KERNEL_ERROR_EBUSY;
    }

    if (!plat_mutex_trylock(&m->inner)) {
        PROF_ADD_MUTEX(true, 0);
        return ORBIS_KERNEL_ERROR_EBUSY;
    }
    PROF_ADD_MUTEX(false, 0);
    m->owner_tid = tid;
    m->recursion = 1;
    return ORBIS_OK;
}

int32_t hle_mutex_unlock(HleMutex *m) {
    if (!m || !m->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    uint64_t tid = plat_thread_current_id();

    if (m->owner_tid != tid) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (m->recursion > 1) {
        m->recursion--;
        return ORBIS_OK;
    }
    m->recursion = 0;
    m->owner_tid = 0;
    plat_mutex_unlock(&m->inner);
    return ORBIS_OK;
}

/* ---- Condition variable ---- */
int32_t hle_cond_init(HleCond *c) {
    if (!c) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(c, 0, sizeof(*c));
    if (!plat_cond_init(&c->inner)) return ORBIS_KERNEL_ERROR_ENOMEM;
    c->initialized = true;
    return ORBIS_OK;
}

int32_t hle_cond_destroy(HleCond *c) {
    if (!c || !c->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_cond_destroy(&c->inner);
    c->initialized = false;
    return ORBIS_OK;
}

int32_t hle_cond_wait(HleCond *c, HleMutex *m) {
    if (!c || !c->initialized || !m || !m->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    uint64_t saved_tid = m->owner_tid;
    uint32_t saved_rec = m->recursion;
    m->owner_tid = 0;
    m->recursion = 0;
    plat_cond_wait(&c->inner, &m->inner);
    m->owner_tid = saved_tid;
    m->recursion = saved_rec;
    return ORBIS_OK;
}

int32_t hle_cond_timedwait(HleCond *c, HleMutex *m, uint64_t timeout_us) {
    if (!c || !c->initialized || !m || !m->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    uint64_t saved_tid = m->owner_tid;
    uint32_t saved_rec = m->recursion;
    m->owner_tid = 0;
    m->recursion = 0;
    bool signaled = plat_cond_timedwait_ns(&c->inner, &m->inner, timeout_us * 1000ULL);
    m->owner_tid = saved_tid;
    m->recursion = saved_rec;
    return signaled ? ORBIS_OK : ORBIS_KERNEL_ERROR_ETIMEDOUT;
}

int32_t hle_cond_signal(HleCond *c) {
    if (!c || !c->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_cond_signal(&c->inner);
    return ORBIS_OK;
}

int32_t hle_cond_broadcast(HleCond *c) {
    if (!c || !c->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_cond_broadcast(&c->inner);
    return ORBIS_OK;
}

/* ---- RWLock ---- */
int32_t hle_rwlock_init(HleRwLock *rw) {
    if (!rw) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(rw, 0, sizeof(*rw));
    if (!plat_rwlock_init(&rw->inner)) return ORBIS_KERNEL_ERROR_ENOMEM;
    rw->initialized = true;
    return ORBIS_OK;
}

int32_t hle_rwlock_destroy(HleRwLock *rw) {
    if (!rw || !rw->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_rwlock_destroy(&rw->inner);
    rw->initialized = false;
    return ORBIS_OK;
}

int32_t hle_rwlock_rdlock(HleRwLock *rw) {
    if (!rw || !rw->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_rwlock_rdlock(&rw->inner);
    return ORBIS_OK;
}

int32_t hle_rwlock_tryrdlock(HleRwLock *rw) {
    if (!rw || !rw->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    return plat_rwlock_tryrdlock(&rw->inner) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EBUSY;
}

int32_t hle_rwlock_wrlock(HleRwLock *rw) {
    if (!rw || !rw->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_rwlock_wrlock(&rw->inner);
    return ORBIS_OK;
}

int32_t hle_rwlock_trywrlock(HleRwLock *rw) {
    if (!rw || !rw->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    return plat_rwlock_trywrlock(&rw->inner) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EBUSY;
}

int32_t hle_rwlock_unlock(HleRwLock *rw, bool is_writer) {
    if (!rw || !rw->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    if (is_writer) plat_rwlock_wrunlock(&rw->inner);
    else plat_rwlock_rdunlock(&rw->inner);
    return ORBIS_OK;
}

/* ---- Semaphore ---- */
int32_t hle_sema_create(HleSema *s, const char *name, int32_t init_count, int32_t max_count) {
    if (!s || init_count < 0 || max_count <= 0 || init_count > max_count) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    memset(s, 0, sizeof(*s));
    if (!plat_mutex_init(&s->lock)) return ORBIS_KERNEL_ERROR_ENOMEM;
    if (!plat_cond_init(&s->cond)) {
        plat_mutex_destroy(&s->lock);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    s->count = init_count;
    s->max_count = max_count;
    if (name) strncpy(s->name, name, sizeof(s->name) - 1);
    s->initialized = true;
    return ORBIS_OK;
}

int32_t hle_sema_delete(HleSema *s) {
    if (!s || !s->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&s->lock);
    s->canceled = true;
    plat_cond_broadcast(&s->cond);
    plat_mutex_unlock(&s->lock);
    plat_cond_destroy(&s->cond);
    plat_mutex_destroy(&s->lock);
    s->initialized = false;
    return ORBIS_OK;
}

int32_t hle_sema_wait(HleSema *s, int32_t need_count, uint32_t *timeout_us) {
    if (!s || !s->initialized || need_count <= 0 || need_count > s->max_count) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    plat_mutex_lock(&s->lock);
    uint64_t start_ns = plat_time_ns();
    uint64_t budget_ns = timeout_us ? ((uint64_t)(*timeout_us) * 1000ULL) : UINT64_MAX;
    int32_t rc = ORBIS_OK;

    s->waiters++;
    while (s->count < need_count && !s->canceled) {
        if (timeout_us) {
            uint64_t elapsed = plat_time_ns() - start_ns;
            if (elapsed >= budget_ns) {
                rc = ORBIS_KERNEL_ERROR_ETIMEDOUT;
                break;
            }
            if (!plat_cond_timedwait_ns(&s->cond, &s->lock, budget_ns - elapsed)) {
                rc = ORBIS_KERNEL_ERROR_ETIMEDOUT;
                break;
            }
        } else {
            plat_cond_wait(&s->cond, &s->lock);
        }
    }
    s->waiters--;

    if (rc == ORBIS_OK) {
        if (s->canceled) {
            rc = ORBIS_KERNEL_ERROR_ECANCELED;
        } else {
            s->count -= need_count;
        }
    }
    if (timeout_us) {
        uint64_t elapsed = plat_time_ns() - start_ns;
        *timeout_us = (elapsed >= budget_ns) ? 0u : (uint32_t)((budget_ns - elapsed) / 1000ULL);
    }
    plat_mutex_unlock(&s->lock);
    return rc;
}

int32_t hle_sema_poll(HleSema *s, int32_t need_count) {
    if (!s || !s->initialized || need_count <= 0) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&s->lock);
    int32_t rc = (s->count >= need_count) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EBUSY;
    if (rc == ORBIS_OK) s->count -= need_count;
    plat_mutex_unlock(&s->lock);
    return rc;
}

int32_t hle_sema_signal(HleSema *s, int32_t signal_count) {
    if (!s || !s->initialized || signal_count <= 0) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&s->lock);
    if ((int64_t)s->count + (int64_t)signal_count > (int64_t)s->max_count) {
        plat_mutex_unlock(&s->lock);
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    s->count += signal_count;
    plat_cond_broadcast(&s->cond);
    plat_mutex_unlock(&s->lock);
    return ORBIS_OK;
}

int32_t hle_sema_cancel(HleSema *s, int32_t set_count, int32_t *out_waiters) {
    if (!s || !s->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&s->lock);
    if (out_waiters) *out_waiters = (int32_t)s->waiters;
    s->canceled = true;
    if (set_count >= 0 && set_count <= s->max_count) s->count = set_count;
    plat_cond_broadcast(&s->cond);
    plat_mutex_unlock(&s->lock);
    return ORBIS_OK;
}

/* ---- Kernel Event Queue ---- */
int32_t hle_equeue_create(HleEqueue *eq, const char *name) {
    if (!eq) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(eq, 0, sizeof(*eq));
    if (!plat_mutex_init(&eq->lock)) return ORBIS_KERNEL_ERROR_ENOMEM;
    if (!plat_cond_init(&eq->cond)) {
        plat_mutex_destroy(&eq->lock);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    if (name) strncpy(eq->name, name, sizeof(eq->name) - 1);
    eq->initialized = true;
    return ORBIS_OK;
}

int32_t hle_equeue_delete(HleEqueue *eq) {
    if (!eq || !eq->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_cond_destroy(&eq->cond);
    plat_mutex_destroy(&eq->lock);
    eq->initialized = false;
    return ORBIS_OK;
}

int32_t hle_equeue_add_user_event(HleEqueue *eq, uintptr_t id, void *udata) {
    if (!eq || !eq->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&eq->lock);
    for (size_t i = 0; i < HLE_MAX_EQUEUE_EVENTS; ++i) {
        if (eq->events[i].active && eq->events[i].ident == id) {
            eq->events[i].udata = udata;
            plat_mutex_unlock(&eq->lock);
            return ORBIS_OK;
        }
    }
    for (size_t i = 0; i < HLE_MAX_EQUEUE_EVENTS; ++i) {
        if (!eq->events[i].active) {
            eq->events[i].active = true;
            eq->events[i].ident = id;
            eq->events[i].udata = udata;
            eq->events[i].triggered = false;
            eq->events[i].data = 0;
            plat_mutex_unlock(&eq->lock);
            return ORBIS_OK;
        }
    }
    plat_mutex_unlock(&eq->lock);
    return ORBIS_KERNEL_ERROR_ENOMEM;
}

int32_t hle_equeue_delete_user_event(HleEqueue *eq, uintptr_t id) {
    if (!eq || !eq->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&eq->lock);
    for (size_t i = 0; i < HLE_MAX_EQUEUE_EVENTS; ++i) {
        if (eq->events[i].active && eq->events[i].ident == id) {
            memset(&eq->events[i], 0, sizeof(eq->events[i]));
            plat_mutex_unlock(&eq->lock);
            return ORBIS_OK;
        }
    }
    plat_mutex_unlock(&eq->lock);
    return ORBIS_KERNEL_ERROR_ENOENT;
}

int32_t hle_equeue_trigger_user_event(HleEqueue *eq, uintptr_t id, void *udata) {
    if (!eq || !eq->initialized) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&eq->lock);
    for (size_t i = 0; i < HLE_MAX_EQUEUE_EVENTS; ++i) {
        if (eq->events[i].active && eq->events[i].ident == id) {
            eq->events[i].triggered = true;
            eq->events[i].udata = udata;
            eq->events[i].data++;
            plat_cond_broadcast(&eq->cond);
            plat_mutex_unlock(&eq->lock);
            return ORBIS_OK;
        }
    }
    plat_mutex_unlock(&eq->lock);
    return ORBIS_KERNEL_ERROR_ENOENT;
}

int32_t hle_equeue_wait(HleEqueue *eq, HleKevent *out_ev, int max_events,
                        int *out_count, uint32_t *timeout_us) {
    if (!eq || !eq->initialized || !out_ev || max_events <= 0 || !out_count) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *out_count = 0;
    plat_mutex_lock(&eq->lock);
    uint64_t start_ns = plat_time_ns();
    uint64_t budget_ns = timeout_us ? ((uint64_t)(*timeout_us) * 1000ULL) : UINT64_MAX;

    for (;;) {
        int found = 0;
        for (size_t i = 0; i < HLE_MAX_EQUEUE_EVENTS && found < max_events; ++i) {
            if (eq->events[i].active && eq->events[i].triggered) {
                memset(&out_ev[found], 0, sizeof(HleKevent));
                out_ev[found].ident = eq->events[i].ident;
                out_ev[found].filter = -11; /* EVFILT_USER */
                out_ev[found].data = eq->events[i].data;
                out_ev[found].udata = eq->events[i].udata;
                eq->events[i].triggered = false;
                eq->events[i].data = 0;
                found++;
            }
        }
        if (found > 0) {
            *out_count = found;
            plat_mutex_unlock(&eq->lock);
            return ORBIS_OK;
        }
        if (timeout_us) {
            uint64_t elapsed = plat_time_ns() - start_ns;
            if (elapsed >= budget_ns) {
                plat_mutex_unlock(&eq->lock);
                return ORBIS_KERNEL_ERROR_ETIMEDOUT;
            }
            if (!plat_cond_timedwait_ns(&eq->cond, &eq->lock, budget_ns - elapsed)) {
                plat_mutex_unlock(&eq->lock);
                return ORBIS_KERNEL_ERROR_ETIMEDOUT;
            }
        } else {
            plat_cond_wait(&eq->cond, &eq->lock);
        }
    }
}
