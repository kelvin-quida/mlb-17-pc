#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static LogLevel g_min_level =
#if defined(MLB17_ENABLE_DIAGNOSTICS) && (MLB17_ENABLE_DIAGNOSTICS == 1)
    LOG_INFO;
#else
    LOG_WARN;
#endif
static bool g_buffered = false;
static uint64_t g_start_ns = 0;

static const char *const k_level_names[] = {
    "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL"
};

static const char *const k_cat_names[LOG_CAT_COUNT] = {
    "CORE", "LOADER", "VMEM", "SYNC", "THREAD", "VFS",
    "HLE", "PM4", "GCN", "VK", "PROF"
};

const char *log_level_name(LogLevel level) {
    if ((int)level < 0 || level > LOG_FATAL) return "?";
    return k_level_names[(int)level];
}

const char *log_cat_name(LogCategory cat) {
    if ((int)cat < 0 || cat >= LOG_CAT_COUNT) return "?";
    return k_cat_names[(int)cat];
}

void log_init(LogLevel min_level, bool buffered) {
    if (g_start_ns == 0) {
        g_start_ns = plat_time_ns();
    }
    g_min_level = min_level;
    g_buffered = buffered;

    const char *env_buf = getenv("MLB17_LOG_BUFFER");
    if (env_buf) {
        g_buffered = (strcmp(env_buf, "0") != 0);
    }
    const char *env_lvl = getenv("MLB17_LOG_LEVEL");
    if (env_lvl) {
        if (strcmp(env_lvl, "trace") == 0) g_min_level = LOG_TRACE;
        else if (strcmp(env_lvl, "debug") == 0) g_min_level = LOG_DEBUG;
        else if (strcmp(env_lvl, "info") == 0) g_min_level = LOG_INFO;
        else if (strcmp(env_lvl, "warn") == 0) g_min_level = LOG_WARN;
        else if (strcmp(env_lvl, "error") == 0) g_min_level = LOG_ERROR;
    }
}

void log_set_level(LogLevel min_level) { g_min_level = min_level; }
LogLevel log_get_level(void) { return g_min_level; }
void log_set_buffered(bool buffered) { g_buffered = buffered; }

void log_flush(void) {
    fflush(stderr);
}

void log_write(LogLevel level, LogCategory cat, const char *fmt, ...) {
    if (level < g_min_level) return;
    if (g_start_ns == 0) g_start_ns = plat_time_ns();

    uint64_t elapsed_ms = (plat_time_ns() - g_start_ns) / 1000000ULL;
    uint64_t tid = plat_thread_current_id();

    char buf[2048];
    int head = snprintf(buf, sizeof(buf), "[%7llu ms][T%llu][%-5s][%-6s] ",
                        (unsigned long long)elapsed_ms,
                        (unsigned long long)tid,
                        log_level_name(level),
                        log_cat_name(cat));
    if (head < 0) return;
    size_t pos = (size_t)head;
    if (pos >= sizeof(buf) - 2) pos = sizeof(buf) - 2;

    va_list args;
    va_start(args, fmt);
    int body = vsnprintf(buf + pos, sizeof(buf) - pos - 1, fmt, args);
    va_end(args);

    if (body > 0) {
        size_t blen = (size_t)body;
        if (pos + blen >= sizeof(buf) - 1) pos = sizeof(buf) - 2;
        else pos += blen;
    }
    if (pos == 0 || buf[pos - 1] != '\n') {
        buf[pos++] = '\n';
    }
    buf[pos] = '\0';

    fputs(buf, stderr);
    if (!g_buffered || level >= LOG_WARN) {
        fflush(stderr);
    }
}

/* Shared platform helpers & error mapping */
uint64_t plat_align_up(uint64_t value, uint64_t align) {
    if (align == 0) return value;
    uint64_t rem = value % align;
    return rem ? (value + (align - rem)) : value;
}

uint64_t plat_align_down(uint64_t value, uint64_t align) {
    if (align == 0) return value;
    return value - (value % align);
}

bool plat_is_aligned(uint64_t value, uint64_t align) {
    if (align == 0) return true;
    return (value % align) == 0;
}

int32_t orbis_errno_from_host(int host_errno) {
    switch (host_errno) {
    case 0:            return 0;
    case EPERM:        return ORBIS_POSIX_EPERM;
    case ENOENT:       return ORBIS_POSIX_ENOENT;
    case ESRCH:        return ORBIS_POSIX_ESRCH;
    case EINTR:        return ORBIS_POSIX_EINTR;
    case EIO:          return ORBIS_POSIX_EIO;
    case EBADF:        return ORBIS_POSIX_EBADF;
    case EDEADLK:      return ORBIS_POSIX_EDEADLK;
    case ENOMEM:       return ORBIS_POSIX_ENOMEM;
    case EACCES:       return ORBIS_POSIX_EACCES;
    case EFAULT:       return ORBIS_POSIX_EFAULT;
    case EBUSY:        return ORBIS_POSIX_EBUSY;
    case EEXIST:       return ORBIS_POSIX_EEXIST;
    case ENOTDIR:      return ORBIS_POSIX_ENOTDIR;
    case EISDIR:       return ORBIS_POSIX_EISDIR;
    case EINVAL:       return ORBIS_POSIX_EINVAL;
    case EMFILE:       return ORBIS_POSIX_EMFILE;
    case ENOSPC:       return ORBIS_POSIX_ENOSPC;
    case EROFS:        return ORBIS_POSIX_EROFS;
    case EAGAIN:       return ORBIS_POSIX_EAGAIN;
#ifdef EOPNOTSUPP
    case EOPNOTSUPP:   return ORBIS_POSIX_EOPNOTSUPP;
#endif
#ifdef ETIMEDOUT
    case ETIMEDOUT:    return ORBIS_POSIX_ETIMEDOUT;
#endif
    case ENAMETOOLONG: return ORBIS_POSIX_ENAMETOOLONG;
    case ENOTEMPTY:    return ORBIS_POSIX_ENOTEMPTY;
    case ENOSYS:       return ORBIS_POSIX_ENOSYS;
#ifdef ECANCELED
    case ECANCELED:    return ORBIS_POSIX_ECANCELED;
#endif
#ifdef EOVERFLOW
    case EOVERFLOW:    return ORBIS_POSIX_EOVERFLOW;
#endif
    default:           return ORBIS_POSIX_EINVAL;
    }
}

int32_t orbis_kernel_err_from_host(int host_errno) {
    if (host_errno == 0) return ORBIS_OK;
    return (int32_t)(0x80020000u | (uint32_t)orbis_errno_from_host(host_errno));
}

const char *orbis_error_name(int32_t code) {
    switch (code) {
    case ORBIS_OK:                      return "ORBIS_OK";
    case ORBIS_KERNEL_ERROR_EPERM:      return "EPERM";
    case ORBIS_KERNEL_ERROR_ENOENT:     return "ENOENT";
    case ORBIS_KERNEL_ERROR_ESRCH:      return "ESRCH";
    case ORBIS_KERNEL_ERROR_EINTR:      return "EINTR";
    case ORBIS_KERNEL_ERROR_EIO:        return "EIO";
    case ORBIS_KERNEL_ERROR_EBADF:      return "EBADF";
    case ORBIS_KERNEL_ERROR_EDEADLK:    return "EDEADLK";
    case ORBIS_KERNEL_ERROR_ENOMEM:     return "ENOMEM";
    case ORBIS_KERNEL_ERROR_EACCES:     return "EACCES";
    case ORBIS_KERNEL_ERROR_EFAULT:     return "EFAULT";
    case ORBIS_KERNEL_ERROR_EBUSY:      return "EBUSY";
    case ORBIS_KERNEL_ERROR_EEXIST:     return "EEXIST";
    case ORBIS_KERNEL_ERROR_ENOTDIR:    return "ENOTDIR";
    case ORBIS_KERNEL_ERROR_EISDIR:     return "EISDIR";
    case ORBIS_KERNEL_ERROR_EINVAL:     return "EINVAL";
    case ORBIS_KERNEL_ERROR_EMFILE:     return "EMFILE";
    case ORBIS_KERNEL_ERROR_ENOSPC:     return "ENOSPC";
    case ORBIS_KERNEL_ERROR_EROFS:      return "EROFS";
    case ORBIS_KERNEL_ERROR_EAGAIN:     return "EAGAIN";
    case ORBIS_KERNEL_ERROR_EOPNOTSUPP: return "EOPNOTSUPP";
    case ORBIS_KERNEL_ERROR_ETIMEDOUT:  return "ETIMEDOUT";
    case ORBIS_KERNEL_ERROR_ENOSYS:     return "ENOSYS";
    case ORBIS_KERNEL_ERROR_ECANCELED:  return "ECANCELED";
    case ORBIS_KERNEL_ERROR_EOVERFLOW:  return "EOVERFLOW";
    default:                            return "UNKNOWN_ORBIS_ERROR";
    }
}
