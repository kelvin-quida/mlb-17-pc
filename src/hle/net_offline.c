#include "hle/net_offline.h"
#include "core/orbis_error.h"
#include "core/platform.h"

#include <string.h>

static _Thread_local int32_t tl_net_errno = 0;
static uint32_t g_next_id = 1;

static uint16_t bswap16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static uint32_t bswap32(uint32_t v) {
    return ((v >> 24) & 0xFFu) | ((v >> 8) & 0xFF00u) |
           ((v << 8) & 0xFF0000u) | ((v << 24) & 0xFF000000u);
}

/* ---- libSceNet (31) ---- */
static PS4_ABI int32_t net_init(void) { return ORBIS_OK; }
static PS4_ABI int32_t net_term(void) { return ORBIS_OK; }
static PS4_ABI int32_t *net_errno_loc(void) { return &tl_net_errno; }
static PS4_ABI uint32_t net_htonl(uint32_t v) { return bswap32(v); }
static PS4_ABI uint32_t net_ntohl(uint32_t v) { return bswap32(v); }
static PS4_ABI uint16_t net_htons(uint16_t v) { return bswap16(v); }
static PS4_ABI uint16_t net_ntohs(uint16_t v) { return bswap16(v); }

static PS4_ABI int32_t net_get_mac(uint8_t out_mac[6], int32_t flags) {
    (void)flags;
    if (!out_mac) { tl_net_errno = 22; return ORBIS_NET_ERROR_EINVAL; }
    static const uint8_t k_mac[6] = { 0x02, 0x00, 0x00, 0x17, 0x63, 0x87 };
    memcpy(out_mac, k_mac, 6);
    return ORBIS_OK;
}
static PS4_ABI int32_t net_pool_create(const char *name, int32_t sz, int32_t flags) {
    (void)name; (void)flags;
    return sz > 0 ? (int32_t)(g_next_id++) : ORBIS_NET_ERROR_EINVAL;
}
static PS4_ABI int32_t net_pool_destroy(int32_t memid) {
    return memid > 0 ? ORBIS_OK : ORBIS_NET_ERROR_EINVAL;
}
static PS4_ABI int32_t net_epoll_create(const char *name, int32_t flags) {
    (void)name; (void)flags;
    return (int32_t)(g_next_id++);
}
static PS4_ABI int32_t net_epoll_destroy(int32_t eid) { return eid > 0 ? ORBIS_OK : ORBIS_NET_ERROR_EBADF; }
static PS4_ABI int32_t net_epoll_ctl(int32_t eid, int32_t op, int32_t id, void *ev) {
    (void)op; (void)id; (void)ev;
    return eid > 0 ? ORBIS_OK : ORBIS_NET_ERROR_EBADF;
}
static PS4_ABI int32_t net_epoll_wait(int32_t eid, void *ev, int32_t maxev, int32_t tmo) {
    (void)ev; (void)maxev; (void)tmo;
    return eid > 0 ? 0 : ORBIS_NET_ERROR_EBADF;
}
static PS4_ABI int32_t net_resolver_create(const char *name, int32_t memid, int32_t flags) {
    (void)name; (void)memid; (void)flags;
    return (int32_t)(g_next_id++);
}
static PS4_ABI int32_t net_resolver_destroy(int32_t rid) { return rid > 0 ? ORBIS_OK : ORBIS_NET_ERROR_EINVAL; }
static PS4_ABI int32_t net_resolver_ntoa(int32_t rid, const char *host, uint32_t *addr, int32_t tmo, int32_t retry, int32_t flags) {
    (void)rid; (void)host; (void)addr; (void)tmo; (void)retry; (void)flags;
    tl_net_errno = 51; /* ENETUNREACH */
    return ORBIS_NET_ERROR_ENETUNREACH;
}
static PS4_ABI int32_t net_socket(const char *name, int32_t dom, int32_t type, int32_t proto) {
    (void)name; (void)dom; (void)type; (void)proto;
    tl_net_errno = 51;
    return ORBIS_NET_ERROR_ENETUNREACH;
}
static PS4_ABI int32_t net_offline_op(int32_t s) {
    (void)s;
    tl_net_errno = 51;
    return ORBIS_NET_ERROR_ENETUNREACH;
}
static PS4_ABI int32_t net_close(int32_t s) { (void)s; return ORBIS_OK; }

/* ---- libSceNetCtl (7) ---- */
static PS4_ABI int32_t netctl_init(void) { return ORBIS_OK; }
static PS4_ABI int32_t netctl_get_state(int32_t *state) {
    if (!state) return ORBIS_KERNEL_ERROR_EINVAL;
    *state = 0; /* SCE_NET_CTL_STATE_DISCONNECTED */
    return ORBIS_OK;
}
static PS4_ABI int32_t netctl_get_info(int32_t code, void *info) {
    (void)code; (void)info;
    return (int32_t)0x80412108; /* SCE_NET_CTL_ERROR_NOT_CONNECTED */
}
static PS4_ABI int32_t netctl_reg_cb(void *cb, void *arg, int32_t *cid) {
    (void)cb; (void)arg;
    if (!cid) return ORBIS_KERNEL_ERROR_EINVAL;
    *cid = (int32_t)(g_next_id++);
    return ORBIS_OK;
}
static PS4_ABI int32_t netctl_unreg_cb(int32_t cid) { return cid > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t netctl_check_cb(void) { return ORBIS_OK; }

/* ---- libSceSsl (3) ---- */
static PS4_ABI int32_t ssl_init(size_t pool_sz) { return pool_sz > 0 ? (int32_t)(g_next_id++) : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t ssl_term(int32_t ctx) { return ctx > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t ssl_get_serial(int32_t ctx, void *cert, const uint8_t **data, size_t *len) {
    (void)ctx; (void)cert; (void)data; (void)len;
    return (int32_t)0x80435001;
}

/* ---- libSceHttp (29) ---- */
static PS4_ABI int32_t http_init(int32_t memid, int32_t ssl_id, size_t pool_sz) {
    (void)memid; (void)ssl_id; (void)pool_sz;
    return (int32_t)(g_next_id++);
}
static PS4_ABI int32_t http_term(int32_t ctx) { return ctx > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t http_create_handle(void) { return (int32_t)(g_next_id++); }
static PS4_ABI int32_t http_delete_handle(int32_t id) { return id > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t http_ok_opt(int32_t id) { return id > 0 ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL; }
static PS4_ABI int32_t http_send_req(int32_t req, const void *body, size_t len) {
    (void)req; (void)body; (void)len;
    return ORBIS_HTTP_ERROR_NETWORK; /* Explicitly offline */
}
static PS4_ABI int32_t http_read_data(int32_t req, void *data, size_t sz) {
    (void)req; (void)data; (void)sz;
    return ORBIS_HTTP_ERROR_NETWORK;
}
static PS4_ABI int32_t http_get_status(int32_t req, int32_t *code) {
    (void)req;
    if (code) *code = 0;
    return ORBIS_HTTP_ERROR_NETWORK;
}

/* ---- NP offline contracts (signed out / offline) ---- */
static PS4_ABI int32_t np_ok(void) { return ORBIS_OK; }
static PS4_ABI int32_t np_create_id(void) { return (int32_t)(g_next_id++); }
static PS4_ABI int32_t np_delete_id(int32_t id) { return id > 0 ? ORBIS_OK : ORBIS_NP_ERROR_INVALID_PARAM; }
static PS4_ABI int32_t np_signed_out(void) { return ORBIS_NP_ERROR_SIGNED_OUT; }
static PS4_ABI int32_t np_get_account_id(int32_t uid, uint64_t *out_aid) {
    (void)uid;
    if (out_aid) *out_aid = 0ULL;
    return ORBIS_NP_ERROR_SIGNED_OUT;
}
static PS4_ABI int32_t np_dlg_status(void) { return 3; /* FINISHED */ }
static PS4_ABI int32_t np_dlg_result(void *res) {
    if (res) memset(res, 0, 16);
    return ORBIS_OK;
}

size_t hle_register_net_offline_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct { const char *mod; const char *lib; const char *nid; const char *name; void *fn; } defs[] = {
        /* libSceNet (31) */
        { "libSceNet", "libSceNet", "Nlev7Lg8k3A", "sceNetInit",              (void *)&net_init },
        { "libSceNet", "libSceNet", "cTGkc6-TBlI", "sceNetTerm",              (void *)&net_term },
        { "libSceNet", "libSceNet", "HQOwnfMGipQ", "sceNetErrnoLoc",          (void *)&net_errno_loc },
        { "libSceNet", "libSceNet", "9T2pDF2Ryqg", "sceNetHtonl",             (void *)&net_htonl },
        { "libSceNet", "libSceNet", "pQGpHYopAIY", "sceNetNtohl",             (void *)&net_ntohl },
        { "libSceNet", "libSceNet", "iWQWrwiSt8A", "sceNetHtons",             (void *)&net_htons },
        { "libSceNet", "libSceNet", "Rbvt+5Y2iEw", "sceNetNtohs",             (void *)&net_ntohs },
        { "libSceNet", "libSceNet", "6Oc0bLsIYe0", "sceNetGetMacAddress",     (void *)&net_get_mac },
        { "libSceNet", "libSceNet", "dgJBaeJnGpo", "sceNetPoolCreate",        (void *)&net_pool_create },
        { "libSceNet", "libSceNet", "K7RlrTkI-mw", "sceNetPoolDestroy",       (void *)&net_pool_destroy },
        { "libSceNet", "libSceNet", "SF47kB2MNTo", "sceNetEpollCreate",       (void *)&net_epoll_create },
        { "libSceNet", "libSceNet", "Inp1lfL+Jdw", "sceNetEpollDestroy",      (void *)&net_epoll_destroy },
        { "libSceNet", "libSceNet", "ZVw46bsasAk", "sceNetEpollControl",      (void *)&net_epoll_ctl },
        { "libSceNet", "libSceNet", "drjIbDbA7UQ", "sceNetEpollWait",         (void *)&net_epoll_wait },
        { "libSceNet", "libSceNet", "C4UgDHHPvdw", "sceNetResolverCreate",    (void *)&net_resolver_create },
        { "libSceNet", "libSceNet", "kJlYH5uMAWI", "sceNetResolverDestroy",   (void *)&net_resolver_destroy },
        { "libSceNet", "libSceNet", "Nd91WaWmG2w", "sceNetResolverStartNtoa", (void *)&net_resolver_ntoa },
        { "libSceNet", "libSceNet", "Q4qBuN-c0ZM", "sceNetSocket",            (void *)&net_socket },
        { "libSceNet", "libSceNet", "45ggEzakPJQ", "sceNetSocketClose",       (void *)&net_close },
        { "libSceNet", "libSceNet", "zJGf8xjFnQE", "sceNetSocketAbort",       (void *)&net_close },
        { "libSceNet", "libSceNet", "2mKX2Spso7I", "sceNetSetsockopt",        (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "OXXX4mUk3uk", "sceNetConnect",           (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "bErx49PgxyY", "sceNetBind",              (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "kOj1HiAGE54", "sceNetListen",            (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "PIWqhn9oSxc", "sceNetAccept",            (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "beRjXBn-z+o", "sceNetSend",              (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "gvD1greCu0A", "sceNetSendto",            (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "9wO9XrMsNhc", "sceNetRecv",              (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "304ooNZxWDY", "sceNetRecvfrom",          (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "hoOAofhhRvE", "sceNetGetsockname",       (void *)&net_offline_op },
        { "libSceNet", "libSceNet", "hLuXdjHnhiI", "sceNetGetSockInfo",       (void *)&net_offline_op },
        /* libSceNetCtl (7) */
        { "libSceNetCtl", "libSceNetCtl", "gky0+oaNM4k", "sceNetCtlInit",               (void *)&netctl_init },
        { "libSceNetCtl", "libSceNetCtl", "uBPlr0lbuiI", "sceNetCtlGetState",           (void *)&netctl_get_state },
        { "libSceNetCtl", "libSceNetCtl", "obuxdTiwkF8", "sceNetCtlGetInfo",            (void *)&netctl_get_info },
        { "libSceNetCtl", "libSceNetCtl", "JO4yuTuMoKI", "sceNetCtlGetNatInfo",         (void *)&netctl_get_info },
        { "libSceNetCtl", "libSceNetCtl", "UJ+Z7Q+4ck0", "sceNetCtlRegisterCallback",   (void *)&netctl_reg_cb },
        { "libSceNetCtl", "libSceNetCtl", "Rqm2OnZMCz0", "sceNetCtlUnregisterCallback", (void *)&netctl_unreg_cb },
        { "libSceNetCtl", "libSceNetCtl", "iQw3iQPhvUQ", "sceNetCtlCheckCallback",      (void *)&netctl_check_cb },
        /* libSceSsl (3) */
        { "libSceSsl", "libSceSsl", "hdpVEUDFW3s", "sceSslInit",            (void *)&ssl_init },
        { "libSceSsl", "libSceSsl", "0K1yQ6Lv-Yc", "sceSslTerm",            (void *)&ssl_term },
        { "libSceSsl", "libSceSsl", "DOwXL+FQMEY", "sceSslGetSerialNumber", (void *)&ssl_get_serial },
        /* libSceHttp (29) */
        { "libSceHttp", "libSceHttp", "A9cVMUtEp4Y", "sceHttpInit",                    (void *)&http_init },
        { "libSceHttp", "libSceHttp", "Ik-KpLTlf7Q", "sceHttpTerm",                    (void *)&http_term },
        { "libSceHttp", "libSceHttp", "0gYjPTR-6cY", "sceHttpCreateTemplate",          (void *)&http_create_handle },
        { "libSceHttp", "libSceHttp", "4I8vEpuEhZ8", "sceHttpDeleteTemplate",          (void *)&http_delete_handle },
        { "libSceHttp", "libSceHttp", "qgxDBjorUxs", "sceHttpCreateConnectionWithURL", (void *)&http_create_handle },
        { "libSceHttp", "libSceHttp", "P6A3ytpsiYc", "sceHttpDeleteConnection",        (void *)&http_delete_handle },
        { "libSceHttp", "libSceHttp", "Aeu5wVKkF9w", "sceHttpCreateRequestWithURL",    (void *)&http_create_handle },
        { "libSceHttp", "libSceHttp", "qe7oZ+v4PWA", "sceHttpDeleteRequest",           (void *)&http_delete_handle },
        { "libSceHttp", "libSceHttp", "6381dWF+xsQ", "sceHttpCreateEpoll",             (void *)&http_create_handle },
        { "libSceHttp", "libSceHttp", "wYhXVfS2Et4", "sceHttpDestroyEpoll",            (void *)&http_delete_handle },
        { "libSceHttp", "libSceHttp", "-xm7kZQNpHI", "sceHttpSetEpoll",                (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "59tL1AQBb8U", "sceHttpUnsetEpoll",              (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "s2-NPIvz+iA", "sceHttpSetNonblock",             (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "EY28T2bkN7k", "sceHttpAddRequestHeader",        (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "PTiFIUxCpJc", "sceHttpSetRequestContentLength", (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "XNUoD2B9a6A", "sceHttpSetCookieEnabled",        (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "Kh6bS2HQKbo", "sceHttpSetCookieRecvCallback",   (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "seCvUt91WHY", "sceHttpCookieFlush",             (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "+G+UsJpeXPc", "sceHttpGetCookie",               (void *)&http_send_req },
        { "libSceHttp", "libSceHttp", "xkymWiGdMiI", "sceHttpGetCookieStats",          (void *)&http_send_req },
        { "libSceHttp", "libSceHttp", "htyBOoWeS58", "sceHttpsSetSslCallback",         (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "mSQCxzWTwVI", "sceHttpsDisableOption",          (void *)&http_ok_opt },
        { "libSceHttp", "libSceHttp", "1e2BNwI-XzE", "sceHttpSendRequest",             (void *)&http_send_req },
        { "libSceHttp", "libSceHttp", "qISjDHrxONc", "sceHttpWaitRequest",             (void *)&http_send_req },
        { "libSceHttp", "libSceHttp", "P5pdoykPYTk", "sceHttpReadData",                (void *)&http_read_data },
        { "libSceHttp", "libSceHttp", "0a2TBNfE3BU", "sceHttpGetStatusCode",           (void *)&http_get_status },
        { "libSceHttp", "libSceHttp", "aCYPMSUIaP8", "sceHttpGetAllResponseHeaders",   (void *)&http_send_req },
        { "libSceHttp", "libSceHttp", "hPTXo3bICzI", "sceHttpParseResponseHeader",     (void *)&http_send_req },
        { "libSceHttp", "libSceHttp", "yuO2H2Uvnos", "sceHttpGetResponseContentLength",(void *)&http_send_req },
        /* libSceNpManager (18) */
        { "libSceNpManager", "libSceNpManager", "3Zl8BePTh9Y", "sceNpCheckCallback",                (void *)&np_ok },
        { "libSceNpManager", "libSceNpManager", "Ec63y59l9tw", "sceNpSetNpTitleId",                 (void *)&np_ok },
        { "libSceNpManager", "libSceNpManager", "A2CQ3kgSopQ", "sceNpSetContentRestriction",        (void *)&np_ok },
        { "libSceNpManager", "libSceNpManager", "Gaxrp3EWY-M", "sceNpNotifyPlusFeature",            (void *)&np_ok },
        { "libSceNpManager", "libSceNpManager", "GpLQDNKICac", "sceNpCreateRequest",                (void *)&np_create_id },
        { "libSceNpManager", "libSceNpManager", "eiqMCt9UshI", "sceNpCreateAsyncRequest",           (void *)&np_create_id },
        { "libSceNpManager", "libSceNpManager", "S7QTn72PrDw", "sceNpDeleteRequest",                (void *)&np_delete_id },
        { "libSceNpManager", "libSceNpManager", "OzKvTvg3ZYU", "sceNpAbortRequest",                 (void *)&np_delete_id },
        { "libSceNpManager", "libSceNpManager", "uqcPJLWL08M", "sceNpPollAsync",                    (void *)&np_signed_out },
        { "libSceNpManager", "libSceNpManager", "8Z2Jc5GvGDI", "sceNpCheckNpAvailabilityA",         (void *)&np_signed_out },
        { "libSceNpManager", "libSceNpManager", "r6MyYJkryz8", "sceNpCheckPlus",                    (void *)&np_signed_out },
        { "libSceNpManager", "libSceNpManager", "m9L3O6yst-U", "sceNpGetParentalControlInfoA",      (void *)&np_signed_out },
        { "libSceNpManager", "libSceNpManager", "a8R9-75u4iM", "sceNpGetAccountId",                 (void *)&np_get_account_id },
        { "libSceNpManager", "libSceNpManager", "XDncXQIJUSk", "sceNpGetOnlineId",                  (void *)&np_signed_out },
        { "libSceNpManager", "libSceNpManager", "p-o74CnoNzY", "sceNpGetNpId",                      (void *)&np_signed_out },
        { "libSceNpManager", "libSceNpManager", "qQJfO8HAiaY", "sceNpRegisterStateCallbackA",       (void *)&np_create_id },
        { "libSceNpManager", "libSceNpManager", "M3wFXbYQtAA", "sceNpUnregisterStateCallbackA",     (void *)&np_delete_id },
        { "libSceNpManager", "libSceNpManager", "uFJpaKNBAj4", "sceNpRegisterGamePresenceCallback", (void *)&np_create_id },
        /* libSceNpAuth (4) */
        { "libSceNpAuth", "libSceNpAuth", "N+mr7GjTvr8", "sceNpAuthCreateAsyncRequest",   (void *)&np_create_id },
        { "libSceNpAuth", "libSceNpAuth", "H8wG9Bk-nPc", "sceNpAuthDeleteRequest",        (void *)&np_delete_id },
        { "libSceNpAuth", "libSceNpAuth", "gjSyfzSsDcE", "sceNpAuthPollAsync",            (void *)&np_signed_out },
        { "libSceNpAuth", "libSceNpAuth", "qAUXQ9GdWp8", "sceNpAuthGetAuthorizationCodeA",(void *)&np_signed_out },
        /* libSceNpCommerce (7) */
        { "libSceNpCommerce", "libSceNpCommerce", "0aR2aWmQal4", "sceNpCommerceDialogInitialize",   (void *)&np_ok },
        { "libSceNpCommerce", "libSceNpCommerce", "m-I92Ab50W8", "sceNpCommerceDialogTerminate",    (void *)&np_ok },
        { "libSceNpCommerce", "libSceNpCommerce", "DfSCDRA3EjY", "sceNpCommerceDialogOpen",         (void *)&np_signed_out },
        { "libSceNpCommerce", "libSceNpCommerce", "LR5cwFMMCVE", "sceNpCommerceDialogUpdateStatus", (void *)&np_dlg_status },
        { "libSceNpCommerce", "libSceNpCommerce", "r42bWcQbtZY", "sceNpCommerceDialogGetResult",    (void *)&np_dlg_result },
        { "libSceNpCommerce", "libSceNpCommerce", "DHmwsa6S8Tc", "sceNpCommerceShowPsStoreIcon",    (void *)&np_ok },
        { "libSceNpCommerce", "libSceNpCommerce", "dsqCVsNM0Zg", "sceNpCommerceHidePsStoreIcon",    (void *)&np_ok },
        /* libSceNpProfileDialog (4) */
        { "libSceNpProfileDialog", "libSceNpProfileDialog", "Lg+NCE6pTwQ", "sceNpProfileDialogInitialize",   (void *)&np_ok },
        { "libSceNpProfileDialog", "libSceNpProfileDialog", "0Sp9vJcB1-w", "sceNpProfileDialogTerminate",    (void *)&np_ok },
        { "libSceNpProfileDialog", "libSceNpProfileDialog", "uj9Cz7Tk0cc", "sceNpProfileDialogOpen",         (void *)&np_signed_out },
        { "libSceNpProfileDialog", "libSceNpProfileDialog", "haVZE9FgKqE", "sceNpProfileDialogUpdateStatus", (void *)&np_dlg_status },
        /* libSceNpSignaling (8) */
        { "libSceNpSignaling", "libSceNpSignaling", "3KOuC4RmZZU", "sceNpSignalingInitialize",            (void *)&np_ok },
        { "libSceNpSignaling", "libSceNpSignaling", "NPhw0UXaNrk", "sceNpSignalingTerminate",             (void *)&np_ok },
        { "libSceNpSignaling", "libSceNpSignaling", "5yYjEdd4t8Y", "sceNpSignalingCreateContext",         (void *)&np_create_id },
        { "libSceNpSignaling", "libSceNpSignaling", "hx+LIg-1koI", "sceNpSignalingDeleteContext",         (void *)&np_delete_id },
        { "libSceNpSignaling", "libSceNpSignaling", "0UvTFeomAUM", "sceNpSignalingActivateConnection",    (void *)&np_signed_out },
        { "libSceNpSignaling", "libSceNpSignaling", "6UEembipgrM", "sceNpSignalingDeactivateConnection",  (void *)&np_ok },
        { "libSceNpSignaling", "libSceNpSignaling", "b4qaXPzMJxo", "sceNpSignalingTerminateConnection",   (void *)&np_ok },
        { "libSceNpSignaling", "libSceNpSignaling", "bD-JizUb3JM", "sceNpSignalingGetConnectionStatus",   (void *)&np_signed_out },
        /* libSceNpUtility (6) */
        { "libSceNpUtility", "libSceNpUtility", "8533Q+LU7EQ", "sceNpLookupCreateTitleCtx",     (void *)&np_create_id },
        { "libSceNpUtility", "libSceNpUtility", "mtqDK9zkoIE", "sceNpLookupDeleteTitleCtx",     (void *)&np_delete_id },
        { "libSceNpUtility", "libSceNpUtility", "JA4+sS39GMs", "sceNpLookupCreateAsyncRequest", (void *)&np_create_id },
        { "libSceNpUtility", "libSceNpUtility", "wLaxchvEEnk", "sceNpLookupDeleteRequest",      (void *)&np_delete_id },
        { "libSceNpUtility", "libSceNpUtility", "T6tnM1Uti4g", "sceNpLookupNpId",               (void *)&np_signed_out },
        { "libSceNpUtility", "libSceNpUtility", "V4EVrruHuy8", "sceNpLookupPollAsync",          (void *)&np_signed_out },
        /* libSceNpWebApi (19) */
        { "libSceNpWebApi", "libSceNpWebApi", "G3AnLNdRBjE", "sceNpWebApiInitialize",                         (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "asz3TtIqGF8", "sceNpWebApiTerminate",                          (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "x1Y7yiYSk7c", "sceNpWebApiCreateContext",                      (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "XUjdsSTTZ3U", "sceNpWebApiDeleteContext",                      (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "79M-JqvvGo0", "sceNpWebApiCreateHandle",                       (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "5Mn7TYwpl30", "sceNpWebApiDeleteHandle",                       (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "rdgs5Z1MyFw", "sceNpWebApiCreateRequest",                      (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "noQgleu+KLE", "sceNpWebApiDeleteRequest",                      (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "JzhYTP2fG18", "sceNpWebApiAbortRequest",                       (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "KjNeZ-29ysQ", "sceNpWebApiSendRequest2",                       (void *)&np_signed_out },
        { "libSceNpWebApi", "libSceNpWebApi", "CQtPRSF6Ds8", "sceNpWebApiReadData",                           (void *)&np_signed_out },
        { "libSceNpWebApi", "libSceNpWebApi", "y5Ta5JCzQHY", "sceNpWebApiCreatePushEventFilter",              (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "zE+R6Rcx3W0", "sceNpWebApiDeletePushEventFilter",              (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "PfSTDCgNMgc", "sceNpWebApiRegisterPushEventCallback",          (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "qK4o2656W4w", "sceNpWebApiUnregisterPushEventCallback",        (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "sIFx734+xys", "sceNpWebApiCreateServicePushEventFilter",       (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "PfQ+f6ws764", "sceNpWebApiDeleteServicePushEventFilter",       (void *)&np_delete_id },
        { "libSceNpWebApi", "libSceNpWebApi", "kJQJE0uKm5w", "sceNpWebApiRegisterServicePushEventCallback",   (void *)&np_create_id },
        { "libSceNpWebApi", "libSceNpWebApi", "2edrkr0c-wg", "sceNpWebApiUnregisterServicePushEventCallback", (void *)&np_delete_id },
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
