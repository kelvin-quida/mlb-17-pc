#include "core/log.h"
#include "core/platform.h"
#include "hle/json2.h"
#include "loader/nid.h"
#include "test_check.h"

#include <string.h>

static void *must_get(NidRegistry *reg, const char *name) {
    char nid[12];
    nid_from_name(name, nid);
    const char *rn = NULL;
    void *fn = nid_registry_resolve(reg, "libSceJson", "libSceJson2", nid, &rn);
    TEST_CHECK(fn != NULL);
    return fn;
}

int main(void) {
    log_init(LOG_INFO, false);
    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 128));
    TEST_CHECK(hle_register_json2_symbols(&reg) == 26u);

    /* Confirm newly identified NID gLzCc67aTbw resolves */
    const char *rn = NULL;
    void *ref_idx_fn = nid_registry_resolve(&reg, "libSceJson", "libSceJson2", "gLzCc67aTbw", &rn);
    TEST_CHECK(ref_idx_fn != NULL);

    typedef void (PS4_ABI *ValCtorFn)(SceJsonValue *);
    typedef void (PS4_ABI *ValDtorFn)(SceJsonValue *);
    typedef int32_t (PS4_ABI *ParseFn)(SceJsonValue *, const char *, uint64_t);
    typedef int32_t (PS4_ABI *GetTypeFn)(const SceJsonValue *);
    typedef uint64_t (PS4_ABI *CountFn)(const SceJsonValue *);
    typedef const SceJsonValue *(PS4_ABI *AtKeyFn)(const SceJsonValue *, const char *);
    typedef const SceJsonValue *(PS4_ABI *ReferIdxFn)(SceJsonValue *, uint64_t);
    typedef const uint8_t *(PS4_ABI *GetBoolFn)(const SceJsonValue *);
    typedef const int64_t *(PS4_ABI *GetI64Fn)(const SceJsonValue *);
    typedef const uint64_t *(PS4_ABI *GetU64Fn)(const SceJsonValue *);
    typedef const SceJsonString *(PS4_ABI *GetStrFn)(const SceJsonValue *);
    typedef void (PS4_ABI *StrCtorFn)(SceJsonString *, const char *);
    typedef void (PS4_ABI *StrDtorFn)(SceJsonString *);
    typedef const char *(PS4_ABI *StrCStrFn)(const SceJsonString *);
    typedef int32_t (PS4_ABI *StrEqFn)(const SceJsonString *, const char *);
    typedef SceJsonString *(PS4_ABI *StrSubFn)(SceJsonString *, const SceJsonString *, uint64_t, uint64_t);

    ValCtorFn vctor = (ValCtorFn)must_get(&reg, "_ZN3sce4Json5ValueC1Ev");
    ValDtorFn vdtor = (ValDtorFn)must_get(&reg, "_ZN3sce4Json5ValueD1Ev");
    ParseFn parse = (ParseFn)must_get(&reg, "_ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm");
    GetTypeFn vtype = (GetTypeFn)must_get(&reg, "_ZNK3sce4Json5Value7getTypeEv");
    CountFn vcount = (CountFn)must_get(&reg, "_ZNK3sce4Json5Value5countEv");
    AtKeyFn vatkey = (AtKeyFn)must_get(&reg, "_ZNK3sce4Json5ValueixEPKc");
    ReferIdxFn vrefidx = (ReferIdxFn)ref_idx_fn;
    GetBoolFn vbool = (GetBoolFn)must_get(&reg, "_ZNK3sce4Json5Value10getBooleanEv");
    GetI64Fn vi64 = (GetI64Fn)must_get(&reg, "_ZNK3sce4Json5Value10getIntegerEv");
    GetU64Fn vu64 = (GetU64Fn)must_get(&reg, "_ZNK3sce4Json5Value11getUIntegerEv");
    GetStrFn vstr = (GetStrFn)must_get(&reg, "_ZNK3sce4Json5Value9getStringEv");
    StrCtorFn sctor = (StrCtorFn)must_get(&reg, "_ZN3sce4Json6StringC1EPKc");
    StrDtorFn sdtor = (StrDtorFn)must_get(&reg, "_ZN3sce4Json6StringD1Ev");
    StrCStrFn scstr = (StrCStrFn)must_get(&reg, "_ZNK3sce4Json6String5c_strEv");
    StrEqFn seq = (StrEqFn)must_get(&reg, "_ZNK3sce4Json6StringeqEPKc");
    StrSubFn ssub = (StrSubFn)must_get(&reg, "_ZNK3sce4Json6String6substrEmm");

    const char *sample =
        "{\"title\":\"MLB\\u002017\",\"ok\":true,\"neg\":-42,"
        "\"big\":18446744073709551615,\"arr\":[10,20,\"hi\"]}";

    SceJsonValue root;
    vctor(&root);
    TEST_CHECK(parse(&root, sample, strlen(sample)) == 0);
    TEST_CHECK(vtype(&root) == SCE_JSON_TYPE_OBJECT);
    TEST_CHECK(vcount(&root) == 5);

    const SceJsonString *t = vstr(vatkey(&root, "title"));
    TEST_CHECK(seq(t, "MLB 17") == 1);
    TEST_CHECK(*vbool(vatkey(&root, "ok")) == 1);
    TEST_CHECK(*vi64(vatkey(&root, "neg")) == -42);
    TEST_CHECK(*vu64(vatkey(&root, "big")) == 18446744073709551615ULL);

    SceJsonValue *arr = (SceJsonValue *)vatkey(&root, "arr");
    TEST_CHECK(vtype(arr) == SCE_JSON_TYPE_ARRAY && vcount(arr) == 3);
    TEST_CHECK(*vi64(vrefidx(arr, 1)) == 20);
    TEST_CHECK(strcmp(scstr(vstr(vrefidx(arr, 2))), "hi") == 0);

    /* Missing key returns Null node without crashing */
    TEST_CHECK(vtype(vatkey(&root, "missing")) == SCE_JSON_TYPE_NULL);

    /* Invalid JSON returns SCE_JSON_ERROR_PARSE_FAILED */
    TEST_CHECK(parse(&root, "{bad json", 9) == SCE_JSON_ERROR_PARSE_FAILED);

    /* String substr */
    SceJsonString s1, s2;
    sctor(&s1, "CUSA06387");
    ssub(&s2, &s1, 4, 5);
    TEST_CHECK(strcmp(scstr(&s2), "06387") == 0);
    sdtor(&s2);
    sdtor(&s1);

    vdtor(&root);
    nid_registry_destroy(&reg);
    LOG_INFO_MSG(LOG_CAT_HLE, "test_hle_json2 PASSED (26/26 NIDs)");
    return 0;
}
