#include "core/log.h"
#include "core/orbis_error.h"
#include "hle/vfs.h"
#include "test_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#define test_mkdir(p) _mkdir(p)
#define test_rmdir(p) _rmdir(p)
#else
#include <sys/stat.h>
#include <unistd.h>
#define test_mkdir(p) mkdir((p), 0755)
#define test_rmdir(p) rmdir(p)
#endif

int main(void) {
    log_init(LOG_INFO, false);

    const char *root_rw = "test_vfs_tmp_rw";
    const char *root_ro = "test_vfs_tmp_ro";
    (void)test_mkdir(root_rw);
    (void)test_mkdir(root_ro);

    VfsContext vfs;
    TEST_CHECK(hle_vfs_init(&vfs) == ORBIS_OK);
    TEST_CHECK(hle_vfs_mount(&vfs, "/savedata0", root_rw, false) == ORBIS_OK);
    TEST_CHECK(hle_vfs_mount(&vfs, "/app0", root_ro, true) == ORBIS_OK);

    /* Path traversal MUST be rejected */
    char out[512];
    TEST_CHECK(hle_vfs_translate(&vfs, "/app0/../../etc/passwd", out, sizeof(out), NULL)
               == ORBIS_KERNEL_ERROR_EACCES);

    /* Write on read-only mount MUST fail with EROFS */
    TEST_CHECK(hle_vfs_open(&vfs, "/app0/illegal.txt", ORBIS_O_WRONLY | ORBIS_O_CREAT, 0644)
               == ORBIS_KERNEL_ERROR_EROFS);

    /* Write, seek, read, pread, stat, fstat, rename, unlink on writable mount */
    int32_t fd = hle_vfs_open(&vfs, "/savedata0/test.dat",
                              ORBIS_O_RDWR | ORBIS_O_CREAT | ORBIS_O_TRUNC, 0644);
    TEST_CHECK(fd >= 3);

    const char *msg = "MLB17_VFS_TEST_OK";
    size_t len = strlen(msg);
    TEST_CHECK(hle_vfs_write(&vfs, fd, msg, len) == (int64_t)len);
    TEST_CHECK(hle_vfs_lseek(&vfs, fd, 0, ORBIS_SEEK_SET) == 0);

    char rbuf[64];
    memset(rbuf, 0, sizeof(rbuf));
    TEST_CHECK(hle_vfs_read(&vfs, fd, rbuf, len) == (int64_t)len);
    TEST_CHECK(strcmp(rbuf, msg) == 0);

    memset(rbuf, 0, sizeof(rbuf));
    TEST_CHECK(hle_vfs_pread(&vfs, fd, rbuf, 5, 6) == 5);
    TEST_CHECK(strcmp(rbuf, "VFS_T") == 0);

    VfsStat st;
    TEST_CHECK(hle_vfs_fstat(&vfs, fd, &st) == ORBIS_OK);
    TEST_CHECK(st.size == len && !st.is_dir);
    TEST_CHECK(hle_vfs_close(&vfs, fd) == ORBIS_OK);

    TEST_CHECK(hle_vfs_rename(&vfs, "/savedata0/test.dat", "/savedata0/test2.dat") == ORBIS_OK);
    TEST_CHECK(hle_vfs_stat(&vfs, "/savedata0/test2.dat", &st) == ORBIS_OK);
    TEST_CHECK(st.size == len);
    TEST_CHECK(hle_vfs_unlink(&vfs, "/savedata0/test2.dat") == ORBIS_OK);
    TEST_CHECK(hle_vfs_stat(&vfs, "/savedata0/test2.dat", &st) == ORBIS_KERNEL_ERROR_ENOENT);

    hle_vfs_destroy(&vfs);
    (void)test_rmdir(root_rw);
    (void)test_rmdir(root_ro);

    LOG_INFO_MSG(LOG_CAT_VFS, "test_vfs PASSED");
    return 0;
}
