#ifndef MLB17_CPU_SAMPLER_H
#define MLB17_CPU_SAMPLER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CpuSamplerGuestMod {
    char name[64];
    uint64_t base;
    uint64_t size;
} CpuSamplerGuestMod;

/* Registers a guest executable/PRX module so offline symbolizers can map RVAs. */
void cpu_sampler_register_guest_module(const char *name, uint64_t base, uint64_t size);

/* Starts the background sampling thread at `hz` Hz (clamped to [10, 2000]). */
bool cpu_sampler_start(uint32_t hz, const char *output_dir);

/* Returns true if the sampler is currently running. */
bool cpu_sampler_is_running(void);

/* Idempotently stops the sampler and writes cpu_samples.json and cpu_stacks.folded. */
void cpu_sampler_stop_and_dump(void);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_CPU_SAMPLER_H */
