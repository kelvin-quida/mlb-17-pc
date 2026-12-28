#include "core/log.h"
#include "core/orbis_error.h"
#include "core/platform.h"
#include "hle/libkernel_ext.h"
#include "hle/vfs.h"
#include "hle/vmem.h"
#include "loader/nid.h"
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

    /* Verify VFS telemetry counters so far */
    TEST_CHECK(vfs.stats.opens == 1u);
    TEST_CHECK(vfs.stats.writes == 1u && vfs.stats.write_bytes == len);
    TEST_CHECK(vfs.stats.reads == 1u && vfs.stats.read_bytes == len);
    TEST_CHECK(vfs.stats.preads == 1u && vfs.stats.pread_bytes == 5u);
    TEST_CHECK(vfs.stats.fstats == 1u);
    TEST_CHECK(vfs.stats.stats == 0u);
    TEST_CHECK(vfs.stats.closes == 0u);

    /* Verify sceKernelStat & sceKernelFstat populate FreeBSD/PS4 OrbisKernelStat */
    NidRegistry reg;
    TEST_CHECK(nid_registry_init(&reg, 512));
    TEST_CHECK(hle_register_kernel_ext_symbols(&reg) > 0);
    hle_kernel_attach(NULL, NULL, &vfs);

    char stat_nid[12], fstat_nid[12];
    nid_from_name("sceKernelStat", stat_nid);
    nid_from_name("sceKernelFstat", fstat_nid);
    typedef PS4_ABI int32_t (*FnStat)(const char *, OrbisKernelStat *);
    typedef PS4_ABI int32_t (*FnFstat)(int32_t, OrbisKernelStat *);
    FnStat fn_stat = (FnStat)(uintptr_t)nid_registry_resolve(&reg, "libkernel", "libkernel", stat_nid, NULL);
    FnFstat fn_fstat = (FnFstat)(uintptr_t)nid_registry_resolve(&reg, "libkernel", "libkernel", fstat_nid, NULL);
    TEST_CHECK(fn_stat != NULL && fn_fstat != NULL);

    OrbisKernelStat kst;
    memset(&kst, 0xAA, sizeof(kst));
    TEST_CHECK(fn_fstat(fd, &kst) == ORBIS_OK);
    TEST_CHECK(kst.st_mode == (uint16_t)(0x8000u | 0644u));
    TEST_CHECK(kst.st_nlink >= 1u);
    TEST_CHECK(kst.st_size == (int64_t)len);
    TEST_CHECK(kst.st_blocks == (int64_t)((len + 511ULL) / 512ULL));
    TEST_CHECK(kst.st_blksize == 4096u);
    TEST_CHECK(kst.st_mtim.tv_sec > 0);

    memset(&kst, 0xAA, sizeof(kst));
    TEST_CHECK(fn_stat("/savedata0/test.dat", &kst) == ORBIS_OK);
    TEST_CHECK(kst.st_mode == (uint16_t)(0x8000u | 0644u));
    TEST_CHECK(kst.st_nlink >= 1u);
    TEST_CHECK(kst.st_size == (int64_t)len);
    TEST_CHECK(kst.st_blocks == (int64_t)((len + 511ULL) / 512ULL));
    TEST_CHECK(kst.st_blksize == 4096u);
    TEST_CHECK(kst.st_mtim.tv_sec > 0);

    memset(&kst, 0xAA, sizeof(kst));
    TEST_CHECK(fn_stat("/savedata0", &kst) == ORBIS_OK);
    TEST_CHECK(kst.st_mode == (uint16_t)(0x4000u | 0755u));
    TEST_CHECK(kst.st_nlink >= 1u);
    TEST_CHECK(kst.st_blksize == 4096u);
    TEST_CHECK(kst.st_mtim.tv_sec > 0);

    TEST_CHECK(vfs.stats.stats == 2u);
    TEST_CHECK(vfs.stats.fstats == 2u);

    hle_kernel_attach(NULL, NULL, NULL);
    nid_registry_destroy(&reg);

    TEST_CHECK(hle_vfs_close(&vfs, fd) == ORBIS_OK);
    TEST_CHECK(vfs.stats.closes == 1u);

    TEST_CHECK(hle_vfs_rename(&vfs, "/savedata0/test.dat", "/savedata0/test2.dat") == ORBIS_OK);
    TEST_CHECK(hle_vfs_stat(&vfs, "/savedata0/test2.dat", &st) == ORBIS_OK);
    TEST_CHECK(st.size == len);
    TEST_CHECK(vfs.stats.stats == 3u);
    TEST_CHECK(hle_vfs_unlink(&vfs, "/savedata0/test2.dat") == ORBIS_OK);
    TEST_CHECK(hle_vfs_stat(&vfs, "/savedata0/test2.dat", &st) == ORBIS_KERNEL_ERROR_ENOENT);
    TEST_CHECK(vfs.stats.stats == 3u);

    /* Regression test: demand-paged (MEM_RESERVE) guest buffer passed to sceKernelPread
     * (OS kernel NtReadFile bypasses user-mode VEH and fails unless committed upfront). */
    {
        VmemManager vm;
        TEST_CHECK(hle_vmem_init(&vm, 64ULL * 1024ULL * 1024ULL, 32ULL * 1024ULL * 1024ULL) == ORBIS_OK);
        hle_vmem_set_demand_paging(&vm, true);

        const uint64_t map_sz = 2ULL * 1024ULL * 1024ULL;
        const uint64_t file_sz = 0x180000ULL; /* 1.5 MiB */
        const uint64_t read_sz = 0x100000ULL; /* 1.0 MiB (matches eboot pool slot 7) */
        void *dp_buf = NULL;
        TEST_CHECK(hle_map_flexible_memory(&vm, &dp_buf, map_sz,
                                           ORBIS_PROT_CPU_READ | ORBIS_PROT_CPU_WRITE,
                                           "test_pread_dp") == ORBIS_OK);
        TEST_CHECK(dp_buf != NULL);

        uint8_t *src = (uint8_t *)malloc((size_t)file_sz);
        TEST_CHECK(src != NULL);
        for (uint64_t i = 0; i < file_sz; ++i) {
            src[i] = (uint8_t)((i * 37u + (i >> 8) * 13u + 0x5Au) & 0xFFu);
        }

        int32_t wfd = hle_vfs_open(&vfs, "/savedata0/big_dp.bin",
                                   ORBIS_O_RDWR | ORBIS_O_CREAT | ORBIS_O_TRUNC, 0644);
        TEST_CHECK(wfd >= 3);
        TEST_CHECK(hle_vfs_write(&vfs, wfd, src, file_sz) == (int64_t)file_sz);
        TEST_CHECK(hle_vfs_close(&vfs, wfd) == ORBIS_OK);

        int32_t rfd = hle_vfs_open(&vfs, "/savedata0/big_dp.bin", ORBIS_O_RDONLY, 0);
        TEST_CHECK(rfd >= 3);

        NidRegistry reg2;
        TEST_CHECK(nid_registry_init(&reg2, 512));
        TEST_CHECK(hle_register_kernel_ext_symbols(&reg2) > 0);
        hle_kernel_attach(NULL, &vm, &vfs);

        char pread_nid[12];
        nid_from_name("sceKernelPread", pread_nid);
        typedef PS4_ABI int64_t (*FnPread)(int32_t, void *, uint64_t, int64_t);
        FnPread fn_pread = (FnPread)(uintptr_t)nid_registry_resolve(&reg2, "libkernel", "libkernel", pread_nid, NULL);
        TEST_CHECK(fn_pread != NULL);

        /* dp_buf has NEVER been touched — all pages are MEM_RESERVE before this call! */
        int64_t got = fn_pread(rfd, dp_buf, read_sz, 0x40000LL);
        TEST_CHECK(got == (int64_t)read_sz);
        TEST_CHECK(vfs.stats.pread_errors == 0u);

        const uint8_t *dst = (const uint8_t *)dp_buf;
        TEST_CHECK(dst[0] == src[0x40000]);
        TEST_CHECK(dst[read_sz / 2u] == src[0x40000 + read_sz / 2u]);
        TEST_CHECK(dst[read_sz - 1u] == src[0x40000 + read_sz - 1u]);
        TEST_CHECK(memcmp(dst, src + 0x40000, (size_t)read_sz) == 0);

        hle_kernel_attach(NULL, NULL, NULL);
        nid_registry_destroy(&reg2);
        TEST_CHECK(hle_vfs_close(&vfs, rfd) == ORBIS_OK);
        TEST_CHECK(hle_vfs_unlink(&vfs, "/savedata0/big_dp.bin") == ORBIS_OK);
        free(src);
        hle_vmem_destroy(&vm);
    }

    /* Regression tests: directory open/fstat/getdirentries/getdents/lseek,
     * overwrite-rename, and ftruncate/truncate. */
    {
        NidRegistry reg3;
        TEST_CHECK(nid_registry_init(&reg3, 512));
        TEST_CHECK(hle_register_kernel_ext_symbols(&reg3) > 0);
        hle_kernel_attach(NULL, NULL, &vfs);

        char gd_nid[12], gents_nid[12], dfstat_nid[12], ftr_nid[12], tr_nid[12];
        nid_from_name("sceKernelGetdirentries", gd_nid);
        nid_from_name("sceKernelGetdents", gents_nid);
        nid_from_name("sceKernelFstat", dfstat_nid);
        nid_from_name("sceKernelFtruncate", ftr_nid);
        nid_from_name("sceKernelTruncate", tr_nid);

        typedef PS4_ABI int32_t (*FnGetdirentries)(int32_t, char *, uint64_t, int64_t *);
        typedef PS4_ABI int32_t (*FnGetdents)(int32_t, char *, uint64_t);
        typedef PS4_ABI int32_t (*FnDirFstat)(int32_t, OrbisKernelStat *);
        typedef PS4_ABI int32_t (*FnFtruncate)(int32_t, int64_t);
        typedef PS4_ABI int32_t (*FnTruncate)(const char *, int64_t);

        FnGetdirentries fn_gd = (FnGetdirentries)(uintptr_t)nid_registry_resolve(&reg3, "libkernel", "libkernel", gd_nid, NULL);
        FnGetdents fn_gents = (FnGetdents)(uintptr_t)nid_registry_resolve(&reg3, "libkernel", "libkernel", gents_nid, NULL);
        FnDirFstat fn_dfstat = (FnDirFstat)(uintptr_t)nid_registry_resolve(&reg3, "libkernel", "libkernel", dfstat_nid, NULL);
        FnFtruncate fn_ftr = (FnFtruncate)(uintptr_t)nid_registry_resolve(&reg3, "libkernel", "libkernel", ftr_nid, NULL);
        FnTruncate fn_tr = (FnTruncate)(uintptr_t)nid_registry_resolve(&reg3, "libkernel", "libkernel", tr_nid, NULL);
        TEST_CHECK(fn_gd != NULL && fn_gents != NULL && fn_dfstat != NULL && fn_ftr != NULL && fn_tr != NULL);

        TEST_CHECK(hle_vfs_mkdir(&vfs, "/savedata0/subdir") == ORBIS_OK);
        int32_t f1 = hle_vfs_open(&vfs, "/savedata0/alpha.txt", ORBIS_O_RDWR | ORBIS_O_CREAT | ORBIS_O_TRUNC, 0644);
        int32_t f2 = hle_vfs_open(&vfs, "/savedata0/beta.tx4", ORBIS_O_RDWR | ORBIS_O_CREAT | ORBIS_O_TRUNC, 0644);
        TEST_CHECK(f1 >= 3 && f2 >= 3);
        TEST_CHECK(hle_vfs_write(&vfs, f1, "0123456789ABCDEF", 16) == 16);
        TEST_CHECK(fn_ftr(f1, 10) == ORBIS_OK);
        VfsStat st_tr;
        TEST_CHECK(hle_vfs_fstat(&vfs, f1, &st_tr) == ORBIS_OK && st_tr.size == 10u);
        TEST_CHECK(hle_vfs_close(&vfs, f1) == ORBIS_OK);
        TEST_CHECK(fn_tr("/savedata0/alpha.txt", 4) == ORBIS_OK);
        TEST_CHECK(hle_vfs_stat(&vfs, "/savedata0/alpha.txt", &st_tr) == ORBIS_OK && st_tr.size == 4u);
        TEST_CHECK(hle_vfs_write(&vfs, f2, "XYZ", 3) == 3);
        TEST_CHECK(hle_vfs_close(&vfs, f2) == ORBIS_OK);

        /* Opening a regular file with ORBIS_O_DIRECTORY must fail with ENOTDIR. */
        TEST_CHECK(hle_vfs_open(&vfs, "/savedata0/alpha.txt", ORBIS_O_RDONLY | ORBIS_O_DIRECTORY, 0)
                   == ORBIS_KERNEL_ERROR_ENOTDIR);

        /* Open directory with ORBIS_O_DIRECTORY and verify fstat + getdirentries. */
        int32_t dfd = hle_vfs_open(&vfs, "/savedata0", ORBIS_O_RDONLY | ORBIS_O_DIRECTORY, 0);
        TEST_CHECK(dfd >= 3);

        OrbisKernelStat dst;
        TEST_CHECK(fn_dfstat(dfd, &dst) == ORBIS_OK);
        TEST_CHECK(dst.st_mode == (uint16_t)(0x4000u | 0755u));

        char dbuf[1024];
        int64_t basep = -1;
        int32_t nbytes = fn_gd(dfd, dbuf, sizeof(dbuf), &basep);
        TEST_CHECK(nbytes > 0 && basep == 0);

        bool saw_alpha = false, saw_beta = false, saw_sub = false;
        int32_t off = 0;
        while (off < nbytes) {
            uint16_t reclen = 0;
            memcpy(&reclen, dbuf + off + 4, 2);
            uint8_t dtype = (uint8_t)dbuf[off + 6];
            uint8_t namlen = (uint8_t)dbuf[off + 7];
            const char *name = dbuf + off + 8;
            TEST_CHECK(reclen >= 16 && (reclen & 7u) == 0u);
            TEST_CHECK(name[namlen] == '\0' && strlen(name) == namlen);
            if (strcmp(name, "alpha.txt") == 0) { TEST_CHECK(dtype == ORBIS_DT_REG); saw_alpha = true; }
            if (strcmp(name, "beta.tx4") == 0)  { TEST_CHECK(dtype == ORBIS_DT_REG); saw_beta = true; }
            if (strcmp(name, "subdir") == 0)    { TEST_CHECK(dtype == ORBIS_DT_DIR); saw_sub = true; }
            off += reclen;
        }
        TEST_CHECK(off == nbytes && saw_alpha && saw_beta && saw_sub);
        TEST_CHECK(fn_gd(dfd, dbuf, sizeof(dbuf), &basep) == 0); /* EOF */

        /* Rewind directory cursor and re-read via sceKernelGetdents. */
        TEST_CHECK(hle_vfs_lseek(&vfs, dfd, 0, ORBIS_SEEK_SET) == 0);
        int32_t nbytes2 = fn_gents(dfd, dbuf, sizeof(dbuf));
        TEST_CHECK(nbytes2 == nbytes);
        TEST_CHECK(hle_vfs_close(&vfs, dfd) == ORBIS_OK);

        /* Overwrite-rename must replace existing destination on Windows. */
        TEST_CHECK(hle_vfs_rename(&vfs, "/savedata0/beta.tx4", "/savedata0/alpha.txt") == ORBIS_OK);
        TEST_CHECK(hle_vfs_stat(&vfs, "/savedata0/alpha.txt", &st_tr) == ORBIS_OK && st_tr.size == 3u);

        TEST_CHECK(hle_vfs_unlink(&vfs, "/savedata0/alpha.txt") == ORBIS_OK);
        TEST_CHECK(hle_vfs_unlink(&vfs, "/savedata0/subdir") == ORBIS_OK || test_rmdir("test_vfs_tmp_rw/subdir") == 0);

        hle_kernel_attach(NULL, NULL, NULL);
        nid_registry_destroy(&reg3);
    }

    hle_vfs_destroy(&vfs);
    (void)test_rmdir(root_rw);
    (void)test_rmdir(root_ro);

    LOG_INFO_MSG(LOG_CAT_VFS, "test_vfs PASSED");
    return 0;
}
