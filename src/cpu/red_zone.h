#ifndef MLB17_RED_ZONE_H
#define MLB17_RED_ZONE_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A loaded module segment relative to the module's base address. */
typedef struct CpuRedZoneSegment {
    uint64_t address;
    uint64_t mem_size;
    uint64_t file_size;
    uint32_t elf_flags; /* 1=PF_X, 2=PF_W, 4=PF_R */
} CpuRedZoneSegment;

typedef struct CpuRedZoneStats {
    uint32_t functions_scanned;
    uint32_t red_zone_functions;
    uint32_t accesses_patched;
    uint32_t jumps_emitted;
    uint32_t neighbours_moved;
    uint32_t accesses_left;
    uint32_t skipped_calls;
    uint32_t skipped_indirect;
    uint32_t skipped_lsda;
    uint32_t skipped_undecodable;
} CpuRedZoneStats;

typedef struct CpuRedZoneRegion {
    uint64_t thunk_start;
    uint64_t thunk_end;
    uint64_t site_offset;
    char module_name[64];
    _Atomic uint8_t seen;
} CpuRedZoneRegion;

typedef struct CpuRedZoneUnprotected {
    uint64_t start_va;
    uint64_t end_va;
    uint64_t mod_base;
    char module_name[64];
    const char *why;
} CpuRedZoneUnprotected;

typedef struct CpuRedZone {
    uint8_t *reserved_base;
    size_t reserved_size;
    size_t reserved_used;

    uint8_t **extra_chunks;
    size_t extra_chunk_count;
    size_t extra_chunk_cap;

    uint8_t *active_chunk;
    size_t active_chunk_used;

    CpuRedZoneRegion *regions;
    size_t region_count;
    size_t region_cap;

    CpuRedZoneUnprotected *unprotected;
    size_t unprotected_count;
    size_t unprotected_cap;

    _Atomic uint64_t faults_kept;
    _Atomic uint64_t unprotected_faults;
    bool initialized;
} CpuRedZone;

void cpu_red_zone_init(CpuRedZone *rz);
void cpu_red_zone_destroy(CpuRedZone *rz);

/* Reserves virtual address space for executable thunks near guest modules
 * before the GPU/Vulkan driver allocates memory in the same rel32 window. */
void cpu_red_zone_reserve_hint(CpuRedZone *rz, uint64_t hint_va, size_t reserve_bytes);

/* Scans a loaded guest module (while still writable, AFTER FS->GS and SSE4a
 * patches and BEFORE applying RX/RO protections) and redirects memory accesses
 * inside System V red-zone leaf functions to thunks that lower RSP by 128 bytes.
 * Controlled by MLB17_RED_ZONE (fallback BB_RED_ZONE): "0" disables, "list" logs. */
bool cpu_red_zone_patch_module(CpuRedZone *rz,
                               const char *module_name,
                               uint8_t *image,
                               uint64_t image_size,
                               const CpuRedZoneSegment *segments,
                               size_t segment_count,
                               uint64_t eh_frame_hdr_offset,
                               uint64_t eh_frame_hdr_size,
                               CpuRedZoneStats *out_stats);

/* Returns true if `addr` lies inside a red-zone thunk, reporting its origin. */
bool cpu_red_zone_lookup_thunk(const CpuRedZone *rz,
                               uint64_t addr,
                               const char **out_module,
                               uint64_t *out_site_offset);

/* Called when a page fault at `rip` was resolved by the VEH handler. */
void cpu_red_zone_on_fault_handled(CpuRedZone *rz, uint64_t rip);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_RED_ZONE_H */
