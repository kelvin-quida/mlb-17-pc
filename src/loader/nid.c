#include "loader/nid.h"
#include "core/diag.h"
#include "core/log.h"

#include <stdlib.h>
#include <string.h>

/* ---- Self-contained SHA-1 (FIPS 180-4) for PS4 NID generation ---- */
typedef struct Sha1Ctx {
    uint32_t state[5];
    uint64_t count;
    uint8_t buffer[64];
} Sha1Ctx;

static uint32_t rotl32(uint32_t v, uint32_t bits) {
    return (v << bits) | (v >> (32u - bits));
}

static void sha1_transform(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)block[i * 4 + 0] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 80; ++i) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (int i = 0; i < 80; ++i) {
        uint32_t f, k;
        if (i < 20)      { f = (b & c) | ((~b) & d);          k = 0x5A827999u; }
        else if (i < 40) { f = b ^ c ^ d;                     k = 0x6ED9EBA1u; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d);   k = 0x8F1BBCDCu; }
        else             { f = b ^ c ^ d;                     k = 0xCA62C1D6u; }
        uint32_t t = rotl32(a, 5) + f + e + k + w[i];
        e = d; d = c; c = rotl32(b, 30); b = a; a = t;
    }

    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

static void sha1_init(Sha1Ctx *ctx) {
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xEFCDAB89u;
    ctx->state[2] = 0x98BADCFEu;
    ctx->state[3] = 0x10325476u;
    ctx->state[4] = 0xC3D2E1F0u;
    ctx->count = 0;
}

static void sha1_update(Sha1Ctx *ctx, const uint8_t *data, size_t len) {
    size_t idx = (size_t)(ctx->count & 63u);
    ctx->count += len;
    for (size_t i = 0; i < len; ++i) {
        ctx->buffer[idx++] = data[i];
        if (idx == 64) {
            sha1_transform(ctx->state, ctx->buffer);
            idx = 0;
        }
    }
}

static void sha1_final(Sha1Ctx *ctx, uint8_t digest[20]) {
    uint64_t bits = ctx->count * 8ULL;
    uint8_t pad = 0x80;
    sha1_update(ctx, &pad, 1);
    uint8_t zero = 0;
    while ((ctx->count & 63u) != 56u) {
        sha1_update(ctx, &zero, 1);
    }
    uint8_t len_be[8];
    for (int i = 0; i < 8; ++i) {
        len_be[i] = (uint8_t)(bits >> (56 - i * 8));
    }
    sha1_update(ctx, len_be, 8);
    for (int i = 0; i < 5; ++i) {
        digest[i * 4 + 0] = (uint8_t)(ctx->state[i] >> 24);
        digest[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
        digest[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 8);
        digest[i * 4 + 3] = (uint8_t)(ctx->state[i]);
    }
}

static const char k_ps4_b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";

static const uint8_t k_ps4_nid_suffix[16] = {
    0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1,
    0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30
};

void nid_from_name(const char *symbol_name, char out_nid[12]) {
    Sha1Ctx ctx;
    uint8_t digest[20];
    sha1_init(&ctx);
    if (symbol_name) {
        sha1_update(&ctx, (const uint8_t *)symbol_name, strlen(symbol_name));
    }
    sha1_update(&ctx, k_ps4_nid_suffix, sizeof(k_ps4_nid_suffix));
    sha1_final(&ctx, digest);

    /* Reverse first 8 bytes (LE -> BE) and base64-encode 11 chars with PS4 alphabet */
    uint8_t rev[9];
    for (int i = 0; i < 8; ++i) {
        rev[i] = digest[7 - i];
    }
    rev[8] = 0;

    int out_pos = 0;
    for (int i = 0; i < 9 && out_pos < 11; i += 3) {
        uint32_t triple = ((uint32_t)rev[i] << 16) |
                          ((uint32_t)rev[i + 1] << 8) |
                          ((uint32_t)rev[i + 2]);
        for (int s = 18; s >= 0 && out_pos < 11; s -= 6) {
            out_nid[out_pos++] = k_ps4_b64[(triple >> s) & 0x3Fu];
        }
    }
    out_nid[11] = '\0';
}

bool nid_decode_b64_id(const char *token, uint16_t *out_id) {
    if (!token || !*token || !out_id) return false;
    uint32_t val = 0;
    for (const char *p = token; *p; ++p) {
        const char *hit = strchr(k_ps4_b64, *p);
        if (!hit) return false;
        val = (val << 6) | (uint32_t)(hit - k_ps4_b64);
        if (val > 0xFFFFu) return false;
    }
    *out_id = (uint16_t)val;
    return true;
}

bool nid_split_symbol(const char *full_sym,
                      char out_nid[16],
                      char out_lib_tok[16],
                      char out_mod_tok[16]) {
    if (!full_sym) return false;
    const char *p1 = strchr(full_sym, '#');
    if (!p1) return false;
    const char *p2 = strchr(p1 + 1, '#');
    if (!p2 || strchr(p2 + 1, '#') != NULL) return false;

    size_t n_len = (size_t)(p1 - full_sym);
    size_t l_len = (size_t)(p2 - (p1 + 1));
    size_t m_len = strlen(p2 + 1);
    if (n_len == 0 || n_len >= 16 || l_len == 0 || l_len >= 16 || m_len == 0 || m_len >= 16) {
        return false;
    }

    memcpy(out_nid, full_sym, n_len);
    out_nid[n_len] = '\0';
    memcpy(out_lib_tok, p1 + 1, l_len);
    out_lib_tok[l_len] = '\0';
    memcpy(out_mod_tok, p2 + 1, m_len);
    out_mod_tok[m_len] = '\0';
    return true;
}

/* ---- FNV-1a open-addressed hash table ---- */
static uint64_t hash_key(const char *module, const char *library, const char *nid) {
    uint64_t h = 14695981039346656037ULL;
    const char *parts[3] = { module ? module : "", library ? library : "", nid ? nid : "" };
    for (int p = 0; p < 3; ++p) {
        for (const unsigned char *s = (const unsigned char *)parts[p]; *s; ++s) {
            h ^= *s;
            h *= 1099511628211ULL;
        }
        h ^= 0xFFu;
        h *= 1099511628211ULL;
    }
    return h;
}

static size_t next_pow2(size_t x) {
    size_t p = 64;
    while (p < x) p <<= 1;
    return p;
}

bool nid_registry_init(NidRegistry *reg, size_t initial_capacity) {
    if (!reg) return false;
    memset(reg, 0, sizeof(*reg));
    size_t cap = next_pow2(initial_capacity < 64 ? 64 : initial_capacity);
    reg->slots = (NidEntry *)calloc(cap, sizeof(NidEntry));
    if (!reg->slots) return false;
    reg->capacity = cap;
    return true;
}

void nid_registry_destroy(NidRegistry *reg) {
    if (!reg) return;
    free(reg->slots);
    memset(reg, 0, sizeof(*reg));
}

static bool nid_registry_grow(NidRegistry *reg) {
    size_t new_cap = reg->capacity * 2;
    NidEntry *new_slots = (NidEntry *)calloc(new_cap, sizeof(NidEntry));
    if (!new_slots) return false;

    for (size_t i = 0; i < reg->capacity; ++i) {
        if (!reg->slots[i].occupied) continue;
        size_t idx = (size_t)(hash_key(reg->slots[i].module,
                                       reg->slots[i].library,
                                       reg->slots[i].nid) & (new_cap - 1));
        while (new_slots[idx].occupied) idx = (idx + 1) & (new_cap - 1);
        new_slots[idx] = reg->slots[i];
    }
    free(reg->slots);
    reg->slots = new_slots;
    reg->capacity = new_cap;
    return true;
}

bool nid_registry_register(NidRegistry *reg,
                           const char *module,
                           const char *library,
                           const char *nid,
                           const char *name,
                           void *address,
                           uint32_t flags) {
    if (!reg || !reg->slots || !module || !library || !nid || !address) {
        return false;
    }
    if ((reg->count + 1) * 10 >= reg->capacity * 7) {
        if (!nid_registry_grow(reg)) return false;
    }

    size_t idx = (size_t)(hash_key(module, library, nid) & (reg->capacity - 1));
    while (reg->slots[idx].occupied) {
        NidEntry *e = &reg->slots[idx];
        if (strcmp(e->module, module) == 0 &&
            strcmp(e->library, library) == 0 &&
            strcmp(e->nid, nid) == 0) {
            e->address = address;
            e->flags = flags;
            if (name) {
                strncpy(e->name, name, sizeof(e->name) - 1);
                e->name[sizeof(e->name) - 1] = '\0';
            }
            return true;
        }
        idx = (idx + 1) & (reg->capacity - 1);
    }

    NidEntry *e = &reg->slots[idx];
    e->occupied = true;
    strncpy(e->module, module, sizeof(e->module) - 1);
    strncpy(e->library, library, sizeof(e->library) - 1);
    strncpy(e->nid, nid, sizeof(e->nid) - 1);
    if (name) strncpy(e->name, name, sizeof(e->name) - 1);
    e->address = address;
    e->flags = flags;
    reg->count++;
    if (flags & NID_SYM_HLE) {
        DiagApiStatus st = (flags & NID_SYM_STUB) ? DIAG_API_STUB
                         : (flags & NID_SYM_PARTIAL) ? DIAG_API_PARTIAL
                         : DIAG_API_IMPLEMENTED;
        diag_api_register(module, library, nid, name, st);
    }
    return true;
}

bool nid_registry_register_override(NidRegistry *reg,
                                    const char *module,
                                    const char *library,
                                    const char *nid,
                                    const char *name,
                                    void *address,
                                    uint32_t flags) {
    /* nid_registry_register updates matching (module, library, nid) slots in-place. */
    return nid_registry_register(reg, module, library, nid, name, address, flags);
}

bool nid_registry_register_by_name(NidRegistry *reg,
                                   const char *module,
                                   const char *library,
                                   const char *name,
                                   void *address,
                                   uint32_t flags) {
    if (!name) return false;
    char nid[12];
    nid_from_name(name, nid);
    return nid_registry_register(reg, module, library, nid, name, address, flags);
}

static const NidEntry *lookup_exact(const NidRegistry *reg,
                                    const char *module,
                                    const char *library,
                                    const char *nid) {
    size_t idx = (size_t)(hash_key(module, library, nid) & (reg->capacity - 1));
    for (size_t probe = 0; probe < reg->capacity; ++probe) {
        const NidEntry *e = &reg->slots[idx];
        if (!e->occupied) return NULL;
        if (strcmp(e->module, module) == 0 &&
            strcmp(e->library, library) == 0 &&
            strcmp(e->nid, nid) == 0) {
            return e;
        }
        idx = (idx + 1) & (reg->capacity - 1);
    }
    return NULL;
}

void *nid_registry_resolve(NidRegistry *reg,
                           const char *module,
                           const char *library,
                           const char *nid,
                           const char **out_resolved_name) {
    if (!reg || !reg->slots || !module || !library || !nid) return NULL;

    const NidEntry *e = lookup_exact(reg, module, library, nid);

    /* Documented MLB PC / PS4 libc quirk: identical POSIX contracts may be imported
     * under either libkernel::libScePosix or libkernel::libkernel. */
    if (!e && strcmp(module, "libkernel") == 0) {
        if (strcmp(library, "libScePosix") == 0) {
            e = lookup_exact(reg, "libkernel", "libkernel", nid);
        } else if (strcmp(library, "libkernel") == 0) {
            e = lookup_exact(reg, "libkernel", "libScePosix", nid);
        }
    }

    if (!e) {
        reg->unresolved_count++;
        return NULL;
    }
    if (out_resolved_name) {
        *out_resolved_name = e->name[0] ? e->name : e->nid;
    }
    return e->address;
}

size_t nid_registry_count(const NidRegistry *reg) {
    return reg ? reg->count : 0;
}
