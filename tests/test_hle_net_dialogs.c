#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/dialogs_aux.h"
#include "hle/net_offline.h"
#include "loader/nid.h"
#include "test_check.h"

static void *must_get(NidRegistry *reg, const char *mod, const char *lib, const char *nid) {
    const char *rn = NULL;
    void *fn = nid_registry_resolve(reg, mod, lib, nid, &rn);
    TEST_CHECK(fn != NULL);
    return fn;
}

int main(void) {
    log_init(LOG_INFO, false);
    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 512));

    TEST_CHECK(hle_register_net_offline_symbols(&reg) == 136u);
    TEST_CHECK(hle_register_dialogs_aux_symbols(&reg) == 51u);

    /* Byte-order helpers */
    typedef uint32_t (PS4_ABI *Bswap32Fn)(uint32_t);
    Bswap32Fn htonl_fn = (Bswap32Fn)must_get(&reg, "libSceNet", "libSceNet", "9T2pDF2Ryqg");
    TEST_CHECK(htonl_fn(0x12345678u) == 0x78563412u);

    /* NetCtl reports disconnected */
    typedef int32_t (PS4_ABI *GetStateFn)(int32_t *);
    GetStateFn ctl_state = (GetStateFn)must_get(&reg, "libSceNetCtl", "libSceNetCtl", "uBPlr0lbuiI");
    int32_t st = -1;
    TEST_CHECK(ctl_state(&st) == ORBIS_OK && st == 0);

    /* HTTP send fails explicitly offline */
    typedef int32_t (PS4_ABI *HttpSendFn)(int32_t, const void *, size_t);
    HttpSendFn send_fn = (HttpSendFn)must_get(&reg, "libSceHttp", "libSceHttp", "1e2BNwI-XzE");
    TEST_CHECK(send_fn(1, NULL, 0) == ORBIS_HTTP_ERROR_NETWORK);

    /* NP GetAccountId (a8R9-75u4iM) reports signed out */
    typedef int32_t (PS4_ABI *GetAidFn)(int32_t, uint64_t *);
    GetAidFn aid_fn = (GetAidFn)must_get(&reg, "libSceNpManager", "libSceNpManager", "a8R9-75u4iM");
    uint64_t aid = 99;
    TEST_CHECK(aid_fn(0x10000001, &aid) == ORBIS_NP_ERROR_SIGNED_OUT && aid == 0);

    /* Dialog lifecycle (GameCustomDataDialog incl. 5TvttyRuU84) */
    typedef int32_t (PS4_ABI *VoidFn)(void);
    typedef int32_t (PS4_ABI *PtrFn)(const void *);
    VoidFn gcd_init = (VoidFn)must_get(&reg, "libGameCustomDataDialog", "libSceGameCustomDataDialog", "xtbb-2f703A");
    PtrFn gcd_open = (PtrFn)must_get(&reg, "libGameCustomDataDialog", "libSceGameCustomDataDialog", "5TvttyRuU84");
    VoidFn gcd_upd = (VoidFn)must_get(&reg, "libGameCustomDataDialog", "libSceGameCustomDataDialog", "PkdLsRA4ON0");
    VoidFn gcd_term = (VoidFn)must_get(&reg, "libGameCustomDataDialog", "libSceGameCustomDataDialog", "HwEtHFCpU5U");
    TEST_CHECK(gcd_init() == ORBIS_OK);
    TEST_CHECK(gcd_upd() == ORBIS_DIALOG_STATUS_INITIALIZED);
    TEST_CHECK(gcd_open(NULL) == ORBIS_OK);
    TEST_CHECK(gcd_upd() == ORBIS_DIALOG_STATUS_FINISHED);
    TEST_CHECK(gcd_term() == ORBIS_OK);
    TEST_CHECK(gcd_upd() == ORBIS_DIALOG_STATUS_NONE);

    /* UsbStorage reports 0 devices */
    typedef int32_t (PS4_ABI *UsbListFn)(uint32_t *, uint32_t, uint32_t *);
    UsbListFn usbl = (UsbListFn)must_get(&reg, "libSceUsbStorage", "libSceUsbStorage", "mryrNITeYvI");
    uint32_t num = 99;
    TEST_CHECK(usbl(NULL, 0, &num) == ORBIS_OK && num == 0);

    nid_registry_destroy(&reg);
    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_net_dialogs PASSED (187/187 NIDs)");
    return 0;
}
