#include "hle/libc_internal.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint8_t g_fake_stdout[64];
static uint32_t g_need_sce_libc_internal = 1u;

static void tm_host_to_orbis(const struct tm *src, OrbisTm *dst) {
    dst->tm_sec = src->tm_sec;
    dst->tm_min = src->tm_min;
    dst->tm_hour = src->tm_hour;
    dst->tm_mday = src->tm_mday;
    dst->tm_mon = src->tm_mon;
    dst->tm_year = src->tm_year;
    dst->tm_wday = src->tm_wday;
    dst->tm_yday = src->tm_yday;
    dst->tm_isdst = src->tm_isdst;
    dst->tm_gmtoff = 0;
    dst->tm_zone = "UTC";
}

static void tm_orbis_to_host(const OrbisTm *src, struct tm *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->tm_sec = src->tm_sec;
    dst->tm_min = src->tm_min;
    dst->tm_hour = src->tm_hour;
    dst->tm_mday = src->tm_mday;
    dst->tm_mon = src->tm_mon;
    dst->tm_year = src->tm_year;
    dst->tm_wday = src->tm_wday;
    dst->tm_yday = src->tm_yday;
    dst->tm_isdst = src->tm_isdst;
}

static PS4_ABI void *lc_malloc(size_t sz) { return malloc(sz); }
static PS4_ABI void lc_free(void *p) { free(p); }
static PS4_ABI void *lc_memcpy(void *dst, const void *src, size_t n) { return memcpy(dst, src, n); }
static PS4_ABI void *lc_memset(void *dst, int c, size_t n) { return memset(dst, c, n); }
static PS4_ABI void lc_cxa_finalize(void *dso) { (void)dso; }
static PS4_ABI int32_t lc_fflush(void *fp) {
    (void)fp;
    return fflush(stdout);
}

static PS4_ABI int64_t lc_time(int64_t *tloc) {
    time_t t = time(NULL);
    if (tloc) *tloc = (int64_t)t;
    return (int64_t)t;
}

static _Thread_local OrbisTm tl_tm;

static PS4_ABI OrbisTm *lc_gmtime(const int64_t *tloc) {
    if (!tloc) return NULL;
    time_t tt = (time_t)(*tloc);
    struct tm host;
#ifdef _WIN32
    if (gmtime_s(&host, &tt) != 0) return NULL;
#else
    if (!gmtime_r(&tt, &host)) return NULL;
#endif
    tm_host_to_orbis(&host, &tl_tm);
    return &tl_tm;
}

static PS4_ABI int32_t lc_gmtime_s(const int64_t *tloc, OrbisTm *out) {
    if (!tloc || !out) return ORBIS_POSIX_EINVAL;
    time_t tt = (time_t)(*tloc);
    struct tm host;
#ifdef _WIN32
    if (gmtime_s(&host, &tt) != 0) return ORBIS_POSIX_EINVAL;
#else
    if (!gmtime_r(&tt, &host)) return ORBIS_POSIX_EINVAL;
#endif
    tm_host_to_orbis(&host, out);
    return 0;
}

static PS4_ABI OrbisTm *lc_localtime(const int64_t *tloc) {
    if (!tloc) return NULL;
    time_t tt = (time_t)(*tloc);
    struct tm host;
#ifdef _WIN32
    if (localtime_s(&host, &tt) != 0) return NULL;
#else
    if (!localtime_r(&tt, &host)) return NULL;
#endif
    tm_host_to_orbis(&host, &tl_tm);
    return &tl_tm;
}

static PS4_ABI int64_t lc_mktime(OrbisTm *t) {
    if (!t) return -1;
    struct tm host;
    tm_orbis_to_host(t, &host);
    time_t r = mktime(&host);
    if (r != (time_t)-1) tm_host_to_orbis(&host, t);
    return (int64_t)r;
}

/* On Windows+Clang (x86_64-pc-windows-msvc), __builtin_sysv_va_list is unavailable and
 * va_start is rejected inside sysv_abi functions. Decode the standard AMD64 System V ABI
 * va_list struct directly for vprintf/vsnprintf, and read SysV GP register arguments for printf. */
#if defined(_WIN32) && defined(__clang__) && (defined(__x86_64__) || defined(_M_X64))
typedef struct SysvVaList {
    uint32_t gp_offset;
    uint32_t fp_offset;
    uint8_t *overflow_arg_area;
    uint8_t *reg_save_area;
} SysvVaList;

static uint64_t sysv_next_gp(SysvVaList *ap) {
    if (ap->gp_offset <= 40u && ap->reg_save_area) {
        uint64_t v = 0;
        memcpy(&v, ap->reg_save_area + ap->gp_offset, sizeof(v));
        ap->gp_offset += 8u;
        return v;
    }
    if (ap->overflow_arg_area) {
        uint64_t v = 0;
        memcpy(&v, ap->overflow_arg_area, sizeof(v));
        ap->overflow_arg_area += 8u;
        return v;
    }
    return 0;
}

static double sysv_next_fp(SysvVaList *ap) {
    if (ap->fp_offset <= 160u && ap->reg_save_area) {
        double v = 0.0;
        memcpy(&v, ap->reg_save_area + ap->fp_offset, sizeof(v));
        ap->fp_offset += 16u;
        return v;
    }
    if (ap->overflow_arg_area) {
        double v = 0.0;
        memcpy(&v, ap->overflow_arg_area, sizeof(v));
        ap->overflow_arg_area += 8u;
        return v;
    }
    return 0.0;
}

static void append_char(char *out, size_t cap, size_t *pos, char ch) {
    if (out && *pos + 1 < cap) out[*pos] = ch;
    (*pos)++;
}

static void append_bytes(char *out, size_t cap, size_t *pos, const char *s, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        append_char(out, cap, pos, s[i]);
    }
}

static int format_simple_sysv(char *out, size_t cap, const char *fmt, SysvVaList *ap) {
    if (!fmt) return 0;
    size_t pos = 0;
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') {
            append_char(out, cap, &pos, *p);
            continue;
        }
        p++;
        if (!*p) break;
        if (*p == '%') {
            append_char(out, cap, &pos, '%');
            continue;
        }

        /* Collect flags */
        char spec[64];
        size_t sp = 0;
        spec[sp++] = '%';
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') {
            if (sp + 1 < sizeof(spec) - 16) spec[sp++] = *p;
            p++;
        }

        /* Width */
        int dyn_width = 0;
        bool has_dyn_width = false;
        if (*p == '*') {
            has_dyn_width = true;
            dyn_width = (int)(int32_t)sysv_next_gp(ap);
            if (sp + 1 < sizeof(spec) - 16) spec[sp++] = '*';
            p++;
        } else {
            while (*p >= '0' && *p <= '9') {
                if (sp + 1 < sizeof(spec) - 16) spec[sp++] = *p;
                p++;
            }
        }

        /* Precision */
        int dyn_prec = 0;
        bool has_dyn_prec = false;
        bool has_prec = false;
        int parsed_prec = 0;
        if (*p == '.') {
            has_prec = true;
            if (sp + 1 < sizeof(spec) - 16) spec[sp++] = '.';
            p++;
            if (*p == '*') {
                has_dyn_prec = true;
                dyn_prec = (int)(int32_t)sysv_next_gp(ap);
                if (sp + 1 < sizeof(spec) - 16) spec[sp++] = '*';
                p++;
            } else {
                while (*p >= '0' && *p <= '9') {
                    parsed_prec = parsed_prec * 10 + (*p - '0');
                    if (sp + 1 < sizeof(spec) - 16) spec[sp++] = *p;
                    p++;
                }
            }
        }

        /* Length modifier */
        int len_kind = 0; /* 0=default, -2=hh, -1=h, 1=l, 2=ll/z/t/j */
        if (*p == 'h') {
            p++;
            if (*p == 'h') { len_kind = -2; p++; }
            else len_kind = -1;
        } else if (*p == 'l') {
            p++;
            if (*p == 'l') { len_kind = 2; p++; }
            else len_kind = 1;
        } else if (*p == 'z' || *p == 't' || *p == 'j') {
            len_kind = 2;
            p++;
        }
        if (!*p) break;
        char conv = *p;

        if (conv == 's') {
            const char *s = (const char *)(uintptr_t)sysv_next_gp(ap);
            if (!s) s = "(null)";
            size_t slen = strlen(s);
            int max_len = has_dyn_prec ? dyn_prec : (has_prec ? parsed_prec : -1);
            if (max_len >= 0 && (size_t)max_len < slen) slen = (size_t)max_len;
            append_bytes(out, cap, &pos, s, slen);
            continue;
        }

        char tmp[128];
        int ilen = 0;
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wformat-nonliteral"
#endif
        if (conv == 'd' || conv == 'i') {
            uint64_t raw = sysv_next_gp(ap);
            long long v = (len_kind >= 1) ? (long long)raw
                        : (len_kind == -1) ? (long long)(short)raw
                        : (len_kind == -2) ? (long long)(signed char)raw
                        : (long long)(int32_t)raw;
            spec[sp++] = 'l'; spec[sp++] = 'l'; spec[sp++] = conv; spec[sp] = '\0';
            if (has_dyn_width && has_dyn_prec)      ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, dyn_prec, v);
            else if (has_dyn_width)                 ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, v);
            else if (has_dyn_prec)                  ilen = snprintf(tmp, sizeof(tmp), spec, dyn_prec, v);
            else                                    ilen = snprintf(tmp, sizeof(tmp), spec, v);
        } else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
            uint64_t raw = sysv_next_gp(ap);
            unsigned long long v = (len_kind >= 1) ? (unsigned long long)raw
                                 : (len_kind == -1) ? (unsigned long long)(unsigned short)raw
                                 : (len_kind == -2) ? (unsigned long long)(unsigned char)raw
                                 : (unsigned long long)(uint32_t)raw;
            spec[sp++] = 'l'; spec[sp++] = 'l'; spec[sp++] = conv; spec[sp] = '\0';
            if (has_dyn_width && has_dyn_prec)      ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, dyn_prec, v);
            else if (has_dyn_width)                 ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, v);
            else if (has_dyn_prec)                  ilen = snprintf(tmp, sizeof(tmp), spec, dyn_prec, v);
            else                                    ilen = snprintf(tmp, sizeof(tmp), spec, v);
        } else if (conv == 'c') {
            int ch = (int)(unsigned char)sysv_next_gp(ap);
            spec[sp++] = 'c'; spec[sp] = '\0';
            if (has_dyn_width) ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, ch);
            else               ilen = snprintf(tmp, sizeof(tmp), spec, ch);
        } else if (conv == 'p') {
            void *vp = (void *)(uintptr_t)sysv_next_gp(ap);
            spec[sp++] = 'p'; spec[sp] = '\0';
            if (has_dyn_width) ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, vp);
            else               ilen = snprintf(tmp, sizeof(tmp), spec, vp);
        } else if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
                   conv == 'g' || conv == 'G') {
            double dv = sysv_next_fp(ap);
            spec[sp++] = conv; spec[sp] = '\0';
            if (has_dyn_width && has_dyn_prec)      ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, dyn_prec, dv);
            else if (has_dyn_width)                 ilen = snprintf(tmp, sizeof(tmp), spec, dyn_width, dv);
            else if (has_dyn_prec)                  ilen = snprintf(tmp, sizeof(tmp), spec, dyn_prec, dv);
            else                                    ilen = snprintf(tmp, sizeof(tmp), spec, dv);
        } else {
            tmp[0] = conv; tmp[1] = '\0'; ilen = 1;
        }
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

        if (ilen > 0) {
            size_t copy = ((size_t)ilen < sizeof(tmp)) ? (size_t)ilen : (sizeof(tmp) - 1u);
            append_bytes(out, cap, &pos, tmp, copy);
        }
    }
    if (out && cap > 0) {
        out[(pos < cap) ? pos : (cap - 1)] = '\0';
    }
    return (int)pos;
}

static PS4_ABI int32_t lc_vsnprintf(char *buf, size_t cap, const char *fmt, SysvVaList *ap) {
    if (!ap) return 0;
    SysvVaList copy = *ap;
    return (int32_t)format_simple_sysv(buf, cap, fmt, &copy);
}

static PS4_ABI int32_t lc_vprintf(const char *fmt, SysvVaList *ap) {
    if (!ap) return 0;
    char tmp[1024];
    SysvVaList copy = *ap;
    int n = format_simple_sysv(tmp, sizeof(tmp), fmt, &copy);
    if (n > 0) fputs(tmp, stdout);
    return n;
}

static PS4_ABI int32_t lc_printf(const char *fmt, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4) {
    uint64_t regs[6] = { (uint64_t)(uintptr_t)fmt, a0, a1, a2, a3, a4 };
    SysvVaList ap = { .gp_offset = 8u, .fp_offset = 48u,
                      .overflow_arg_area = NULL, .reg_save_area = (uint8_t *)regs };
    return lc_vprintf(fmt, &ap);
}
#else
static PS4_ABI int32_t lc_vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) {
    return (int32_t)vsnprintf(buf, cap, fmt, ap);
}
static PS4_ABI int32_t lc_vprintf(const char *fmt, va_list ap) {
    return (int32_t)vprintf(fmt, ap);
}
static PS4_ABI int32_t lc_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int32_t n = (int32_t)vprintf(fmt, ap);
    va_end(ap);
    return n;
}
#endif

static PS4_ABI int32_t lc_heap_get_trace_info(OrbisLibcHeapTraceInfo *info) {
    if (!info) return ORBIS_KERNEL_ERROR_EINVAL;
    info->max_system_size = 512ULL * 1024ULL * 1024ULL;
    info->current_system_size = 0;
    info->max_inuse_size = 0;
    info->current_inuse_size = 0;
    return 0;
}

size_t hle_register_libc_internal_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct {
        const char *lib;
        const char *name;
        void *fn;
        uint32_t flags;
    } defs[] = {
        { "libSceLibcInternal", "malloc",               (void *)&lc_malloc, 0 },
        { "libSceLibcInternal", "free",                 (void *)&lc_free, 0 },
        { "libSceLibcInternal", "memcpy",               (void *)&lc_memcpy, 0 },
        { "libSceLibcInternal", "memset",               (void *)&lc_memset, 0 },
        { "libSceLibcInternal", "time",                 (void *)&lc_time, 0 },
        { "libSceLibcInternal", "gmtime",               (void *)&lc_gmtime, 0 },
        { "libSceLibcInternal", "gmtime_s",             (void *)&lc_gmtime_s, 0 },
        { "libSceLibcInternal", "localtime",            (void *)&lc_localtime, 0 },
        { "libSceLibcInternal", "mktime",               (void *)&lc_mktime, 0 },
        { "libSceLibcInternal", "printf",               (void *)&lc_printf, 0 },
        { "libSceLibcInternal", "vprintf",              (void *)&lc_vprintf, 0 },
        { "libSceLibcInternal", "vsnprintf",            (void *)&lc_vsnprintf, 0 },
        { "libSceLibcInternal", "fflush",               (void *)&lc_fflush, 0 },
        { "libSceLibcInternal", "_Stdout",              (void *)&g_fake_stdout, NID_SYM_DATA },
        { "libSceLibcInternal", "__cxa_finalize",       (void *)&lc_cxa_finalize, 0 },
        { "libSceLibcInternal", "Need_sceLibcInternal", (void *)&g_need_sce_libc_internal, NID_SYM_DATA },
        { "libSceLibcInternalExt", "sceLibcHeapGetTraceInfo", (void *)&lc_heap_get_trace_info, 0 },
    };
    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register_by_name(reg, "libSceLibcInternal", defs[i].lib,
                                          defs[i].name, defs[i].fn, NID_SYM_HLE | defs[i].flags)) {
            count++;
        }
    }
    return count;
}
