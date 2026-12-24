#include "hle/json2.h"
#include "core/log.h"
#include "core/platform.h"

#include <stdlib.h>
#include <string.h>

#define J_MAGIC 0x4A534E32u /* 'JSN2' */

typedef struct JsonNode {
    SceJsonValueType type;
    SceJsonValue face; /* Embedded Value so operator[]/referValue return stable references */
    bool boolean;
    int64_t integer;
    uint64_t uinteger;
    double real;
    SceJsonString string;
    char *owned_text;
    char **keys;
    struct JsonNode **items;
    size_t count;
    size_t cap;
} JsonNode;

static JsonNode g_null_node = {
    .type = SCE_JSON_TYPE_NULL,
    .face = { 0, J_MAGIC, &g_null_node }
};

static const SceJsonString g_empty_str = { "" };
static const uint8_t g_false_val = 0;
static const int64_t g_zero_i64 = 0;
static const uint64_t g_zero_u64 = 0;

static JsonNode *jnode_of(const SceJsonValue *v) {
    if (!v || v->magic != J_MAGIC || !v->node) return &g_null_node;
    return v->node;
}

static JsonNode *jnew(SceJsonValueType type) {
    JsonNode *n = (JsonNode *)calloc(1, sizeof(JsonNode));
    if (!n) return NULL;
    n->type = type;
    n->face.magic = J_MAGIC;
    n->face.node = n;
    return n;
}

static void jfree_tree(JsonNode *n) {
    if (!n || n == &g_null_node) return;
    free(n->owned_text);
    for (size_t i = 0; i < n->count; ++i) {
        if (n->keys) free(n->keys[i]);
        if (n->items) jfree_tree(n->items[i]);
    }
    free(n->keys);
    free(n->items);
    free(n);
}

static bool jappend(JsonNode *parent, char *key, JsonNode *child) {
    if (parent->count == parent->cap) {
        size_t ncap = parent->cap ? parent->cap * 2 : 8;
        JsonNode **ni = (JsonNode **)realloc(parent->items, ncap * sizeof(JsonNode *));
        if (!ni) return false;
        parent->items = ni;
        if (parent->type == SCE_JSON_TYPE_OBJECT) {
            char **nk = (char **)realloc(parent->keys, ncap * sizeof(char *));
            if (!nk) return false;
            parent->keys = nk;
        }
        parent->cap = ncap;
    }
    if (parent->type == SCE_JSON_TYPE_OBJECT) parent->keys[parent->count] = key;
    parent->items[parent->count++] = child;
    return true;
}

typedef struct JParser {
    const char *at;
    const char *end;
    int depth;
} JParser;

static void jspace(JParser *p) {
    while (p->at < p->end) {
        char c = *p->at;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') p->at++;
        else break;
    }
}

static bool jhex4(JParser *p, uint32_t *out) {
    if (p->end - p->at < 4) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        char c = *p->at++;
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return false;
    }
    *out = v;
    return true;
}

static void jemit_utf8(char **out, uint32_t cp) {
    char *o = *out;
    if (cp < 0x80u) {
        *o++ = (char)cp;
    } else if (cp < 0x800u) {
        *o++ = (char)(0xC0u | (cp >> 6));
        *o++ = (char)(0x80u | (cp & 0x3Fu));
    } else if (cp < 0x10000u) {
        *o++ = (char)(0xE0u | (cp >> 12));
        *o++ = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        *o++ = (char)(0x80u | (cp & 0x3Fu));
    } else {
        *o++ = (char)(0xF0u | (cp >> 18));
        *o++ = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        *o++ = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        *o++ = (char)(0x80u | (cp & 0x3Fu));
    }
    *out = o;
}

static char *jstring(JParser *p) {
    if (p->at >= p->end || *p->at != '"') return NULL;
    p->at++;
    const char *start = p->at;
    while (p->at < p->end && *p->at != '"') {
        if (*p->at == '\\') {
            p->at++;
            if (p->at >= p->end) return NULL;
        }
        p->at++;
    }
    if (p->at >= p->end) return NULL;
    size_t span = (size_t)(p->at - start);
    char *buf = (char *)malloc(span + 1);
    if (!buf) return NULL;

    p->at = start;
    char *o = buf;
    while (*p->at != '"') {
        char c = *p->at++;
        if (c != '\\') { *o++ = c; continue; }
        c = *p->at++;
        switch (c) {
        case 'b': *o++ = '\b'; break;
        case 'f': *o++ = '\f'; break;
        case 'n': *o++ = '\n'; break;
        case 'r': *o++ = '\r'; break;
        case 't': *o++ = '\t'; break;
        case 'u': {
            uint32_t cp = 0;
            if (!jhex4(p, &cp)) { free(buf); return NULL; }
            if (cp >= 0xD800u && cp < 0xDC00u &&
                p->end - p->at >= 6 && p->at[0] == '\\' && p->at[1] == 'u') {
                p->at += 2;
                uint32_t lo = 0;
                if (!jhex4(p, &lo) || lo < 0xDC00u || lo >= 0xE000u) {
                    free(buf);
                    return NULL;
                }
                cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
            }
            jemit_utf8(&o, cp);
            break;
        }
        case '"':
        case '\\':
        case '/':
            *o++ = c;
            break;
        default:
            free(buf);
            return NULL;
        }
    }
    p->at++; /* skip closing '"' */
    *o = '\0';
    return buf;
}

static JsonNode *jparse_value(JParser *p);

static JsonNode *jparse_container(JParser *p, bool is_obj) {
    JsonNode *n = jnew(is_obj ? SCE_JSON_TYPE_OBJECT : SCE_JSON_TYPE_ARRAY);
    if (!n) return NULL;
    p->at++; /* skip { or [ */
    jspace(p);
    if (p->at < p->end && *p->at == (is_obj ? '}' : ']')) {
        p->at++;
        return n;
    }
    for (;;) {
        char *key = NULL;
        jspace(p);
        if (is_obj) {
            key = jstring(p);
            if (!key) { jfree_tree(n); return NULL; }
            jspace(p);
            if (p->at >= p->end || *p->at++ != ':') {
                free(key);
                jfree_tree(n);
                return NULL;
            }
        }
        JsonNode *child = jparse_value(p);
        if (!child || !jappend(n, key, child)) {
            free(key);
            jfree_tree(child);
            jfree_tree(n);
            return NULL;
        }
        jspace(p);
        if (p->at >= p->end) { jfree_tree(n); return NULL; }
        char sep = *p->at++;
        if (sep == ',') continue;
        if (sep == (is_obj ? '}' : ']')) return n;
        jfree_tree(n);
        return NULL;
    }
}

static JsonNode *jparse_value(JParser *p) {
    jspace(p);
    if (p->at >= p->end || p->depth >= 256) return NULL;
    p->depth++;
    JsonNode *n = NULL;
    char c = *p->at;

    if (c == '{' || c == '[') {
        n = jparse_container(p, c == '{');
    } else if (c == '"') {
        char *s = jstring(p);
        if (s) {
            n = jnew(SCE_JSON_TYPE_STRING);
            if (n) { n->owned_text = s; n->string.text = s; }
            else free(s);
        }
    } else if (p->end - p->at >= 4 && memcmp(p->at, "true", 4) == 0) {
        p->at += 4;
        n = jnew(SCE_JSON_TYPE_BOOLEAN);
        if (n) n->boolean = true;
    } else if (p->end - p->at >= 5 && memcmp(p->at, "false", 5) == 0) {
        p->at += 5;
        n = jnew(SCE_JSON_TYPE_BOOLEAN);
        if (n) n->boolean = false;
    } else if (p->end - p->at >= 4 && memcmp(p->at, "null", 4) == 0) {
        p->at += 4;
        n = jnew(SCE_JSON_TYPE_NULL);
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        char num[64];
        size_t len = 0;
        bool is_real = false;
        while (p->at < p->end && len + 1 < sizeof(num)) {
            char ch = *p->at;
            if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' ||
                ch == '.' || ch == 'e' || ch == 'E') {
                if (ch == '.' || ch == 'e' || ch == 'E') is_real = true;
                num[len++] = ch;
                p->at++;
            } else {
                break;
            }
        }
        num[len] = '\0';
        if (is_real) {
            n = jnew(SCE_JSON_TYPE_REAL);
            if (n) n->real = strtod(num, NULL);
        } else if (num[0] != '-') {
            unsigned long long u = strtoull(num, NULL, 10);
            if (u > (unsigned long long)INT64_MAX) {
                n = jnew(SCE_JSON_TYPE_UINTEGER);
                if (n) { n->uinteger = (uint64_t)u; n->integer = (int64_t)u; n->real = (double)u; }
            } else {
                n = jnew(SCE_JSON_TYPE_INTEGER);
                if (n) { n->integer = (int64_t)u; n->uinteger = (uint64_t)u; n->real = (double)u; }
            }
        } else {
            long long s = strtoll(num, NULL, 10);
            n = jnew(SCE_JSON_TYPE_INTEGER);
            if (n) { n->integer = (int64_t)s; n->uinteger = (uint64_t)s; n->real = (double)s; }
        }
    }

    p->depth--;
    return n;
}

/* ---- PS4_ABI sce::Json C++ methods ---- */
static PS4_ABI void j_init_ctor(void *self) { (void)self; }
static PS4_ABI void j_init_dtor(void *self) { (void)self; }
static PS4_ABI int32_t j_init_initialize(void *self, const void *param) {
    (void)self; (void)param;
    return 0;
}
static PS4_ABI void j_alloc_ctor(void *self) { (void)self; }
static PS4_ABI void j_alloc_dtor(void *self) { (void)self; }
static PS4_ABI void j_alloc_notify_error(void *self, int32_t err, uint64_t sz, void *user) {
    (void)self; (void)user;
    LOG_WARN_MSG(LOG_CAT_HLE, "sce::Json::MemAllocator error=0x%x size=%llu",
                 (unsigned)err, (unsigned long long)sz);
}

static PS4_ABI void j_val_ctor(SceJsonValue *v) {
    if (v) { v->pad = 0; v->magic = J_MAGIC; v->node = NULL; }
}
static PS4_ABI void j_val_dtor(SceJsonValue *v) {
    if (!v) return;
    JsonNode *n = (v->magic == J_MAGIC) ? v->node : NULL;
    if (n && n != &g_null_node && v != &n->face) {
        jfree_tree(n);
    }
    v->magic = 0;
    v->node = NULL;
}
static PS4_ABI void j_val_clear(SceJsonValue *v) {
    if (!v) return;
    JsonNode *n = (v->magic == J_MAGIC) ? v->node : NULL;
    if (n && n != &g_null_node && v != &n->face) {
        jfree_tree(n);
    }
    v->node = NULL;
}
static PS4_ABI int32_t j_val_set_null_cb(void *cb, void *ctx) {
    (void)cb; (void)ctx; return 0;
}
static PS4_ABI uint64_t j_val_count(const SceJsonValue *v) {
    JsonNode *n = jnode_of(v);
    if (n->type == SCE_JSON_TYPE_ARRAY || n->type == SCE_JSON_TYPE_OBJECT) {
        return (uint64_t)n->count;
    }
    return 0;
}
static PS4_ABI int32_t j_val_get_type(const SceJsonValue *v) {
    return (int32_t)jnode_of(v)->type;
}
static PS4_ABI const SceJsonString *j_val_get_string(const SceJsonValue *v) {
    JsonNode *n = jnode_of(v);
    return (n->type == SCE_JSON_TYPE_STRING) ? &n->string : &g_empty_str;
}
static PS4_ABI const uint8_t *j_val_get_boolean(const SceJsonValue *v) {
    JsonNode *n = jnode_of(v);
    return (n->type == SCE_JSON_TYPE_BOOLEAN) ? (const uint8_t *)&n->boolean : &g_false_val;
}
static PS4_ABI const int64_t *j_val_get_integer(const SceJsonValue *v) {
    JsonNode *n = jnode_of(v);
    return (n->type == SCE_JSON_TYPE_INTEGER || n->type == SCE_JSON_TYPE_UINTEGER)
        ? &n->integer : &g_zero_i64;
}
static PS4_ABI const uint64_t *j_val_get_uinteger(const SceJsonValue *v) {
    JsonNode *n = jnode_of(v);
    return (n->type == SCE_JSON_TYPE_UINTEGER || n->type == SCE_JSON_TYPE_INTEGER)
        ? &n->uinteger : &g_zero_u64;
}
static PS4_ABI const SceJsonValue *j_val_at_key(const SceJsonValue *v, const char *key) {
    JsonNode *n = jnode_of(v);
    if (n->type == SCE_JSON_TYPE_OBJECT && key) {
        for (size_t i = 0; i < n->count; ++i) {
            if (n->keys[i] && strcmp(n->keys[i], key) == 0) {
                return &n->items[i]->face;
            }
        }
    }
    return &g_null_node.face;
}
static PS4_ABI const SceJsonValue *j_val_at_index(const SceJsonValue *v, uint64_t idx) {
    JsonNode *n = jnode_of(v);
    if ((n->type == SCE_JSON_TYPE_ARRAY || n->type == SCE_JSON_TYPE_OBJECT) && idx < n->count) {
        return &n->items[idx]->face;
    }
    return &g_null_node.face;
}
static PS4_ABI const SceJsonValue *j_val_refer_str(SceJsonValue *v, const SceJsonString *key) {
    return j_val_at_key(v, (key && key->text) ? key->text : "");
}
static PS4_ABI const SceJsonValue *j_val_refer_idx(SceJsonValue *v, uint64_t idx) {
    return j_val_at_index(v, idx);
}
static PS4_ABI int32_t j_parser_parse(SceJsonValue *out, const char *buf, uint64_t size) {
    if (!out || !buf) return SCE_JSON_ERROR_INVALID_ARG;
    JParser p = { buf, buf + size, 0 };
    JsonNode *root = jparse_value(&p);
    if (!root) return SCE_JSON_ERROR_PARSE_FAILED;
    jspace(&p);
    if (p.at != p.end) {
        jfree_tree(root);
        return SCE_JSON_ERROR_PARSE_FAILED;
    }
    j_val_clear(out);
    out->pad = 0;
    out->magic = J_MAGIC;
    out->node = root;
    return 0;
}

static PS4_ABI void j_str_ctor_cstr(SceJsonString *s, const char *text) {
    if (!s) return;
    size_t len = text ? strlen(text) : 0;
    char *copy = (char *)malloc(len + 1);
    if (copy) {
        if (len > 0) memcpy(copy, text, len);
        copy[len] = '\0';
    }
    s->text = copy;
}
static PS4_ABI void j_str_dtor(SceJsonString *s) {
    if (!s) return;
    free((void *)s->text);
    s->text = NULL;
}
static PS4_ABI const char *j_str_cstr(const SceJsonString *s) {
    return (s && s->text) ? s->text : "";
}
static PS4_ABI int32_t j_str_eq_cstr(const SceJsonString *s, const char *other) {
    const char *a = (s && s->text) ? s->text : "";
    const char *b = other ? other : "";
    return strcmp(a, b) == 0 ? 1 : 0;
}
static PS4_ABI SceJsonString *j_str_substr(SceJsonString *ret, const SceJsonString *self,
                                           uint64_t pos, uint64_t len) {
    const char *src = (self && self->text) ? self->text : "";
    size_t slen = strlen(src);
    if (pos > slen) pos = slen;
    size_t avail = slen - (size_t)pos;
    size_t take = (len < avail) ? (size_t)len : avail;
    char *copy = (char *)malloc(take + 1);
    if (copy) {
        if (take > 0) memcpy(copy, src + pos, take);
        copy[take] = '\0';
    }
    if (ret) ret->text = copy;
    return ret;
}

size_t hle_register_json2_symbols(NidRegistry *reg) {
    if (!reg) return 0;
    struct {
        const char *name;
        void *fn;
    } defs[] = {
        { "_ZN3sce4Json11InitializerC1Ev",                                       (void *)&j_init_ctor },
        { "_ZN3sce4Json11InitializerD1Ev",                                       (void *)&j_init_dtor },
        { "_ZN3sce4Json11Initializer10initializeEPKNS0_13InitParameterE",        (void *)&j_init_initialize },
        { "_ZN3sce4Json12MemAllocatorC2Ev",                                      (void *)&j_alloc_ctor },
        { "_ZN3sce4Json12MemAllocatorD2Ev",                                      (void *)&j_alloc_dtor },
        { "_ZN3sce4Json12MemAllocator11notifyErrorEimPv",                        (void *)&j_alloc_notify_error },
        { "_ZN3sce4Json5ValueC1Ev",                                              (void *)&j_val_ctor },
        { "_ZN3sce4Json5ValueD1Ev",                                              (void *)&j_val_dtor },
        { "_ZN3sce4Json5Value5clearEv",                                          (void *)&j_val_clear },
        { "_ZNK3sce4Json5Value5countEv",                                         (void *)&j_val_count },
        { "_ZNK3sce4Json5Value7getTypeEv",                                       (void *)&j_val_get_type },
        { "_ZN3sce4Json5Value21setNullAccessCallBackEPFRKS1_NS0_9ValueTypeEPS2_PvES6_", (void *)&j_val_set_null_cb },
        { "_ZNK3sce4Json5ValueixEPKc",                                           (void *)&j_val_at_key },
        { "_ZNK3sce4Json5ValueixEm",                                             (void *)&j_val_at_index },
        { "_ZN3sce4Json5Value10referValueERKNS0_6StringE",                       (void *)&j_val_refer_str },
        { "_ZN3sce4Json5Value10referValueEm",                                    (void *)&j_val_refer_idx },
        { "_ZNK3sce4Json5Value10getBooleanEv",                                   (void *)&j_val_get_boolean },
        { "_ZNK3sce4Json5Value10getIntegerEv",                                   (void *)&j_val_get_integer },
        { "_ZNK3sce4Json5Value11getUIntegerEv",                                  (void *)&j_val_get_uinteger },
        { "_ZNK3sce4Json5Value9getStringEv",                                     (void *)&j_val_get_string },
        { "_ZN3sce4Json6Parser5parseERNS0_5ValueEPKcm",                          (void *)&j_parser_parse },
        { "_ZN3sce4Json6StringC1EPKc",                                           (void *)&j_str_ctor_cstr },
        { "_ZN3sce4Json6StringD1Ev",                                             (void *)&j_str_dtor },
        { "_ZNK3sce4Json6String5c_strEv",                                        (void *)&j_str_cstr },
        { "_ZNK3sce4Json6StringeqEPKc",                                          (void *)&j_str_eq_cstr },
        { "_ZNK3sce4Json6String6substrEmm",                                      (void *)&j_str_substr },
    };

    size_t count = 0;
    for (size_t i = 0; i < sizeof(defs) / sizeof(defs[0]); ++i) {
        if (nid_registry_register_by_name(reg, "libSceJson", "libSceJson2",
                                          defs[i].name, defs[i].fn, NID_SYM_HLE)) {
            count++;
        }
    }
    return count;
}
