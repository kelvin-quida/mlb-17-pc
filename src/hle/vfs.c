#include "hle/vfs.h"
#include "core/diag.h"
#include "core/log.h"
#include "core/orbis_error.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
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
        if (vfs->fds[i].active && vfs->fds[i].host_fd >= 0) {
            vfs_close_raw(vfs->fds[i].host_fd);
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
    bool wants_write = (acc == ORBIS_O_WRONLY || acc == ORBIS_O_RDWR ||
                        (flags & ORBIS_O_CREAT) || (flags & ORBIS_O_TRUNC));
    if (ro && wants_write) return ORBIS_KERNEL_ERROR_EROFS;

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

    int hfd = vfs_open_raw(host_path, hflags, 0644);
    if (hfd < 0) {
        diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, true, false);
        return orbis_kernel_err_from_host(errno);
    }

    plat_mutex_lock(&vfs->lock);
    for (int32_t i = 3; i < (int32_t)VFS_MAX_FDS; ++i) {
        if (!vfs->fds[i].active) {
            vfs->fds[i].active = true;
            vfs->fds[i].host_fd = hfd;
            vfs->fds[i].read_only = ro;
            strncpy(vfs->fds[i].guest_path, guest_path, sizeof(vfs->fds[i].guest_path) - 1);
            vfs->stats.opens++;
            plat_mutex_unlock(&vfs->lock);
            diag_io_record_vfs(DIAG_VFS_OPEN, guest_path, 0u, 0u, false, false);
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
    int hfd = vfs->fds[fd].host_fd;
    vfs->fds[fd].active = false;
    vfs->fds[fd].host_fd = -1;
    plat_mutex_unlock(&vfs->lock);
    if (vfs_close_raw(hfd) != 0) return orbis_kernel_err_from_host(errno);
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
    int hfd = vfs->fds[fd].host_fd;
    plat_mutex_unlock(&vfs->lock);
    host_stat_t st;
    if (vfs_fstat_raw(hfd, &st) != 0) return orbis_kernel_err_from_host(errno);
    out->size = (uint64_t)st.st_size;
    out->mode = (uint32_t)st.st_mode;
    out->mtime_sec = (int64_t)st.st_mtime;
    out->is_dir = (st.st_mode & S_IFDIR) != 0;
    plat_mutex_lock(&vfs->lock);
    vfs->stats.fstats++;
    plat_mutex_unlock(&vfs->lock);
    return ORBIS_OK;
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
    if (rename(old_host, new_host) != 0) return orbis_kernel_err_from_host(errno);
    return ORBIS_OK;
}
