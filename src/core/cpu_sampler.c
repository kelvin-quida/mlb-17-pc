#include "core/cpu_sampler.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CS_MAX_GUEST_MODS 16
#define CS_MAX_THREADS    128
#define CS_MAX_FRAMES     16
#define CS_RIP_CAP        65536u /* power of 2 */
#define CS_STACK_CAP      32768u /* power of 2 */
#define CS_MAX_MODS       512

static CpuSamplerGuestMod g_guest_mods[CS_MAX_GUEST_MODS];
static _Atomic uint32_t g_guest_mod_count = 0;

void cpu_sampler_register_guest_module(const char *name, uint64_t base, uint64_t size) {
    if (!name || !name[0] || base == 0 || size == 0) return;
    uint32_t idx = atomic_fetch_add_explicit(&g_guest_mod_count, 1u, memory_order_acq_rel);
    if (idx >= CS_MAX_GUEST_MODS) return;
    size_t len = strlen(name);
    if (len >= sizeof(g_guest_mods[idx].name)) len = sizeof(g_guest_mods[idx].name) - 1;
    memcpy(g_guest_mods[idx].name, name, len);
    g_guest_mods[idx].name[len] = '\0';
    g_guest_mods[idx].base = base;
    g_guest_mods[idx].size = size;
}

#ifdef _WIN32

#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>

typedef struct CsThreadEntry {
    DWORD tid;
    HANDLE handle;
    bool active;
    bool can_suspend;
    bool has_stack_bounds;
    uint64_t stack_base;
    uint64_t stack_limit;
    uint64_t start_user_100ns;
    uint64_t start_kernel_100ns;
    uint64_t last_user_100ns;
    uint64_t last_kernel_100ns;
    uint64_t start_cycles;
    uint64_t last_cycles;
    uint64_t samples;
    char name[96];
} CsThreadEntry;

typedef struct CsRipSlot {
    uint64_t rip;
    uint32_t tid;
    uint32_t count;
} CsRipSlot;

typedef struct CsStackSlot {
    uint64_t hash;
    uint32_t tid;
    uint32_t count;
    uint32_t frame_count;
    uint32_t pad;
    uint64_t frames[CS_MAX_FRAMES];
} CsStackSlot;

typedef struct CsModInfo {
    char name[96];
    char path[512];
    uint64_t base;
    uint64_t size;
    bool is_guest;
} CsModInfo;

/* Minimal structs for dynamic kernel32 / ntdll lookups (avoids extra link libs). */
typedef struct CsModuleInfoApi {
    LPVOID lpBaseOfDll;
    DWORD SizeOfImage;
    LPVOID EntryPoint;
} CsModuleInfoApi;

typedef struct CsClientId {
    PVOID UniqueProcess;
    PVOID UniqueThread;
} CsClientId;

typedef struct CsThreadBasicInfo {
    LONG ExitStatus;
    PVOID TebBaseAddress;
    CsClientId ClientId;
    ULONG_PTR AffinityMask;
    LONG Priority;
    LONG BasePriority;
} CsThreadBasicInfo;

typedef struct CsProcMemCountersEx {
    DWORD cb;
    DWORD PageFaultCount;
    SIZE_T PeakWorkingSetSize;
    SIZE_T WorkingSetSize;
    SIZE_T QuotaPeakPagedPoolUsage;
    SIZE_T QuotaPagedPoolUsage;
    SIZE_T QuotaPeakNonPagedPoolUsage;
    SIZE_T QuotaNonPagedPoolUsage;
    SIZE_T PagefileUsage;
    SIZE_T PeakPagefileUsage;
    SIZE_T PrivateUsage;
} CsProcMemCountersEx;

/* Minimal PDH types for dynamic pdh.dll lookups (avoids extra link libs). */
typedef HANDLE CsPdhQuery;
typedef HANDLE CsPdhCounter;
typedef struct CsPdhFmtValue {
    DWORD CStatus;
    union {
        LONG longValue;
        double doubleValue;
        LONGLONG largeValue;
        LPCSTR AnsiStringValue;
        LPCWSTR WideStringValue;
    } u;
} CsPdhFmtValue;
typedef struct CsPdhFmtCounterItemA {
    LPSTR szName;
    CsPdhFmtValue FmtValue;
} CsPdhFmtCounterItemA;

typedef HRESULT (WINAPI *FnGetThreadDescription)(HANDLE, PWSTR *);
typedef LONG (NTAPI *FnNtQueryInformationThread)(HANDLE, ULONG, PVOID, ULONG, PULONG);
typedef BOOL (WINAPI *FnK32EnumProcessModules)(HANDLE, HMODULE *, DWORD, LPDWORD);
typedef DWORD (WINAPI *FnK32GetModuleFileNameExA)(HANDLE, HMODULE, LPSTR, DWORD);
typedef BOOL (WINAPI *FnK32GetModuleInformation)(HANDLE, HMODULE, CsModuleInfoApi *, DWORD);
typedef BOOL (WINAPI *FnQueryThreadCycleTime)(HANDLE, PULONG64);
typedef BOOL (WINAPI *FnK32GetProcessMemoryInfo)(HANDLE, CsProcMemCountersEx *, DWORD);
typedef MMRESULT (WINAPI *FnTimeBeginPeriod)(UINT);
typedef MMRESULT (WINAPI *FnTimeEndPeriod)(UINT);
typedef LONG (WINAPI *FnPdhOpenQueryA)(LPCSTR, DWORD_PTR, CsPdhQuery *);
typedef LONG (WINAPI *FnPdhAddEnglishCounterA)(CsPdhQuery, LPCSTR, DWORD_PTR, CsPdhCounter *);
typedef LONG (WINAPI *FnPdhCollectQueryData)(CsPdhQuery);
typedef LONG (WINAPI *FnPdhGetFormattedCounterArrayA)(CsPdhCounter, DWORD, LPDWORD, LPDWORD, CsPdhFmtCounterItemA *);
typedef LONG (WINAPI *FnPdhCloseQuery)(CsPdhQuery);

typedef struct CsGpuPdhStats {
    bool enabled;
    bool has_prev_mem;
    int64_t last_qpc;
    uint64_t samples;
    double eng_3d_sum, eng_3d_max;
    double eng_compute_sum, eng_compute_max;
    double eng_copy_sum, eng_copy_max;
    double eng_video_sum, eng_video_max;
    double ded_vram_sum_mib, ded_vram_max_mib, ded_prev_mib, ded_delta_mib_s_max;
    double shared_vram_sum_mib, shared_vram_max_mib, shared_prev_mib, shared_delta_mib_s_max;
} CsGpuPdhStats;

typedef struct CsHostHeapStats {
    bool valid;
    uint32_t heap_count;
    uint64_t live_blocks;
    uint64_t live_bytes;
    uint64_t overhead_bytes;
    uint64_t committed_bytes;
    uint64_t buckets[6]; /* <=64, <=256, <=1K, <=16K, <=256K, >256K */
    bool truncated;
} CsHostHeapStats;

typedef struct CsState {
    _Atomic bool running;
    _Atomic bool stop_req;
    _Atomic bool dumped;
    HANDLE thread;
    DWORD sampler_tid;
    uint32_t hz;
    char out_dir[640];

    LARGE_INTEGER qpc_freq;
    int64_t start_qpc;
    int64_t end_qpc;

    uint64_t total_ticks;
    uint64_t total_samples;
    uint64_t suspended_fail;

    CsThreadEntry threads[CS_MAX_THREADS];
    size_t thread_count;

    CsRipSlot *rip_table;
    CsStackSlot *stack_table;

    FnGetThreadDescription fn_get_thread_desc;
    FnNtQueryInformationThread fn_nt_query_thread;
    FnK32EnumProcessModules fn_enum_mods;
    FnK32GetModuleFileNameExA fn_get_mod_name;
    FnK32GetModuleInformation fn_get_mod_info;
    FnQueryThreadCycleTime fn_query_thread_cycles;
    FnK32GetProcessMemoryInfo fn_get_proc_mem;
    FnTimeBeginPeriod fn_time_begin_period;
    FnTimeEndPeriod fn_time_end_period;
    HMODULE winmm_mod;
    bool timer_period_set;

    CsProcMemCountersEx start_mem;
    CsProcMemCountersEx end_mem;
    bool has_start_mem;
    bool has_end_mem;

    HMODULE pdh_mod;
    FnPdhOpenQueryA fn_pdh_open;
    FnPdhAddEnglishCounterA fn_pdh_add_en;
    FnPdhCollectQueryData fn_pdh_collect;
    FnPdhGetFormattedCounterArrayA fn_pdh_get_arr;
    FnPdhCloseQuery fn_pdh_close;
    CsPdhQuery pdh_query;
    CsPdhCounter pdh_eng;
    CsPdhCounter pdh_ded;
    CsPdhCounter pdh_shared;
    bool pdh_ok;
    CsGpuPdhStats pdh_stats;
    uint8_t *pdh_buf;
    DWORD pdh_buf_size;
} CsState;

static CsState g_cs;

static uint64_t filetime_to_u64(const FILETIME *ft) {
    return ((uint64_t)ft->dwHighDateTime << 32) | (uint64_t)ft->dwLowDateTime;
}

static uint64_t fnv1a_u64(uint64_t h, uint64_t v) {
    const uint8_t *p = (const uint8_t *)&v;
    for (int i = 0; i < 8; ++i) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void json_write_escaped(FILE *fp, const char *s) {
    fputc('"', fp);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
            unsigned char c = *p;
            if (c == '"' || c == '\\') {
                fputc('\\', fp);
                fputc((int)c, fp);
            } else if (c == '\n') {
                fputs("\\n", fp);
            } else if (c == '\r') {
                fputs("\\r", fp);
            } else if (c == '\t') {
                fputs("\\t", fp);
            } else if (c < 0x20) {
                fprintf(fp, "\\u%04x", (unsigned)c);
            } else {
                fputc((int)c, fp);
            }
        }
    }
    fputc('"', fp);
}

static void resolve_dynamic_apis(void) {
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    HMODULE kbase = GetModuleHandleA("kernelbase.dll");
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");

    if (kbase) {
        g_cs.fn_get_thread_desc = (FnGetThreadDescription)(void *)GetProcAddress(kbase, "GetThreadDescription");
    }
    if (!g_cs.fn_get_thread_desc && k32) {
        g_cs.fn_get_thread_desc = (FnGetThreadDescription)(void *)GetProcAddress(k32, "GetThreadDescription");
    }
    if (ntdll) {
        g_cs.fn_nt_query_thread = (FnNtQueryInformationThread)(void *)GetProcAddress(ntdll, "NtQueryInformationThread");
    }
    if (k32) {
        g_cs.fn_enum_mods = (FnK32EnumProcessModules)(void *)GetProcAddress(k32, "K32EnumProcessModules");
        g_cs.fn_get_mod_name = (FnK32GetModuleFileNameExA)(void *)GetProcAddress(k32, "K32GetModuleFileNameExA");
        g_cs.fn_get_mod_info = (FnK32GetModuleInformation)(void *)GetProcAddress(k32, "K32GetModuleInformation");
        g_cs.fn_query_thread_cycles = (FnQueryThreadCycleTime)(void *)GetProcAddress(k32, "QueryThreadCycleTime");
        g_cs.fn_get_proc_mem = (FnK32GetProcessMemoryInfo)(void *)GetProcAddress(k32, "K32GetProcessMemoryInfo");
    }
    g_cs.winmm_mod = LoadLibraryA("winmm.dll");
    if (g_cs.winmm_mod) {
        g_cs.fn_time_begin_period = (FnTimeBeginPeriod)(void *)GetProcAddress(g_cs.winmm_mod, "timeBeginPeriod");
        g_cs.fn_time_end_period = (FnTimeEndPeriod)(void *)GetProcAddress(g_cs.winmm_mod, "timeEndPeriod");
    }
    g_cs.pdh_mod = LoadLibraryA("pdh.dll");
    if (g_cs.pdh_mod) {
        g_cs.fn_pdh_open = (FnPdhOpenQueryA)(void *)GetProcAddress(g_cs.pdh_mod, "PdhOpenQueryA");
        g_cs.fn_pdh_add_en = (FnPdhAddEnglishCounterA)(void *)GetProcAddress(g_cs.pdh_mod, "PdhAddEnglishCounterA");
        g_cs.fn_pdh_collect = (FnPdhCollectQueryData)(void *)GetProcAddress(g_cs.pdh_mod, "PdhCollectQueryData");
        g_cs.fn_pdh_get_arr = (FnPdhGetFormattedCounterArrayA)(void *)GetProcAddress(g_cs.pdh_mod, "PdhGetFormattedCounterArrayA");
        g_cs.fn_pdh_close = (FnPdhCloseQuery)(void *)GetProcAddress(g_cs.pdh_mod, "PdhCloseQuery");
        if (g_cs.fn_pdh_open && g_cs.fn_pdh_add_en && g_cs.fn_pdh_collect &&
            g_cs.fn_pdh_get_arr && g_cs.fn_pdh_close) {
            DWORD pid = GetCurrentProcessId();
            char c_eng[160], c_ded[160], c_shr[160];
            snprintf(c_eng, sizeof(c_eng), "\\GPU Engine(pid_%lu_*)\\Utilization Percentage", (unsigned long)pid);
            snprintf(c_ded, sizeof(c_ded), "\\GPU Process Memory(pid_%lu_*)\\Dedicated Usage", (unsigned long)pid);
            snprintf(c_shr, sizeof(c_shr), "\\GPU Process Memory(pid_%lu_*)\\Shared Usage", (unsigned long)pid);
            if (g_cs.fn_pdh_open(NULL, 0, &g_cs.pdh_query) == 0) {
                LONG s1 = g_cs.fn_pdh_add_en(g_cs.pdh_query, c_eng, 0, &g_cs.pdh_eng);
                LONG s2 = g_cs.fn_pdh_add_en(g_cs.pdh_query, c_ded, 0, &g_cs.pdh_ded);
                LONG s3 = g_cs.fn_pdh_add_en(g_cs.pdh_query, c_shr, 0, &g_cs.pdh_shared);
                if (s1 == 0 || s2 == 0 || s3 == 0) {
                    (void)g_cs.fn_pdh_collect(g_cs.pdh_query);
                    g_cs.pdh_ok = true;
                    g_cs.pdh_stats.enabled = true;
                    g_cs.pdh_buf_size = 65536u;
                    g_cs.pdh_buf = (uint8_t *)malloc(g_cs.pdh_buf_size);
                } else {
                    g_cs.fn_pdh_close(g_cs.pdh_query);
                    g_cs.pdh_query = NULL;
                }
            }
        }
    }
}

static bool pdh_fetch_array(CsPdhCounter counter, DWORD fmt, DWORD *out_count, CsPdhFmtCounterItemA **out_items) {
    if (!counter || !g_cs.fn_pdh_get_arr || !g_cs.pdh_buf) return false;
    DWORD buf_sz = g_cs.pdh_buf_size;
    DWORD cnt = 0;
    LONG st = g_cs.fn_pdh_get_arr(counter, fmt, &buf_sz, &cnt, (CsPdhFmtCounterItemA *)g_cs.pdh_buf);
    if ((ULONG)st == 0x800007D2UL /* PDH_MORE_DATA */ && buf_sz <= (1024u * 1024u)) {
        uint8_t *nb = (uint8_t *)realloc(g_cs.pdh_buf, buf_sz);
        if (!nb) return false;
        g_cs.pdh_buf = nb;
        g_cs.pdh_buf_size = buf_sz;
        st = g_cs.fn_pdh_get_arr(counter, fmt, &buf_sz, &cnt, (CsPdhFmtCounterItemA *)g_cs.pdh_buf);
    }
    if (st != 0) return false;
    *out_count = cnt;
    *out_items = (CsPdhFmtCounterItemA *)g_cs.pdh_buf;
    return true;
}

static void sample_gpu_pdh(int64_t now_qpc) {
    if (!g_cs.pdh_ok || !g_cs.pdh_query || !g_cs.fn_pdh_collect) return;
    if (g_cs.fn_pdh_collect(g_cs.pdh_query) != 0) return;

    CsGpuPdhStats *ps = &g_cs.pdh_stats;
    double dt_s = 0.0;
    if (ps->has_prev_mem && g_cs.qpc_freq.QuadPart > 0 && now_qpc > ps->last_qpc) {
        dt_s = (double)(now_qpc - ps->last_qpc) / (double)g_cs.qpc_freq.QuadPart;
    }

    double u_3d = 0.0, u_comp = 0.0, u_copy = 0.0, u_vid = 0.0;
    DWORD cnt = 0;
    CsPdhFmtCounterItemA *items = NULL;
    if (pdh_fetch_array(g_cs.pdh_eng, 0x00000200UL /* PDH_FMT_DOUBLE */, &cnt, &items)) {
        for (DWORD i = 0; i < cnt; ++i) {
            if (items[i].FmtValue.CStatus != 0 || !items[i].szName) continue;
            double v = items[i].FmtValue.u.doubleValue;
            if (v < 0.0) v = 0.0;
            if (strstr(items[i].szName, "engtype_3D")) {
                u_3d += v;
            } else if (strstr(items[i].szName, "engtype_Compute")) {
                u_comp += v;
            } else if (strstr(items[i].szName, "engtype_Copy")) {
                u_copy += v;
            } else if (strstr(items[i].szName, "engtype_Video")) {
                u_vid += v;
            }
        }
    }
    if (u_3d > 100.0) u_3d = 100.0;
    if (u_comp > 100.0) u_comp = 100.0;
    if (u_copy > 100.0) u_copy = 100.0;
    if (u_vid > 100.0) u_vid = 100.0;
    ps->eng_3d_sum += u_3d;
    ps->eng_compute_sum += u_comp;
    ps->eng_copy_sum += u_copy;
    ps->eng_video_sum += u_vid;
    if (u_3d > ps->eng_3d_max) ps->eng_3d_max = u_3d;
    if (u_comp > ps->eng_compute_max) ps->eng_compute_max = u_comp;
    if (u_copy > ps->eng_copy_max) ps->eng_copy_max = u_copy;
    if (u_vid > ps->eng_video_max) ps->eng_video_max = u_vid;

    double ded_mib = 0.0, shr_mib = 0.0;
    if (pdh_fetch_array(g_cs.pdh_ded, 0x00000400UL /* PDH_FMT_LARGE */, &cnt, &items)) {
        for (DWORD i = 0; i < cnt; ++i) {
            if (items[i].FmtValue.CStatus == 0 && items[i].FmtValue.u.largeValue > 0) {
                ded_mib += (double)items[i].FmtValue.u.largeValue / (1024.0 * 1024.0);
            }
        }
    }
    if (pdh_fetch_array(g_cs.pdh_shared, 0x00000400UL /* PDH_FMT_LARGE */, &cnt, &items)) {
        for (DWORD i = 0; i < cnt; ++i) {
            if (items[i].FmtValue.CStatus == 0 && items[i].FmtValue.u.largeValue > 0) {
                shr_mib += (double)items[i].FmtValue.u.largeValue / (1024.0 * 1024.0);
            }
        }
    }
    ps->ded_vram_sum_mib += ded_mib;
    ps->shared_vram_sum_mib += shr_mib;
    if (ded_mib > ps->ded_vram_max_mib) ps->ded_vram_max_mib = ded_mib;
    if (shr_mib > ps->shared_vram_max_mib) ps->shared_vram_max_mib = shr_mib;
    if (ps->has_prev_mem && dt_s > 0.05) {
        double dd = (ded_mib - ps->ded_prev_mib) / dt_s;
        double ds = (shr_mib - ps->shared_prev_mib) / dt_s;
        if (dd < 0.0) dd = -dd;
        if (ds < 0.0) ds = -ds;
        if (dd > ps->ded_delta_mib_s_max) ps->ded_delta_mib_s_max = dd;
        if (ds > ps->shared_delta_mib_s_max) ps->shared_delta_mib_s_max = ds;
    }
    ps->ded_prev_mib = ded_mib;
    ps->shared_prev_mib = shr_mib;
    ps->last_qpc = now_qpc;
    ps->has_prev_mem = true;
    ps->samples++;
}

static void collect_host_heap_stats(CsHostHeapStats *out) {
    memset(out, 0, sizeof(*out));
    HANDLE heaps[64];
    DWORD count = GetProcessHeaps(64u, heaps);
    if (count == 0) return;
    if (count > 64u) count = 64u;
    out->valid = true;
    out->heap_count = count;
    const uint64_t max_entries = 2000000ULL;
    uint64_t visited = 0;
    for (DWORD i = 0; i < count && visited < max_entries; ++i) {
        if (!heaps[i]) continue;
        if (!HeapLock(heaps[i])) continue;
        PROCESS_HEAP_ENTRY entry;
        memset(&entry, 0, sizeof(entry));
        while (visited < max_entries && HeapWalk(heaps[i], &entry)) {
            visited++;
            if (entry.wFlags & PROCESS_HEAP_ENTRY_BUSY) {
                uint64_t sz = (uint64_t)entry.cbData;
                out->live_blocks++;
                out->live_bytes += sz;
                out->overhead_bytes += (uint64_t)entry.cbOverhead;
                if (sz <= 64ULL) out->buckets[0]++;
                else if (sz <= 256ULL) out->buckets[1]++;
                else if (sz <= 1024ULL) out->buckets[2]++;
                else if (sz <= 16384ULL) out->buckets[3]++;
                else if (sz <= 262144ULL) out->buckets[4]++;
                else out->buckets[5]++;
            } else if (entry.wFlags & PROCESS_HEAP_REGION) {
                out->committed_bytes += (uint64_t)entry.Region.dwCommittedSize;
            }
        }
        HeapUnlock(heaps[i]);
    }
    if (visited >= max_entries) out->truncated = true;
}

static void update_thread_name(CsThreadEntry *te) {
    if (!g_cs.fn_get_thread_desc || !te->handle) return;
    PWSTR wname = NULL;
    if (SUCCEEDED(g_cs.fn_get_thread_desc(te->handle, &wname)) && wname) {
        if (wname[0] != L'\0') {
            int n = WideCharToMultiByte(CP_UTF8, 0, wname, -1, te->name, (int)sizeof(te->name), NULL, NULL);
            if (n <= 0) te->name[0] = '\0';
            te->name[sizeof(te->name) - 1] = '\0';
        }
        LocalFree(wname);
    }
}

static void update_thread_times(CsThreadEntry *te, bool is_initial) {
    if (!te->handle) return;
    FILETIME ct, et, kt, ut;
    if (GetThreadTimes(te->handle, &ct, &et, &kt, &ut)) {
        uint64_t u = filetime_to_u64(&ut);
        uint64_t k = filetime_to_u64(&kt);
        if (is_initial) {
            te->start_user_100ns = u;
            te->start_kernel_100ns = k;
        }
        te->last_user_100ns = u;
        te->last_kernel_100ns = k;
    }
    if (g_cs.fn_query_thread_cycles) {
        ULONG64 cyc = 0;
        if (g_cs.fn_query_thread_cycles(te->handle, &cyc)) {
            if (is_initial) {
                te->start_cycles = (uint64_t)cyc;
            }
            te->last_cycles = (uint64_t)cyc;
        }
    }
}

static void update_thread_stack_bounds(CsThreadEntry *te) {
    if (te->has_stack_bounds || !g_cs.fn_nt_query_thread || !te->handle) return;
    CsThreadBasicInfo tbi;
    memset(&tbi, 0, sizeof(tbi));
    ULONG ret_len = 0;
    LONG st = g_cs.fn_nt_query_thread(te->handle, 0 /* ThreadBasicInformation */, &tbi, sizeof(tbi), &ret_len);
    if (st == 0 && tbi.TebBaseAddress != NULL) {
        /* Read NT_TIB StackBase ([1]) and StackLimit ([2]) carefully. */
        uint64_t *tib = (uint64_t *)tbi.TebBaseAddress;
        uint64_t sbase = tib[1];
        uint64_t slimit = tib[2];
        if (sbase > slimit && (sbase - slimit) <= (256ULL << 20)) {
            te->stack_base = sbase;
            te->stack_limit = slimit;
            te->has_stack_bounds = true;
        }
    }
}

static CsThreadEntry *find_or_add_thread(DWORD tid) {
    for (size_t i = 0; i < g_cs.thread_count; ++i) {
        if (g_cs.threads[i].tid == tid) {
            return &g_cs.threads[i];
        }
    }
    if (g_cs.thread_count >= CS_MAX_THREADS) {
        return NULL;
    }
    CsThreadEntry *te = &g_cs.threads[g_cs.thread_count++];
    memset(te, 0, sizeof(*te));
    te->tid = tid;
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (h) {
        te->handle = h;
        te->can_suspend = true;
    } else {
        te->handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
        te->can_suspend = false;
    }
    te->active = (te->handle != NULL);
    snprintf(te->name, sizeof(te->name), "T%lu", (unsigned long)tid);
    update_thread_name(te);
    update_thread_times(te, true);
    update_thread_stack_bounds(te);
    return te;
}

static void refresh_threads(void) {
    DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    bool seen[CS_MAX_THREADS];
    memset(seen, 0, sizeof(seen));

    THREADENTRY32 te32;
    te32.dwSize = sizeof(te32);
    if (Thread32First(snap, &te32)) {
        do {
            if (te32.th32OwnerProcessID != pid) continue;
            if (te32.th32ThreadID == g_cs.sampler_tid) continue;
            CsThreadEntry *te = find_or_add_thread(te32.th32ThreadID);
            if (!te) continue;
            size_t idx = (size_t)(te - g_cs.threads);
            if (idx < CS_MAX_THREADS) seen[idx] = true;
            if (!te->active) continue;
            update_thread_name(te);
            update_thread_times(te, false);
            if (!te->has_stack_bounds) update_thread_stack_bounds(te);
        } while (Thread32Next(snap, &te32));
    }
    CloseHandle(snap);

    for (size_t i = 0; i < g_cs.thread_count; ++i) {
        if (!seen[i] && g_cs.threads[i].active) {
            update_thread_times(&g_cs.threads[i], false);
            g_cs.threads[i].active = false;
            g_cs.threads[i].can_suspend = false;
            if (g_cs.threads[i].handle) {
                CloseHandle(g_cs.threads[i].handle);
                g_cs.threads[i].handle = NULL;
            }
        }
    }
}

static void record_rip(uint32_t tid, uint64_t rip) {
    uint64_t h = fnv1a_u64(14695981039346656037ULL, rip);
    h = fnv1a_u64(h, (uint64_t)tid);
    uint32_t mask = CS_RIP_CAP - 1u;
    uint32_t idx = (uint32_t)h & mask;
    for (uint32_t probe = 0; probe < 128u; ++probe) {
        CsRipSlot *s = &g_cs.rip_table[(idx + probe) & mask];
        if (s->count == 0u) {
            s->tid = tid;
            s->rip = rip;
            s->count = 1u;
            return;
        }
        if (s->tid == tid && s->rip == rip) {
            s->count++;
            return;
        }
    }
}

static void record_stack(uint32_t tid, const uint64_t *frames, uint32_t frame_count) {
    if (frame_count == 0u) return;
    uint64_t h = fnv1a_u64(14695981039346656037ULL, (uint64_t)tid);
    for (uint32_t i = 0; i < frame_count; ++i) {
        h = fnv1a_u64(h, frames[i]);
    }
    uint32_t mask = CS_STACK_CAP - 1u;
    uint32_t idx = (uint32_t)h & mask;
    for (uint32_t probe = 0; probe < 64u; ++probe) {
        CsStackSlot *s = &g_cs.stack_table[(idx + probe) & mask];
        if (s->count == 0u) {
            s->hash = h;
            s->tid = tid;
            s->frame_count = frame_count;
            memcpy(s->frames, frames, frame_count * sizeof(uint64_t));
            s->count = 1u;
            return;
        }
        if (s->hash == h && s->tid == tid && s->frame_count == frame_count &&
            memcmp(s->frames, frames, frame_count * sizeof(uint64_t)) == 0) {
            s->count++;
            return;
        }
    }
}

static DWORD WINAPI sampler_thread_proc(LPVOID param) {
    (void)param;
    g_cs.sampler_tid = GetCurrentThreadId();
    if (g_cs.fn_get_thread_desc) {
        /* SetThreadDescription is optional; ignore missing. */
    }
    HMODULE kbase = GetModuleHandleA("kernelbase.dll");
    typedef HRESULT (WINAPI *FnSetThreadDescription)(HANDLE, PCWSTR);
    if (kbase) {
        FnSetThreadDescription fn_set = (FnSetThreadDescription)(void *)GetProcAddress(kbase, "SetThreadDescription");
        if (fn_set) (void)fn_set(GetCurrentThread(), L"mlb17:cpu_sampler");
    }

    QueryPerformanceFrequency(&g_cs.qpc_freq);
    LARGE_INTEGER now_li;
    QueryPerformanceCounter(&now_li);
    g_cs.start_qpc = now_li.QuadPart;

    const double interval_s = 1.0 / (double)g_cs.hz;
    const int64_t interval_ticks = (int64_t)(interval_s * (double)g_cs.qpc_freq.QuadPart);
    const int64_t refresh_ticks = g_cs.qpc_freq.QuadPart / 4; /* 250 ms */
    const int64_t pdh_ticks = g_cs.qpc_freq.QuadPart / 2;     /* 500 ms */

    if (g_cs.fn_get_proc_mem) {
        g_cs.start_mem.cb = (DWORD)sizeof(g_cs.start_mem);
        g_cs.has_start_mem = (g_cs.fn_get_proc_mem(GetCurrentProcess(), &g_cs.start_mem, sizeof(g_cs.start_mem)) != FALSE);
    }

    refresh_threads();
    sample_gpu_pdh(g_cs.start_qpc);
    int64_t next_refresh = g_cs.start_qpc + refresh_ticks;
    int64_t next_pdh = g_cs.start_qpc + pdh_ticks;
    int64_t next_tick = g_cs.start_qpc + interval_ticks;

    while (!atomic_load_explicit(&g_cs.stop_req, memory_order_acquire)) {
        QueryPerformanceCounter(&now_li);
        if (now_li.QuadPart >= next_refresh) {
            refresh_threads();
            next_refresh = now_li.QuadPart + refresh_ticks;
        }
        if (now_li.QuadPart >= next_pdh) {
            sample_gpu_pdh(now_li.QuadPart);
            next_pdh = now_li.QuadPart + pdh_ticks;
        }

        g_cs.total_ticks++;
        for (size_t i = 0; i < g_cs.thread_count; ++i) {
            CsThreadEntry *te = &g_cs.threads[i];
            if (!te->active || !te->can_suspend || !te->handle) continue;

            uint64_t frames[CS_MAX_FRAMES];
            uint32_t frame_count = 0u;
            DWORD tid = te->tid;

            /* CRITICAL: Zero heap allocs, zero locks, zero I/O while target is suspended. */
            DWORD prev_suspend = SuspendThread(te->handle);
            if (prev_suspend == (DWORD)-1) {
                g_cs.suspended_fail++;
                continue;
            }
            CONTEXT ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            BOOL ok = GetThreadContext(te->handle, &ctx);
            if (ok && ctx.Rip != 0) {
                frames[frame_count++] = (uint64_t)ctx.Rip;
                uint64_t rbp = (uint64_t)ctx.Rbp;
                uint64_t sbase = te->stack_base;
                uint64_t slimit = te->stack_limit;
                /* Re-read current StackLimit from rsp when possible: stack grows down so
                 * rbp must be >= ctx.Rsp - 128 and strictly within committed [slimit, sbase-16]. */
                if (te->has_stack_bounds && sbase > 16 && rbp != 0) {
                    uint64_t lower = (uint64_t)ctx.Rsp;
                    if (lower < slimit) lower = slimit;
                    while (frame_count < CS_MAX_FRAMES) {
                        if ((rbp & 7ULL) != 0) break;
                        if (rbp < lower || rbp > sbase - 16ULL) break;
                        const uint64_t *fp_ptr = (const uint64_t *)(uintptr_t)rbp;
                        uint64_t next_rbp = fp_ptr[0];
                        uint64_t ret_addr = fp_ptr[1];
                        if (ret_addr < 0x10000ULL) break;
                        frames[frame_count++] = ret_addr;
                        if (next_rbp <= rbp || (next_rbp - rbp) >= 0x100000ULL) break;
                        lower = rbp + 8ULL;
                        rbp = next_rbp;
                    }
                }
            }
            (void)ResumeThread(te->handle);

            if (frame_count > 0u) {
                te->samples++;
                g_cs.total_samples++;
                record_rip((uint32_t)tid, frames[0]);
                record_stack((uint32_t)tid, frames, frame_count);
            }
        }

        /* Sleep until close to next tick, then short yield/pause. */
        QueryPerformanceCounter(&now_li);
        int64_t rem = next_tick - now_li.QuadPart;
        if (rem > 0) {
            int64_t rem_ms = (rem * 1000LL) / g_cs.qpc_freq.QuadPart;
            if (rem_ms >= 2) {
                Sleep((DWORD)(rem_ms - 1));
            }
            do {
                if (atomic_load_explicit(&g_cs.stop_req, memory_order_acquire)) break;
                QueryPerformanceCounter(&now_li);
                if (next_tick - now_li.QuadPart > 0) SwitchToThread();
            } while (now_li.QuadPart < next_tick);
        } else {
            next_tick = now_li.QuadPart;
        }
        next_tick += interval_ticks;
    }

    QueryPerformanceCounter(&now_li);
    g_cs.end_qpc = now_li.QuadPart;
    sample_gpu_pdh(now_li.QuadPart);
    if (g_cs.fn_get_proc_mem) {
        g_cs.end_mem.cb = (DWORD)sizeof(g_cs.end_mem);
        g_cs.has_end_mem = (g_cs.fn_get_proc_mem(GetCurrentProcess(), &g_cs.end_mem, sizeof(g_cs.end_mem)) != FALSE);
    }
    for (size_t i = 0; i < g_cs.thread_count; ++i) {
        if (g_cs.threads[i].active) {
            update_thread_name(&g_cs.threads[i]);
            update_thread_times(&g_cs.threads[i], false);
        }
    }
    return 0;
}

static const char *base_name_of_path(const char *path) {
    if (!path) return "";
    const char *s1 = strrchr(path, '\\');
    const char *s2 = strrchr(path, '/');
    const char *s = (s1 > s2) ? s1 : s2;
    return s ? (s + 1) : path;
}

static size_t collect_modules(CsModInfo *out, size_t cap) {
    size_t count = 0;
    /* Guest modules first */
    uint32_t gcount = atomic_load_explicit(&g_guest_mod_count, memory_order_acquire);
    if (gcount > CS_MAX_GUEST_MODS) gcount = CS_MAX_GUEST_MODS;
    for (uint32_t i = 0; i < gcount && count < cap; ++i) {
        CsModInfo *m = &out[count++];
        memset(m, 0, sizeof(*m));
        strncpy(m->name, g_guest_mods[i].name, sizeof(m->name) - 1);
        strncpy(m->path, g_guest_mods[i].name, sizeof(m->path) - 1);
        m->base = g_guest_mods[i].base;
        m->size = g_guest_mods[i].size;
        m->is_guest = true;
    }

    if (g_cs.fn_enum_mods && g_cs.fn_get_mod_name && g_cs.fn_get_mod_info) {
        HMODULE mods[CS_MAX_MODS];
        DWORD needed = 0;
        HANDLE proc = GetCurrentProcess();
        if (g_cs.fn_enum_mods(proc, mods, sizeof(mods), &needed)) {
            size_t n = needed / sizeof(HMODULE);
            if (n > CS_MAX_MODS) n = CS_MAX_MODS;
            for (size_t i = 0; i < n && count < cap; ++i) {
                CsModuleInfoApi mi;
                memset(&mi, 0, sizeof(mi));
                if (!g_cs.fn_get_mod_info(proc, mods[i], &mi, sizeof(mi))) continue;
                char path[512];
                path[0] = '\0';
                (void)g_cs.fn_get_mod_name(proc, mods[i], path, (DWORD)sizeof(path));
                CsModInfo *m = &out[count++];
                memset(m, 0, sizeof(*m));
                strncpy(m->path, path, sizeof(m->path) - 1);
                strncpy(m->name, base_name_of_path(path), sizeof(m->name) - 1);
                m->base = (uint64_t)(uintptr_t)mi.lpBaseOfDll;
                m->size = (uint64_t)mi.SizeOfImage;
                m->is_guest = false;
            }
        }
    }
    return count;
}

static const CsModInfo *find_mod_for_addr(const CsModInfo *mods, size_t mod_count, uint64_t addr) {
    for (size_t i = 0; i < mod_count; ++i) {
        if (addr >= mods[i].base && addr < mods[i].base + mods[i].size) {
            return &mods[i];
        }
    }
    return NULL;
}

static const char *find_thread_name(uint32_t tid) {
    for (size_t i = 0; i < g_cs.thread_count; ++i) {
        if (g_cs.threads[i].tid == tid) return g_cs.threads[i].name;
    }
    return "unknown";
}

static int cmp_rip_desc(const void *a, const void *b) {
    const CsRipSlot *ra = *(const CsRipSlot *const *)a;
    const CsRipSlot *rb = *(const CsRipSlot *const *)b;
    if (rb->count != ra->count) return (rb->count > ra->count) ? 1 : -1;
    if (ra->tid != rb->tid) return (ra->tid < rb->tid) ? -1 : 1;
    return (ra->rip < rb->rip) ? -1 : (ra->rip > rb->rip ? 1 : 0);
}

static int cmp_stack_desc(const void *a, const void *b) {
    const CsStackSlot *sa = *(const CsStackSlot *const *)a;
    const CsStackSlot *sb = *(const CsStackSlot *const *)b;
    if (sb->count != sa->count) return (sb->count > sa->count) ? 1 : -1;
    return 0;
}

static void ensure_dir_for_sampler(const char *path) {
    char tmp[640];
    size_t len = strlen(path);
    if (len == 0 || len >= sizeof(tmp)) return;
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '\\' || *p == '/') {
            char c = *p;
            *p = '\0';
            (void)CreateDirectoryA(tmp, NULL);
            *p = c;
        }
    }
    (void)CreateDirectoryA(tmp, NULL);
}

bool cpu_sampler_start(uint32_t hz, const char *output_dir) {
    if (hz == 0) return false;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&g_cs.running, &expected, true)) {
        return true;
    }
    if (hz < 10u) hz = 10u;
    if (hz > 2000u) hz = 2000u;

    /* Preserve already-registered guest modules (stored in global array). */
    memset(&g_cs, 0, sizeof(g_cs));
    atomic_store(&g_cs.running, true);
    atomic_store(&g_cs.stop_req, false);
    atomic_store(&g_cs.dumped, false);
    g_cs.hz = hz;
    strncpy(g_cs.out_dir, (output_dir && output_dir[0]) ? output_dir : ".", sizeof(g_cs.out_dir) - 1);
    ensure_dir_for_sampler(g_cs.out_dir);

    g_cs.rip_table = (CsRipSlot *)calloc(CS_RIP_CAP, sizeof(CsRipSlot));
    g_cs.stack_table = (CsStackSlot *)calloc(CS_STACK_CAP, sizeof(CsStackSlot));
    if (!g_cs.rip_table || !g_cs.stack_table) {
        free(g_cs.rip_table);
        free(g_cs.stack_table);
        g_cs.rip_table = NULL;
        g_cs.stack_table = NULL;
        atomic_store(&g_cs.running, false);
        return false;
    }

    resolve_dynamic_apis();
    if (g_cs.fn_time_begin_period) {
        g_cs.timer_period_set = (g_cs.fn_time_begin_period(1u) == 0);
    }

    g_cs.thread = CreateThread(NULL, 1024u * 1024u, sampler_thread_proc, NULL, 0, NULL);
    if (!g_cs.thread) {
        if (g_cs.timer_period_set && g_cs.fn_time_end_period) {
            (void)g_cs.fn_time_end_period(1u);
        }
        free(g_cs.rip_table);
        free(g_cs.stack_table);
        g_cs.rip_table = NULL;
        g_cs.stack_table = NULL;
        atomic_store(&g_cs.running, false);
        return false;
    }
    (void)SetThreadPriority(g_cs.thread, THREAD_PRIORITY_HIGHEST);
    return true;
}

bool cpu_sampler_is_running(void) {
    return atomic_load_explicit(&g_cs.running, memory_order_acquire);
}

void cpu_sampler_stop_and_dump(void) {
    if (!atomic_load_explicit(&g_cs.running, memory_order_acquire)) return;
    bool already = false;
    if (!atomic_compare_exchange_strong(&g_cs.dumped, &already, true)) {
        return;
    }

    atomic_store_explicit(&g_cs.stop_req, true, memory_order_release);
    if (g_cs.thread) {
        (void)WaitForSingleObject(g_cs.thread, 1000u);
        CloseHandle(g_cs.thread);
        g_cs.thread = NULL;
    }
    if (g_cs.timer_period_set && g_cs.fn_time_end_period) {
        (void)g_cs.fn_time_end_period(1u);
        g_cs.timer_period_set = false;
    }

    ensure_dir_for_sampler(g_cs.out_dir);

    CsModInfo *mods = (CsModInfo *)calloc(CS_MAX_MODS + CS_MAX_GUEST_MODS, sizeof(CsModInfo));
    size_t mod_count = mods ? collect_modules(mods, CS_MAX_MODS + CS_MAX_GUEST_MODS) : 0;

    /* Collect & sort RIP samples */
    CsRipSlot **rips = (CsRipSlot **)malloc(CS_RIP_CAP * sizeof(CsRipSlot *));
    size_t rip_count = 0;
    if (rips && g_cs.rip_table) {
        for (uint32_t i = 0; i < CS_RIP_CAP; ++i) {
            if (g_cs.rip_table[i].count > 0u) rips[rip_count++] = &g_cs.rip_table[i];
        }
        qsort(rips, rip_count, sizeof(CsRipSlot *), cmp_rip_desc);
    }

    /* Collect & sort stack samples */
    CsStackSlot **stacks = (CsStackSlot **)malloc(CS_STACK_CAP * sizeof(CsStackSlot *));
    size_t stack_count = 0;
    if (stacks && g_cs.stack_table) {
        for (uint32_t i = 0; i < CS_STACK_CAP; ++i) {
            if (g_cs.stack_table[i].count > 0u) stacks[stack_count++] = &g_cs.stack_table[i];
        }
        qsort(stacks, stack_count, sizeof(CsStackSlot *), cmp_stack_desc);
    }

    double elapsed_ms = 0.0;
    if (g_cs.qpc_freq.QuadPart > 0 && g_cs.end_qpc > g_cs.start_qpc) {
        elapsed_ms = (double)(g_cs.end_qpc - g_cs.start_qpc) * 1000.0 / (double)g_cs.qpc_freq.QuadPart;
    }

    CsHostHeapStats heap_stats;
    collect_host_heap_stats(&heap_stats);

    char json_path[700];
    snprintf(json_path, sizeof(json_path), "%s/cpu_samples.json", g_cs.out_dir);
    FILE *jfp = fopen(json_path, "wb");
    if (jfp) {
        fprintf(jfp, "{\n");
        fprintf(jfp, "  \"elapsed_ms\": %.3f,\n", elapsed_ms);
        fprintf(jfp, "  \"sample_hz\": %u,\n", g_cs.hz);
        fprintf(jfp, "  \"total_ticks\": %llu,\n", (unsigned long long)g_cs.total_ticks);
        fprintf(jfp, "  \"total_samples\": %llu,\n", (unsigned long long)g_cs.total_samples);
        fprintf(jfp, "  \"suspend_failures\": %llu,\n", (unsigned long long)g_cs.suspended_fail);
        fprintf(jfp, "  \"unique_rips\": %zu,\n", rip_count);
        fprintf(jfp, "  \"unique_stacks\": %zu,\n", stack_count);

        fprintf(jfp, "  \"modules\": [\n");
        for (size_t i = 0; i < mod_count; ++i) {
            fprintf(jfp, "    {\"name\": ");
            json_write_escaped(jfp, mods[i].name);
            fprintf(jfp, ", \"path\": ");
            json_write_escaped(jfp, mods[i].path);
            fprintf(jfp, ", \"base\": \"0x%llx\", \"size\": %llu, \"is_guest\": %s}%s\n",
                    (unsigned long long)mods[i].base,
                    (unsigned long long)mods[i].size,
                    mods[i].is_guest ? "true" : "false",
                    (i + 1 < mod_count) ? "," : "");
        }
        fprintf(jfp, "  ],\n");

        fprintf(jfp, "  \"threads\": [\n");
        for (size_t i = 0; i < g_cs.thread_count; ++i) {
            const CsThreadEntry *te = &g_cs.threads[i];
            double user_ms = (te->last_user_100ns >= te->start_user_100ns)
                ? (double)(te->last_user_100ns - te->start_user_100ns) / 10000.0 : 0.0;
            double kern_ms = (te->last_kernel_100ns >= te->start_kernel_100ns)
                ? (double)(te->last_kernel_100ns - te->start_kernel_100ns) / 10000.0 : 0.0;
            uint64_t cycles = (te->last_cycles >= te->start_cycles)
                ? (te->last_cycles - te->start_cycles) : 0ULL;
            double cpu_ms = user_ms + kern_ms;
            double eff_ghz = (cpu_ms > 0.0 && cycles > 0ULL) ? ((double)cycles / (cpu_ms * 1e6)) : 0.0;
            fprintf(jfp, "    {\"tid\": %lu, \"name\": ", (unsigned long)te->tid);
            json_write_escaped(jfp, te->name);
            fprintf(jfp, ", \"user_ms\": %.3f, \"kernel_ms\": %.3f, \"cycles\": %llu, \"effective_ghz\": %.3f, \"samples\": %llu}%s\n",
                    user_ms, kern_ms, (unsigned long long)cycles, eff_ghz, (unsigned long long)te->samples,
                    (i + 1 < g_cs.thread_count) ? "," : "");
        }
        fprintf(jfp, "  ],\n");

        if (g_cs.has_end_mem) {
            uint64_t pf_delta = (g_cs.has_start_mem && g_cs.end_mem.PageFaultCount >= g_cs.start_mem.PageFaultCount)
                ? (uint64_t)(g_cs.end_mem.PageFaultCount - g_cs.start_mem.PageFaultCount)
                : (uint64_t)g_cs.end_mem.PageFaultCount;
            fprintf(jfp, "  \"process_memory\": {\"page_faults_delta\": %llu, \"working_set_mib\": %.2f, \"peak_working_set_mib\": %.2f, \"private_bytes_mib\": %.2f, \"pagefile_peak_mib\": %.2f},\n",
                    (unsigned long long)pf_delta,
                    (double)g_cs.end_mem.WorkingSetSize / (1024.0 * 1024.0),
                    (double)g_cs.end_mem.PeakWorkingSetSize / (1024.0 * 1024.0),
                    (double)g_cs.end_mem.PrivateUsage / (1024.0 * 1024.0),
                    (double)g_cs.end_mem.PeakPagefileUsage / (1024.0 * 1024.0));
        }

        if (heap_stats.valid) {
            fprintf(jfp, "  \"host_heap\": {\"heap_count\": %u, \"live_blocks\": %llu, \"live_bytes\": %llu, \"overhead_bytes\": %llu, \"committed_bytes\": %llu, \"truncated\": %s, \"buckets\": {\"le64\": %llu, \"le256\": %llu, \"le1k\": %llu, \"le16k\": %llu, \"le256k\": %llu, \"gt256k\": %llu}},\n",
                    heap_stats.heap_count,
                    (unsigned long long)heap_stats.live_blocks,
                    (unsigned long long)heap_stats.live_bytes,
                    (unsigned long long)heap_stats.overhead_bytes,
                    (unsigned long long)heap_stats.committed_bytes,
                    heap_stats.truncated ? "true" : "false",
                    (unsigned long long)heap_stats.buckets[0],
                    (unsigned long long)heap_stats.buckets[1],
                    (unsigned long long)heap_stats.buckets[2],
                    (unsigned long long)heap_stats.buckets[3],
                    (unsigned long long)heap_stats.buckets[4],
                    (unsigned long long)heap_stats.buckets[5]);
        }

        if (g_cs.pdh_stats.enabled && g_cs.pdh_stats.samples > 0) {
            const CsGpuPdhStats *ps = &g_cs.pdh_stats;
            double n = (double)ps->samples;
            fprintf(jfp, "  \"gpu_pdh_telemetry\": {\"samples\": %llu, \"eng_3d_avg_pct\": %.2f, \"eng_3d_max_pct\": %.2f, \"eng_compute_avg_pct\": %.2f, \"eng_compute_max_pct\": %.2f, \"eng_copy_avg_pct\": %.2f, \"eng_copy_max_pct\": %.2f, \"eng_video_avg_pct\": %.2f, \"eng_video_max_pct\": %.2f, \"ded_vram_avg_mib\": %.2f, \"ded_vram_max_mib\": %.2f, \"shared_vram_avg_mib\": %.2f, \"shared_vram_max_mib\": %.2f, \"ded_delta_mib_s_max\": %.2f, \"shared_delta_mib_s_max\": %.2f},\n",
                    (unsigned long long)ps->samples,
                    ps->eng_3d_sum / n, ps->eng_3d_max,
                    ps->eng_compute_sum / n, ps->eng_compute_max,
                    ps->eng_copy_sum / n, ps->eng_copy_max,
                    ps->eng_video_sum / n, ps->eng_video_max,
                    ps->ded_vram_sum_mib / n, ps->ded_vram_max_mib,
                    ps->shared_vram_sum_mib / n, ps->shared_vram_max_mib,
                    ps->ded_delta_mib_s_max, ps->shared_delta_mib_s_max);
        }

        size_t rip_emit = (rip_count < 8192u) ? rip_count : 8192u;
        fprintf(jfp, "  \"rip_samples\": [\n");
        for (size_t i = 0; i < rip_emit; ++i) {
            fprintf(jfp, "    {\"tid\": %u, \"rip\": \"0x%llx\", \"count\": %u}%s\n",
                    rips[i]->tid, (unsigned long long)rips[i]->rip, rips[i]->count,
                    (i + 1 < rip_emit) ? "," : "");
        }
        fprintf(jfp, "  ],\n");

        size_t stack_emit = (stack_count < 4096u) ? stack_count : 4096u;
        fprintf(jfp, "  \"stack_samples\": [\n");
        for (size_t i = 0; i < stack_emit; ++i) {
            const CsStackSlot *st = stacks[i];
            fprintf(jfp, "    {\"tid\": %u, \"count\": %u, \"frames\": [", st->tid, st->count);
            for (uint32_t f = 0; f < st->frame_count; ++f) {
                fprintf(jfp, "\"0x%llx\"%s", (unsigned long long)st->frames[f],
                        (f + 1 < st->frame_count) ? "," : "");
            }
            fprintf(jfp, "]}%s\n", (i + 1 < stack_emit) ? "," : "");
        }
        fprintf(jfp, "  ]\n");
        fprintf(jfp, "}\n");
        fclose(jfp);
    }

    char folded_path[700];
    snprintf(folded_path, sizeof(folded_path), "%s/cpu_stacks.folded", g_cs.out_dir);
    FILE *ffp = fopen(folded_path, "wb");
    if (ffp) {
        size_t stack_emit = (stack_count < 4096u) ? stack_count : 4096u;
        for (size_t i = 0; i < stack_emit; ++i) {
            const CsStackSlot *st = stacks[i];
            const char *tname = find_thread_name(st->tid);
            fprintf(ffp, "%s", tname);
            for (int f = (int)st->frame_count - 1; f >= 0; --f) {
                uint64_t addr = st->frames[f];
                const CsModInfo *m = mods ? find_mod_for_addr(mods, mod_count, addr) : NULL;
                if (m) {
                    fprintf(ffp, ";%s+0x%llx", m->name, (unsigned long long)(addr - m->base));
                } else {
                    fprintf(ffp, ";0x%llx", (unsigned long long)addr);
                }
            }
            fprintf(ffp, " %u\n", st->count);
        }
        fclose(ffp);
    }

    for (size_t i = 0; i < g_cs.thread_count; ++i) {
        if (g_cs.threads[i].handle) {
            CloseHandle(g_cs.threads[i].handle);
            g_cs.threads[i].handle = NULL;
        }
    }
    free(mods);
    free(rips);
    free(stacks);
    free(g_cs.rip_table);
    free(g_cs.stack_table);
    free(g_cs.pdh_buf);
    g_cs.rip_table = NULL;
    g_cs.stack_table = NULL;
    g_cs.pdh_buf = NULL;
    if (g_cs.pdh_query && g_cs.fn_pdh_close) {
        g_cs.fn_pdh_close(g_cs.pdh_query);
        g_cs.pdh_query = NULL;
    }
    if (g_cs.pdh_mod) {
        FreeLibrary(g_cs.pdh_mod);
        g_cs.pdh_mod = NULL;
    }
    atomic_store_explicit(&g_cs.running, false, memory_order_release);
}

#else /* POSIX stub */

bool cpu_sampler_start(uint32_t hz, const char *output_dir) {
    (void)hz;
    (void)output_dir;
    return false;
}

bool cpu_sampler_is_running(void) {
    return false;
}

void cpu_sampler_stop_and_dump(void) {
}

#endif
