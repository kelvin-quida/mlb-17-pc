#ifndef MLB17_NID_H
#define MLB17_NID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MLB17_NID_LEN 11u

typedef enum NidSymbolFlags {
    NID_SYM_NONE    = 0u,
    NID_SYM_DATA    = (1u << 0),
    NID_SYM_WEAK    = (1u << 1),
    NID_SYM_HLE     = (1u << 2),
    NID_SYM_PRX     = (1u << 3),
    NID_SYM_PARTIAL = (1u << 4),
    NID_SYM_STUB    = (1u << 5)
} NidSymbolFlags;

typedef struct NidEntry {
    char module[64];
    char library[64];
    char nid[16];
    char name[96];
    void *address;
    uint32_t flags;
    bool occupied;
} NidEntry;

typedef struct NidRegistry {
    NidEntry *slots;
    size_t capacity;
    size_t count;
    size_t unresolved_count;
} NidRegistry;

/* Computes the 11-char PS4 NID from a symbol name using SHA-1 + PS4 suffix. */
void nid_from_name(const char *symbol_name, char out_nid[12]);

/* Decodes a PS4 base64 library/module ID token (e.g. "q", "J", "AB"). */
bool nid_decode_b64_id(const char *token, uint16_t *out_id);

/* Splits "NID#libToken#modToken" into components. */
bool nid_split_symbol(const char *full_sym,
                      char out_nid[16],
                      char out_lib_tok[16],
                      char out_mod_tok[16]);

bool nid_registry_init(NidRegistry *reg, size_t initial_capacity);
void nid_registry_destroy(NidRegistry *reg);

/* Registers an explicit symbol contract (NULL address is rejected). */
bool nid_registry_register(NidRegistry *reg,
                           const char *module,
                           const char *library,
                           const char *nid,
                           const char *name,
                           void *address,
                           uint32_t flags);

/* Registers or updates an existing (module, library, nid) entry in-place.
 * Returns false on invalid arguments or OOM. */
bool nid_registry_register_override(NidRegistry *reg,
                                    const char *module,
                                    const char *library,
                                    const char *nid,
                                    const char *name,
                                    void *address,
                                    uint32_t flags);

bool nid_registry_register_by_name(NidRegistry *reg,
                                   const char *module,
                                   const char *library,
                                   const char *name,
                                   void *address,
                                   uint32_t flags);

/* Strict lookup: returns NULL if unresolved (NEVER invents auto-success stubs).
 * Supports documented libkernel <-> libScePosix equivalence for identical contracts. */
void *nid_registry_resolve(NidRegistry *reg,
                           const char *module,
                           const char *library,
                           const char *nid,
                           const char **out_resolved_name);

size_t nid_registry_count(const NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_NID_H */
