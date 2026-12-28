#ifndef MLB17_HLE_GNM_DRIVER_H
#define MLB17_HLE_GNM_DRIVER_H

#include "gpu/pm4.h"
#include "hle/sync.h"
#include "loader/nid.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GNM_MAX_COMPUTE_QUEUES   64u
#define GNM_MAX_WORKLOAD_STREAMS 32u

typedef struct GnmComputeQueue {
    bool mapped;
    uint32_t pipe_id;
    uint32_t queue_id;
    uint32_t priority;
    void *ring_base;
    uint32_t ring_size_dw;
    uint32_t *read_ptr;
    uint64_t ding_dongs;
} GnmComputeQueue;

typedef struct GnmWorkloadStream {
    bool active;
    bool in_workload;
    uint64_t submit_count;
    char name[32];
} GnmWorkloadStream;

typedef struct GnmDriverState {
    Pm4Processor *pm4;
    GnmComputeQueue queues[GNM_MAX_COMPUTE_QUEUES];
    GnmWorkloadStream workloads[GNM_MAX_WORKLOAD_STREAMS];
    HleEqueue *eop_equeue;
    uintptr_t eop_event_id;
    void *eop_event_udata;
    uint64_t submit_count;
    uint64_t submit_flip_count;
    uint64_t submit_errors;
    uint32_t max_dcb_count;
    uint32_t last_dcb_count;
    uint64_t mip_stats_reports;
    uint64_t es_binds;
    uint64_t gs_binds;
    uint64_t hs_binds;
    uint64_t ls_binds;
    const void *last_waited_addr;
    uint64_t tess_ring_base;
    bool initialized;
} GnmDriverState;

void hle_gnm_init(GnmDriverState *state, Pm4Processor *pm4);
void hle_gnm_attach(GnmDriverState *state);

/* Registers all 85 libSceGnmDriver SDK 3.50/4.00 symbols imported by MLB 17. */
size_t hle_register_gnm_driver_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_GNM_DRIVER_H */
