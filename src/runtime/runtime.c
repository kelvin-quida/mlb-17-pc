#include "runtime/runtime.h"
#include "core/cpu_sampler.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/ajm.h"
#include "hle/audio.h"
#include "hle/dialogs_aux.h"
#include "hle/hle_registry.h"
#include "hle/imagedec.h"
#include "hle/json2.h"
#include "hle/libc_internal.h"
#include "hle/libkernel_ext.h"
#include "hle/net_offline.h"
#include "hle/pad_input.h"
#include "hle/sys_services.h"
#include "hle/thread.h"

#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define rt_mkdir(p) _mkdir(p)
#else
#include <sys/stat.h>
#define rt_mkdir(p) mkdir((p), 0755)
#endif

#define RT_DEFAULT_ARENA_BYTES  (8ULL * 1024ULL * 1024ULL * 1024ULL)
#define RT_DEFAULT_DIRECT_BYTES 0x120000000ULL /* 4.5 GiB base PS4 direct memory */
#define RT_TCB_SIZE             0x100u
#define RT_DEFAULT_CANARY       0x595E9FBD94FDA700ULL

static RuntimeContext *g_active_rt = NULL;
static _Atomic bool g_in_fault_dump = false;
static _Atomic bool g_watchdog_cancel = false;
static jmp_buf g_guest_exit_jmp;
static volatile bool g_guest_exit_armed = false;
static volatile int g_guest_exit_code = 0;

static _Thread_local uint8_t *tl_tcb_raw = NULL;
static _Thread_local uint8_t *tl_tcb_ptr = NULL;
static _Thread_local uint64_t tl_tcb_static_size = 0;

static _Atomic uint64_t g_eboot_fps_base = 0;
static _Atomic uint64_t g_pacer_logged_rvas[16];
static _Atomic uint64_t g_eboot_onramp_base = 0;
static _Atomic uint64_t g_eboot_onramp_orig_enter = 0;
static _Atomic uint64_t g_eboot_onramp_orig_exit = 0;
static _Atomic uint64_t g_eboot_onramp_orig_update = 0;
static _Atomic uint64_t g_eboot_onramp_update_ticks = 0;
static _Atomic uint64_t g_eboot_onramp_clear_count = 0;
static _Atomic uint64_t g_eboot_fade_base = 0;
static _Atomic uint64_t g_eboot_orig_pres_fade_in = 0;
static _Atomic uint64_t g_eboot_orig_pres_fade_out = 0;
static _Atomic uint64_t g_eboot_orig_game_app_init_base = 0;
static _Atomic uint64_t g_eboot_pres_fade_in_logs = 0;
static _Atomic uint64_t g_eboot_pres_fade_out_logs = 0;
static _Atomic uint64_t g_eboot_gameplay_fade_fixes = 0;
static _Atomic uint64_t g_eboot_fade_gate_logs = 0;
static _Atomic uint64_t g_eboot_fade_gate_rescues = 0;
static _Atomic uint64_t g_eboot_orig_gs_enter[9];
static _Atomic uint64_t g_eboot_orig_gs_update[9];
static _Atomic uint64_t g_eboot_gs_enter_logs[9];
static _Atomic uint64_t g_eboot_gs_stuck_since_ns[9];

static void reset_all_gs_stuck_timers(void) {
    for (size_t i = 0; i < 9; ++i) {
        atomic_store_explicit(&g_eboot_gs_stuck_since_ns[i], 0ULL, memory_order_relaxed);
    }
}

bool runtime_gameplay_fade_should_rescue(size_t gs_idx, uint64_t *stuck_since_ns, uint64_t now_ns) {
    const uint64_t timeout_ns = (gs_idx < 4u) ? 2500000000ULL : 5000000000ULL;
    if (!stuck_since_ns || now_ns == 0ULL) {
        return false;
    }
    if (*stuck_since_ns == 0ULL || now_ns < *stuck_since_ns) {
        *stuck_since_ns = now_ns;
        return false;
    }
    if ((now_ns - *stuck_since_ns) >= timeout_ns) {
        *stuck_since_ns = 0ULL;
        return true;
    }
    return false;
}

#ifdef _WIN32
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002u
#endif
static _Thread_local LONGLONG tl_menu_next_qpc = 0;
static _Thread_local HANDLE tl_menu_timer = NULL;
static _Thread_local bool tl_menu_timer_inited = false;
#else
static _Thread_local uint64_t tl_menu_next_ns = 0;
#endif

bool runtime_fps_pacer_caller_is_gameplay(uint64_t caller_rva) {
    return caller_rva == 0x9d696dULL || /* GAME::WaitForFrame (vtable +0xe0 @ 0x19092b8) */
           caller_rva == 0x9d687fULL || /* GAME render/callback loop (0x9d62e0) */
           caller_rva == 0x961443ULL;   /* HRDERBY / TRAIN / Practice 3D gameplay */
}

static void pacer_log_caller_once(uint64_t rva, bool unlocked) {
    uint64_t key = (rva != 0ULL) ? rva : UINT64_MAX;
    for (size_t i = 0; i < 16; ++i) {
        uint64_t cur = atomic_load_explicit(&g_pacer_logged_rvas[i], memory_order_relaxed);
        if (cur == key) return;
        if (cur == 0ULL) {
            uint64_t expected = 0ULL;
            if (atomic_compare_exchange_strong_explicit(
                    &g_pacer_logged_rvas[i], &expected, key,
                    memory_order_acq_rel, memory_order_relaxed)) {
                LOG_INFO_MSG(LOG_CAT_LOADER,
                             "UnlockFPS pacer caller eboot+0x%llx -> %s",
                             (unsigned long long)rva,
                             unlocked ? "UNLOCKED (gameplay)" : "60 FPS (menu/loading/FMV)");
                return;
            }
            if (expected == key) return;
        }
    }
}

static PS4_ABI int32_t runtime_fps_pacer_pre_hook(int32_t min_ticks, uint64_t caller_ret) {
    uint64_t base = atomic_load_explicit(&g_eboot_fps_base, memory_order_relaxed);
    uint64_t rva = (base != 0ULL && caller_ret >= base) ? (caller_ret - base) : 0ULL;
    bool unlocked = (rva != 0ULL) && runtime_fps_pacer_caller_is_gameplay(rva);
    pacer_log_caller_once(rva, unlocked);

    if (unlocked) {
#ifdef _WIN32
        tl_menu_next_qpc = 0;
#else
        tl_menu_next_ns = 0;
#endif
        return min_ticks;
    }

#ifdef _WIN32
    static _Atomic LONGLONG s_qpc_freq = 0;
    LONGLONG qpc_freq = atomic_load_explicit(&s_qpc_freq, memory_order_relaxed);
    if (qpc_freq == 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        qpc_freq = (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        atomic_store_explicit(&s_qpc_freq, qpc_freq, memory_order_relaxed);
    }
    if (!tl_menu_timer_inited) {
        tl_menu_timer = CreateWaitableTimerExW(NULL, NULL,
                                                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                                TIMER_ALL_ACCESS);
        if (!tl_menu_timer) {
            tl_menu_timer = CreateWaitableTimerW(NULL, TRUE, NULL);
        }
        tl_menu_timer_inited = true;
    }
    const LONGLONG period_qpc = qpc_freq / 60;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (tl_menu_next_qpc == 0 || (now.QuadPart - tl_menu_next_qpc) > period_qpc * 2) {
        tl_menu_next_qpc = now.QuadPart + period_qpc;
        return min_ticks;
    }
    while (now.QuadPart < tl_menu_next_qpc) {
        const LONGLONG rem_qpc = tl_menu_next_qpc - now.QuadPart;
        const LONGLONG rem_us = (rem_qpc * 1000000LL) / qpc_freq;
        if (rem_us > 1500 && tl_menu_timer) {
            LARGE_INTEGER due;
            due.QuadPart = -((rem_us - 500) * 10LL);
            if (SetWaitableTimer(tl_menu_timer, &due, 0, NULL, NULL, FALSE)) {
                WaitForSingleObject(tl_menu_timer, 20);
            } else {
                Sleep(1);
            }
        } else if (rem_us > 2000) {
            Sleep(1);
        } else {
            SwitchToThread();
        }
        QueryPerformanceCounter(&now);
    }
    tl_menu_next_qpc += period_qpc;
#else
    const uint64_t period_ns = 16666667ULL;
    uint64_t now_ns = plat_time_ns();
    if (tl_menu_next_ns == 0 || (now_ns > tl_menu_next_ns && (now_ns - tl_menu_next_ns) > period_ns * 2ULL)) {
        tl_menu_next_ns = now_ns + period_ns;
        return min_ticks;
    }
    while (now_ns < tl_menu_next_ns) {
        uint64_t rem_ns = tl_menu_next_ns - now_ns;
        if (rem_ns > 1500000ULL) {
            plat_sleep_ns(rem_ns - 500000ULL);
        } else {
            plat_sleep_ns(0);
        }
        now_ns = plat_time_ns();
    }
    tl_menu_next_ns += period_ns;
#endif
    return min_ticks;
}

bool runtime_patch_eboot_fps_pacer(uint8_t *seg_data, uint64_t seg_vaddr,
                                   uint64_t seg_filesz, uint64_t eboot_base) {
    static const uint64_t k_gate_rva = 0x5296efULL;
    static const uint64_t k_imm_neg_rva = 0x5298b3ULL;
    static const uint64_t k_imm_step_rva = 0x5298e9ULL;
    static const uint64_t k_pool_rva = 0x16751fcULL;
    static const uint64_t k_pool_end_rva = 0x1675210ULL;

    static const uint8_t k_sig_gate[21] = {
        0x48, 0x8b, 0x05, 0x4a, 0x3b, 0xb5, 0x0c,
        0x48, 0x85, 0xc0,
        0x74, 0x65,
        0x83, 0xb8, 0xa4, 0x02, 0x00, 0x00, 0x01,
        0x75, 0x5c
    };
    static const uint8_t k_sig_imm_neg[6] = {
        0x41, 0xb8, 0x0f, 0x74, 0x5a, 0xba /* mov r8d, -0.05/60f */
    };
    static const uint8_t k_sig_imm_step[5] = {
        0xb9, 0x89, 0x88, 0x88, 0x3c /* mov ecx, 1/60f */
    };
    static const uint8_t k_sig_pool[20] = {
        0xbd, 0x37, 0x86, 0x35, /* 1e-6f */
        0x89, 0x88, 0x88, 0x3c, /* 1/60f @ 0x1675200 */
        0x00, 0x00, 0x80, 0x3f, /* 1.0f @ 0x1675204 */
        0x0f, 0x74, 0x5a, 0xba, /* -0.05/60f @ 0x1675208 */
        0x00, 0x24, 0x74, 0x49  /* 1000000.0f @ 0x167520c */
    };

    if (!seg_data || seg_vaddr > k_gate_rva || seg_filesz < (k_pool_end_rva - seg_vaddr)) {
        return false;
    }

    uint8_t *gate = seg_data + (k_gate_rva - seg_vaddr);
    uint8_t *imm_neg = seg_data + (k_imm_neg_rva - seg_vaddr);
    uint8_t *imm_step = seg_data + (k_imm_step_rva - seg_vaddr);
    uint8_t *pool = seg_data + (k_pool_rva - seg_vaddr);

    if (memcmp(gate, k_sig_gate, sizeof(k_sig_gate)) != 0 ||
        memcmp(imm_neg, k_sig_imm_neg, sizeof(k_sig_imm_neg)) != 0 ||
        memcmp(imm_step, k_sig_imm_step, sizeof(k_sig_imm_step)) != 0 ||
        memcmp(pool, k_sig_pool, sizeof(k_sig_pool)) != 0) {
        return false;
    }

    /* Redirect gate @ 0x5296ef to pre-hook, then jump to normal path @ 0x529760. */
    static const uint8_t k_inv_8192[4] = { 0x00, 0x00, 0x00, 0x39 };       /* 1/8192f (0x39000000) */
    static const uint8_t k_neg_clamp[4] = { 0x00, 0x00, 0x00, 0xb7 };      /* -1/131072f (0xb7000000) */
    static const uint8_t k_zero_f[4] = { 0x00, 0x00, 0x00, 0x00 };         /* 0.0f (skip usleep loop) */

    uint64_t hook_addr = (uint64_t)(uintptr_t)&runtime_fps_pacer_pre_hook;
    gate[0] = 0x48; /* mov rsi, [rbp+8] (caller return address) */
    gate[1] = 0x8b;
    gate[2] = 0x75;
    gate[3] = 0x08;
    gate[4] = 0x48; /* movabs rax, hook_addr */
    gate[5] = 0xb8;
    memcpy(gate + 6, &hook_addr, 8);
    gate[14] = 0xff; /* call rax */
    gate[15] = 0xd0;
    gate[16] = 0x89; /* mov edi, eax (restore min_ticks) */
    gate[17] = 0xc7;
    gate[18] = 0xeb; /* jmp rel8 +0x5d -> 0x529760 */
    gate[19] = 0x5d;
    gate[20] = 0x90; /* nop */

    memcpy(imm_neg + 2, k_neg_clamp, 4);
    memcpy(imm_step + 1, k_inv_8192, 4);
    memcpy(pool + 4, k_inv_8192, 4);
    memcpy(pool + 12, k_neg_clamp, 4);
    memcpy(pool + 16, k_zero_f, 4);

    for (size_t i = 0; i < 16; ++i) {
        atomic_store_explicit(&g_pacer_logged_rvas[i], 0ULL, memory_order_relaxed);
    }
    atomic_store_explicit(&g_eboot_fps_base, eboot_base, memory_order_release);
    return true;
}

static bool clear_stuck_black_fade_impl(uint8_t *fade_struct, const char *phase, bool should_log) {
    if (!fade_struct) {
        return false;
    }
    volatile uint8_t *b = (volatile uint8_t *)fade_struct;
    const uint8_t prev_alpha = b[0x03];  /* 0xa861fe7 */
    const uint8_t prev_active = b[0x04]; /* 0xa861fe8 */
    if (prev_alpha == 0u && prev_active == 0u) {
        return false;
    }

    const uint8_t prev_r = b[0x00];      /* 0xa861fe4 */
    const uint8_t prev_g = b[0x01];      /* 0xa861fe5 */
    const uint8_t prev_b = b[0x02];      /* 0xa861fe6 */
    const uint8_t prev_dir = b[0x0c];    /* 0xa861ff0 */
    int32_t prev_hold = 0;
    memcpy(&prev_hold, (const void *)(fade_struct + 0x20), sizeof(prev_hold));

    b[0x03] = 0u; /* alpha */
    b[0x04] = 0u; /* active */
    b[0x0c] = 0u; /* direction */
    const uint64_t zero64 = 0ULL;
    const uint32_t zero32 = 0u;
    memcpy(fade_struct + 0x14, &zero64, sizeof(zero64)); /* completion callback ptr (0xa861ff8) */
    memcpy(fade_struct + 0x1c, &zero32, sizeof(zero32)); /* completion callback val (0xa862000) */
    memcpy(fade_struct + 0x20, &zero32, sizeof(zero32)); /* hold_frames (0xa862004) */

    if (should_log) {
        LOG_INFO_MSG(LOG_CAT_LOADER,
                     "BlackFade[%s]: cleared stuck Black Fade (prev rgba=%02x,%02x,%02x,%02x active=%u dir=%u hold=%d)",
                     phase ? phase : "?",
                     (unsigned)prev_r, (unsigned)prev_g, (unsigned)prev_b, (unsigned)prev_alpha,
                     (unsigned)prev_active, (unsigned)prev_dir, (int)prev_hold);
    }
    return true;
}

bool runtime_patch_eboot_neo_display_height(uint8_t *seg_data, uint64_t seg_vaddr,
                                            uint64_t seg_filesz, uint32_t target_height) {
    static const uint64_t k_neo_table_rva = 0x1773ad0ULL;
    static const uint64_t k_mode_heights_rva = 0x177e260ULL;
    static const uint64_t k_patch_end_rva = 0x177e26cULL;
    static const uint32_t k_expected_neo_table[8] = {
        1920u, 1080u, 2560u, 1440u, 3200u, 1800u, 3840u, 2160u
    };
    static const uint32_t k_expected_mode_heights[3] = {
        1080u, 1440u, 2160u
    };

    if (!seg_data || (target_height != 1080u && target_height != 1440u && target_height != 2160u) ||
        seg_vaddr > k_neo_table_rva || seg_filesz < (k_patch_end_rva - seg_vaddr)) {
        return false;
    }

    uint8_t *neo_table = seg_data + (k_neo_table_rva - seg_vaddr);
    uint8_t *mode_heights = seg_data + (k_mode_heights_rva - seg_vaddr);

    if (memcmp(neo_table, k_expected_neo_table, sizeof(k_expected_neo_table)) != 0 ||
        memcmp(mode_heights, k_expected_mode_heights, sizeof(k_expected_mode_heights)) != 0) {
        return false;
    }

    const uint32_t forced_heights[3] = { target_height, target_height, target_height };
    memcpy(mode_heights, forced_heights, sizeof(forced_heights));

    if (target_height == 1080u) {
        static const uint32_t k_table_1080[8] = {
            1920u, 1080u, 1920u, 1080u, 1920u, 1080u, 1920u, 1080u
        };
        memcpy(neo_table, k_table_1080, sizeof(k_table_1080));
    } else if (target_height == 1440u) {
        static const uint32_t k_table_1440[8] = {
            1920u, 1080u, 2560u, 1440u, 2560u, 1440u, 2560u, 1440u
        };
        memcpy(neo_table, k_table_1440, sizeof(k_table_1440));
    }
    return true;
}

bool runtime_clear_stuck_black_fade(uint8_t *fade_struct) {
    return clear_stuck_black_fade_impl(fade_struct, "Enter", true);
}

static void clear_onramp_fade_rate_limited(uint8_t *fade, const char *phase) {
    if (!fade) {
        return;
    }
    volatile uint8_t *b = (volatile uint8_t *)fade;
    if (b[0x03] == 0u && b[0x04] == 0u) {
        return;
    }
    uint64_t n = atomic_fetch_add_explicit(&g_eboot_onramp_clear_count, 1ULL, memory_order_relaxed) + 1ULL;
    bool should_log = (n <= 8ULL || (n & (n - 1ULL)) == 0ULL);
    (void)clear_stuck_black_fade_impl(fade, phase, should_log);
}

typedef PS4_ABI void (*GameStateEnterFn)(void *self);
typedef PS4_ABI void (*GameStateExitFn)(void *self);
typedef PS4_ABI void (*GameStateUpdateFn)(void *self, float dt);

static PS4_ABI void runtime_options_on_ramp_enter_hook(void *self) {
    uint64_t base = atomic_load_explicit(&g_eboot_onramp_base, memory_order_acquire);
    uint64_t orig = atomic_load_explicit(&g_eboot_onramp_orig_enter, memory_order_acquire);
    atomic_store_explicit(&g_eboot_onramp_update_ticks, 0ULL, memory_order_relaxed);
    atomic_store_explicit(&g_eboot_onramp_clear_count, 0ULL, memory_order_relaxed);

    uint8_t *fade = NULL;
    if (base != 0ULL) {
        fade = (uint8_t *)(uintptr_t)(base + 0xa861fe4ULL);
        volatile uint8_t *b = (volatile uint8_t *)fade;
        int32_t hold = 0;
        memcpy(&hold, (const void *)(fade + 0x20), sizeof(hold));
        LOG_INFO_MSG(LOG_CAT_LOADER,
                     "OptionsOnRamp::Enter (pre rgba=%02x,%02x,%02x,%02x active=%u dir=%u hold=%d)",
                     (unsigned)b[0x00], (unsigned)b[0x01], (unsigned)b[0x02], (unsigned)b[0x03],
                     (unsigned)b[0x04], (unsigned)b[0x0c], (int)hold);
        clear_onramp_fade_rate_limited(fade, "Enter-pre");
    }
    if (orig != 0ULL) {
        ((GameStateEnterFn)(uintptr_t)orig)(self);
    }
    if (fade != NULL) {
        clear_onramp_fade_rate_limited(fade, "Enter-post");
    }
}

static PS4_ABI void runtime_options_on_ramp_exit_hook(void *self) {
    uint64_t base = atomic_load_explicit(&g_eboot_onramp_base, memory_order_acquire);
    uint64_t orig = atomic_load_explicit(&g_eboot_onramp_orig_exit, memory_order_acquire);
    uint64_t ticks = atomic_load_explicit(&g_eboot_onramp_update_ticks, memory_order_relaxed);
    uint64_t clears = atomic_load_explicit(&g_eboot_onramp_clear_count, memory_order_relaxed);
    if (base != 0ULL) {
        const volatile uint8_t *b = (const volatile uint8_t *)(uintptr_t)(base + 0xa861fe4ULL);
        LOG_INFO_MSG(LOG_CAT_LOADER,
                     "OptionsOnRamp::Exit (ticks=%llu clears=%llu rgba=%02x,%02x,%02x,%02x active=%u)",
                     (unsigned long long)ticks, (unsigned long long)clears,
                     (unsigned)b[0x00], (unsigned)b[0x01], (unsigned)b[0x02], (unsigned)b[0x03],
                     (unsigned)b[0x04]);
    }
    if (orig != 0ULL) {
        ((GameStateExitFn)(uintptr_t)orig)(self);
    }
}

static PS4_ABI void runtime_options_on_ramp_update_hook(void *self, float dt) {
    uint64_t base = atomic_load_explicit(&g_eboot_onramp_base, memory_order_acquire);
    uint64_t orig = atomic_load_explicit(&g_eboot_onramp_orig_update, memory_order_acquire);
    uint64_t tick = atomic_fetch_add_explicit(&g_eboot_onramp_update_ticks, 1ULL, memory_order_relaxed) + 1ULL;

    uint8_t *fade = NULL;
    if (base != 0ULL) {
        fade = (uint8_t *)(uintptr_t)(base + 0xa861fe4ULL);
        if (tick == 1ULL) {
            uint32_t substate = 0u;
            if (self != NULL) {
                memcpy(&substate, (const uint8_t *)self + 0x18, sizeof(substate));
            }
            const volatile uint8_t *b = (const volatile uint8_t *)fade;
            LOG_INFO_MSG(LOG_CAT_LOADER,
                         "OptionsOnRamp::Update first tick (substate=%u rgba=%02x,%02x,%02x,%02x active=%u)",
                         (unsigned)substate,
                         (unsigned)b[0x00], (unsigned)b[0x01], (unsigned)b[0x02], (unsigned)b[0x03],
                         (unsigned)b[0x04]);
        }
        clear_onramp_fade_rate_limited(fade, "Update-pre");
    }
    if (orig != 0ULL) {
        ((GameStateUpdateFn)(uintptr_t)orig)(self, dt);
    }
    if (fade != NULL) {
        clear_onramp_fade_rate_limited(fade, "Update-post");
    }
}

bool runtime_patch_eboot_options_on_ramp_fade(uint8_t *relro_data, uint64_t seg_vaddr,
                                              uint64_t seg_filesz, uint64_t eboot_base) {
    static const uint64_t k_vt_first_rva = 0x190f908ULL;
    static const uint64_t k_vt_end_rva = 0x190f938ULL;
    static const uint64_t k_expected_rvas[6] = {
        0x0dc2190ULL, /* vtable[2] GetName -> "GAME_STATE_OPTIONS_ON_RAMP" */
        0x0dc21a0ULL, /* vtable[3] */
        0x0c05170ULL, /* vtable[4] */
        0x0dc21c0ULL, /* vtable[5] Enter (no direct callers in eboot.bin) */
        0x0dc2b70ULL, /* vtable[6] Exit */
        0x0dc2da0ULL  /* vtable[7] Update */
    };

    if (!relro_data || eboot_base == 0ULL ||
        seg_vaddr > k_vt_first_rva || seg_filesz < (k_vt_end_rva - seg_vaddr)) {
        return false;
    }

    uint8_t *vt = relro_data + (k_vt_first_rva - seg_vaddr);
    for (size_t i = 0; i < 6; ++i) {
        uint64_t got = 0ULL;
        memcpy(&got, vt + i * sizeof(uint64_t), sizeof(got));
        if (got != eboot_base + k_expected_rvas[i]) {
            return false;
        }
    }

    atomic_store_explicit(&g_eboot_onramp_base, eboot_base, memory_order_release);
    atomic_store_explicit(&g_eboot_onramp_orig_enter, eboot_base + k_expected_rvas[3], memory_order_release);
    atomic_store_explicit(&g_eboot_onramp_orig_exit, eboot_base + k_expected_rvas[4], memory_order_release);
    atomic_store_explicit(&g_eboot_onramp_orig_update, eboot_base + k_expected_rvas[5], memory_order_release);

    uint64_t enter_hook = (uint64_t)(uintptr_t)&runtime_options_on_ramp_enter_hook;
    uint64_t exit_hook = (uint64_t)(uintptr_t)&runtime_options_on_ramp_exit_hook;
    uint64_t update_hook = (uint64_t)(uintptr_t)&runtime_options_on_ramp_update_hook;
    memcpy(vt + 3u * sizeof(uint64_t), &enter_hook, sizeof(enter_hook));
    memcpy(vt + 4u * sizeof(uint64_t), &exit_hook, sizeof(exit_hook));
    memcpy(vt + 5u * sizeof(uint64_t), &update_hook, sizeof(update_hook));
    return true;
}

static bool should_log_rate_limited(uint64_t n) {
    return n <= 8ULL || (n & (n - 1ULL)) == 0ULL;
}

static bool should_log_16_or_pow2(uint64_t n) {
    return n <= 16ULL || (n & (n - 1ULL)) == 0ULL;
}

bool runtime_sanitize_gameplay_black_fade(uint8_t *fade_struct, const char *phase, bool should_log) {
    if (!fade_struct) {
        return false;
    }
    volatile uint8_t *b = (volatile uint8_t *)fade_struct;
    const uint8_t alpha = b[0x03];  /* 0xa861fe7 */
    const uint8_t active = b[0x04]; /* 0xa861fe8 */
    const uint8_t dir = b[0x0c];    /* 0xa861ff0 */
    int32_t hold = 0;
    memcpy(&hold, (const void *)(fade_struct + 0x20), sizeof(hold));

    /* Case A: Bug 3 snap (alpha=0xff, active=1, dir=1, hold>0) never fades back out. */
    if (active != 0u && dir != 0u && alpha == 0xffu && hold > 0) {
        const uint8_t prev_r = b[0x00];
        const uint8_t prev_g = b[0x01];
        const uint8_t prev_b = b[0x02];
        uint32_t prev_step = 0u;
        memcpy(&prev_step, (const void *)(fade_struct + 0x08), sizeof(prev_step));
        uint32_t new_step = (prev_step == 0u) ? 15u : ((prev_step < 5u) ? 5u : prev_step);
        b[0x0c] = 0u; /* force fade-out direction */
        if (new_step != prev_step) {
            memcpy(fade_struct + 0x08, &new_step, sizeof(new_step));
        }
        if (should_log) {
            LOG_INFO_MSG(LOG_CAT_LOADER,
                         "GameplayFade[%s]: flipped stuck dir=1 hold snap to fade-out (prev rgba=%02x,%02x,%02x,%02x active=%u dir=%u step=%u->%u hold=%d)",
                         phase ? phase : "Gameplay",
                         (unsigned)prev_r, (unsigned)prev_g, (unsigned)prev_b, (unsigned)alpha,
                         (unsigned)active, (unsigned)dir, (unsigned)prev_step, (unsigned)new_step,
                         (int)hold);
        }
        return true;
    }

    /* Case B: Inactive fade with non-zero residual alpha leaves screen black/dim. */
    if (active == 0u && alpha != 0u) {
        return clear_stuck_black_fade_impl(fade_struct, phase ? phase : "Gameplay", should_log);
    }
    return false;
}

typedef PS4_ABI void (*PresFadeFn)(void *self);

static void log_xfade_snapshot(const char *tag, uint64_t base, const uint8_t *fade, const void *self) {
    const volatile uint8_t *fb = (const volatile uint8_t *)fade;
    int32_t hold = 0;
    memcpy(&hold, fade + 0x20, sizeof(hold));
    const volatile uint8_t *xf = (const volatile uint8_t *)(uintptr_t)(base + 0xa861fd0ULL);
    int32_t xf_alpha = 0;
    memcpy(&xf_alpha, (const void *)(base + 0xa861fd8ULL), sizeof(xf_alpha));
    LOG_INFO_MSG(LOG_CAT_LOADER,
                 "%s (self=%p rgba=%02x,%02x,%02x,%02x active=%u dir=%u hold=%d xfade[active=%u cap=%u a=%d])",
                 tag, self,
                 (unsigned)fb[0x00], (unsigned)fb[0x01], (unsigned)fb[0x02], (unsigned)fb[0x03],
                 (unsigned)fb[0x04], (unsigned)fb[0x0c], (int)hold,
                 (unsigned)xf[0x00], (unsigned)xf[0x01], (int)xf_alpha);
}

static PS4_ABI void runtime_pres_fade_in_hook(void *self) {
    uint64_t orig = atomic_load_explicit(&g_eboot_orig_pres_fade_in, memory_order_acquire);
    uint64_t base = atomic_load_explicit(&g_eboot_fade_base, memory_order_acquire);
    if (orig != 0ULL) {
        ((PresFadeFn)(uintptr_t)orig)(self);
    }
    reset_all_gs_stuck_timers();
    if (base != 0ULL) {
        uint64_t n = atomic_fetch_add_explicit(&g_eboot_pres_fade_in_logs, 1ULL, memory_order_relaxed) + 1ULL;
        if (should_log_16_or_pow2(n)) {
            log_xfade_snapshot("PresFadeIn", base, (const uint8_t *)(uintptr_t)(base + 0xa861fe4ULL), self);
        }
    }
}

static PS4_ABI void runtime_pres_fade_out_hook(void *self) {
    uint64_t orig = atomic_load_explicit(&g_eboot_orig_pres_fade_out, memory_order_acquire);
    uint64_t base = atomic_load_explicit(&g_eboot_fade_base, memory_order_acquire);
    uint8_t *fade = (base != 0ULL) ? (uint8_t *)(uintptr_t)(base + 0xa861fe4ULL) : NULL;
    const char *pre_action = NULL;
    const char *post_action = NULL;

    if (fade != NULL) {
        volatile uint8_t *b = (volatile uint8_t *)fade;
        /* Bug 1: PresFadeOut skips cancelling an active fade-in (dir=1, active=1). */
        if (b[0x04] != 0u && b[0x0c] != 0u) {
            if (b[0x03] == 0u) {
                /* Zombie fade-in hasn't darkened the screen yet; cancel it outright. */
                b[0x04] = 0u;
                b[0x0c] = 0u;
                const uint64_t zero64 = 0ULL;
                const uint32_t zero32 = 0u;
                memcpy(fade + 0x14, &zero64, sizeof(zero64));
                memcpy(fade + 0x1c, &zero32, sizeof(zero32));
                memcpy(fade + 0x20, &zero32, sizeof(zero32));
                pre_action = "cancel-zombie-in";
            } else {
                /* Clear active so original PresFadeOut emits a normal dir=0 fade-out. */
                b[0x04] = 0u;
                pre_action = "clear-active-in";
            }
        }
    }

    if (orig != 0ULL) {
        ((PresFadeFn)(uintptr_t)orig)(self);
    }
    reset_all_gs_stuck_timers();

    if (fade != NULL) {
        volatile uint8_t *b = (volatile uint8_t *)fade;
        if ((b[0x04] != 0u && b[0x0c] != 0u) || (b[0x04] == 0u && b[0x03] != 0u)) {
            if (b[0x03] == 0u) {
                b[0x04] = 0u;
                b[0x0c] = 0u;
                const uint64_t zero64 = 0ULL;
                const uint32_t zero32 = 0u;
                memcpy(fade + 0x14, &zero64, sizeof(zero64));
                memcpy(fade + 0x1c, &zero32, sizeof(zero32));
                memcpy(fade + 0x20, &zero32, sizeof(zero32));
                post_action = "cancel-zero";
            } else {
                uint32_t step = 0u;
                memcpy(&step, fade + 0x08, sizeof(step));
                if (step < 15u) {
                    step = 15u;
                    memcpy(fade + 0x08, &step, sizeof(step));
                }
                const uint32_t zero32 = 0u;
                memcpy(fade + 0x20, &zero32, sizeof(zero32)); /* hold = 0 */
                b[0x0c] = 0u; /* dir = fade-out */
                b[0x04] = 1u; /* active = 1 */
                post_action = "force-out";
            }
        }

        uint64_t n = atomic_fetch_add_explicit(&g_eboot_pres_fade_out_logs, 1ULL, memory_order_relaxed) + 1ULL;
        if (pre_action != NULL || post_action != NULL || should_log_16_or_pow2(n)) {
            if (n <= 16ULL || (n & (n - 1ULL)) == 0ULL || pre_action != NULL || post_action != NULL) {
                char tag[96];
                snprintf(tag, sizeof(tag), "PresFadeOut[pre=%s post=%s]",
                         pre_action ? pre_action : "none",
                         post_action ? post_action : "none");
                log_xfade_snapshot(tag, base, fade, self);
            }
        }
    }
}

static const char *const k_gameplay_gs_names[9] = {
    "PRE_PLAY", "IN_PLAY", "BAT_PRACTICE", "WARMUP",
    "GAME_INTRO", "LINEUP_INTRO", "BATTER_UP", "PLAY_OVER", "INNING_OVER"
};

static void gameplay_gs_enter_common(size_t idx, void *self) {
    uint64_t base = atomic_load_explicit(&g_eboot_fade_base, memory_order_acquire);
    uint64_t orig = atomic_load_explicit(&g_eboot_orig_gs_enter[idx], memory_order_acquire);
    uint8_t *fade = (base != 0ULL) ? (uint8_t *)(uintptr_t)(base + 0xa861fe4ULL) : NULL;
    atomic_store_explicit(&g_eboot_gs_stuck_since_ns[idx], 0ULL, memory_order_relaxed);

    if (fade != NULL) {
        const volatile uint8_t *fb = (const volatile uint8_t *)fade;
        const volatile uint8_t *xf = (const volatile uint8_t *)(uintptr_t)(base + 0xa861fd0ULL);
        if (fb[0x03] != 0u || fb[0x04] != 0u || xf[0x00] != 0u) {
            uint64_t n = atomic_fetch_add_explicit(&g_eboot_gs_enter_logs[idx], 1ULL, memory_order_relaxed) + 1ULL;
            if (should_log_rate_limited(n)) {
                char tag[64];
                snprintf(tag, sizeof(tag), "%s::Enter-pre", k_gameplay_gs_names[idx]);
                log_xfade_snapshot(tag, base, fade, self);
            }
        }
    }

    if (orig != 0ULL) {
        ((GameStateEnterFn)(uintptr_t)orig)(self);
    }

    if (fade != NULL) {
        volatile uint8_t *b = (volatile uint8_t *)fade;
        if (b[0x03] != 0u) {
            int32_t hold = 0;
            memcpy(&hold, (const void *)(fade + 0x20), sizeof(hold));
            bool bug3_snap = (b[0x04] != 0u && b[0x0c] != 0u && b[0x03] == 0xffu && hold > 0);
            if (bug3_snap) {
                uint64_t f = atomic_fetch_add_explicit(&g_eboot_gameplay_fade_fixes, 1ULL, memory_order_relaxed) + 1ULL;
                char phase[48];
                snprintf(phase, sizeof(phase), "%s::Enter-post", k_gameplay_gs_names[idx]);
                (void)runtime_sanitize_gameplay_black_fade(fade, phase, should_log_rate_limited(f));
            }
        }
    }
}

static void gameplay_gs_update_common(size_t idx, void *self, float dt) {
    uint64_t base = atomic_load_explicit(&g_eboot_fade_base, memory_order_acquire);
    uint64_t orig = atomic_load_explicit(&g_eboot_orig_gs_update[idx], memory_order_acquire);
    if (orig != 0ULL) {
        ((GameStateUpdateFn)(uintptr_t)orig)(self, dt);
    }
    if (base != 0ULL) {
        uint8_t *fade = (uint8_t *)(uintptr_t)(base + 0xa861fe4ULL);
        volatile uint8_t *b = (volatile uint8_t *)fade;
        if (b[0x03] == 0u) {
            if (atomic_load_explicit(&g_eboot_gs_stuck_since_ns[idx], memory_order_relaxed) != 0ULL) {
                atomic_store_explicit(&g_eboot_gs_stuck_since_ns[idx], 0ULL, memory_order_relaxed);
            }
            return;
        }
        int32_t hold = 0;
        memcpy(&hold, (const void *)(fade + 0x20), sizeof(hold));
        bool bug3_snap = (b[0x04] != 0u && b[0x0c] != 0u && b[0x03] == 0xffu && hold > 0);
        if (bug3_snap) {
            if (atomic_load_explicit(&g_eboot_gs_stuck_since_ns[idx], memory_order_relaxed) != 0ULL) {
                atomic_store_explicit(&g_eboot_gs_stuck_since_ns[idx], 0ULL, memory_order_relaxed);
            }
            uint64_t f = atomic_fetch_add_explicit(&g_eboot_gameplay_fade_fixes, 1ULL, memory_order_relaxed) + 1ULL;
            char phase[48];
            snprintf(phase, sizeof(phase), "%s::Update-post", k_gameplay_gs_names[idx]);
            (void)runtime_sanitize_gameplay_black_fade(fade, phase, should_log_rate_limited(f));
        } else if (b[0x04] == 0u) {
            uint64_t since = atomic_load_explicit(&g_eboot_gs_stuck_since_ns[idx], memory_order_relaxed);
            uint64_t now_ns = plat_time_ns();
            uint64_t elapsed_ms = (since != 0ULL && now_ns >= since) ? ((now_ns - since) / 1000000ULL) : 0ULL;
            bool rescue = runtime_gameplay_fade_should_rescue(idx, &since, now_ns);
            atomic_store_explicit(&g_eboot_gs_stuck_since_ns[idx], since, memory_order_relaxed);
            if (rescue) {
                if (idx < 4u) {
                    uint64_t f = atomic_fetch_add_explicit(&g_eboot_gameplay_fade_fixes, 1ULL, memory_order_relaxed) + 1ULL;
                    char phase[48];
                    snprintf(phase, sizeof(phase), "%s::Update-post", k_gameplay_gs_names[idx]);
                    (void)runtime_sanitize_gameplay_black_fade(fade, phase, should_log_rate_limited(f));
                } else {
                    const uint8_t prev_r = b[0x00];
                    const uint8_t prev_g = b[0x01];
                    const uint8_t prev_b = b[0x02];
                    const uint8_t prev_a = b[0x03];
                    const uint8_t prev_dir = b[0x0c];
                    uint32_t step = 15u;
                    const uint64_t zero64 = 0ULL;
                    const uint32_t zero32 = 0u;
                    memcpy(fade + 0x08, &step, sizeof(step));
                    memcpy(fade + 0x14, &zero64, sizeof(zero64));
                    memcpy(fade + 0x1c, &zero32, sizeof(zero32));
                    memcpy(fade + 0x20, &zero32, sizeof(zero32));
                    b[0x0c] = 0u;
                    b[0x04] = 1u;
                    uint64_t f = atomic_fetch_add_explicit(&g_eboot_gameplay_fade_fixes, 1ULL, memory_order_relaxed) + 1ULL;
                    if (should_log_rate_limited(f)) {
                        LOG_INFO_MSG(LOG_CAT_LOADER,
                                     "GameplayFade[%s::Update-stuck]: triggered fade-out after %llu ms stuck opaque (rgba=%02x,%02x,%02x,%02x dir=%u)",
                                     k_gameplay_gs_names[idx], (unsigned long long)elapsed_ms,
                                     (unsigned)prev_r, (unsigned)prev_g, (unsigned)prev_b, (unsigned)prev_a,
                                     (unsigned)prev_dir);
                    }
                }
            }
        } else if (atomic_load_explicit(&g_eboot_gs_stuck_since_ns[idx], memory_order_relaxed) != 0ULL) {
            atomic_store_explicit(&g_eboot_gs_stuck_since_ns[idx], 0ULL, memory_order_relaxed);
        }
    }
}

static PS4_ABI void runtime_gs_enter_hook_0(void *self) { gameplay_gs_enter_common(0, self); }
static PS4_ABI void runtime_gs_enter_hook_1(void *self) { gameplay_gs_enter_common(1, self); }
static PS4_ABI void runtime_gs_enter_hook_2(void *self) { gameplay_gs_enter_common(2, self); }
static PS4_ABI void runtime_gs_enter_hook_3(void *self) { gameplay_gs_enter_common(3, self); }
static PS4_ABI void runtime_gs_enter_hook_4(void *self) { gameplay_gs_enter_common(4, self); }
static PS4_ABI void runtime_gs_enter_hook_5(void *self) { gameplay_gs_enter_common(5, self); }
static PS4_ABI void runtime_gs_enter_hook_6(void *self) { gameplay_gs_enter_common(6, self); }
static PS4_ABI void runtime_gs_enter_hook_7(void *self) { gameplay_gs_enter_common(7, self); }
static PS4_ABI void runtime_gs_enter_hook_8(void *self) { gameplay_gs_enter_common(8, self); }

static PS4_ABI void runtime_gs_update_hook_0(void *self, float dt) { gameplay_gs_update_common(0, self, dt); }
static PS4_ABI void runtime_gs_update_hook_1(void *self, float dt) { gameplay_gs_update_common(1, self, dt); }
static PS4_ABI void runtime_gs_update_hook_2(void *self, float dt) { gameplay_gs_update_common(2, self, dt); }
static PS4_ABI void runtime_gs_update_hook_3(void *self, float dt) { gameplay_gs_update_common(3, self, dt); }
static PS4_ABI void runtime_gs_update_hook_4(void *self, float dt) { gameplay_gs_update_common(4, self, dt); }
static PS4_ABI void runtime_gs_update_hook_5(void *self, float dt) { gameplay_gs_update_common(5, self, dt); }
static PS4_ABI void runtime_gs_update_hook_6(void *self, float dt) { gameplay_gs_update_common(6, self, dt); }
static PS4_ABI void runtime_gs_update_hook_7(void *self, float dt) { gameplay_gs_update_common(7, self, dt); }
static PS4_ABI void runtime_gs_update_hook_8(void *self, float dt) { gameplay_gs_update_common(8, self, dt); }

uint8_t runtime_eval_game_app_fade_gate(uint32_t *pending_req_ptr, uint8_t is_busy,
                                        uint8_t *fade_struct, uint64_t eboot_base,
                                        const void *game_app) {
    if (!pending_req_ptr) {
        return 0u;
    }
    const uint32_t req = *pending_req_ptr;
    if (req == 0u) {
        return 0u;
    }

    if (req == 1u) {
        if (fade_struct != NULL) {
            volatile uint8_t *b = (volatile uint8_t *)fade_struct;
            const uint8_t alpha = b[0x03];
            const uint8_t active = b[0x04];
            const uint8_t dir = b[0x0c];

            /* Subcase A: active Fade-IN racing Fade-OUT -> cancel or reverse instead of dropping. */
            if (active != 0u && dir != 0u) {
                const char *action;
                if (alpha == 0u) {
                    b[0x04] = 0u;
                    b[0x0c] = 0u;
                    const uint64_t zero64 = 0ULL;
                    const uint32_t zero32 = 0u;
                    memcpy(fade_struct + 0x14, &zero64, sizeof(zero64));
                    memcpy(fade_struct + 0x1c, &zero32, sizeof(zero32));
                    memcpy(fade_struct + 0x20, &zero32, sizeof(zero32));
                    action = "cancel-zombie-in";
                } else {
                    uint32_t step = 0u;
                    memcpy(&step, fade_struct + 0x08, sizeof(step));
                    if (step < 15u) {
                        step = 15u;
                        memcpy(fade_struct + 0x08, &step, sizeof(step));
                    }
                    const uint32_t zero32 = 0u;
                    memcpy(fade_struct + 0x20, &zero32, sizeof(zero32)); /* hold = 0 */
                    b[0x0c] = 0u; /* dir = fade-out */
                    b[0x04] = 1u; /* active = 1 */
                    action = "reverse-to-out";
                }
                *pending_req_ptr = 0u;
                uint64_t r = atomic_fetch_add_explicit(&g_eboot_fade_gate_rescues, 1ULL, memory_order_relaxed) + 1ULL;
                if (should_log_16_or_pow2(r)) {
                    LOG_INFO_MSG(LOG_CAT_LOADER,
                                 "GameAppFadeGate: rescued Fade-OUT racing active Fade-IN (action=%s prev_a=%02x busy=%u)",
                                 action, (unsigned)alpha, (unsigned)(is_busy != 0u));
                }
                return 0u;
            }

            /* Subcase B: already fading out. */
            if (active != 0u && dir == 0u) {
                *pending_req_ptr = 0u;
                return 0u;
            }

            /* Subcase C: another fade/crossfade is busy -> preserve req=1 to retry next frame. */
            if (is_busy != 0u) {
                if (alpha == 0u) {
                    *pending_req_ptr = 0u;
                    return 0u;
                }
                uint64_t r = atomic_fetch_add_explicit(&g_eboot_fade_gate_rescues, 1ULL, memory_order_relaxed) + 1ULL;
                if (should_log_16_or_pow2(r)) {
                    LOG_INFO_MSG(LOG_CAT_LOADER,
                                 "GameAppFadeGate: deferred Fade-OUT while busy=1 (alpha=%02x)",
                                 (unsigned)alpha);
                }
                return 0u;
            }

            /* Subcase D: not busy -> drop if already clear, else proceed to original 0x961faa. */
            if (alpha == 0u) {
                *pending_req_ptr = 0u;
                return 0u;
            }
            if (eboot_base != 0ULL) {
                uint64_t n = atomic_fetch_add_explicit(&g_eboot_fade_gate_logs, 1ULL, memory_order_relaxed) + 1ULL;
                if (should_log_16_or_pow2(n)) {
                    log_xfade_snapshot("GameAppFadeGate[req=1 proceed]", eboot_base, fade_struct, game_app);
                }
            }
            return 1u;
        }
        return (is_busy != 0u) ? 0u : 1u;
    }

    /* req != 1 (req=2 Fade-IN, req=3 Crossfade, etc.) */
    if (eboot_base != 0ULL && fade_struct != NULL) {
        uint64_t n = atomic_fetch_add_explicit(&g_eboot_fade_gate_logs, 1ULL, memory_order_relaxed) + 1ULL;
        if (should_log_16_or_pow2(n)) {
            char tag[64];
            snprintf(tag, sizeof(tag), "GameAppFadeGate[req=%u busy=%u]",
                     (unsigned)req, (unsigned)(is_busy != 0u));
            log_xfade_snapshot(tag, eboot_base, fade_struct, game_app);
        }
    }
    if (is_busy != 0u) {
        *pending_req_ptr = 0u;
        return 0u;
    }
    return 1u;
}

typedef PS4_ABI uint8_t (*GameAppIsFadeBusyFn)(void *self);

static PS4_ABI uint8_t runtime_game_app_fade_gate_hook(void *game_app) {
    if (!game_app) {
        return 0u;
    }
    uint32_t *req_ptr = (uint32_t *)((uint8_t *)game_app + 0x3c);
    uint8_t *vt = *(uint8_t **)game_app;
    GameAppIsFadeBusyFn is_busy_fn = NULL;
    if (vt) {
        memcpy(&is_busy_fn, vt + 0x158, sizeof(is_busy_fn));
    }
    uint8_t busy = is_busy_fn ? is_busy_fn(game_app) : 0u;
    uint64_t base = atomic_load_explicit(&g_eboot_fade_base, memory_order_acquire);
    uint8_t *fade = (base != 0ULL) ? (uint8_t *)(uintptr_t)(base + 0xa861fe4ULL) : NULL;
    return runtime_eval_game_app_fade_gate(req_ptr, busy, fade, base, game_app);
}

bool runtime_patch_eboot_game_app_fade_gate(uint8_t *seg_data, uint64_t seg_vaddr,
                                            uint64_t seg_filesz, uint64_t eboot_base) {
    static const uint64_t k_gate_rva = 0x961f8aULL;
    static const uint64_t k_gate_end_rva = 0x961faaULL;
    static const uint8_t k_sig[32] = {
        0x41, 0x83, 0x7d, 0x3c, 0x00,
        0x0f, 0x84, 0xd0, 0x03, 0x00, 0x00,
        0x49, 0x8b, 0x45, 0x00,
        0x4c, 0x89, 0xef,
        0xff, 0x90, 0x58, 0x01, 0x00, 0x00,
        0x84, 0xc0,
        0x0f, 0x85, 0xb3, 0x03, 0x00, 0x00
    };

    if (!seg_data || eboot_base == 0ULL ||
        seg_vaddr > k_gate_rva || seg_filesz < (k_gate_end_rva - seg_vaddr)) {
        return false;
    }

    uint8_t *gate = seg_data + (k_gate_rva - seg_vaddr);
    if (memcmp(gate, k_sig, sizeof(k_sig)) != 0) {
        return false;
    }

    atomic_store_explicit(&g_eboot_fade_base, eboot_base, memory_order_release);

    uint64_t hook_addr = (uint64_t)(uintptr_t)&runtime_game_app_fade_gate_hook;
    gate[0]  = 0x41; gate[1] = 0x83; gate[2] = 0x7d; gate[3] = 0x3c; gate[4] = 0x00; /* cmp dword ptr [r13+0x3c], 0 */
    gate[5]  = 0x74; gate[6] = 0x13;                                                 /* je +0x13 -> 0x961fa4 */
    gate[7]  = 0x4c; gate[8] = 0x89; gate[9] = 0xef;                                 /* mov rdi, r13 */
    gate[10] = 0x48; gate[11] = 0xb8;                                                /* movabs rax, hook_addr */
    memcpy(gate + 12, &hook_addr, sizeof(hook_addr));
    gate[20] = 0xff; gate[21] = 0xd0;                                                /* call rax */
    gate[22] = 0x84; gate[23] = 0xc0;                                                /* test al, al */
    gate[24] = 0x90; gate[25] = 0x90;                                                /* nop; nop */
    gate[26] = 0x0f; gate[27] = 0x84; gate[28] = 0xbb; gate[29] = 0x03; gate[30] = 0x00; gate[31] = 0x00; /* je 0x962365 */
    return true;
}

typedef PS4_ABI void (*GameAppInitBaseFn)(void *self);

static PS4_ABI void runtime_game_app_init_base_hook(void *self) {
    uint64_t orig = atomic_load_explicit(&g_eboot_orig_game_app_init_base, memory_order_acquire);
    uint32_t prev_req = 0u;
    if (self != NULL) {
        memcpy(&prev_req, (const uint8_t *)self + 0x3c, sizeof(prev_req));
    }
    if (orig != 0ULL) {
        ((GameAppInitBaseFn)(uintptr_t)orig)(self);
    }
    if (self != NULL) {
        uint32_t post_req = 0u;
        memcpy(&post_req, (const uint8_t *)self + 0x3c, sizeof(post_req));
        if (post_req != 0u) {
            const uint32_t zero32 = 0u;
            memcpy((uint8_t *)self + 0x3c, &zero32, sizeof(zero32));
            LOG_INFO_MSG(LOG_CAT_LOADER,
                         "GameApp::InitBase: cleared stale uninitialized pending_fade at +0x3c (self=%p pre=%u post=%u -> 0)",
                         self, (unsigned)prev_req, (unsigned)post_req);
        }
    }
}

uint32_t runtime_patch_eboot_global_fade_fixes(uint8_t *relro_data, uint64_t seg_vaddr,
                                               uint64_t seg_filesz, uint64_t eboot_base) {
    static const uint64_t k_pres_vt_rvas[5] = {
        0x018dd448ULL, /* 0x018dd048 + 0x400 */
        0x0190f128ULL, /* 0x0190ed28 + 0x400 (Gameplay: Exhibition / Retro Mode / Options Explorer) */
        0x01917020ULL, /* 0x01916c20 + 0x400 (Home Run Derby) */
        0x01926618ULL, /* 0x01926218 + 0x400 (Base) */
        0x019318a0ULL  /* 0x019314a0 + 0x400 (Training / Practice) */
    };
    static const uint64_t k_pres_expected[3] = {
        0x012c5d90ULL, /* +0x400 PresFadeUpdate */
        0x012c5ea0ULL, /* +0x408 PresFadeIn */
        0x012c6730ULL  /* +0x410 PresFadeOut */
    };
    typedef struct GameplayGsSpec {
        uint64_t first_rva;
        uint64_t expected[6];
    } GameplayGsSpec;
    static const GameplayGsSpec k_gs_specs[9] = {
        { 0x0190fa40ULL, { 0x00dd3690ULL, 0x00dd36a0ULL, 0x00c05170ULL, 0x00dd3700ULL, 0x00dd37b0ULL, 0x00dd38e0ULL } }, /* PRE_PLAY */
        { 0x0190e4f0ULL, { 0x00c797e0ULL, 0x00c797f0ULL, 0x00c05170ULL, 0x00c79810ULL, 0x00c798f0ULL, 0x00c79920ULL } }, /* IN_PLAY */
        { 0x0190dda0ULL, { 0x00c0ed10ULL, 0x00c0ed20ULL, 0x00c05170ULL, 0x00c0ed30ULL, 0x00c0f530ULL, 0x00c0f580ULL } }, /* BAT_PRACTICE */
        { 0x0190ec00ULL, { 0x00d2deb0ULL, 0x00d2dec0ULL, 0x00c05170ULL, 0x00d2dee0ULL, 0x00d2e4c0ULL, 0x00d2e6b0ULL } }, /* WARMUP */
        { 0x0190e118ULL, { 0x00c55410ULL, 0x00c55420ULL, 0x00c05170ULL, 0x00c55430ULL, 0x00c554d0ULL, 0x00c554e0ULL } }, /* GAME_INTRO */
        { 0x0190e5e8ULL, { 0x00ceae80ULL, 0x00ceae90ULL, 0x00c05170ULL, 0x00ceaeb0ULL, 0x00ceb330ULL, 0x00ceb350ULL } }, /* LINEUP_INTRO */
        { 0x0190dee0ULL, { 0x00c1b950ULL, 0x00c1b960ULL, 0x00c05170ULL, 0x00c1b990ULL, 0x00c2c1d0ULL, 0x00c2c200ULL } }, /* BATTER_UP */
        { 0x0190e980ULL, { 0x00cfc150ULL, 0x00cfc160ULL, 0x00c05170ULL, 0x00cfc190ULL, 0x00cfc750ULL, 0x00cfc990ULL } }, /* PLAY_OVER */
        { 0x0190e3b8ULL, { 0x00c6ce30ULL, 0x00c05160ULL, 0x00c05170ULL, 0x00c6ce40ULL, 0x00c6d2b0ULL, 0x00c6d4a0ULL } }  /* INNING_OVER */
    };
    static const uint64_t k_enter_hooks[9] = {
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_0,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_1,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_2,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_3,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_4,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_5,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_6,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_7,
        (uint64_t)(uintptr_t)&runtime_gs_enter_hook_8
    };
    static const uint64_t k_update_hooks[9] = {
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_0,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_1,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_2,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_3,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_4,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_5,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_6,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_7,
        (uint64_t)(uintptr_t)&runtime_gs_update_hook_8
    };

    if (!relro_data || eboot_base == 0ULL) {
        return 0u;
    }

    reset_all_gs_stuck_timers();
    uint32_t patched = 0u;
    const uint64_t fade_in_hook = (uint64_t)(uintptr_t)&runtime_pres_fade_in_hook;
    const uint64_t fade_out_hook = (uint64_t)(uintptr_t)&runtime_pres_fade_out_hook;

    for (size_t i = 0; i < 5; ++i) {
        const uint64_t first_rva = k_pres_vt_rvas[i];
        const uint64_t end_rva = first_rva + 3u * sizeof(uint64_t);
        if (seg_vaddr > first_rva || seg_filesz < (end_rva - seg_vaddr)) {
            continue;
        }
        uint8_t *vt = relro_data + (first_rva - seg_vaddr);
        bool match = true;
        for (size_t j = 0; j < 3; ++j) {
            uint64_t got = 0ULL;
            memcpy(&got, vt + j * sizeof(uint64_t), sizeof(got));
            if (got != eboot_base + k_pres_expected[j]) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }
        atomic_store_explicit(&g_eboot_fade_base, eboot_base, memory_order_release);
        atomic_store_explicit(&g_eboot_orig_pres_fade_in, eboot_base + k_pres_expected[1], memory_order_release);
        atomic_store_explicit(&g_eboot_orig_pres_fade_out, eboot_base + k_pres_expected[2], memory_order_release);
        memcpy(vt + 1u * sizeof(uint64_t), &fade_in_hook, sizeof(fade_in_hook));
        memcpy(vt + 2u * sizeof(uint64_t), &fade_out_hook, sizeof(fade_out_hook));
        patched++;
    }

    for (size_t i = 0; i < 9; ++i) {
        const uint64_t first_rva = k_gs_specs[i].first_rva;
        const uint64_t end_rva = first_rva + 6u * sizeof(uint64_t);
        if (seg_vaddr > first_rva || seg_filesz < (end_rva - seg_vaddr)) {
            continue;
        }
        uint8_t *vt = relro_data + (first_rva - seg_vaddr);
        bool match = true;
        for (size_t j = 0; j < 6; ++j) {
            uint64_t got = 0ULL;
            memcpy(&got, vt + j * sizeof(uint64_t), sizeof(got));
            if (got != eboot_base + k_gs_specs[i].expected[j]) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }
        atomic_store_explicit(&g_eboot_fade_base, eboot_base, memory_order_release);
        atomic_store_explicit(&g_eboot_orig_gs_enter[i], eboot_base + k_gs_specs[i].expected[3], memory_order_release);
        atomic_store_explicit(&g_eboot_orig_gs_update[i], eboot_base + k_gs_specs[i].expected[5], memory_order_release);
        memcpy(vt + 3u * sizeof(uint64_t), &k_enter_hooks[i], sizeof(k_enter_hooks[i]));
        memcpy(vt + 5u * sizeof(uint64_t), &k_update_hooks[i], sizeof(k_update_hooks[i]));
        patched++;
    }

    typedef struct GameAppInitSpec {
        uint64_t first_rva;   /* vtable + 0x70 */
        uint64_t expected[4]; /* +0x70, +0x78, +0x80 (InitBase), +0x88 */
    } GameAppInitSpec;
    static const GameAppInitSpec k_app_init_specs[4] = {
        { 0x01909248ULL, { 0x00959fd0ULL, 0x009cdc60ULL, 0x0095b1c0ULL, 0x0095b240ULL } }, /* GAME */
        { 0x019151b0ULL, { 0x00959fd0ULL, 0x00ed7880ULL, 0x0095b1c0ULL, 0x0095b240ULL } }, /* HRDerby */
        { 0x01920550ULL, { 0x00959fd0ULL, 0x011c06f0ULL, 0x0095b1c0ULL, 0x0095b240ULL } }, /* Oz / Practice */
        { 0x0192e380ULL, { 0x00959fd0ULL, 0x013a5e60ULL, 0x0095b1c0ULL, 0x0095b240ULL } }  /* Training */
    };
    const uint64_t init_base_hook = (uint64_t)(uintptr_t)&runtime_game_app_init_base_hook;

    for (size_t i = 0; i < 4; ++i) {
        const uint64_t first_rva = k_app_init_specs[i].first_rva;
        const uint64_t end_rva = first_rva + 4u * sizeof(uint64_t);
        if (seg_vaddr > first_rva || seg_filesz < (end_rva - seg_vaddr)) {
            continue;
        }
        uint8_t *vt = relro_data + (first_rva - seg_vaddr);
        bool match = true;
        for (size_t j = 0; j < 4; ++j) {
            uint64_t got = 0ULL;
            memcpy(&got, vt + j * sizeof(uint64_t), sizeof(got));
            if (got != eboot_base + k_app_init_specs[i].expected[j]) {
                match = false;
                break;
            }
        }
        if (!match) {
            continue;
        }
        atomic_store_explicit(&g_eboot_orig_game_app_init_base, eboot_base + 0x0095b1c0ULL, memory_order_release);
        memcpy(vt + 2u * sizeof(uint64_t), &init_base_hook, sizeof(init_base_hook));
        patched++;
    }

    return patched;
}

static void track_current_thread(RuntimeContext *rt) {
#ifdef _WIN32
    if (!rt || !rt->threads_lock_init) return;
    uint64_t tid = plat_thread_current_id();
    HANDLE dup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                         GetCurrentProcess(), &dup,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                         FALSE, 0)) {
        return;
    }
    plat_mutex_lock(&rt->threads_lock);
    for (size_t i = 0; i < RT_MAX_TRACKED_THREADS; ++i) {
        if (rt->threads[i].active && rt->threads[i].tid == tid) {
            plat_mutex_unlock(&rt->threads_lock);
            CloseHandle(dup);
            return;
        }
    }
    for (size_t i = 0; i < RT_MAX_TRACKED_THREADS; ++i) {
        if (!rt->threads[i].active) {
            rt->threads[i].tid = tid;
            rt->threads[i].os_handle = dup;
            rt->threads[i].active = true;
            plat_mutex_unlock(&rt->threads_lock);
            return;
        }
    }
    plat_mutex_unlock(&rt->threads_lock);
    CloseHandle(dup);
#else
    (void)rt;
#endif
}

static void untrack_current_thread(RuntimeContext *rt) {
#ifdef _WIN32
    if (!rt || !rt->threads_lock_init) return;
    uint64_t tid = plat_thread_current_id();
    HANDLE to_close = NULL;
    plat_mutex_lock(&rt->threads_lock);
    for (size_t i = 0; i < RT_MAX_TRACKED_THREADS; ++i) {
        if (rt->threads[i].active && rt->threads[i].tid == tid) {
            to_close = (HANDLE)rt->threads[i].os_handle;
            rt->threads[i].active = false;
            rt->threads[i].tid = 0;
            rt->threads[i].os_handle = NULL;
            break;
        }
    }
    plat_mutex_unlock(&rt->threads_lock);
    if (to_close) CloseHandle(to_close);
#else
    (void)rt;
#endif
}

static void pm4_capture_writer(void *udata, const uint32_t *dwords, size_t dword_count) {
    RuntimeContext *rt = (RuntimeContext *)udata;
    if (!rt || !rt->pm4_dump_lock_init || !rt->pm4_dump_fp || !dwords || dword_count == 0) return;
    uint32_t hdr[2] = { 0x344D504Du /* 'MPM4' */, (uint32_t)dword_count };
    plat_mutex_lock(&rt->pm4_dump_lock);
    if (rt->pm4_dump_fp) {
        (void)fwrite(hdr, sizeof(hdr), 1, rt->pm4_dump_fp);
        (void)fwrite(dwords, sizeof(uint32_t), dword_count, rt->pm4_dump_fp);
        fflush(rt->pm4_dump_fp);
    }
    plat_mutex_unlock(&rt->pm4_dump_lock);
}

static void pm4_anomaly_writer(void *udata,
                               const char *reason,
                               uint32_t hdr,
                               const uint32_t *dwords,
                               size_t pos,
                               size_t dword_count) {
    RuntimeContext *rt = (RuntimeContext *)udata;
    if (!rt || !rt->config.user_data_dir || !*rt->config.user_data_dir) return;
    uint32_t idx = atomic_fetch_add_explicit(&rt->pm4_anomaly_count, 1u, memory_order_relaxed);
    if (idx >= 8u) return;

    char path[640];
    snprintf(path, sizeof(path), "%s/pm4_anomaly_dump.txt", rt->config.user_data_dir);

    if (rt->threads_lock_init) plat_mutex_lock(&rt->threads_lock);
    FILE *fp = fopen(path, (idx == 0u) ? "w" : "a");
    if (fp) {
        fprintf(fp,
                "=== PM4 ANOMALY #%u: reason=%s pos=%zu/%zu hdr=0x%08x submit=%llu last_dcbs=%u dcb_ptr=%p ===\n",
                idx,
                reason ? reason : "UNKNOWN",
                pos,
                dword_count,
                hdr,
                (unsigned long long)rt->gnm.submit_count,
                rt->gnm.last_dcb_count,
                (const void *)dwords);
        if (dwords && dword_count > 0) {
            if (pos > 160u) {
                size_t head_end = (dword_count < 32u) ? dword_count : 32u;
                fprintf(fp, "--- DCB head [0..%zu) ---\n", head_end);
                for (size_t i = 0; i < head_end; i += 8u) {
                    fprintf(fp, "@%05zu:", i);
                    for (size_t j = 0; j < 8u && i + j < head_end; ++j) {
                        fprintf(fp, " %08x", dwords[i + j]);
                    }
                    fprintf(fp, "\n");
                }
            }
            size_t start = (pos > 128u) ? (pos - 128u) : 0u;
            size_t end = (pos + 32u < dword_count) ? (pos + 32u) : dword_count;
            fprintf(fp, "--- Window [%zu..%zu) (anomaly at %zu) ---\n", start, end, pos);
            for (size_t i = start; i < end; i += 8u) {
                fprintf(fp, "@%05zu:", i);
                for (size_t j = 0; j < 8u && i + j < end; ++j) {
                    fprintf(fp, " %08x", dwords[i + j]);
                }
                fprintf(fp, "\n");
            }
        }
        fclose(fp);
    }
    if (rt->threads_lock_init) plat_mutex_unlock(&rt->threads_lock);
}

void runtime_config_default(RuntimeConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->vmem_arena_bytes = (size_t)RT_DEFAULT_ARENA_BYTES;
    cfg->vmem_direct_bytes = RT_DEFAULT_DIRECT_BYTES;
    cfg->patch_fs_to_gs = true;
    cfg->patch_sse4a = true;
    cfg->patch_red_zone = true;
    cfg->enable_veh = true;
    cfg->max_stage = RUNTIME_STAGE_LINK_ONLY;
}

static size_t register_all_hle_symbols(NidRegistry *reg) {
    size_t n = 0;
    n += hle_register_kernel_ext_symbols(reg);
    n += hle_register_libc_internal_symbols(reg);
    n += hle_register_json2_symbols(reg);
    n += hle_register_video_out_symbols(reg);
    n += hle_register_gnm_driver_symbols(reg);
    n += hle_register_sys_services_symbols(reg);
    n += hle_register_pad_input_symbols(reg);
    n += hle_register_imagedec_symbols(reg);
    n += hle_register_audio_symbols(reg);
    n += hle_register_ajm_symbols(reg);
    n += hle_register_net_offline_symbols(reg);
    n += hle_register_dialogs_aux_symbols(reg);
    return n;
}

static bool ensure_dir(const char *path) {
    if (!path || !*path) return false;
    if (rt_mkdir(path) == 0) return true;
    return errno == EEXIST;
}

static bool mount_vfs_dirs(RuntimeContext *ctx) {
    if (ctx->config.game_dir && *ctx->config.game_dir) {
        if (hle_vfs_mount(&ctx->vfs, "/app0", ctx->config.game_dir, true) != ORBIS_OK) {
            LOG_ERROR_MSG(LOG_CAT_VFS, "Failed to mount /app0 -> %s", ctx->config.game_dir);
            return false;
        }
    }

    if (ctx->config.user_data_dir && *ctx->config.user_data_dir) {
        if (!ensure_dir(ctx->config.user_data_dir)) {
            LOG_ERROR_MSG(LOG_CAT_VFS, "Failed to create user_data_dir: %s",
                          ctx->config.user_data_dir);
            return false;
        }
        static const char *const k_dirs[] = { "savedata0", "temp0", "download0", "download1" };
        static const char *const k_mounts[] = { "/savedata0", "/temp0", "/download0", "/download1" };
        for (size_t i = 0; i < 4; ++i) {
            char full[640];
            snprintf(full, sizeof(full), "%s/%s", ctx->config.user_data_dir, k_dirs[i]);
            if (!ensure_dir(full)) {
                LOG_ERROR_MSG(LOG_CAT_VFS, "Failed to create %s", full);
                return false;
            }
            if (hle_vfs_mount(&ctx->vfs, k_mounts[i], full, false) != ORBIS_OK) {
                LOG_ERROR_MSG(LOG_CAT_VFS, "Failed to mount %s -> %s", k_mounts[i], full);
                return false;
            }
        }
    }
    return true;
}

uint64_t runtime_current_canary(void) {
    return RT_DEFAULT_CANARY;
}

void *runtime_current_tcb(void) {
    return tl_tcb_ptr;
}

void runtime_init_current_thread_tcb(void) {
    if (tl_tcb_ptr) return;

    uint64_t tls_align = 1u;
    uint64_t memsz = 0u;
    uint64_t filesz = 0u;
    const uint8_t *init_data = NULL;

    RuntimeContext *rt = g_active_rt;
    if (rt) {
        if (rt->main_tls_align > 0u) tls_align = rt->main_tls_align;
        memsz = rt->main_tls_memsz;
        filesz = rt->main_tls_filesz;
        init_data = rt->main_tls_init_data;
    }

    uint64_t tcb_align = (tls_align > 64u) ? tls_align : 64u;
    uint64_t tls_offset = (memsz > 0u) ? plat_align_up(memsz, tls_align) : 0u;
    uint64_t alloc_static_sz = plat_align_up(tls_offset, tcb_align);
    if (alloc_static_sz < tcb_align) alloc_static_sz = tcb_align;
    size_t total = (size_t)(alloc_static_sz + RT_TCB_SIZE + tcb_align);

    uint8_t *raw = (uint8_t *)calloc(1, total);
    if (!raw) {
        LOG_FATAL_MSG(LOG_CAT_HLE, "Out of memory allocating guest TCB (%zu bytes)", total);
        return;
    }

    uint8_t *aligned_base = (uint8_t *)(uintptr_t)plat_align_up((uintptr_t)raw, tcb_align);
    uint8_t *tcb = aligned_base + alloc_static_sz;

    if (init_data && filesz > 0u && tls_offset > 0u) {
        size_t copy_sz = (filesz <= tls_offset) ? (size_t)filesz : (size_t)tls_offset;
        /* Variant II TLS: static block starts at (tcb - align_up(memsz, tls_align)),
         * independent of any larger allocation alignment used for the TCB itself. */
        memcpy(tcb - tls_offset, init_data, copy_sz);
    }

    *(uint64_t *)(tcb + 0x00u) = (uint64_t)(uintptr_t)tcb;
    *(uint64_t *)(tcb + 0x28u) = RT_DEFAULT_CANARY;

    tl_tcb_raw = raw;
    tl_tcb_ptr = tcb;
    tl_tcb_static_size = alloc_static_sz;

#ifdef _WIN32
    if (rt && rt->tls_slots_valid) {
        TlsSetValue(rt->tls_tcb_slot, tcb);
        TlsSetValue(rt->tls_canary_slot, (LPVOID)(uintptr_t)RT_DEFAULT_CANARY);
    }
#endif
    track_current_thread(rt);
}

void runtime_teardown_current_thread_tcb(void) {
    RuntimeContext *rt = g_active_rt;
    untrack_current_thread(rt);
#ifdef _WIN32
    if (rt && rt->tls_slots_valid) {
        TlsSetValue(rt->tls_tcb_slot, NULL);
        TlsSetValue(rt->tls_canary_slot, NULL);
    }
#endif
    modmgr_tls_reset_current_thread();
#ifdef _WIN32
    if (tl_menu_timer) {
        CloseHandle(tl_menu_timer);
        tl_menu_timer = NULL;
    }
    tl_menu_timer_inited = false;
    tl_menu_next_qpc = 0;
#else
    tl_menu_next_ns = 0;
#endif
    free(tl_tcb_raw);
    tl_tcb_raw = NULL;
    tl_tcb_ptr = NULL;
    tl_tcb_static_size = 0;
}

void runtime_format_addr(const RuntimeContext *ctx, uint64_t addr, char *out, size_t cap) {
    if (!out || cap == 0) return;
    if (ctx) {
        for (size_t i = 0; i < ctx->modmgr.module_count; ++i) {
            const LoadedModule *m = &ctx->modmgr.modules[i];
            if (m->active && m->base_addr != 0 &&
                addr >= m->base_addr && addr < m->base_addr + m->mapped_size) {
                snprintf(out, cap, "%s+0x%llx", m->name,
                         (unsigned long long)(addr - m->base_addr));
                return;
            }
        }
        const char *rz_mod = NULL;
        uint64_t rz_off = 0;
        if (cpu_red_zone_lookup_thunk(&ctx->red_zone, addr, &rz_mod, &rz_off)) {
            snprintf(out, cap, "%s+0x%llx [redzone]", rz_mod ? rz_mod : "?",
                     (unsigned long long)rz_off);
            return;
        }
    }
    snprintf(out, cap, "0x%016llx", (unsigned long long)addr);
}

PS4_ABI void runtime_unresolved_import_trap(void) {
    uint64_t ret_addr = (uint64_t)(uintptr_t)__builtin_return_address(0);
    char where[128];
    runtime_format_addr(g_active_rt, ret_addr, where, sizeof(where));
    diag_api_record_call("unresolved", "runtime_unresolved_import_trap",
                         DIAG_API_MISSING, -1, true, ret_addr);
    diag_flush_outputs();
    LOG_FATAL_MSG(LOG_CAT_LOADER, "TRAP: unresolved import called from %s", where);
    fprintf(stderr, "\n[FATAL] Unresolved import trap hit from %s\n", where);
    abort();
}

static PS4_ABI void guest_exit_callback(void) {
    LOG_INFO_MSG(LOG_CAT_HLE, "Guest eboot exit callback invoked");
    if (g_guest_exit_armed) {
        g_guest_exit_code = 0;
        longjmp(g_guest_exit_jmp, 1);
    }
}

#ifdef _WIN32
static DWORD64 *win_ctx_gpr(CONTEXT *c, uint8_t idx) {
    switch (idx) {
    case 0:  return &c->Rax;
    case 1:  return &c->Rcx;
    case 2:  return &c->Rdx;
    case 3:  return &c->Rbx;
    case 4:  return &c->Rsp;
    case 5:  return &c->Rbp;
    case 6:  return &c->Rsi;
    case 7:  return &c->Rdi;
    case 8:  return &c->R8;
    case 9:  return &c->R9;
    case 10: return &c->R10;
    case 11: return &c->R11;
    case 12: return &c->R12;
    case 13: return &c->R13;
    case 14: return &c->R14;
    case 15: return &c->R15;
    default: return NULL;
    }
}

static M128A *win_ctx_xmm(CONTEXT *c, uint8_t idx) {
    switch (idx) {
    case 0:  return &c->Xmm0;
    case 1:  return &c->Xmm1;
    case 2:  return &c->Xmm2;
    case 3:  return &c->Xmm3;
    case 4:  return &c->Xmm4;
    case 5:  return &c->Xmm5;
    case 6:  return &c->Xmm6;
    case 7:  return &c->Xmm7;
    case 8:  return &c->Xmm8;
    case 9:  return &c->Xmm9;
    case 10: return &c->Xmm10;
    case 11: return &c->Xmm11;
    case 12: return &c->Xmm12;
    case 13: return &c->Xmm13;
    case 14: return &c->Xmm14;
    case 15: return &c->Xmm15;
    default: return NULL;
    }
}

static bool is_readable_range(uint64_t addr, size_t len) {
    if (addr < 0x10000ULL) return false;
    PlatVmRegionInfo info;
    if (!plat_vm_query((const void *)(uintptr_t)addr, &info)) return false;
    if (!info.committed || (info.prot & PLAT_PROT_READ) == 0) return false;
    return (addr + len) <= (info.base + info.size);
}

static const char *exc_code_name(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION:     return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_ILLEGAL_INSTRUCTION:  return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_PRIV_INSTRUCTION:     return "EXCEPTION_PRIV_INSTRUCTION";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:   return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_STACK_OVERFLOW:       return "EXCEPTION_STACK_OVERFLOW";
    case EXCEPTION_BREAKPOINT:           return "EXCEPTION_BREAKPOINT";
    default:                             return "UNKNOWN_EXCEPTION";
    }
}

static void write_fatal_exception_report(RuntimeContext *rt, EXCEPTION_POINTERS *ep, FILE *fp) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    CONTEXT *c = ep->ContextRecord;
    uint64_t rip = (uint64_t)c->Rip;
    char rip_sym[128];
    runtime_format_addr(rt, rip, rip_sym, sizeof(rip_sym));

    fprintf(fp, "\n================ MLB17 FATAL EXCEPTION ================\n");
    fprintf(fp, "Code    : 0x%08lx (%s)\n", (unsigned long)er->ExceptionCode,
            exc_code_name(er->ExceptionCode));
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        const char *op = (er->ExceptionInformation[0] == 0) ? "READ"
                       : (er->ExceptionInformation[0] == 1) ? "WRITE"
                       : (er->ExceptionInformation[0] == 8) ? "DEP/EXEC" : "ACCESS";
        uint64_t fault_va = (uint64_t)er->ExceptionInformation[1];
        char fault_sym[128];
        runtime_format_addr(rt, fault_va, fault_sym, sizeof(fault_sym));
        fprintf(fp, "Fault   : %s at %s (0x%016llx)\n", op, fault_sym,
                (unsigned long long)fault_va);
        PlatVmRegionInfo vi;
        memset(&vi, 0, sizeof(vi));
        bool vi_ok = plat_vm_query((const void *)(uintptr_t)fault_va, &vi);
        fprintf(fp, "OS VM   : ok=%d base=0x%llx size=0x%llx committed=%d reserved=%d prot=0x%x\n",
                vi_ok ? 1 : 0, (unsigned long long)vi.base, (unsigned long long)vi.size,
                vi.committed ? 1 : 0, vi.reserved ? 1 : 0, vi.prot);
        if (rt) {
            VmemQueryResult vq;
            int32_t vrc = hle_virtual_query(&rt->vmem, (const void *)(uintptr_t)fault_va, &vq);
            fprintf(fp, "VMemMap : rc=0x%x mapped=%d range=0x%llx..0x%llx prot=0x%x kind=%d name=%s\n",
                    (unsigned)vrc, vq.is_mapped ? 1 : 0,
                    (unsigned long long)vq.start, (unsigned long long)vq.end,
                    vq.prot, (int)vq.kind, vq.name);
        }
    }
    fprintf(fp, "RIP     : %s (0x%016llx)\n", rip_sym, (unsigned long long)rip);
    if (is_readable_range(rip, 15)) {
        char dis[128];
        uint8_t ilen = 0;
        if (cpu_format_instruction((const uint8_t *)(uintptr_t)rip, 15, rip,
                                   dis, sizeof(dis), &ilen)) {
            fprintf(fp, "Insn    : %s (len=%u)\n", dis, (unsigned)ilen);
        }
    }
    fprintf(fp, "RAX=%016llx RBX=%016llx RCX=%016llx RDX=%016llx\n",
            (unsigned long long)c->Rax, (unsigned long long)c->Rbx,
            (unsigned long long)c->Rcx, (unsigned long long)c->Rdx);
    fprintf(fp, "RSI=%016llx RDI=%016llx RBP=%016llx RSP=%016llx\n",
            (unsigned long long)c->Rsi, (unsigned long long)c->Rdi,
            (unsigned long long)c->Rbp, (unsigned long long)c->Rsp);
    fprintf(fp, "R8 =%016llx R9 =%016llx R10=%016llx R11=%016llx\n",
            (unsigned long long)c->R8,  (unsigned long long)c->R9,
            (unsigned long long)c->R10, (unsigned long long)c->R11);
    fprintf(fp, "R12=%016llx R13=%016llx R14=%016llx R15=%016llx\n",
            (unsigned long long)c->R12, (unsigned long long)c->R13,
            (unsigned long long)c->R14, (unsigned long long)c->R15);
    fprintf(fp, "RFLAGS=%08lx\n", (unsigned long)c->EFlags);

    fprintf(fp, "Stack (top 8 qwords):\n");
    for (int i = 0; i < 8; ++i) {
        uint64_t sp = (uint64_t)c->Rsp + (uint64_t)i * 8u;
        if (!is_readable_range(sp, 8)) break;
        uint64_t val = *(const uint64_t *)(uintptr_t)sp;
        char vsym[128];
        runtime_format_addr(rt, val, vsym, sizeof(vsym));
        fprintf(fp, "  [RSP+0x%02x] 0x%016llx  (%s)\n",
                i * 8, (unsigned long long)val, vsym);
    }
    fprintf(fp, "Backtrace (RBP chain):\n");
    uint64_t fp_cur = (uint64_t)c->Rbp;
    for (int f = 0; f < 12; ++f) {
        if (fp_cur < 0x10000ULL || (fp_cur & 7u) != 0 || !is_readable_range(fp_cur, 16)) break;
        uint64_t next_fp = *(const uint64_t *)(uintptr_t)fp_cur;
        uint64_t ret_ip  = *(const uint64_t *)(uintptr_t)(fp_cur + 8u);
        if (ret_ip < 0x10000ULL) break;
        char fsym[128];
        runtime_format_addr(rt, ret_ip, fsym, sizeof(fsym));
        fprintf(fp, "  [BT#%02d] %s (0x%016llx)\n", f, fsym, (unsigned long long)ret_ip);
        if (next_fp <= fp_cur || (next_fp - fp_cur) > 0x100000ULL) break;
        fp_cur = next_fp;
    }
    fprintf(fp, "=====================================================\n");
    fflush(fp);
}

static void dump_fatal_exception(RuntimeContext *rt, EXCEPTION_POINTERS *ep) {
    if (atomic_exchange_explicit(&g_in_fault_dump, true, memory_order_acq_rel)) {
        return;
    }
    write_fatal_exception_report(rt, ep, stderr);
    if (rt && rt->config.user_data_dir && *rt->config.user_data_dir) {
        char cpath[700];
        snprintf(cpath, sizeof(cpath), "%s/last_crash_report.txt", rt->config.user_data_dir);
        FILE *cfp = fopen(cpath, "wb");
        if (cfp) {
            write_fatal_exception_report(rt, ep, cfp);
            fclose(cfp);
            fprintf(stderr, "CrashReport: %s\n", cpath);
            fflush(stderr);
        }
    }
    atomic_store_explicit(&g_in_fault_dump, false, memory_order_release);
}

static bool is_guest_module_addr(const RuntimeContext *ctx, uint64_t addr) {
    if (!ctx) return false;
    for (size_t i = 0; i < ctx->modmgr.module_count; ++i) {
        const LoadedModule *m = &ctx->modmgr.modules[i];
        if (m->active && m->base_addr != 0 &&
            addr >= m->base_addr && addr < m->base_addr + m->mapped_size) {
            return true;
        }
    }
    return false;
}

void runtime_dump_live_threads(RuntimeContext *ctx, FILE *fp) {
    if (!ctx || !fp) return;
    fprintf(fp, "\n================ MLB17 LIVE THREAD SNAPSHOT ================\n");
    fprintf(fp, "PM4 Stats  : pkts=%llu draws=%llu dispatches=%llu eop=%llu eos=%llu "
                "wdata=%llu ib=%llu acquire=%llu unknown=%llu err=%llu zpad=%llu\n",
            (unsigned long long)ctx->pm4.stats.packets,
            (unsigned long long)ctx->pm4.stats.draw_calls,
            (unsigned long long)ctx->pm4.stats.compute_dispatches,
            (unsigned long long)ctx->pm4.stats.eop_events,
            (unsigned long long)ctx->pm4.stats.eos_events,
            (unsigned long long)ctx->pm4.stats.write_data_ops,
            (unsigned long long)ctx->pm4.stats.indirect_buffers,
            (unsigned long long)ctx->pm4.stats.acquire_mem_ops,
            (unsigned long long)ctx->pm4.stats.unknown_opcodes,
            (unsigned long long)ctx->pm4.stats.stream_errors,
            (unsigned long long)ctx->pm4.stats.zero_pad_dwords);
    if (ctx->pm4.stats.unknown_opcodes > 0) {
        fprintf(fp, "PM4 Unknown: last_op=0x%02x hdr=0x%08x\n",
                ctx->pm4.last_unknown_op,
                ctx->pm4.last_unknown_hdr);
    }
    if (ctx->pm4.stats.stream_errors > 0) {
        if (ctx->pm4.has_first_err) {
            const Pm4ErrRecord *er = &ctx->pm4.first_err;
            fprintf(fp, "PM4 FirstErr: rc=%d hdr=0x%08x pos=%u/%u @%u:",
                    er->rc, er->hdr, er->pos, er->dw_count, er->ctx_start);
            for (uint32_t i = 0; i < er->ctx_len; ++i) {
                fprintf(fp, " %08x", er->ctx[i]);
            }
            fprintf(fp, "\n");
        }
        {
            const Pm4ErrRecord *er = &ctx->pm4.last_err_rec;
            fprintf(fp, "PM4 LastErr: rc=%d hdr=0x%08x pos=%u/%u @%u:",
                    er->rc, er->hdr, er->pos, er->dw_count, er->ctx_start);
            for (uint32_t i = 0; i < er->ctx_len; ++i) {
                fprintf(fp, " %08x", er->ctx[i]);
            }
            fprintf(fp, "\n");
        }
    }
    fprintf(fp, "VideoOut   : flips=%llu cur_buf=%d last_arg=%lld\n",
            (unsigned long long)ctx->video_out.ports[0].flip_count,
            ctx->video_out.ports[0].current_buffer,
            (long long)ctx->video_out.ports[0].last_flip_arg);
    fprintf(fp, "VEH Stats  : fs=%llu sse4a=%llu vmem=%llu gpu=%llu bss=%llu unhandled=%llu rz_kept=%llu rz_unprot=%llu\n",
            (unsigned long long)atomic_load(&ctx->stats.veh_fs_emulated),
            (unsigned long long)atomic_load(&ctx->stats.veh_sse4a_emulated),
            (unsigned long long)atomic_load(&ctx->stats.veh_vmem_faults),
            (unsigned long long)atomic_load(&ctx->stats.veh_gpu_faults),
            (unsigned long long)atomic_load(&ctx->stats.veh_bss_faults),
            (unsigned long long)atomic_load(&ctx->stats.veh_unhandled_faults),
            (unsigned long long)atomic_load(&ctx->red_zone.faults_kept),
            (unsigned long long)atomic_load(&ctx->red_zone.unprotected_faults));
    {
        uint32_t mapped_cq = 0;
        uint64_t total_dd = 0;
        for (uint32_t i = 0; i < GNM_MAX_COMPUTE_QUEUES; ++i) {
            const GnmComputeQueue *q = &ctx->gnm.queues[i];
            if (q->mapped) mapped_cq++;
            total_dd += q->ding_dongs;
        }
        fprintf(fp, "GnmDriver  : submits=%llu submit_flips=%llu sub_err=%llu max_dcbs=%u last_dcbs=%u "
                    "dma=%llu mapped_cq=%u ding_dongs=%llu last_eop=0x%llx (0x%llx)\n",
                (unsigned long long)ctx->gnm.submit_count,
                (unsigned long long)ctx->gnm.submit_flip_count,
                (unsigned long long)ctx->gnm.submit_errors,
                ctx->gnm.max_dcb_count,
                ctx->gnm.last_dcb_count,
                (unsigned long long)ctx->pm4.stats.dma_transfers,
                mapped_cq,
                (unsigned long long)total_dd,
                (unsigned long long)ctx->pm4.last_eop_addr,
                (unsigned long long)ctx->pm4.last_eop_data);
        fprintf(fp, "GnmStages  : es=%llu gs=%llu hs=%llu ls=%llu\n",
                (unsigned long long)ctx->gnm.es_binds,
                (unsigned long long)ctx->gnm.gs_binds,
                (unsigned long long)ctx->gnm.hs_binds,
                (unsigned long long)ctx->gnm.ls_binds);
        if (ctx->pm4.recent_eop_head > 0) {
            uint32_t head = ctx->pm4.recent_eop_head;
            uint32_t cnt = (head < PM4_RECENT_EOPS) ? head : PM4_RECENT_EOPS;
            uint32_t start = head - cnt;
            fprintf(fp, "Recent EOPs:");
            for (uint32_t i = 0; i < cnt; ++i) {
                const Pm4EopRecord *rec = &ctx->pm4.recent_eops[(start + i) % PM4_RECENT_EOPS];
                fprintf(fp, " (0x%llx=0x%llx)",
                        (unsigned long long)rec->addr,
                        (unsigned long long)rec->data);
            }
            fprintf(fp, "\n");
        }
        for (uint32_t i = 0; i < GNM_MAX_COMPUTE_QUEUES; ++i) {
            const GnmComputeQueue *q = &ctx->gnm.queues[i];
            if (q->mapped || q->ding_dongs > 0) {
                fprintf(fp, "  CQ[%u]     : mapped=%d pipe=%u q=%u ring=%p sz_dw=%u rd_ptr=%p ding_dongs=%llu\n",
                        i, q->mapped ? 1 : 0, q->pipe_id, q->queue_id,
                        q->ring_base, q->ring_size_dw, (const void *)q->read_ptr,
                        (unsigned long long)q->ding_dongs);
            }
        }
    }
    VfsStats vfs_snap;
    memset(&vfs_snap, 0, sizeof(vfs_snap));
    if (ctx->vfs.initialized) {
        plat_mutex_lock(&ctx->vfs.lock);
        vfs_snap = ctx->vfs.stats;
        plat_mutex_unlock(&ctx->vfs.lock);
    }
    fprintf(fp, "VFS Stats  : opens=%llu closes=%llu reads=%llu (%llu B) preads=%llu (%llu B) "
                "read_err=%llu pread_err=%llu stats=%llu fstats=%llu\n",
            (unsigned long long)vfs_snap.opens,
            (unsigned long long)vfs_snap.closes,
            (unsigned long long)vfs_snap.reads,
            (unsigned long long)vfs_snap.read_bytes,
            (unsigned long long)vfs_snap.preads,
            (unsigned long long)vfs_snap.pread_bytes,
            (unsigned long long)vfs_snap.read_errors,
            (unsigned long long)vfs_snap.pread_errors,
            (unsigned long long)vfs_snap.stats,
            (unsigned long long)vfs_snap.fstats);

#ifdef _WIN32
    RuntimeThreadSlot snap[RT_MAX_TRACKED_THREADS];
    size_t count = 0;
    uint64_t self_tid = plat_thread_current_id();

    if (ctx->threads_lock_init) {
        plat_mutex_lock(&ctx->threads_lock);
        for (size_t i = 0; i < RT_MAX_TRACKED_THREADS; ++i) {
            if (ctx->threads[i].active && ctx->threads[i].os_handle &&
                ctx->threads[i].tid != self_tid) {
                snap[count++] = ctx->threads[i];
            }
        }
        plat_mutex_unlock(&ctx->threads_lock);
    }

    fprintf(fp, "Tracked threads (excluding sampler): %zu\n", count);
    for (size_t i = 0; i < count; ++i) {
        HANDLE th = (HANDLE)snap[i].os_handle;
        char report[4096];
        int pos = 0;

        if (SuspendThread(th) == (DWORD)-1) {
            fprintf(fp, "  [T%llu] SuspendThread failed\n", (unsigned long long)snap[i].tid);
            continue;
        }
        CONTEXT c;
        memset(&c, 0, sizeof(c));
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        BOOL got_ctx = GetThreadContext(th, &c);
        if (got_ctx) {
            uint64_t rip = (uint64_t)c.Rip;
            char rip_sym[128];
            runtime_format_addr(ctx, rip, rip_sym, sizeof(rip_sym));
            char dis[128] = "<unreadable>";
            uint8_t ilen = 0;
            if (is_readable_range(rip, 15)) {
                (void)cpu_format_instruction((const uint8_t *)(uintptr_t)rip, 15, rip,
                                             dis, sizeof(dis), &ilen);
            }
            pos += snprintf(report + pos, sizeof(report) - (size_t)pos,
                            "  [T%llu] RIP=%s (0x%016llx) | %s\n"
                            "          RAX=%016llx RDI=%016llx RSI=%016llx RBP=%016llx RSP=%016llx\n",
                            (unsigned long long)snap[i].tid, rip_sym, (unsigned long long)rip, dis,
                            (unsigned long long)c.Rax, (unsigned long long)c.Rdi,
                            (unsigned long long)c.Rsi, (unsigned long long)c.Rbp,
                            (unsigned long long)c.Rsp);
            for (int k = 0; k < 4 && pos < (int)sizeof(report) - 96; ++k) {
                uint64_t sp = (uint64_t)c.Rsp + (uint64_t)k * 8u;
                if (!is_readable_range(sp, 8)) break;
                uint64_t val = *(const uint64_t *)(uintptr_t)sp;
                char vsym[128];
                runtime_format_addr(ctx, val, vsym, sizeof(vsym));
                pos += snprintf(report + pos, sizeof(report) - (size_t)pos,
                                "          [RSP+0x%02x] 0x%016llx (%s)\n",
                                k * 8, (unsigned long long)val, vsym);
            }
            uint64_t fp_cur = (uint64_t)c.Rbp;
            for (int f = 0; f < 12 && pos < (int)sizeof(report) - 128; ++f) {
                if (fp_cur < 0x10000ULL || (fp_cur & 7u) != 0 || !is_readable_range(fp_cur, 16)) break;
                uint64_t next_fp = *(const uint64_t *)(uintptr_t)fp_cur;
                uint64_t ret_ip  = *(const uint64_t *)(uintptr_t)(fp_cur + 8u);
                if (ret_ip < 0x10000ULL) break;
                char fsym[128];
                runtime_format_addr(ctx, ret_ip, fsym, sizeof(fsym));
                pos += snprintf(report + pos, sizeof(report) - (size_t)pos,
                                "          [BT#%02d] %s (0x%016llx)\n",
                                f, fsym, (unsigned long long)ret_ip);
                if (next_fp <= fp_cur || (next_fp - fp_cur) > 0x100000ULL) break;
                fp_cur = next_fp;
            }
            int guest_hits = 0;
            for (int k = 0; k < 256 && guest_hits < 8 && pos < (int)sizeof(report) - 128; ++k) {
                uint64_t sp = (uint64_t)c.Rsp + (uint64_t)k * 8u;
                if (!is_readable_range(sp, 8)) break;
                uint64_t val = *(const uint64_t *)(uintptr_t)sp;
                if (is_guest_module_addr(ctx, val)) {
                    char gsym[128];
                    runtime_format_addr(ctx, val, gsym, sizeof(gsym));
                    pos += snprintf(report + pos, sizeof(report) - (size_t)pos,
                                    "          [GSTK+0x%03x] %s (0x%016llx)\n",
                                    k * 8, gsym, (unsigned long long)val);
                    guest_hits++;
                }
            }
        }
        ResumeThread(th);

        if (got_ctx && pos > 0) {
            fputs(report, fp);
        } else {
            fprintf(fp, "  [T%llu] GetThreadContext failed\n", (unsigned long long)snap[i].tid);
        }
    }
#endif
    fprintf(fp, "============================================================\n");
    if (ctx->watchdog_cb) {
        ctx->watchdog_cb(ctx->watchdog_cb_udata, fp);
    }
    if (diag_is_enabled()) {
        diag_dump_text_report(fp);
        diag_flush_outputs();
    }
    fflush(fp);
}

void runtime_set_watchdog_callback(RuntimeContext *ctx, RuntimeWatchdogCallback fn, void *udata) {
    if (!ctx) return;
    ctx->watchdog_cb = fn;
    ctx->watchdog_cb_udata = udata;
}

void runtime_attach_bbgpu(RuntimeContext *ctx, BbGpuBridge *br) {
    if (!ctx) return;
    ctx->bbgpu = br;
}

static LONG CALLBACK runtime_veh_handler(EXCEPTION_POINTERS *ep) {
    RuntimeContext *rt = g_active_rt;
    if (!rt || !ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    CONTEXT *c = ep->ContextRecord;
    uint64_t rip = (uint64_t)c->Rip;

    /* 0. Demand-paged VMem and module BSS commits (Windows overcommit emulation) */
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        ULONG_PTR access = er->ExceptionInformation[0];
        if (access == 0u || access == 1u) {
            uintptr_t fault_va = (uintptr_t)er->ExceptionInformation[1];
            bool is_write = (access == 1u);
            if (hle_vmem_handle_page_fault(&rt->vmem, fault_va, is_write)) {
                atomic_fetch_add_explicit(&rt->stats.veh_vmem_faults, 1, memory_order_relaxed);
                diag_mem_record_veh_event(DIAG_VEH_VMEM_FAULT);
                cpu_red_zone_on_fault_handled(&rt->red_zone, rip);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            if (modmgr_handle_page_fault(&rt->modmgr, fault_va, is_write)) {
                atomic_fetch_add_explicit(&rt->stats.veh_bss_faults, 1, memory_order_relaxed);
                diag_mem_record_veh_event(DIAG_VEH_BSS_FAULT);
                cpu_red_zone_on_fault_handled(&rt->red_zone, rip);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            if (rt->bbgpu && bbgpu_bridge_handle_fault(rt->bbgpu, ep, (void *)fault_va)) {
                atomic_fetch_add_explicit(&rt->stats.veh_gpu_faults, 1, memory_order_relaxed);
                cpu_red_zone_on_fault_handled(&rt->red_zone, rip);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }

    /* 1. Fallback emulation for unpatched `mov r64/r32, fs:[disp]` instructions */
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && is_readable_range(rip, 15)) {
        CpuFsAccessInfo info;
        if (cpu_decode_fs_access((const uint8_t *)(uintptr_t)rip, 15, &info) && info.valid) {
            if (!tl_tcb_ptr) runtime_init_current_thread_tcb();
            DWORD64 *dst = win_ctx_gpr(c, info.dst_gpr);
            if (dst && tl_tcb_ptr) {
                uint64_t val = 0;
                if (info.disp == 0x28) {
                    val = runtime_current_canary();
                } else if (info.disp >= -(int64_t)tl_tcb_static_size &&
                           info.disp + 8 <= (int64_t)RT_TCB_SIZE) {
                    val = *(const uint64_t *)(tl_tcb_ptr + info.disp);
                } else {
                    dump_fatal_exception(rt, ep);
                    atomic_fetch_add_explicit(&rt->stats.veh_unhandled_faults, 1, memory_order_relaxed);
                    return EXCEPTION_CONTINUE_SEARCH;
                }
                if (info.access_bits == 32) {
                    *dst = (DWORD64)(uint32_t)val;
                } else {
                    *dst = (DWORD64)val;
                }
                c->Rip += info.length;
                atomic_fetch_add_explicit(&rt->stats.veh_fs_emulated, 1, memory_order_relaxed);
                diag_mem_record_veh_event(DIAG_VEH_FS_EMULATED);
                return EXCEPTION_CONTINUE_EXECUTION;
            }
        }
    }

    /* 2. Emulation for Zydis-patched SSE4a INT3 trap sites */
    if (er->ExceptionCode == EXCEPTION_BREAKPOINT) {
        for (size_t i = 0; i < rt->modmgr.module_count; ++i) {
            const LoadedModule *m = &rt->modmgr.modules[i];
            const CpuPatchStats *ps = &rt->sse4a_patches[i];
            if (!m->active || !ps->sites) continue;
            for (size_t s = 0; s < ps->sites_count; ++s) {
                const CpuPatchSite *site = &ps->sites[s];
                if (m->base_addr + site->offset == rip) {
                    M128A *dst = win_ctx_xmm(c, site->dst_xmm);
                    M128A *src = win_ctx_xmm(c, site->src_xmm);
                    if (dst) {
                        uint64_t d[2] = { dst->Low, (uint64_t)dst->High };
                        uint64_t sr[2] = { src ? src->Low : 0ULL, src ? (uint64_t)src->High : 0ULL };
                        switch (site->kind) {
                        case CPU_PATCH_EXTRQ_IMM:
                            cpu_eval_extrq_imm(d, site->imm_len, site->imm_idx);
                            break;
                        case CPU_PATCH_EXTRQ_REG:
                            cpu_eval_extrq_reg(d, sr);
                            break;
                        case CPU_PATCH_INSERTQ_IMM:
                            cpu_eval_insertq_imm(d, sr, site->imm_len, site->imm_idx);
                            break;
                        case CPU_PATCH_INSERTQ_REG:
                            cpu_eval_insertq_reg(d, sr);
                            break;
                        }
                        dst->Low = d[0];
                        dst->High = (LONGLONG)d[1];
                        c->Rip += site->length;
                        atomic_fetch_add_explicit(&rt->stats.veh_sse4a_emulated, 1, memory_order_relaxed);
                        diag_mem_record_veh_event(DIAG_VEH_SSE4A_EMULATED);
                        return EXCEPTION_CONTINUE_EXECUTION;
                    }
                }
            }
        }
    }

    /* 3. Diagnostic dump for fatal exceptions */
    switch (er->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_STACK_OVERFLOW:
        atomic_fetch_add_explicit(&rt->stats.veh_unhandled_faults, 1, memory_order_relaxed);
        diag_mem_record_veh_event(DIAG_VEH_UNHANDLED);
        dump_fatal_exception(rt, ep);
        break;
    default:
        break;
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

static bool init_win_gs_tls_slots(RuntimeContext *ctx) {
    DWORD s_tcb = TlsAlloc();
    DWORD s_can = TlsAlloc();
    if (s_tcb == TLS_OUT_OF_INDEXES || s_can == TLS_OUT_OF_INDEXES) {
        if (s_tcb != TLS_OUT_OF_INDEXES) TlsFree(s_tcb);
        if (s_can != TLS_OUT_OF_INDEXES) TlsFree(s_can);
        return false;
    }
    ctx->tls_tcb_slot = (uint32_t)s_tcb;
    ctx->tls_canary_slot = (uint32_t)s_can;
    ctx->tls_slots_valid = true;

    if (s_tcb < 64u && s_can < 64u) {
        const uintptr_t sentinel_tcb = (uintptr_t)0x13579BDF2468ACE0ULL;
        const uintptr_t sentinel_can = (uintptr_t)RT_DEFAULT_CANARY;
        TlsSetValue(s_tcb, (LPVOID)sentinel_tcb);
        TlsSetValue(s_can, (LPVOID)sentinel_can);

        uint8_t *teb = (uint8_t *)NtCurrentTeb();
        uint32_t off_tcb = 0x1480u + (uint32_t)s_tcb * 8u;
        uint32_t off_can = 0x1480u + (uint32_t)s_can * 8u;
        bool ok = (*(const uintptr_t *)(teb + off_tcb) == sentinel_tcb) &&
                  (*(const uintptr_t *)(teb + off_can) == sentinel_can);

        TlsSetValue(s_tcb, NULL);
        TlsSetValue(s_can, NULL);

        if (ok) {
            ctx->stats.gs_tcb_off = off_tcb;
            ctx->stats.gs_canary_off = off_can;
            ctx->stats.gs_fast_path_verified = true;
            LOG_INFO_MSG(LOG_CAT_HLE,
                         "Verified Windows GS TLS fast path: tcb=gs:[0x%x] (slot %lu), canary=gs:[0x%x] (slot %lu)",
                         off_tcb, (unsigned long)s_tcb, off_can, (unsigned long)s_can);
        } else {
            LOG_WARN_MSG(LOG_CAT_HLE,
                         "Windows GS TEB TLS offset verification failed; falling back to VEH FS emulation");
        }
    } else {
        LOG_WARN_MSG(LOG_CAT_HLE,
                     "TLS slots (%lu, %lu) >= 64; falling back to VEH FS emulation",
                     (unsigned long)s_tcb, (unsigned long)s_can);
    }
    return true;
}
#endif

bool runtime_init(RuntimeContext *ctx, const RuntimeConfig *cfg) {
    if (!ctx) return false;
    memset(ctx, 0, sizeof(*ctx));
    if (cfg) ctx->config = *cfg;
    else runtime_config_default(&ctx->config);

    if (ctx->config.vmem_arena_bytes == 0) ctx->config.vmem_arena_bytes = (size_t)RT_DEFAULT_ARENA_BYTES;
    if (ctx->config.vmem_direct_bytes == 0) ctx->config.vmem_direct_bytes = RT_DEFAULT_DIRECT_BYTES;

    cpu_detect_features(&ctx->stats.cpu);
    cpu_red_zone_init(&ctx->red_zone);
    atomic_init(&ctx->stats.veh_fs_emulated, 0);
    atomic_init(&ctx->stats.veh_sse4a_emulated, 0);
    atomic_init(&ctx->stats.veh_vmem_faults, 0);
    atomic_init(&ctx->stats.veh_gpu_faults, 0);
    atomic_init(&ctx->stats.veh_bss_faults, 0);
    atomic_init(&ctx->stats.veh_unhandled_faults, 0);

#ifdef _WIN32
    if (!init_win_gs_tls_slots(ctx)) {
        LOG_ERROR_MSG(LOG_CAT_HLE, "Failed to allocate Windows TLS slots");
        return false;
    }
    if (ctx->config.patch_red_zone) {
        /* Reserve thunk space within rel32 reach of guest modules (0x200000000..0x240000000)
         * before bbgpu/Vulkan allocates inside the same VA window. */
        cpu_red_zone_reserve_hint(&ctx->red_zone, 0x0000000260000000ULL, 16u * 1024u * 1024u);
    }
#endif

    if (hle_vmem_init(&ctx->vmem, ctx->config.vmem_arena_bytes, ctx->config.vmem_direct_bytes) != ORBIS_OK) {
        LOG_ERROR_MSG(LOG_CAT_VMEM, "Failed to initialize VmemManager");
        runtime_destroy(ctx);
        return false;
    }
    if (hle_vfs_init(&ctx->vfs) != ORBIS_OK) {
        LOG_ERROR_MSG(LOG_CAT_VFS, "Failed to initialize VfsContext");
        runtime_destroy(ctx);
        return false;
    }
    if (!mount_vfs_dirs(ctx)) {
        runtime_destroy(ctx);
        return false;
    }
    if (hle_video_out_init(&ctx->video_out, 1920, 1080) != ORBIS_OK) {
        LOG_ERROR_MSG(LOG_CAT_GCN, "Failed to initialize VideoOutState");
        runtime_destroy(ctx);
        return false;
    }
    pm4_init(&ctx->pm4);
    ctx->pm4.execute_memory_ops = true;
    hle_gnm_init(&ctx->gnm, &ctx->pm4);

    if (plat_mutex_init(&ctx->threads_lock)) {
        ctx->threads_lock_init = true;
    }
    atomic_store(&ctx->pm4_anomaly_count, 0u);
    if (ctx->config.user_data_dir && *ctx->config.user_data_dir) {
        pm4_set_anomaly_callback(&ctx->pm4, pm4_anomaly_writer, ctx);
    }
    if (ctx->config.pm4_dump_path && *ctx->config.pm4_dump_path) {
        if (plat_mutex_init(&ctx->pm4_dump_lock)) {
            ctx->pm4_dump_lock_init = true;
            ctx->pm4_dump_fp = fopen(ctx->config.pm4_dump_path, "wb");
            if (ctx->pm4_dump_fp) {
                pm4_set_capture_callback(&ctx->pm4, pm4_capture_writer, ctx);
                LOG_INFO_MSG(LOG_CAT_PM4, "Capturing PM4 stream to %s", ctx->config.pm4_dump_path);
            } else {
                LOG_WARN_MSG(LOG_CAT_PM4, "Failed to open PM4 dump file: %s", ctx->config.pm4_dump_path);
            }
        }
    }

    if (!nid_registry_init(&ctx->registry, 2048)) {
        LOG_ERROR_MSG(LOG_CAT_LOADER, "Failed to initialize NidRegistry");
        runtime_destroy(ctx);
        return false;
    }
    size_t hle_count = register_all_hle_symbols(&ctx->registry);
    LOG_INFO_MSG(LOG_CAT_LOADER, "Registered %zu HLE symbols", hle_count);

    if (!modmgr_init(&ctx->modmgr, &ctx->registry)) {
        LOG_ERROR_MSG(LOG_CAT_LOADER, "Failed to initialize ModuleManager");
        runtime_destroy(ctx);
        return false;
    }

    hle_runtime_attach(&ctx->vmem, &ctx->vfs);
    hle_kernel_attach(&ctx->modmgr, &ctx->vmem, &ctx->vfs);
    hle_video_out_attach(&ctx->video_out);
    hle_gnm_attach(&ctx->gnm);
    diag_set_addr_formatter((DiagAddrFormatFn)runtime_format_addr, ctx);

    g_active_rt = ctx;
    hle_thread_set_lifecycle_hooks(runtime_init_current_thread_tcb,
                                   runtime_teardown_current_thread_tcb);

#ifdef _WIN32
    if (ctx->config.enable_veh) {
        ctx->veh_handle = AddVectoredExceptionHandler(1, runtime_veh_handler);
        if (ctx->veh_handle) {
            hle_vmem_set_demand_paging(&ctx->vmem, true);
            modmgr_set_demand_page_bss(&ctx->modmgr, true);
        } else {
            LOG_WARN_MSG(LOG_CAT_HLE, "AddVectoredExceptionHandler failed");
        }
    }
#endif

    runtime_init_current_thread_tcb();
    ctx->initialized = true;
    return true;
}

bool runtime_prepare_modules(RuntimeContext *ctx) {
    if (!ctx || !ctx->initialized || !ctx->config.game_dir || !*ctx->config.game_dir) {
        return false;
    }

    char p_libc[512], p_fios[512], p_ff[512], p_eboot[512];
    snprintf(p_libc, sizeof(p_libc), "%s/sce_module/libc.prx", ctx->config.game_dir);
    snprintf(p_fios, sizeof(p_fios), "%s/sce_module/libSceFios2.prx", ctx->config.game_dir);
    snprintf(p_ff, sizeof(p_ff), "%s/PS4/ffmpeg.prx", ctx->config.game_dir);
    snprintf(p_eboot, sizeof(p_eboot), "%s/eboot.bin", ctx->config.game_dir);

    if (ctx->bbgpu) {
        (void)bbgpu_bridge_register_symbols(ctx->bbgpu, &ctx->registry);
    }

    LinkedModuleSpec specs[4] = {
        { "libc",        p_libc },
        { "libSceFios2", p_fios },
        { "ffmpeg",      p_ff },
        { "eboot",       p_eboot }
    };

    LinkerOptions opts;
    linker_options_default(&opts);
    opts.strict_unresolved = true;
    opts.apply_protections = false; /* Keep RW until FS->GS & SSE4a patches complete */

    LinkerError lerr = linker_load_and_link_batch(&ctx->modmgr, specs, 4, &opts, &ctx->stats.link);
    if (lerr != LINKER_OK) {
        LOG_ERROR_MSG(LOG_CAT_LOADER, "Module batch link failed: %s", linker_error_name(lerr));
        return false;
    }

    /* Patch executable PT_LOAD segments (FS->GS and SSE4a if needed), then protect RX/RO/RW. */
    for (size_t i = 0; i < ctx->modmgr.module_count; ++i) {
        LoadedModule *mod = &ctx->modmgr.modules[i];
        if (!mod->active || mod->base_addr == 0) continue;

        for (size_t s = 0; s < mod->segment_count; ++s) {
            const LoadedSegment *seg = &mod->segments[s];
            if (seg->type != PT_LOAD || (seg->elf_flags & 1u) == 0 || seg->filesz == 0) continue;
            uint8_t *code = (uint8_t *)(uintptr_t)(mod->base_addr + seg->vaddr);

            if (ctx->config.patch_fs_to_gs && ctx->stats.gs_fast_path_verified) {
                CpuFsPatchStats fps;
                if (!cpu_patch_fs_to_gs_buffer(code, (size_t)seg->filesz,
                                               ctx->stats.gs_tcb_off,
                                               ctx->stats.gs_canary_off,
                                               &fps)) {
                    LOG_ERROR_MSG(LOG_CAT_LOADER, "FS->GS patch failed for %s", mod->name);
                    return false;
                }
                ctx->stats.fs_patch_total.tcb_sites_patched += fps.tcb_sites_patched;
                ctx->stats.fs_patch_total.canary_sites_patched += fps.canary_sites_patched;
                ctx->stats.fs_patch_total.other_fs_sites += fps.other_fs_sites;
                LOG_INFO_MSG(LOG_CAT_LOADER,
                             "FS->GS %s: tcb=%zu canary=%zu other=%zu",
                             mod->name, fps.tcb_sites_patched,
                             fps.canary_sites_patched, fps.other_fs_sites);
            }

            if (ctx->config.patch_sse4a && !ctx->stats.cpu.sse4a) {
                if (!cpu_patch_sse4a_buffer(code, (size_t)seg->filesz, false,
                                            &ctx->sse4a_patches[i])) {
                    LOG_ERROR_MSG(LOG_CAT_LOADER, "SSE4a patch failed for %s", mod->name);
                    return false;
                }
            }

            if (ctx->config.unlock_fps && strcmp(mod->name, "eboot") == 0 &&
                seg->vaddr <= 0x5296efULL && seg->filesz >= (0x1675210ULL - seg->vaddr)) {
                if (runtime_patch_eboot_fps_pacer(code, seg->vaddr, seg->filesz, mod->base_addr)) {
                    ctx->stats.eboot_fps_unlocked = true;
                    LOG_INFO_MSG(LOG_CAT_LOADER,
                                 "UnlockFPS eboot: patched Display Engine frame pacer (8192 Hz dt grid, gameplay unlocked, menus/loading/FMV capped at 60 FPS)");
                } else {
                    LOG_WARN_MSG(LOG_CAT_LOADER,
                                 "UnlockFPS eboot: signature mismatch in frame pacer (0x5296ef/0x5298b3/0x5298e9/0x16751fc); skipping guest patch");
                }
            }

            if (strcmp(mod->name, "eboot") == 0 &&
                seg->vaddr <= 0x1773ad0ULL && seg->filesz >= (0x177e26cULL - seg->vaddr)) {
                const char *neo_h_env = getenv("BB_NEO_DISPLAY_HEIGHT");
                unsigned long neo_h = neo_h_env ? strtoul(neo_h_env, NULL, 10) : 0UL;
                if (neo_h == 1080UL || neo_h == 1440UL || neo_h == 2160UL) {
                    if (runtime_patch_eboot_neo_display_height(code, seg->vaddr, seg->filesz,
                                                               (uint32_t)neo_h)) {
                        ctx->stats.eboot_neo_display_height = (uint32_t)neo_h;
                        LOG_INFO_MSG(LOG_CAT_LOADER,
                                     "NeoDisplay eboot: locked PS4 Pro display mode to %up (tables 0x1773ad0/0x177e260)",
                                     (unsigned)neo_h);
                    } else {
                        LOG_WARN_MSG(LOG_CAT_LOADER,
                                     "NeoDisplay eboot: signature mismatch in resolution tables (0x1773ad0/0x177e260); skipping guest patch");
                    }
                }
            }
        }

        if (ctx->config.patch_red_zone) {
            CpuRedZoneSegment rz_segs[MLB17_MAX_SEGMENTS];
            for (size_t s = 0; s < mod->segment_count; ++s) {
                rz_segs[s].address = mod->segments[s].vaddr;
                rz_segs[s].mem_size = mod->segments[s].memsz;
                rz_segs[s].file_size = mod->segments[s].filesz;
                rz_segs[s].elf_flags = mod->segments[s].elf_flags;
            }
            uint64_t eh_off = (mod->eh_frame_hdr_addr >= mod->base_addr)
                            ? (mod->eh_frame_hdr_addr - mod->base_addr) : 0ULL;
            CpuRedZoneStats rz_st;
            if (!cpu_red_zone_patch_module(&ctx->red_zone, mod->name,
                                           (uint8_t *)(uintptr_t)mod->base_addr,
                                           mod->mapped_size,
                                           rz_segs, mod->segment_count,
                                           eh_off, mod->eh_frame_hdr_size,
                                           &rz_st)) {
                LOG_WARN_MSG(LOG_CAT_LOADER, "RedZone patch failed for %s", mod->name);
            } else {
                ctx->stats.red_zone_total.functions_scanned += rz_st.functions_scanned;
                ctx->stats.red_zone_total.red_zone_functions += rz_st.red_zone_functions;
                ctx->stats.red_zone_total.accesses_patched += rz_st.accesses_patched;
                ctx->stats.red_zone_total.jumps_emitted += rz_st.jumps_emitted;
                ctx->stats.red_zone_total.neighbours_moved += rz_st.neighbours_moved;
                ctx->stats.red_zone_total.accesses_left += rz_st.accesses_left;
                ctx->stats.red_zone_total.skipped_calls += rz_st.skipped_calls;
                ctx->stats.red_zone_total.skipped_indirect += rz_st.skipped_indirect;
                ctx->stats.red_zone_total.skipped_lsda += rz_st.skipped_lsda;
                ctx->stats.red_zone_total.skipped_undecodable += rz_st.skipped_undecodable;
            }
        }

        if (strcmp(mod->name, "eboot") == 0) {
            const char *disable_fade = getenv("MLB17_DISABLE_FADE_HOOKS");
            if (disable_fade && disable_fade[0] != '\0' && disable_fade[0] != '0') {
                LOG_INFO_MSG(LOG_CAT_LOADER,
                             "FadeHooks eboot: disabled via MLB17_DISABLE_FADE_HOOKS=1");
            } else {
                bool patched = false;
                bool gate_patched = false;
                uint32_t global_patched = 0u;
                if (mod->mapped_size > 0xa862008ULL) {
                    for (size_t s = 0; s < mod->segment_count; ++s) {
                        const LoadedSegment *seg = &mod->segments[s];
                        if (seg->type == PT_LOAD && (seg->elf_flags & 1u) != 0u && seg->filesz > 0) {
                            uint8_t *text = (uint8_t *)(uintptr_t)(mod->base_addr + seg->vaddr);
                            if (!gate_patched) {
                                gate_patched = runtime_patch_eboot_game_app_fade_gate(
                                    text, seg->vaddr, seg->filesz, mod->base_addr);
                            }
                        } else if (seg->type == PT_SCE_RELRO && seg->filesz > 0) {
                            uint8_t *relro = (uint8_t *)(uintptr_t)(mod->base_addr + seg->vaddr);
                            patched = runtime_patch_eboot_options_on_ramp_fade(
                                relro, seg->vaddr, seg->filesz, mod->base_addr);
                            global_patched = runtime_patch_eboot_global_fade_fixes(
                                relro, seg->vaddr, seg->filesz, mod->base_addr);
                        }
                    }
                }
                if (patched) {
                    ctx->stats.eboot_onramp_fade_patched = true;
                    LOG_INFO_MSG(LOG_CAT_LOADER,
                                 "OptionsOnRamp eboot: hooked GAME_STATE_OPTIONS_ON_RAMP Enter/Exit/Update (vtable 0x190f920..0x190f930) to clear stuck Black Fade");
                } else {
                    LOG_WARN_MSG(LOG_CAT_LOADER,
                                 "OptionsOnRamp eboot: vtable signature mismatch at 0x190f908..0x190f930; skipping Black Fade hook");
                }
                ctx->stats.eboot_game_app_fade_gate_patched = gate_patched;
                if (gate_patched) {
                    LOG_INFO_MSG(LOG_CAT_LOADER,
                                 "GameAppFadeGate eboot: hooked ProcessPendingFade gate (0x961f8a..0x961faa) to prevent dropped Fade-OUT");
                } else {
                    LOG_WARN_MSG(LOG_CAT_LOADER,
                                 "GameAppFadeGate eboot: signature mismatch at 0x961f8a..0x961faa; skipping fade gate hook");
                }
                ctx->stats.eboot_fade_hooks_patched = global_patched;
                if (global_patched > 0u) {
                    LOG_INFO_MSG(LOG_CAT_LOADER,
                                 "GlobalFade eboot: hooked %u vtables (5 PresentationDirector + 9 Gameplay/Intro GAME_STATE + 4 GameApp::InitBase) to fix stuck Black Fade",
                                 (unsigned)global_patched);
                } else {
                    LOG_WARN_MSG(LOG_CAT_LOADER,
                                 "GlobalFade eboot: no PresentationDirector/Gameplay GAME_STATE vtables matched; skipping global fade hooks");
                }
            }
        }

        if (!modmgr_protect_module(mod, true)) {
            LOG_ERROR_MSG(LOG_CAT_LOADER, "Failed to apply protections for %s", mod->name);
            return false;
        }
    }

    const LoadedModule *eboot = modmgr_find(&ctx->modmgr, "eboot");
    if (eboot) {
        ctx->main_tls_filesz = eboot->tls_filesz;
        ctx->main_tls_memsz = eboot->tls_memsz;
        ctx->main_tls_align = eboot->tls_align;
        ctx->main_tls_init_data = eboot->tls_init_data;
        if (eboot->proc_param_addr != 0) {
            hle_kernel_set_procparam((void *)(uintptr_t)eboot->proc_param_addr);
        }
    }

    /* Rebuild main thread TCB now that eboot's static TLS template is loaded. */
    runtime_teardown_current_thread_tcb();
    runtime_init_current_thread_tcb();

    ctx->modules_prepared = true;
    return true;
}

typedef PS4_ABI void (*GuestPreinitFn)(void);
typedef PS4_ABI int32_t (*GuestModuleInitFn)(size_t args, const void *argp, void *unused);
typedef PS4_ABI void (*GuestStartFn)(const uint64_t *entry_params, void (PS4_ABI *exit_fn)(void));

typedef struct WatchdogArgs {
    RuntimeContext *ctx;
    uint32_t timeout_ms;
} WatchdogArgs;

static void *watchdog_thread_fn(void *arg) {
    WatchdogArgs *wa = (WatchdogArgs *)arg;
    uint64_t deadline = plat_time_ns() + (uint64_t)wa->timeout_ms * 1000000ULL;
    while (plat_time_ns() < deadline) {
        if (atomic_load_explicit(&g_watchdog_cancel, memory_order_acquire)) {
            return NULL;
        }
        plat_sleep_ns(50000000ULL);
    }
    if (atomic_load_explicit(&g_watchdog_cancel, memory_order_acquire)) {
        return NULL;
    }
    runtime_dump_live_threads(wa->ctx, stderr);
    if (wa->ctx->pm4_dump_fp && wa->ctx->pm4_dump_lock_init) {
        plat_mutex_lock(&wa->ctx->pm4_dump_lock);
        if (wa->ctx->pm4_dump_fp) {
            fflush(wa->ctx->pm4_dump_fp);
            fclose(wa->ctx->pm4_dump_fp);
            wa->ctx->pm4_dump_fp = NULL;
        }
        plat_mutex_unlock(&wa->ctx->pm4_dump_lock);
    }
    cpu_sampler_stop_and_dump();
    if (wa->ctx->bbgpu) {
        bbgpu_bridge_flush_profile(wa->ctx->bbgpu, diag_get_output_dir());
    }
    diag_flush_outputs();
    if (wa->ctx->bbgpu) {
        bbgpu_bridge_shutdown(wa->ctx->bbgpu);
    }
    fflush(stdout);
    fflush(stderr);
#ifdef _WIN32
    if (wa->ctx->bbgpu) {
        TerminateProcess(GetCurrentProcess(), 0u);
    }
#endif
    _Exit(0);
}

int runtime_execute_stages(RuntimeContext *ctx, RuntimeBootStage max_stage) {
    if (!ctx || !ctx->initialized || !ctx->modules_prepared) return -1;
    if (max_stage == RUNTIME_STAGE_LINK_ONLY) return 0;

    PlatThread wd_thread;
    WatchdogArgs wd_args = { ctx, ctx->config.timeout_ms };
    bool wd_started = false;
    if (ctx->config.timeout_ms > 0) {
        atomic_store_explicit(&g_watchdog_cancel, false, memory_order_release);
        wd_started = plat_thread_create(&wd_thread, watchdog_thread_fn, &wd_args);
    }

    plat_init_guest_fpu();

    /* Stage 1: libc.prx DT_PREINIT_ARRAY + DT_INIT */
    const LoadedModule *mlibc = modmgr_find(&ctx->modmgr, "libc");
    if (!mlibc) {
        if (wd_started) { atomic_store_explicit(&g_watchdog_cancel, true, memory_order_release); (void)plat_thread_join(&wd_thread, NULL); }
        return -1;
    }
    if (!ctx->stats.libc_initialized) {
        if (mlibc->preinit_array_addr != 0 && mlibc->preinit_array_count > 0) {
            const uint64_t *arr = (const uint64_t *)(uintptr_t)mlibc->preinit_array_addr;
            for (uint64_t i = 0; i < mlibc->preinit_array_count; ++i) {
                if (arr[i] == 0) continue;
                LOG_INFO_MSG(LOG_CAT_LOADER, "Executing libc DT_PREINIT_ARRAY[%llu] @ 0x%llx",
                             (unsigned long long)i, (unsigned long long)arr[i]);
                GuestPreinitFn fn = (GuestPreinitFn)(uintptr_t)arr[i];
                fn();
            }
        }
        if (mlibc->has_init) {
            LOG_INFO_MSG(LOG_CAT_LOADER, "Executing libc DT_INIT @ 0x%llx",
                         (unsigned long long)mlibc->init_addr);
            GuestModuleInitFn init_fn = (GuestModuleInitFn)(uintptr_t)mlibc->init_addr;
            int32_t rc = init_fn(0, NULL, NULL);
            LOG_INFO_MSG(LOG_CAT_LOADER, "libc DT_INIT returned %d (0x%x)", rc, (unsigned)rc);
        }
        ctx->stats.libc_initialized = true;
    }
    if (max_stage <= RUNTIME_STAGE_INIT_LIBC) {
        if (wd_started) { atomic_store_explicit(&g_watchdog_cancel, true, memory_order_release); (void)plat_thread_join(&wd_thread, NULL); }
        return 0;
    }

    /* Stage 2: libSceFios2.prx + ffmpeg.prx DT_INIT */
    const LoadedModule *mfios = modmgr_find(&ctx->modmgr, "libSceFios2");
    if (mfios && mfios->has_init && !ctx->stats.fios2_initialized) {
        LOG_INFO_MSG(LOG_CAT_LOADER, "Executing libSceFios2 DT_INIT @ 0x%llx",
                     (unsigned long long)mfios->init_addr);
        GuestModuleInitFn init_fn = (GuestModuleInitFn)(uintptr_t)mfios->init_addr;
        int32_t rc = init_fn(0, NULL, NULL);
        LOG_INFO_MSG(LOG_CAT_LOADER, "libSceFios2 DT_INIT returned %d (0x%x)", rc, (unsigned)rc);
        ctx->stats.fios2_initialized = true;
    }
    const LoadedModule *mff = modmgr_find(&ctx->modmgr, "ffmpeg");
    if (mff && mff->has_init && !ctx->stats.ffmpeg_initialized) {
        LOG_INFO_MSG(LOG_CAT_LOADER, "Executing ffmpeg DT_INIT @ 0x%llx",
                     (unsigned long long)mff->init_addr);
        GuestModuleInitFn init_fn = (GuestModuleInitFn)(uintptr_t)mff->init_addr;
        int32_t rc = init_fn(0, NULL, NULL);
        LOG_INFO_MSG(LOG_CAT_LOADER, "ffmpeg DT_INIT returned %d (0x%x)", rc, (unsigned)rc);
        ctx->stats.ffmpeg_initialized = true;
    }
    if (max_stage <= RUNTIME_STAGE_INIT_PRXS) {
        if (wd_started) { atomic_store_explicit(&g_watchdog_cancel, true, memory_order_release); (void)plat_thread_join(&wd_thread, NULL); }
        return 0;
    }

    /* Stage 3: eboot.bin _start(entry_params, guest_exit_callback) */
    const LoadedModule *meboot = modmgr_find(&ctx->modmgr, "eboot");
    if (!meboot || meboot->entry_addr == 0) {
        if (wd_started) { atomic_store_explicit(&g_watchdog_cancel, true, memory_order_release); (void)plat_thread_join(&wd_thread, NULL); }
        return -1;
    }

    uint64_t entry_params[4] = {
        1ULL,
        (uint64_t)(uintptr_t)"/app0/eboot.bin",
        0ULL,
        0ULL
    };
    g_guest_exit_code = 0;
    if (setjmp(g_guest_exit_jmp) == 0) {
        g_guest_exit_armed = true;
        ctx->stats.eboot_entered = true;
        LOG_INFO_MSG(LOG_CAT_LOADER, "Entering eboot _start @ 0x%llx",
                     (unsigned long long)meboot->entry_addr);
        GuestStartFn start_fn = (GuestStartFn)(uintptr_t)meboot->entry_addr;
        start_fn(entry_params, guest_exit_callback);
        g_guest_exit_armed = false;
    } else {
        g_guest_exit_armed = false;
    }
    if (wd_started) {
        atomic_store_explicit(&g_watchdog_cancel, true, memory_order_release);
        (void)plat_thread_join(&wd_thread, NULL);
    }
    return g_guest_exit_code;
}

bool runtime_is_guest_mapped(void *ctx, uintptr_t guest_addr, uint64_t size) {
    RuntimeContext *rt = (RuntimeContext *)ctx;
    if (!rt || guest_addr < 0x10000ULL || size == 0ULL) return false;
    uintptr_t end = guest_addr + (uintptr_t)size;
    if (end < guest_addr) return false;

    /* Fast path 1: contiguous readable range inside VMem mappings (zero syscalls;
     * reserved pages within a valid VmemMapping are demand-committed by VEH on read). */
    if (hle_vmem_is_mapped(&rt->vmem, guest_addr, size)) return true;

    /* Fast path 2: unmapped or PROT_NONE range inside the VMem arena. */
    if (rt->vmem.initialized && rt->vmem.arena_base != NULL) {
        uintptr_t abase = (uintptr_t)rt->vmem.arena_base;
        if (guest_addr >= abase && guest_addr < abase + rt->vmem.arena_size) {
            diag_mem_record_veh_event(DIAG_VEH_INVALID_RANGE);
            return false;
        }
    }

    /* Fast path 3: loaded guest module segments. */
    for (size_t i = 0; i < rt->modmgr.module_count; ++i) {
        const LoadedModule *m = &rt->modmgr.modules[i];
        if (m->active && m->base_addr != 0 &&
            guest_addr >= m->base_addr && end <= m->base_addr + m->mapped_size) {
            return true;
        }
    }

#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t cur = guest_addr;
    while (cur < end) {
        if (VirtualQuery((LPCVOID)cur, &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT) return false;
        DWORD prot = mbi.Protect & 0xFFu;
        if (prot == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD)) return false;
        uintptr_t region_end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (region_end <= cur) return false;
        cur = region_end;
    }
    return true;
#else
    return true;
#endif
}

void runtime_destroy(RuntimeContext *ctx) {
    if (!ctx) return;

#ifdef _WIN32
    if (ctx->veh_handle) {
        RemoveVectoredExceptionHandler(ctx->veh_handle);
        ctx->veh_handle = NULL;
    }
#endif

    hle_thread_set_lifecycle_hooks(NULL, NULL);
    runtime_teardown_current_thread_tcb();

    if (ctx->pm4_dump_lock_init) {
        pm4_set_capture_callback(&ctx->pm4, NULL, NULL);
        plat_mutex_lock(&ctx->pm4_dump_lock);
        if (ctx->pm4_dump_fp) {
            fflush(ctx->pm4_dump_fp);
            fclose(ctx->pm4_dump_fp);
            ctx->pm4_dump_fp = NULL;
        }
        plat_mutex_unlock(&ctx->pm4_dump_lock);
        plat_mutex_destroy(&ctx->pm4_dump_lock);
        ctx->pm4_dump_lock_init = false;
    }

    pm4_set_anomaly_callback(&ctx->pm4, NULL, NULL);

    if (ctx->threads_lock_init) {
#ifdef _WIN32
        plat_mutex_lock(&ctx->threads_lock);
        for (size_t i = 0; i < RT_MAX_TRACKED_THREADS; ++i) {
            if (ctx->threads[i].active && ctx->threads[i].os_handle) {
                CloseHandle((HANDLE)ctx->threads[i].os_handle);
                ctx->threads[i].active = false;
                ctx->threads[i].os_handle = NULL;
            }
        }
        plat_mutex_unlock(&ctx->threads_lock);
#endif
        plat_mutex_destroy(&ctx->threads_lock);
        ctx->threads_lock_init = false;
    }

    for (size_t i = 0; i < MLB17_MAX_MODULES; ++i) {
        cpu_patch_stats_destroy(&ctx->sse4a_patches[i]);
    }

    cpu_red_zone_destroy(&ctx->red_zone);
    modmgr_destroy(&ctx->modmgr);
    nid_registry_destroy(&ctx->registry);
    hle_video_out_destroy(&ctx->video_out);
    hle_vfs_destroy(&ctx->vfs);
    hle_vmem_destroy(&ctx->vmem);

#ifdef _WIN32
    if (ctx->tls_slots_valid) {
        TlsFree(ctx->tls_tcb_slot);
        TlsFree(ctx->tls_canary_slot);
        ctx->tls_slots_valid = false;
    }
#endif

    if (g_active_rt == ctx) g_active_rt = NULL;
    atomic_store_explicit(&g_eboot_fps_base, 0ULL, memory_order_release);
    atomic_store_explicit(&g_eboot_fade_base, 0ULL, memory_order_release);
    ctx->initialized = false;
    ctx->modules_prepared = false;
}
