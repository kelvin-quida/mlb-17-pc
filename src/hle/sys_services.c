#include "hle/sys_services.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PS4_RTC_UNIX_EPOCH_TICKS 621355968000000000ULL /* 100ns ticks from 0001-01-01 to 1970-01-01 */
#define ORBIS_USER_SERVICE_INITIAL_USER ((int32_t)0x10000001)
#define ORBIS_USER_SERVICE_ERROR_NO_EVENT ((int32_t)0x80960007)
#define ORBIS_SYSTEM_SERVICE_ERROR_NO_EVENT ((int32_t)0x80A10004)
#define ORBIS_SAVE_DATA_ERROR_NOT_FOUND ((int32_t)0x809F0008)

/* ---- libSceSysmodule (3) ---- */
static uint32_t g_loaded_modules[64];
static size_t g_loaded_mod_count = 0;

static PS4_ABI int32_t sm_load(uint16_t id) {
    for (size_t i = 0; i < g_loaded_mod_count; ++i) {
        if (g_loaded_modules[i] == id) return ORBIS_OK;
    }
    if (g_loaded_mod_count < 64) g_loaded_modules[g_loaded_mod_count++] = id;
    return ORBIS_OK;
}
static PS4_ABI int32_t sm_unload(uint16_t id) {
    for (size_t i = 0; i < g_loaded_mod_count; ++i) {
        if (g_loaded_modules[i] == id) {
            g_loaded_modules[i] = g_loaded_modules[--g_loaded_mod_count];
            return ORBIS_OK;
        }
    }
    return ORBIS_OK;
}
static PS4_ABI int32_t sm_is_loaded(uint16_t id) {
    for (size_t i = 0; i < g_loaded_mod_count; ++i) {
        if (g_loaded_modules[i] == id) return ORBIS_OK;
    }
    return (int32_t)0x805A1000; /* SCE_SYSMODULE_ERROR_UNLOADED */
}

/* ---- libSceDiscMap (2) ---- */
static PS4_ABI int32_t dm_is_on_hdd(const char *path, int64_t off, int64_t len, int32_t *out_flag) {
    (void)path; (void)off; (void)len;
    if (out_flag) *out_flag = 1; /* Local unpacked dump resides on storage */
    return ORBIS_OK;
}
static PS4_ABI int32_t dm_query_range(const char *path, int64_t off, int64_t len, int64_t *flags) {
    (void)path; (void)off; (void)len;
    if (flags) *flags = 0;
    return ORBIS_OK;
}

/* ---- libScePlayGo (8) ---- */
static uint32_t g_pg_handles = 0;

static PS4_ABI int32_t pg_init(const void *param) { (void)param; return ORBIS_OK; }
static PS4_ABI int32_t pg_term(void) { return ORBIS_OK; }
static PS4_ABI int32_t pg_open(int32_t *handle, const void *param) {
    (void)param;
    if (!handle) return ORBIS_KERNEL_ERROR_EINVAL;
    *handle = (int32_t)(++g_pg_handles);
    return ORBIS_OK;
}
static PS4_ABI int32_t pg_close(int32_t handle) { return handle > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t pg_get_locus(int32_t handle, const uint16_t *chunk_ids, uint32_t num, int8_t *out_loci) {
    if (handle <= 0 || !chunk_ids || !out_loci) return ORBIS_KERNEL_ERROR_EINVAL;
    for (uint32_t i = 0; i < num; ++i) out_loci[i] = 3; /* SCE_PLAYGO_LOCUS_LOCAL_FAST */
    return ORBIS_OK;
}
static PS4_ABI int32_t pg_get_progress(int32_t handle, const uint16_t *chunk_ids, uint32_t num, uint64_t *out_prog) {
    (void)chunk_ids; (void)num;
    if (handle <= 0 || !out_prog) return ORBIS_KERNEL_ERROR_EINVAL;
    out_prog[0] = 100u; /* progressSize */
    out_prog[1] = 100u; /* totalSize */
    return ORBIS_OK;
}
static PS4_ABI int32_t pg_get_eta(int32_t handle, const uint16_t *chunk_ids, uint32_t num, uint32_t *out_eta) {
    (void)chunk_ids; (void)num;
    if (handle <= 0 || !out_eta) return ORBIS_KERNEL_ERROR_EINVAL;
    *out_eta = 0u;
    return ORBIS_OK;
}
static PS4_ABI int32_t pg_set_speed(int32_t handle, int32_t speed) {
    (void)speed;
    return handle > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}

/* ---- libSceRtc (7) ---- */
static uint64_t current_rtc_ticks(void) {
    time_t now = time(NULL);
    uint64_t ns = plat_time_ns();
    return PS4_RTC_UNIX_EPOCH_TICKS + (uint64_t)now * 10000000ULL + ((ns / 100ULL) % 10000000ULL);
}

static PS4_ABI int32_t rtc_get_tick(uint64_t *tick) {
    if (!tick) return ORBIS_KERNEL_ERROR_EINVAL;
    *tick = current_rtc_ticks();
    return ORBIS_OK;
}
static PS4_ABI int32_t rtc_convert_utc_local(const uint64_t *utc, uint64_t *local) {
    if (!utc || !local) return ORBIS_KERNEL_ERROR_EINVAL;
    *local = *utc;
    return ORBIS_OK;
}
static PS4_ABI int32_t rtc_get_time_t(const OrbisRtcDateTime *dt, int64_t *out_t) {
    if (!dt || !out_t) return ORBIS_KERNEL_ERROR_EINVAL;
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = (int)dt->year - 1900;
    t.tm_mon = (int)dt->month - 1;
    t.tm_mday = (int)dt->day;
    t.tm_hour = (int)dt->hour;
    t.tm_min = (int)dt->minute;
    t.tm_sec = (int)dt->second;
#ifdef _WIN32
    *out_t = (int64_t)_mkgmtime(&t);
#else
    *out_t = (int64_t)timegm(&t);
#endif
    return ORBIS_OK;
}
static PS4_ABI int32_t rtc_set_tick(OrbisRtcDateTime *dt, const uint64_t *tick) {
    if (!dt || !tick) return ORBIS_KERNEL_ERROR_EINVAL;
    if (*tick < PS4_RTC_UNIX_EPOCH_TICKS) return ORBIS_KERNEL_ERROR_EINVAL;
    uint64_t rel = *tick - PS4_RTC_UNIX_EPOCH_TICKS;
    time_t sec = (time_t)(rel / 10000000ULL);
    struct tm host;
#ifdef _WIN32
    if (gmtime_s(&host, &sec) != 0) return ORBIS_KERNEL_ERROR_EINVAL;
#else
    if (!gmtime_r(&sec, &host)) return ORBIS_KERNEL_ERROR_EINVAL;
#endif
    dt->year = (uint16_t)(host.tm_year + 1900);
    dt->month = (uint16_t)(host.tm_mon + 1);
    dt->day = (uint16_t)host.tm_mday;
    dt->hour = (uint16_t)host.tm_hour;
    dt->minute = (uint16_t)host.tm_min;
    dt->second = (uint16_t)host.tm_sec;
    dt->microsecond = (uint32_t)((rel % 10000000ULL) / 10ULL);
    return ORBIS_OK;
}
static PS4_ABI int32_t rtc_get_clock_local(OrbisRtcDateTime *dt) {
    uint64_t tick = current_rtc_ticks();
    return rtc_set_tick(dt, &tick);
}
static PS4_ABI int32_t rtc_parse_rfc3339(uint64_t *out_tick, const char *str) {
    if (!out_tick || !str) return ORBIS_KERNEL_ERROR_EINVAL;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (sscanf(str, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &s) != 6) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    OrbisRtcDateTime dt = { (uint16_t)y, (uint16_t)mo, (uint16_t)d,
                            (uint16_t)h, (uint16_t)mi, (uint16_t)s, 0 };
    int64_t tt = 0;
    if (rtc_get_time_t(&dt, &tt) != ORBIS_OK || tt < 0) return ORBIS_KERNEL_ERROR_EINVAL;
    *out_tick = PS4_RTC_UNIX_EPOCH_TICKS + (uint64_t)tt * 10000000ULL;
    return ORBIS_OK;
}

/* ---- libSceUserService (7) ---- */
typedef struct OrbisUserServiceEvent {
    int32_t event_type; /* 0 = SCE_USER_SERVICE_EVENT_TYPE_LOGIN */
    int32_t user_id;
} OrbisUserServiceEvent;

static _Atomic bool g_us_login_sent = false;

static PS4_ABI int32_t us_init(const void *p) {
    (void)p;
    atomic_store_explicit(&g_us_login_sent, false, memory_order_release);
    return ORBIS_OK;
}
static PS4_ABI int32_t us_term(void) { return ORBIS_OK; }
static PS4_ABI int32_t us_get_initial_user(int32_t *uid) {
    if (!uid) return ORBIS_KERNEL_ERROR_EINVAL;
    *uid = ORBIS_USER_SERVICE_INITIAL_USER;
    return ORBIS_OK;
}
static PS4_ABI int32_t us_get_login_list(int32_t *list) {
    if (!list) return ORBIS_KERNEL_ERROR_EINVAL;
    list[0] = ORBIS_USER_SERVICE_INITIAL_USER;
    list[1] = list[2] = list[3] = -1;
    return ORBIS_OK;
}
static PS4_ABI int32_t us_get_name(int32_t uid, char *buf, size_t sz) {
    (void)uid;
    if (!buf || sz == 0) return ORBIS_KERNEL_ERROR_EINVAL;
    strncpy(buf, "Player1", sz - 1);
    buf[sz - 1] = '\0';
    return ORBIS_OK;
}
static PS4_ABI int32_t us_get_color(int32_t uid, int32_t *color) {
    (void)uid;
    if (!color) return ORBIS_KERNEL_ERROR_EINVAL;
    *color = 0; /* BLUE */
    return ORBIS_OK;
}
static PS4_ABI int32_t us_get_event(void *ev) {
    if (!ev) return ORBIS_KERNEL_ERROR_EINVAL;
    if (!atomic_exchange_explicit(&g_us_login_sent, true, memory_order_acq_rel)) {
        OrbisUserServiceEvent out;
        out.event_type = 0; /* SCE_USER_SERVICE_EVENT_TYPE_LOGIN */
        out.user_id = ORBIS_USER_SERVICE_INITIAL_USER;
        memcpy(ev, &out, sizeof(out));
        LOG_DEBUG_MSG(LOG_CAT_HLE, "sceUserServiceGetEvent -> LOGIN user=0x%x",
                      (unsigned)ORBIS_USER_SERVICE_INITIAL_USER);
        return ORBIS_OK;
    }
    return ORBIS_USER_SERVICE_ERROR_NO_EVENT;
}

/* ---- libSceSystemService (6) ---- */
static PS4_ABI int32_t ss_hide_splash(void) { return ORBIS_OK; }
static PS4_ABI int32_t ss_get_status(int32_t *status) {
    if (!status) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(status, 0, 16);
    return ORBIS_OK;
}
static PS4_ABI int32_t ss_receive_event(void *ev) {
    (void)ev;
    return ORBIS_SYSTEM_SERVICE_ERROR_NO_EVENT;
}
static PS4_ABI int32_t ss_param_get_int(int32_t param_id, int32_t *val) {
    if (!val) return ORBIS_KERNEL_ERROR_EINVAL;
    if (param_id == 1) *val = 1; /* English (US) */
    else if (param_id == 2) *val = 1; /* Cross = Enter */
    else *val = 0;
    return ORBIS_OK;
}
static PS4_ABI int32_t ss_get_safe_area(float *ratio) {
    if (!ratio) return ORBIS_KERNEL_ERROR_EINVAL;
    *ratio = 1.0f;
    return ORBIS_OK;
}
static PS4_ABI int32_t ss_show_safe_area_settings(void) { return ORBIS_OK; }

/* ---- libSceAppContentUtil (4) ---- */
static PS4_ABI int32_t ac_init(const void *p, void *boot) {
    (void)p;
    if (boot) memset(boot, 0, 16);
    return ORBIS_OK;
}
static PS4_ABI int32_t ac_param_get_int(uint32_t id, int32_t *val) {
    (void)id;
    if (!val) return ORBIS_KERNEL_ERROR_EINVAL;
    *val = 0;
    return ORBIS_OK;
}
static PS4_ABI int32_t ac_temp_mount2(uint32_t opt, char *mount_pt) {
    (void)opt;
    if (!mount_pt) return ORBIS_KERNEL_ERROR_EINVAL;
    strcpy(mount_pt, "/temp0");
    return ORBIS_OK;
}
static PS4_ABI int32_t ac_temp_space(const char *mount_pt, size_t *kb) {
    (void)mount_pt;
    if (!kb) return ORBIS_KERNEL_ERROR_EINVAL;
    *kb = 1024u * 1024u; /* 1 GiB */
    return ORBIS_OK;
}

/* ---- libSceSaveData (9) ---- */
static PS4_ABI int32_t sd_init3(const void *p) { (void)p; return ORBIS_OK; }
static PS4_ABI int32_t sd_term(void) { return ORBIS_OK; }
static PS4_ABI int32_t sd_mount2(const void *param, char *out_mount) {
    (void)param;
    if (!out_mount) return ORBIS_KERNEL_ERROR_EINVAL;
    strcpy(out_mount, "/savedata0");
    return ORBIS_OK;
}
static PS4_ABI int32_t sd_umount(const char *mp) { (void)mp; return ORBIS_OK; }
static PS4_ABI int32_t sd_delete(const void *p) { (void)p; return ORBIS_SAVE_DATA_ERROR_NOT_FOUND; }
static PS4_ABI int32_t sd_set_param(const char *mp, int32_t t, const void *buf, size_t sz) {
    (void)mp; (void)t; (void)buf; (void)sz;
    return ORBIS_OK;
}
static PS4_ABI int32_t sd_save_icon(const char *mp, const void *icon) {
    (void)mp; (void)icon;
    return ORBIS_OK;
}
static PS4_ABI int32_t sd_search(const void *cond, uint32_t *out_res) {
    (void)cond;
    if (out_res) { out_res[0] = 0; out_res[1] = 0; }
    return ORBIS_OK;
}

/* ---- libSceNpTrophy (6) ---- */
static uint32_t g_tr_next = 1;
static PS4_ABI int32_t tr_create_ctx(int32_t *ctx, int32_t uid, uint64_t comm_id, const void *sig, uint64_t opt) {
    (void)uid; (void)comm_id; (void)sig; (void)opt;
    if (!ctx) return ORBIS_KERNEL_ERROR_EINVAL;
    *ctx = (int32_t)(g_tr_next++);
    return ORBIS_OK;
}
static PS4_ABI int32_t tr_destroy_ctx(int32_t ctx) { return ctx > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t tr_create_handle(int32_t *h) {
    if (!h) return ORBIS_KERNEL_ERROR_EINVAL;
    *h = (int32_t)(g_tr_next++);
    return ORBIS_OK;
}
static PS4_ABI int32_t tr_destroy_handle(int32_t h) { return h > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t tr_register_ctx(int32_t ctx, int32_t h, uint64_t opt) {
    (void)opt;
    return (ctx > 0 && h > 0) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}
static PS4_ABI int32_t tr_unlock(int32_t ctx, int32_t h, int32_t id, int32_t *plat_id) {
    (void)ctx; (void)h;
    if (plat_id) *plat_id = -1;
    LOG_INFO_MSG(LOG_CAT_HLE, "Trophy unlocked: id=%d", id);
    return ORBIS_OK;
}

/* ---- libSceUlt (1) & libSceScreenShot (1) ---- */
static PS4_ABI int32_t ult_init(void) { return ORBIS_OK; }
static PS4_ABI int32_t ss_shot_param(const void *p) { (void)p; return ORBIS_OK; }

size_t hle_register_sys_services_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *mod; const char *lib; const char *nid; const char *name; void *fn; } defs[] = {
        /* libSceSysmodule (3) */
        { "libSceSysmodule", "libSceSysmodule", "g8cM39EUZ6o", "sceSysmoduleLoadModule",   (void *)&sm_load },
        { "libSceSysmodule", "libSceSysmodule", "eR2bZFAAU0Q", "sceSysmoduleUnloadModule", (void *)&sm_unload },
        { "libSceSysmodule", "libSceSysmodule", "fMP5NHUOaMk", "sceSysmoduleIsLoaded",     (void *)&sm_is_loaded },
        /* libSceDiscMap (2) */
        { "libSceDiscMap", "libSceDiscMap", "lbQKqsERhtE", "sceDiscMapIsRequestOnHDD", (void *)&dm_is_on_hdd },
        { "libSceDiscMap", "libSceDiscMap", "fJgP+wqifno", "sceDiscMapQueryRange",     (void *)&dm_query_range },
        /* libScePlayGo (8) */
        { "libScePlayGo", "libScePlayGo", "ts6GlZOKRrE", "scePlayGoInitialize",      (void *)&pg_init },
        { "libScePlayGo", "libScePlayGo", "MPe0EeBGM-E", "scePlayGoTerminate",       (void *)&pg_term },
        { "libScePlayGo", "libScePlayGo", "M1Gma1ocrGE", "scePlayGoOpen",            (void *)&pg_open },
        { "libScePlayGo", "libScePlayGo", "Uco1I0dlDi8", "scePlayGoClose",           (void *)&pg_close },
        { "libScePlayGo", "libScePlayGo", "uWIYLFkkwqk", "scePlayGoGetLocus",        (void *)&pg_get_locus },
        { "libScePlayGo", "libScePlayGo", "-RJWNMK3fC8", "scePlayGoGetProgress",     (void *)&pg_get_progress },
        { "libScePlayGo", "libScePlayGo", "v6EZ-YWRdMs", "scePlayGoGetEta",          (void *)&pg_get_eta },
        { "libScePlayGo", "libScePlayGo", "4AAcTU9R3XM", "scePlayGoSetInstallSpeed", (void *)&pg_set_speed },
        /* libSceRtc (7) */
        { "libSceRtc", "libSceRtc", "18B2NS1y9UU", "sceRtcGetCurrentTick",           (void *)&rtc_get_tick },
        { "libSceRtc", "libSceRtc", "zO9UL3qIINQ", "sceRtcGetCurrentNetworkTick",    (void *)&rtc_get_tick },
        { "libSceRtc", "libSceRtc", "ZPD1YOKI+Kw", "sceRtcGetCurrentClockLocalTime", (void *)&rtc_get_clock_local },
        { "libSceRtc", "libSceRtc", "M1TvFst-jrM", "sceRtcConvertUtcToLocalTime",    (void *)&rtc_convert_utc_local },
        { "libSceRtc", "libSceRtc", "BtqmpTRXHgk", "sceRtcGetTime_t",                (void *)&rtc_get_time_t },
        { "libSceRtc", "libSceRtc", "ueega6v3GUw", "sceRtcSetTick",                  (void *)&rtc_set_tick },
        { "libSceRtc", "libSceRtc", "99bMGglFW3I", "sceRtcParseRFC3339",             (void *)&rtc_parse_rfc3339 },
        /* libSceUserService (7) */
        { "libSceUserService", "libSceUserService", "j3YMu1MVNNo", "sceUserServiceInitialize",         (void *)&us_init },
        { "libSceUserService", "libSceUserService", "bwFjS+bX9mA", "sceUserServiceTerminate",          (void *)&us_term },
        { "libSceUserService", "libSceUserService", "CdWp0oHWGr0", "sceUserServiceGetInitialUser",     (void *)&us_get_initial_user },
        { "libSceUserService", "libSceUserService", "fPhymKNvK-A", "sceUserServiceGetLoginUserIdList", (void *)&us_get_login_list },
        { "libSceUserService", "libSceUserService", "1xxcMiGu2fo", "sceUserServiceGetUserName",        (void *)&us_get_name },
        { "libSceUserService", "libSceUserService", "lUoqwTQu4Go", "sceUserServiceGetUserColor",       (void *)&us_get_color },
        { "libSceUserService", "libSceUserService", "yH17Q6NWtVg", "sceUserServiceGetEvent",           (void *)&us_get_event },
        /* libSceSystemService (6) */
        { "libSceSystemService", "libSceSystemService", "Vo5V8KAwCmk", "sceSystemServiceHideSplashScreen",          (void *)&ss_hide_splash },
        { "libSceSystemService", "libSceSystemService", "rPo6tV8D9bM", "sceSystemServiceGetStatus",                 (void *)&ss_get_status },
        { "libSceSystemService", "libSceSystemService", "656LMQSrg6U", "sceSystemServiceReceiveEvent",              (void *)&ss_receive_event },
        { "libSceSystemService", "libSceSystemService", "fZo48un7LK4", "sceSystemServiceParamGetInt",               (void *)&ss_param_get_int },
        { "libSceSystemService", "libSceSystemService", "1n37q1Bvc5Y", "sceSystemServiceGetDisplaySafeAreaInfo",    (void *)&ss_get_safe_area },
        { "libSceSystemService", "libSceSystemService", "tPfQU2pD4-M", "sceSystemServiceShowDisplaySafeAreaSettings", (void *)&ss_show_safe_area_settings },
        /* libSceAppContentUtil (4) */
        { "libSceAppContentUtil", "libSceAppContent", "R9lA82OraNs", "sceAppContentInitialize",                         (void *)&ac_init },
        { "libSceAppContentUtil", "libSceAppContent", "99b82IKXpH4", "sceAppContentAppParamGetInt",                     (void *)&ac_param_get_int },
        { "libSceAppContentUtil", "libSceAppContent", "buYbeLOGWmA", "sceAppContentTemporaryDataMount2",                (void *)&ac_temp_mount2 },
        { "libSceAppContentUtil", "libSceAppContent", "SaKib2Ug0yI", "sceAppContentTemporaryDataGetAvailableSpaceKb",   (void *)&ac_temp_space },
        /* libSceSaveData (9) */
        { "libSceSaveData", "libSceSaveData", "TywrFKCoLGY", "sceSaveDataInitialize3",      (void *)&sd_init3 },
        { "libSceSaveData", "libSceSaveData", "yKDy8S5yLA0", "sceSaveDataTerminate",        (void *)&sd_term },
        { "libSceSaveData", "libSceSaveData", "0z45PIH+SNI", "sceSaveDataMount2",           (void *)&sd_mount2 },
        { "libSceSaveData", "libSceSaveData", "WAzWTZm1H+I", "sceSaveDataTransferringMount",(void *)&sd_mount2 },
        { "libSceSaveData", "libSceSaveData", "BMR4F-Uek3E", "sceSaveDataUmount",           (void *)&sd_umount },
        { "libSceSaveData", "libSceSaveData", "S1GkePI17zQ", "sceSaveDataDelete",           (void *)&sd_delete },
        { "libSceSaveData", "libSceSaveData", "85zul--eGXs", "sceSaveDataSetParam",         (void *)&sd_set_param },
        { "libSceSaveData", "libSceSaveData", "c88Yy54Mx0w", "sceSaveDataSaveIcon",         (void *)&sd_save_icon },
        { "libSceSaveData", "libSceSaveData", "dyIhnXq-0SM", "sceSaveDataDirNameSearch",    (void *)&sd_search },
        /* libSceNpTrophy (6) */
        { "libSceNpTrophy", "libSceNpTrophy", "XbkjbobZlCY", "sceNpTrophyCreateContext",   (void *)&tr_create_ctx },
        { "libSceNpTrophy", "libSceNpTrophy", "E1Wrwd07Lr8", "sceNpTrophyDestroyContext",  (void *)&tr_destroy_ctx },
        { "libSceNpTrophy", "libSceNpTrophy", "q7U6tEAQf7c", "sceNpTrophyCreateHandle",    (void *)&tr_create_handle },
        { "libSceNpTrophy", "libSceNpTrophy", "GNcF4oidY0Y", "sceNpTrophyDestroyHandle",   (void *)&tr_destroy_handle },
        { "libSceNpTrophy", "libSceNpTrophy", "TJCAxto9SEU", "sceNpTrophyRegisterContext", (void *)&tr_register_ctx },
        { "libSceNpTrophy", "libSceNpTrophy", "28xmRUFao68", "sceNpTrophyUnlockTrophy",    (void *)&tr_unlock },
        /* libSceUlt (1) & libSceScreenShot (1) */
        { "libSceUlt", "libSceUlt", "hZIg1EWGsHM", "sceUltInitialize", (void *)&ult_init },
        { "libSceScreenShot", "libSceScreenShot", "G7KlmIYFIZc", "sceScreenShotSetParam", (void *)&ss_shot_param },
    };

    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register(reg, defs[i].mod, defs[i].lib, defs[i].nid,
                                  defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
