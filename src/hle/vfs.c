#include "hle/vfs.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#define vfs_open_raw   _open
#define vfs_close_raw  _close
#define vfs_read_raw   _read
#define vfs_write_raw  _write
#define vfs_lseek_raw  _lseeki64
#define vfs_stat_raw   _stat64
#define vfs_fstat_raw  _fstat64
#define vfs_mkdir_raw(p) _mkdir(p)
#define vfs_unlink_raw _unlink
typedef struct __stat64 host_stat_t;
#else
#include <dirent.h>
#include <unistd.h>
#define vfs_open_raw   open
#define vfs_close_raw  close
#define vfs_read_raw   read
#define vfs_write_raw  write
#define vfs_lseek_raw  lseek
#define vfs_stat_raw   stat
#define vfs_fstat_raw  fstat
#define vfs_mkdir_raw(p) mkdir((p), 0755)
#define vfs_unlink_raw unlink
typedef struct stat host_stat_t;
#endif

struct VfsDirListing {
    char *names;
    size_t *offsets;
    uint8_t *types;
    size_t count;
};

static bool vfs_audio_diag_enabled(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *e = getenv("MLB17_AUDIO_DIAG");
        v = (e && e[0] != '\0' && e[0] != '0') ? 1 : 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v != 0;
}

static bool vfs_str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; ++p) {
        size_t i = 0u;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) return true;
    }
    return false;
}

static bool vfs_is_audio_path(const char *p) {
    if (!p) return false;
    return vfs_str_contains_ci(p, "SNDPS4") ||
           vfs_str_contains_ci(p, "CROWD") ||
           vfs_str_contains_ci(p, "PXP") ||
           vfs_str_contains_ci(p, ".SKX") ||
           vfs_str_contains_ci(p, ".BNK") ||
           vfs_str_contains_ci(p, ".BUS") ||
           vfs_str_contains_ci(p, ".KEY") ||
           vfs_str_contains_ci(p, ".TBL");
}

static _Atomic int g_vfs_diag_lock = 0;
static bool g_vfs_diag_pxp_gt2g = false;
static bool g_vfs_diag_pxp_short = false;
static char g_vfs_diag_crowd_seen[16][128];
static size_t g_vfs_diag_crowd_count = 0u;
static char g_vfs_diag_crowd_short[16][128];
static size_t g_vfs_diag_crowd_short_count = 0u;

static void vfs_audio_diag_note_io(const char *op, const char *gpath,
                                   uint64_t req_size, int64_t offset, int64_t res, int err) {
    if (!vfs_audio_diag_enabled() || !vfs_is_audio_path(gpath)) return;
    if (res < 0) {
        LOG_WARN_MSG(LOG_CAT_VFS, "AUDIO_DIAG %s_err(%s req=%llu off=%lld) -> %lld errno=%d",
                     op, gpath, (unsigned long long)req_size, (long long)offset, (long long)res, err);
        return;
    }
    bool is_pxp_skx = vfs_str_contains_ci(gpath, "PXP.SKX");
    bool is_crowd = vfs_str_contains_ci(gpath, "CROWD") &&
                    (vfs_str_contains_ci(gpath, ".SKX") || vfs_str_contains_ci(gpath, ".BNK"));
    if (!is_pxp_skx && !is_crowd) return;

    bool is_short = (res == 0) || ((uint64_t)res < req_size);
    bool log_pxp_gt2g = false;
    bool log_pxp_short = false;
    bool log_crowd_first = false;
    bool log_crowd_short = false;

    while (atomic_exchange_explicit(&g_vfs_diag_lock, 1, memory_order_acquire) != 0) {
        plat_thread_yield();
    }
    if (is_pxp_skx && offset >= 0x80000000LL && !g_vfs_diag_pxp_gt2g) {
        g_vfs_diag_pxp_gt2g = true;
        log_pxp_gt2g = true;
    }
    if (is_pxp_skx && is_short && !g_vfs_diag_pxp_short) {
        g_vfs_diag_pxp_short = true;
        log_pxp_short = true;
    }
    if (is_crowd) {
        bool found = false;
        for (size_t i = 0u; i < g_vfs_diag_crowd_count; ++i) {
            if (strcmp(g_vfs_diag_crowd_seen[i], gpath) == 0) { found = true; break; }
        }
        if (!found && g_vfs_diag_crowd_count < 16u) {
            strncpy(g_vfs_diag_crowd_seen[g_vfs_diag_crowd_count], gpath, 127u);
            g_vfs_diag_crowd_seen[g_vfs_diag_crowd_count][127u] = '\0';
            g_vfs_diag_crowd_count++;
            log_crowd_first = true;
        }
        if (is_short) {
            bool sfound = false;
            for (size_t i = 0u; i < g_vfs_diag_crowd_short_count; ++i) {
                if (strcmp(g_vfs_diag_crowd_short[i], gpath) == 0) { sfound = true; break; }
            }
            if (!sfound && g_vfs_diag_crowd_short_count < 16u) {
                strncpy(g_vfs_diag_crowd_short[g_vfs_diag_crowd_short_count], gpath, 127u);
                g_vfs_diag_crowd_short[g_vfs_diag_crowd_short_count][127u] = '\0';
                g_vfs_diag_crowd_short_count++;
                log_crowd_short = true;
            }
        }
    }
    atomic_store_explicit(&g_vfs_diag_lock, 0, memory_order_release);

    if (log_pxp_gt2g) {
        LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG %s PXP.SKX >2GiB ok off=0x%llx req=%llu got=%lld",
                     op, (unsigned long long)offset, (unsigned long long)req_size, (long long)res);
    }
    if (log_pxp_short) {
        LOG_WARN_MSG(LOG_CAT_VFS, "AUDIO_DIAG %s PXP.SKX short/eof off=0x%llx req=%llu got=%lld",
                     op, (unsigned long long)offset, (unsigned long long)req_size, (long long)res);
    }
    if (log_crowd_first) {
        LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG %s crowd_first(%s off=0x%llx req=%llu got=%lld)",
                     op, gpath, (unsigned long long)offset, (unsigned long long)req_size, (long long)res);
    }
    if (log_crowd_short) {
        LOG_WARN_MSG(LOG_CAT_VFS, "AUDIO_DIAG %s crowd_short(%s off=0x%llx req=%llu got=%lld)",
                     op, gpath, (unsigned long long)offset, (unsigned long long)req_size, (long long)res);
    }
}

static void vfs_free_listing(VfsDirListing *l) {
    if (!l) return;
    free(l->names);
    free(l->offsets);
    free(l->types);
    free(l);
}

static bool vfs_listing_push(VfsDirListing *l, size_t *cap_entries,
                             size_t *bytes_used, size_t *cap_names,
                             const char *name, uint8_t dtype) {
    size_t n = strlen(name) + 1u;
    if (l->count == *cap_entries) {
        size_t new_cap = (*cap_entries > 0u) ? (*cap_entries * 2u) : 64u;
        size_t *no = (size_t *)realloc(l->offsets, new_cap * sizeof(size_t));
        if (!no) return false;
        l->offsets = no;
        uint8_t *nt = (uint8_t *)realloc(l->types, new_cap);
        if (!nt) return false;
        l->types = nt;
        *cap_entries = new_cap;
    }
    if (*bytes_used + n > *cap_names) {
        size_t new_bytes = (*bytes_used + n) * 2u;
        char *nn = (char *)realloc(l->names, new_bytes);
        if (!nn) return false;
        l->names = nn;
        *cap_names = new_bytes;
    }
    memcpy(l->names + *bytes_used, name, n);
    l->offsets[l->count] = *bytes_used;
    l->types[l->count] = dtype;
    l->count++;
    *bytes_used += n;
    return true;
}

static VfsDirListing *vfs_list_directory(const char *host_path) {
    VfsDirListing *l = (VfsDirListing *)calloc(1, sizeof(*l));
    if (!l) return NULL;
    size_t cap_entries = 0u, bytes_used = 0u, cap_names = 0u;

#ifdef _WIN32
    char pattern[1024];
    size_t plen = strlen(host_path);
    if (plen == 0u || plen + 3u >= sizeof(pattern)) {
        vfs_free_listing(l);
        return NULL;
    }
    memcpy(pattern, host_path, plen + 1u);
    if (pattern[plen - 1u] != '\\' && pattern[plen - 1u] != '/') {
        pattern[plen++] = '\\';
    }
    pattern[plen++] = '*';
    pattern[plen] = '\0';

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND) {
            (void)vfs_listing_push(l, &cap_entries, &bytes_used, &cap_names, ".", ORBIS_DT_DIR);
            (void)vfs_listing_push(l, &cap_entries, &bytes_used, &cap_names, "..", ORBIS_DT_DIR);
            return l;
        }
        vfs_free_listing(l);
        return NULL;
    }
    bool saw_dot = false, saw_dotdot = false;
    do {
        if (strcmp(fd.cFileName, ".") == 0) saw_dot = true;
        else if (strcmp(fd.cFileName, "..") == 0) saw_dotdot = true;
        uint8_t dtype = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                            ? (uint8_t)ORBIS_DT_DIR
                            : (uint8_t)ORBIS_DT_REG;
        if (!vfs_listing_push(l, &cap_entries, &bytes_used, &cap_names, fd.cFileName, dtype)) {
            FindClose(h);
            vfs_free_listing(l);
            return NULL;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    if (!saw_dot) {
        (void)vfs_listing_push(l, &cap_entries, &bytes_used, &cap_names, ".", ORBIS_DT_DIR);
    }
    if (!saw_dotdot) {
        (void)vfs_listing_push(l, &cap_entries, &bytes_used, &cap_names, "..", ORBIS_DT_DIR);
    }
    return l;
#else
    DIR *d = opendir(host_path);
    if (!d) {
        vfs_free_listing(l);
        return NULL;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        uint8_t dtype = ORBIS_DT_UNKNOWN;
        if (e->d_type == DT_DIR) dtype = ORBIS_DT_DIR;
        else if (e->d_type == DT_REG) dtype = ORBIS_DT_REG;
        else {
            char child[1024];
            snprintf(child, sizeof(child), "%s/%s", host_path, e->d_name);
            host_stat_t st;
            if (vfs_stat_raw(child, &st) == 0) {
                if (st.st_mode & S_IFDIR) dtype = ORBIS_DT_DIR;
                else if (st.st_mode & S_IFREG) dtype = ORBIS_DT_REG;
            }
        }
        if (!vfs_listing_push(l, &cap_entries, &bytes_used, &cap_names, e->d_name, dtype)) {
            closedir(d);
            vfs_free_listing(l);
            return NULL;
        }
    }
    closedir(d);
    return l;
#endif
}

int32_t hle_vfs_init(VfsContext *vfs) {
    if (!vfs) return ORBIS_KERNEL_ERROR_EINVAL;
    memset(vfs, 0, sizeof(*vfs));
    if (!plat_mutex_init(&vfs->lock)) return ORBIS_KERNEL_ERROR_ENOMEM;
    for (size_t i = 0; i < VFS_MAX_FDS; ++i) vfs->fds[i].host_fd = -1;
    vfs->initialized = true;
    return ORBIS_OK;
}

void hle_vfs_destroy(VfsContext *vfs) {
    if (!vfs || !vfs->initialized) return;
    plat_mutex_lock(&vfs->lock);
    for (size_t i = 0; i < VFS_MAX_FDS; ++i) {
        if (vfs->fds[i].active) {
            if (vfs->fds[i].is_dir) {
                vfs_free_listing(vfs->fds[i].dir);
                vfs->fds[i].dir = NULL;
                vfs->fds[i].is_dir = false;
                vfs->fds[i].dir_pos = 0u;
            } else if (vfs->fds[i].host_fd >= 0) {
                vfs_close_raw(vfs->fds[i].host_fd);
            }
            vfs->fds[i].active = false;
            vfs->fds[i].host_fd = -1;
        }
    }
    plat_mutex_unlock(&vfs->lock);
    plat_mutex_destroy(&vfs->lock);
    memset(vfs, 0, sizeof(*vfs));
}

int32_t hle_vfs_mount(VfsContext *vfs, const char *guest_prefix,
                      const char *host_root, bool read_only) {
    if (!vfs || !vfs->initialized || !guest_prefix || !host_root ||
        guest_prefix[0] != '/' || !*host_root) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    plat_mutex_lock(&vfs->lock);
    int free_idx = -1;
    for (size_t i = 0; i < VFS_MAX_MOUNTS; ++i) {
        if (vfs->mounts[i].active && strcmp(vfs->mounts[i].guest_prefix, guest_prefix) == 0) {
            strncpy(vfs->mounts[i].host_root, host_root, sizeof(vfs->mounts[i].host_root) - 1);
            vfs->mounts[i].read_only = read_only;
            plat_mutex_unlock(&vfs->lock);
            return ORBIS_OK;
        }
        if (!vfs->mounts[i].active && free_idx < 0) free_idx = (int)i;
    }
    if (free_idx < 0) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    VfsMount *m = &vfs->mounts[free_idx];
    memset(m, 0, sizeof(*m));
    strncpy(m->guest_prefix, guest_prefix, sizeof(m->guest_prefix) - 1);
    strncpy(m->host_root, host_root, sizeof(m->host_root) - 1);
    m->read_only = read_only;
    m->active = true;
    plat_mutex_unlock(&vfs->lock);
    return ORBIS_OK;
}

int32_t hle_vfs_unmount(VfsContext *vfs, const char *guest_prefix) {
    if (!vfs || !vfs->initialized || !guest_prefix) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&vfs->lock);
    for (size_t i = 0; i < VFS_MAX_MOUNTS; ++i) {
        if (vfs->mounts[i].active && strcmp(vfs->mounts[i].guest_prefix, guest_prefix) == 0) {
            memset(&vfs->mounts[i], 0, sizeof(vfs->mounts[i]));
            plat_mutex_unlock(&vfs->lock);
            return ORBIS_OK;
        }
    }
    plat_mutex_unlock(&vfs->lock);
    return ORBIS_KERNEL_ERROR_ENOENT;
}

/* Rejects ".." segments that would escape the mount root */
static bool normalize_relative(const char *rel, char *out, size_t out_cap) {
    char segs[64][128];
    int depth = 0;
    const char *p = rel;

    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.') {
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (depth == 0) return false; /* Escapes mount root! */
            depth--;
            continue;
        }
        if (depth >= 64 || len >= 128) return false;
        memcpy(segs[depth], start, len);
        segs[depth][len] = '\0';
        depth++;
    }

    size_t pos = 0;
    out[0] = '\0';
    for (int i = 0; i < depth; ++i) {
        size_t slen = strlen(segs[i]);
        if (pos + slen + 2 >= out_cap) return false;
        if (pos > 0) out[pos++] = '/';
        memcpy(out + pos, segs[i], slen);
        pos += slen;
        out[pos] = '\0';
    }
    return true;
}

int32_t hle_vfs_translate(const VfsContext *vfs, const char *guest_path,
                          char *out_host, size_t out_cap, bool *out_read_only) {
    if (!vfs || !vfs->initialized || !guest_path || !out_host || out_cap == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    const VfsMount *best = NULL;
    size_t best_len = 0;

    for (size_t i = 0; i < VFS_MAX_MOUNTS; ++i) {
        const VfsMount *m = &vfs->mounts[i];
        if (!m->active) continue;
        size_t plen = strlen(m->guest_prefix);
        if (strncmp(guest_path, m->guest_prefix, plen) == 0 &&
            (guest_path[plen] == '\0' || guest_path[plen] == '/' || guest_path[plen] == '\\')) {
            if (plen > best_len) {
                best = m;
                best_len = plen;
            }
        }
    }
    if (!best) return ORBIS_KERNEL_ERROR_ENOENT;

    char clean_rel[512];
    if (!normalize_relative(guest_path + best_len, clean_rel, sizeof(clean_rel))) {
        return ORBIS_KERNEL_ERROR_EACCES;
    }

    int written;
    if (clean_rel[0]) {
        written = snprintf(out_host, out_cap, "%s/%s", best->host_root, clean_rel);
    } else {
        written = snprintf(out_host, out_cap, "%s", best->host_root);
    }
    if (written < 0 || (size_t)written >= out_cap) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    if (out_read_only) *out_read_only = best->read_only;
    return ORBIS_OK;
}

int32_t hle_vfs_open(VfsContext *vfs, const char *guest_path, int32_t flags, int32_t mode) {
    (void)mode;
    if (!vfs || !vfs->initialized || !guest_path) return ORBIS_KERNEL_ERROR_EINVAL;
    char host_path[512];
    bool ro = false;
    int32_t rc = hle_vfs_translate(vfs, guest_path, host_path, sizeof(host_path), &ro);
    if (rc != ORBIS_OK) return rc;

    int acc = flags & 3;
    bool wants_write_no_creat = (acc == ORBIS_O_WRONLY || acc == ORBIS_O_RDWR ||
                                 (flags & ORBIS_O_TRUNC) || (flags & ORBIS_O_APPEND));
    if (ro && wants_write_no_creat) return ORBIS_KERNEL_ERROR_EROFS;

    host_stat_t st;
    int stat_rc = vfs_stat_raw(host_path, &st);
    int stat_err = (stat_rc != 0) ? errno : 0;

    /* FreeBSD semantics: O_CREAT on a read-only mount opens an existing file read-only. */
    if (ro && (flags & ORBIS_O_CREAT)) {
        if (stat_rc != 0) return ORBIS_KERNEL_ERROR_EROFS;
        flags &= ~ORBIS_O_CREAT;
    }

    if (stat_rc == 0 && (st.st_mode & S_IFDIR) != 0) {
        if (acc != ORBIS_O_RDONLY) {
            diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, true, false);
            if (vfs_audio_diag_enabled() && vfs_is_audio_path(guest_path)) {
                LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG open(%s) -> %d", guest_path, ORBIS_KERNEL_ERROR_EISDIR);
            }
            return ORBIS_KERNEL_ERROR_EISDIR;
        }
        VfsDirListing *dir = vfs_list_directory(host_path);
        if (!dir) {
            diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, true, false);
            if (vfs_audio_diag_enabled() && vfs_is_audio_path(guest_path)) {
                LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG open(%s) -> %d", guest_path, ORBIS_KERNEL_ERROR_EACCES);
            }
            return ORBIS_KERNEL_ERROR_EACCES;
        }
        plat_mutex_lock(&vfs->lock);
        for (int32_t i = 3; i < (int32_t)VFS_MAX_FDS; ++i) {
            if (!vfs->fds[i].active) {
                vfs->fds[i].active = true;
                vfs->fds[i].host_fd = -1;
                vfs->fds[i].read_only = ro;
                vfs->fds[i].is_dir = true;
                vfs->fds[i].dir = dir;
                vfs->fds[i].dir_pos = 0u;
                strncpy(vfs->fds[i].guest_path, guest_path, sizeof(vfs->fds[i].guest_path) - 1);
                vfs->fds[i].guest_path[sizeof(vfs->fds[i].guest_path) - 1] = '\0';
                vfs->stats.opens++;
                plat_mutex_unlock(&vfs->lock);
                diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, false, false);
                if (vfs_audio_diag_enabled() && vfs_is_audio_path(guest_path)) {
                    LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG open(%s) -> %d", guest_path, i);
                }
                return i;
            }
        }
        plat_mutex_unlock(&vfs->lock);
        vfs_free_listing(dir);
        return ORBIS_KERNEL_ERROR_EMFILE;
    }

    if (flags & ORBIS_O_DIRECTORY) {
        diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, true, false);
        int32_t drc = (stat_rc != 0) ? orbis_kernel_err_from_host(stat_err ? stat_err : ENOENT)
                                     : ORBIS_KERNEL_ERROR_ENOTDIR;
        if (vfs_audio_diag_enabled() && vfs_is_audio_path(guest_path)) {
            LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG open(%s) -> %d", guest_path, drc);
        }
        return drc;
    }

    int hflags = 0;
#ifdef _WIN32
    hflags |= _O_BINARY;
#endif
    if (acc == ORBIS_O_WRONLY) hflags |= O_WRONLY;
    else if (acc == ORBIS_O_RDWR) hflags |= O_RDWR;
    else hflags |= O_RDONLY;
    if (flags & ORBIS_O_CREAT)  hflags |= O_CREAT;
    if (flags & ORBIS_O_TRUNC)  hflags |= O_TRUNC;
    if (flags & ORBIS_O_APPEND) hflags |= O_APPEND;
    if (flags & ORBIS_O_EXCL)   hflags |= O_EXCL;

    int hfd = vfs_open_raw(host_path, hflags, 0644);
    if (hfd < 0) {
        int32_t orc = orbis_kernel_err_from_host(errno);
        diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, true, false);
        if (vfs_audio_diag_enabled() && vfs_is_audio_path(guest_path)) {
            LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG open(%s) -> %d", guest_path, orc);
        }
        return orc;
    }

    plat_mutex_lock(&vfs->lock);
    for (int32_t i = 3; i < (int32_t)VFS_MAX_FDS; ++i) {
        if (!vfs->fds[i].active) {
            vfs->fds[i].active = true;
            vfs->fds[i].host_fd = hfd;
            vfs->fds[i].read_only = ro;
            vfs->fds[i].is_dir = false;
            vfs->fds[i].dir = NULL;
            vfs->fds[i].dir_pos = 0u;
            strncpy(vfs->fds[i].guest_path, guest_path, sizeof(vfs->fds[i].guest_path) - 1);
            vfs->fds[i].guest_path[sizeof(vfs->fds[i].guest_path) - 1] = '\0';
            vfs->stats.opens++;
            plat_mutex_unlock(&vfs->lock);
            diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, false, false);
            if (vfs_audio_diag_enabled() && vfs_is_audio_path(guest_path)) {
                LOG_INFO_MSG(LOG_CAT_VFS, "AUDIO_DIAG open(%s) -> %d", guest_path, i);
            }
            return i;
        }
    }
    plat_mutex_unlock(&vfs->lock);
    vfs_close_raw(hfd);
    return ORBIS_KERNEL_ERROR_EMFILE;
}

int32_t hle_vfs_close(VfsContext *vfs, int32_t fd) {
    if (!vfs || !vfs->initialized || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    plat_mutex_lock(&vfs->lock);
    if (!vfs->fds[fd].active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    bool is_dir = vfs->fds[fd].is_dir;
    VfsDirListing *dir = vfs->fds[fd].dir;
    int hfd = vfs->fds[fd].host_fd;
    vfs->fds[fd].active = false;
    vfs->fds[fd].host_fd = -1;
    vfs->fds[fd].is_dir = false;
    vfs->fds[fd].dir = NULL;
    vfs->fds[fd].dir_pos = 0u;
    plat_mutex_unlock(&vfs->lock);
    if (is_dir) {
        vfs_free_listing(dir);
    } else if (vfs_close_raw(hfd) != 0) {
        return orbis_kernel_err_from_host(errno);
    }
    plat_mutex_lock(&vfs->lock);
    vfs->stats.closes++;
    plat_mutex_unlock(&vfs->lock);
    return ORBIS_OK;
}

int64_t hle_vfs_read(VfsContext *vfs, int32_t fd, void *buf, uint64_t size) {
    if (!vfs || !vfs->initialized || !buf || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    plat_mutex_lock(&vfs->lock);
    if (!vfs->fds[fd].active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (vfs->fds[fd].is_dir) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EISDIR;
    }
    int hfd = vfs->fds[fd].host_fd;
    char gpath[128];
    strncpy(gpath, vfs->fds[fd].guest_path, sizeof(gpath) - 1);
    gpath[sizeof(gpath) - 1] = '\0';
    plat_mutex_unlock(&vfs->lock);
    uint64_t dt0 = diag_is_enabled() ? plat_time_ns() : 0u;
    int n = vfs_read_raw(hfd, buf, (unsigned int)size);
    uint64_t io_ns = dt0 ? (plat_time_ns() - dt0) : 0u;
    if (n < 0) {
        int err = errno;
        plat_mutex_lock(&vfs->lock);
        vfs->stats.read_errors++;
        plat_mutex_unlock(&vfs->lock);
        diag_io_record_vfs(DIAG_VFS_READ, gpath, 0u, io_ns, true, false);
        vfs_audio_diag_note_io("read", gpath, size, 0, -1, err);
        LOG_WARN_MSG(LOG_CAT_VFS,
                     "hle_vfs_read(fd=%d buf=%p size=%llu) failed: errno=%d",
                     fd, buf, (unsigned long long)size, err);
        return orbis_kernel_err_from_host(err);
    }
    plat_mutex_lock(&vfs->lock);
    vfs->stats.reads++;
    vfs->stats.read_bytes += (uint64_t)n;
    plat_mutex_unlock(&vfs->lock);
    diag_io_record_vfs(DIAG_VFS_READ, gpath, (uint64_t)n, io_ns, false, false);
    vfs_audio_diag_note_io("read", gpath, size, 0, (int64_t)n, 0);
    return (int64_t)n;
}

int64_t hle_vfs_pread(VfsContext *vfs, int32_t fd, void *buf, uint64_t size, int64_t offset) {
    if (!vfs || !vfs->initialized || !buf || offset < 0 || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    plat_mutex_lock(&vfs->lock);
    if (!vfs->fds[fd].active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (vfs->fds[fd].is_dir) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EISDIR;
    }
    int hfd = vfs->fds[fd].host_fd;
    char gpath[128];
    strncpy(gpath, vfs->fds[fd].guest_path, sizeof(gpath) - 1);
    gpath[sizeof(gpath) - 1] = '\0';
    uint64_t dt0 = diag_is_enabled() ? plat_time_ns() : 0u;
    int64_t saved = (int64_t)vfs_lseek_raw(hfd, 0, SEEK_CUR);
    int64_t res = -1;
    int err = 0;
    if (vfs_lseek_raw(hfd, offset, SEEK_SET) >= 0) {
        res = (int64_t)vfs_read_raw(hfd, buf, (unsigned int)size);
        if (res < 0) err = errno;
    } else {
        err = errno;
    }
    if (saved >= 0) (void)vfs_lseek_raw(hfd, saved, SEEK_SET);
    if (res >= 0) {
        vfs->stats.preads++;
        vfs->stats.pread_bytes += (uint64_t)res;
    } else {
        vfs->stats.pread_errors++;
    }
    plat_mutex_unlock(&vfs->lock);
    uint64_t io_ns = dt0 ? (plat_time_ns() - dt0) : 0u;
    diag_io_record_vfs(DIAG_VFS_PREAD, gpath, res >= 0 ? (uint64_t)res : 0u, io_ns, res < 0, false);
    vfs_audio_diag_note_io("pread", gpath, size, offset, res, err);
    if (res < 0) {
        LOG_WARN_MSG(LOG_CAT_VFS,
                     "hle_vfs_pread(fd=%d buf=%p size=%llu off=%lld) failed: errno=%d",
                     fd, buf, (unsigned long long)size, (long long)offset, err);
        return orbis_kernel_err_from_host(err);
    }
    return res;
}

int64_t hle_vfs_write(VfsContext *vfs, int32_t fd, const void *buf, uint64_t size) {
    if (!vfs || !vfs->initialized || !buf || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    plat_mutex_lock(&vfs->lock);
    if (!vfs->fds[fd].active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (vfs->fds[fd].is_dir) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (vfs->fds[fd].read_only) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EROFS;
    }
    int hfd = vfs->fds[fd].host_fd;
    plat_mutex_unlock(&vfs->lock);
    int n = vfs_write_raw(hfd, buf, (unsigned int)size);
    if (n < 0) return orbis_kernel_err_from_host(errno);
    plat_mutex_lock(&vfs->lock);
    vfs->stats.writes++;
    vfs->stats.write_bytes += (uint64_t)n;
    plat_mutex_unlock(&vfs->lock);
    return (int64_t)n;
}

int64_t hle_vfs_lseek(VfsContext *vfs, int32_t fd, int64_t offset, int32_t whence) {
    if (!vfs || !vfs->initialized || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    int hw;
    switch (whence) {
    case ORBIS_SEEK_SET: hw = SEEK_SET; break;
    case ORBIS_SEEK_CUR: hw = SEEK_CUR; break;
    case ORBIS_SEEK_END: hw = SEEK_END; break;
    default: return ORBIS_KERNEL_ERROR_EINVAL;
    }
    plat_mutex_lock(&vfs->lock);
    if (!vfs->fds[fd].active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (vfs->fds[fd].is_dir) {
        if (whence == ORBIS_SEEK_SET && offset >= 0) {
            vfs->fds[fd].dir_pos = (size_t)offset;
            plat_mutex_unlock(&vfs->lock);
            return offset;
        }
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    int hfd = vfs->fds[fd].host_fd;
    plat_mutex_unlock(&vfs->lock);
    int64_t pos = (int64_t)vfs_lseek_raw(hfd, offset, hw);
    if (pos < 0) return orbis_kernel_err_from_host(errno);
    return pos;
}

int32_t hle_vfs_stat(VfsContext *vfs, const char *guest_path, VfsStat *out) {
    if (!vfs || !vfs->initialized || !guest_path || !out) return ORBIS_KERNEL_ERROR_EINVAL;
    char host_path[512];
    int32_t rc = hle_vfs_translate(vfs, guest_path, host_path, sizeof(host_path), NULL);
    if (rc != ORBIS_OK) return rc;
    host_stat_t st;
    if (vfs_stat_raw(host_path, &st) != 0) return orbis_kernel_err_from_host(errno);
    out->size = (uint64_t)st.st_size;
    out->mode = (uint32_t)st.st_mode;
    out->mtime_sec = (int64_t)st.st_mtime;
    out->is_dir = (st.st_mode & S_IFDIR) != 0;
    plat_mutex_lock(&vfs->lock);
    vfs->stats.stats++;
    plat_mutex_unlock(&vfs->lock);
    return ORBIS_OK;
}

int32_t hle_vfs_fstat(VfsContext *vfs, int32_t fd, VfsStat *out) {
    if (!vfs || !vfs->initialized || !out || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    plat_mutex_lock(&vfs->lock);
    if (!vfs->fds[fd].active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    bool is_dir = vfs->fds[fd].is_dir;
    char gpath[512];
    if (is_dir) {
        strncpy(gpath, vfs->fds[fd].guest_path, sizeof(gpath) - 1);
        gpath[sizeof(gpath) - 1] = '\0';
    }
    int hfd = vfs->fds[fd].host_fd;
    plat_mutex_unlock(&vfs->lock);

    host_stat_t st;
    if (is_dir) {
        char host_path[512];
        int32_t rc = hle_vfs_translate(vfs, gpath, host_path, sizeof(host_path), NULL);
        if (rc != ORBIS_OK) return rc;
        if (vfs_stat_raw(host_path, &st) != 0) return orbis_kernel_err_from_host(errno);
    } else {
        if (vfs_fstat_raw(hfd, &st) != 0) return orbis_kernel_err_from_host(errno);
    }
    out->size = (uint64_t)st.st_size;
    out->mode = (uint32_t)st.st_mode;
    out->mtime_sec = (int64_t)st.st_mtime;
    out->is_dir = (st.st_mode & S_IFDIR) != 0;
    plat_mutex_lock(&vfs->lock);
    vfs->stats.fstats++;
    plat_mutex_unlock(&vfs->lock);
    return ORBIS_OK;
}

int32_t hle_vfs_getdirentries(VfsContext *vfs, int32_t fd, char *buf, uint64_t size, int64_t *basep) {
    if (!vfs || !vfs->initialized || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (!buf) return ORBIS_KERNEL_ERROR_EFAULT;
    plat_mutex_lock(&vfs->lock);
    VfsFdEntry *e = &vfs->fds[fd];
    if (!e->active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (!e->is_dir || !e->dir) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (basep) *basep = (int64_t)e->dir_pos;
    uint64_t written = 0u;
    while (e->dir_pos < e->dir->count) {
        const char *name = e->dir->names + e->dir->offsets[e->dir_pos];
        size_t n = strlen(name);
        if (n > 255u) n = 255u;
        uint16_t reclen = (uint16_t)((8u + n + 1u + 7u) & ~(size_t)7u);
        if (written + reclen > size) {
            if (written == 0u) {
                plat_mutex_unlock(&vfs->lock);
                return ORBIS_KERNEL_ERROR_EINVAL;
            }
            break;
        }
        char *p = buf + written;
        memset(p, 0, reclen);
        uint32_t d_fileno = (uint32_t)(e->dir_pos + 1u);
        memcpy(p + 0, &d_fileno, 4u);
        memcpy(p + 4, &reclen, 2u);
        p[6] = (char)e->dir->types[e->dir_pos];
        p[7] = (char)n;
        memcpy(p + 8, name, n);
        written += reclen;
        e->dir_pos++;
    }
    plat_mutex_unlock(&vfs->lock);
    return (int32_t)written;
}

int32_t hle_vfs_ftruncate(VfsContext *vfs, int32_t fd, int64_t length) {
    if (!vfs || !vfs->initialized || fd < 3 || fd >= (int32_t)VFS_MAX_FDS) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (length < 0) return ORBIS_KERNEL_ERROR_EINVAL;
    plat_mutex_lock(&vfs->lock);
    if (!vfs->fds[fd].active) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (vfs->fds[fd].is_dir) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EISDIR;
    }
    if (vfs->fds[fd].read_only) {
        plat_mutex_unlock(&vfs->lock);
        return ORBIS_KERNEL_ERROR_EROFS;
    }
    int hfd = vfs->fds[fd].host_fd;
    plat_mutex_unlock(&vfs->lock);
#ifdef _WIN32
    errno_t err = _chsize_s(hfd, length);
    return (err == 0) ? ORBIS_OK : orbis_kernel_err_from_host((int)err);
#else
    return (ftruncate(hfd, (off_t)length) == 0) ? ORBIS_OK : orbis_kernel_err_from_host(errno);
#endif
}

int32_t hle_vfs_truncate(VfsContext *vfs, const char *guest_path, int64_t length) {
    if (!vfs || !vfs->initialized || !guest_path || length < 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    char host_path[512];
    bool ro = false;
    int32_t rc = hle_vfs_translate(vfs, guest_path, host_path, sizeof(host_path), &ro);
    if (rc != ORBIS_OK) return rc;
    if (ro) return ORBIS_KERNEL_ERROR_EROFS;
    host_stat_t st;
    if (vfs_stat_raw(host_path, &st) != 0) return orbis_kernel_err_from_host(errno);
    if ((st.st_mode & S_IFDIR) != 0) return ORBIS_KERNEL_ERROR_EISDIR;
    int hflags = O_RDWR;
#ifdef _WIN32
    hflags |= _O_BINARY;
#endif
    int hfd = vfs_open_raw(host_path, hflags, 0);
    if (hfd < 0) return orbis_kernel_err_from_host(errno);
#ifdef _WIN32
    errno_t err = _chsize_s(hfd, length);
    int32_t res = (err == 0) ? ORBIS_OK : orbis_kernel_err_from_host((int)err);
#else
    int32_t res = (ftruncate(hfd, (off_t)length) == 0) ? ORBIS_OK : orbis_kernel_err_from_host(errno);
#endif
    vfs_close_raw(hfd);
    return res;
}

int32_t hle_vfs_mkdir(VfsContext *vfs, const char *guest_path) {
    if (!vfs || !vfs->initialized || !guest_path) return ORBIS_KERNEL_ERROR_EINVAL;
    char host_path[512];
    bool ro = false;
    int32_t rc = hle_vfs_translate(vfs, guest_path, host_path, sizeof(host_path), &ro);
    if (rc != ORBIS_OK) return rc;
    if (ro) return ORBIS_KERNEL_ERROR_EROFS;
    if (vfs_mkdir_raw(host_path) != 0) return orbis_kernel_err_from_host(errno);
    return ORBIS_OK;
}

int32_t hle_vfs_unlink(VfsContext *vfs, const char *guest_path) {
    if (!vfs || !vfs->initialized || !guest_path) return ORBIS_KERNEL_ERROR_EINVAL;
    char host_path[512];
    bool ro = false;
    int32_t rc = hle_vfs_translate(vfs, guest_path, host_path, sizeof(host_path), &ro);
    if (rc != ORBIS_OK) return rc;
    if (ro) return ORBIS_KERNEL_ERROR_EROFS;
    if (vfs_unlink_raw(host_path) != 0) return orbis_kernel_err_from_host(errno);
    return ORBIS_OK;
}

int32_t hle_vfs_rename(VfsContext *vfs, const char *old_guest, const char *new_guest) {
    if (!vfs || !vfs->initialized || !old_guest || !new_guest) return ORBIS_KERNEL_ERROR_EINVAL;
    char old_host[512], new_host[512];
    bool ro1 = false, ro2 = false;
    int32_t rc = hle_vfs_translate(vfs, old_guest, old_host, sizeof(old_host), &ro1);
    if (rc != ORBIS_OK) return rc;
    rc = hle_vfs_translate(vfs, new_guest, new_host, sizeof(new_host), &ro2);
    if (rc != ORBIS_OK) return rc;
    if (ro1 || ro2) return ORBIS_KERNEL_ERROR_EROFS;
#ifdef _WIN32
    /* POSIX rename replaces an existing target; the Windows CRT's fails. */
    if (!MoveFileExA(old_host, new_host, MOVEFILE_REPLACE_EXISTING)) {
        DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return ORBIS_KERNEL_ERROR_ENOENT;
        if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) return ORBIS_KERNEL_ERROR_EACCES;
        if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS) return ORBIS_KERNEL_ERROR_EEXIST;
        if (err == ERROR_DIR_NOT_EMPTY) return ORBIS_KERNEL_ERROR_ENOTEMPTY;
        return ORBIS_KERNEL_ERROR_EIO;
    }
    return ORBIS_OK;
#else
    if (rename(old_host, new_host) != 0) return orbis_kernel_err_from_host(errno);
    return ORBIS_OK;
#endif
}
