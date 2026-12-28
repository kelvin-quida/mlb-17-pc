#ifndef MLB17_HLE_VFS_H
#define MLB17_HLE_VFS_H

#include "core/platform.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PS4/FreeBSD open flags subset */
#define ORBIS_O_RDONLY    0x0000
#define ORBIS_O_WRONLY    0x0001
#define ORBIS_O_RDWR      0x0002
#define ORBIS_O_APPEND    0x0008
#define ORBIS_O_CREAT     0x0200
#define ORBIS_O_TRUNC     0x0400
#define ORBIS_O_EXCL      0x0800
#define ORBIS_O_DIRECTORY 0x20000

#define ORBIS_DT_UNKNOWN  0u
#define ORBIS_DT_DIR      4u
#define ORBIS_DT_REG      8u

#define ORBIS_SEEK_SET 0
#define ORBIS_SEEK_CUR 1
#define ORBIS_SEEK_END 2

#define VFS_MAX_MOUNTS 16u
#define VFS_MAX_FDS    512u

typedef struct VfsMount {
    char guest_prefix[64];
    char host_root[512];
    bool read_only;
    bool active;
} VfsMount;

typedef struct VfsDirListing VfsDirListing;

typedef struct VfsFdEntry {
    int host_fd;
    char guest_path[512];
    bool read_only;
    bool active;
    bool is_dir;
    VfsDirListing *dir;
    size_t dir_pos;
} VfsFdEntry;

typedef struct VfsStat {
    uint64_t size;
    uint32_t mode;
    int64_t mtime_sec;
    bool is_dir;
} VfsStat;

typedef struct VfsStats {
    uint64_t opens;
    uint64_t closes;
    uint64_t reads;
    uint64_t read_bytes;
    uint64_t read_errors;
    uint64_t preads;
    uint64_t pread_bytes;
    uint64_t pread_errors;
    uint64_t writes;
    uint64_t write_bytes;
    uint64_t stats;
    uint64_t fstats;
} VfsStats;

typedef struct VfsContext {
    PlatMutex lock;
    VfsMount mounts[VFS_MAX_MOUNTS];
    VfsFdEntry fds[VFS_MAX_FDS];
    VfsStats stats;
    bool initialized;
} VfsContext;

int32_t hle_vfs_init(VfsContext *vfs);
void hle_vfs_destroy(VfsContext *vfs);

int32_t hle_vfs_mount(VfsContext *vfs, const char *guest_prefix,
                      const char *host_root, bool read_only);
int32_t hle_vfs_unmount(VfsContext *vfs, const char *guest_prefix);

/* Translates a guest path (e.g. "/app0/DATA/x") to host path, rejecting traversal. */
int32_t hle_vfs_translate(const VfsContext *vfs, const char *guest_path,
                          char *out_host, size_t out_cap, bool *out_read_only);

/* File operations: open returns fd >= 3 or negative Orbis error code */
int32_t hle_vfs_open(VfsContext *vfs, const char *guest_path, int32_t flags, int32_t mode);
int32_t hle_vfs_close(VfsContext *vfs, int32_t fd);
int64_t hle_vfs_read(VfsContext *vfs, int32_t fd, void *buf, uint64_t size);
int64_t hle_vfs_pread(VfsContext *vfs, int32_t fd, void *buf, uint64_t size, int64_t offset);
int64_t hle_vfs_write(VfsContext *vfs, int32_t fd, const void *buf, uint64_t size);
int64_t hle_vfs_lseek(VfsContext *vfs, int32_t fd, int64_t offset, int32_t whence);
int32_t hle_vfs_stat(VfsContext *vfs, const char *guest_path, VfsStat *out);
int32_t hle_vfs_fstat(VfsContext *vfs, int32_t fd, VfsStat *out);
int32_t hle_vfs_getdirentries(VfsContext *vfs, int32_t fd, char *buf, uint64_t size, int64_t *basep);
int32_t hle_vfs_ftruncate(VfsContext *vfs, int32_t fd, int64_t length);
int32_t hle_vfs_truncate(VfsContext *vfs, const char *guest_path, int64_t length);
int32_t hle_vfs_mkdir(VfsContext *vfs, const char *guest_path);
int32_t hle_vfs_unlink(VfsContext *vfs, const char *guest_path);
int32_t hle_vfs_rename(VfsContext *vfs, const char *old_guest, const char *new_guest);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_VFS_H */
