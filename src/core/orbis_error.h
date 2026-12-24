#ifndef MLB17_ORBIS_ERROR_H
#define MLB17_ORBIS_ERROR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Success */
#define ORBIS_OK ((int32_t)0x00000000)

/* PS4 Kernel (FreeBSD-based) error codes */
#define ORBIS_KERNEL_ERROR_EPERM        ((int32_t)0x80020001)
#define ORBIS_KERNEL_ERROR_ENOENT       ((int32_t)0x80020002)
#define ORBIS_KERNEL_ERROR_ESRCH        ((int32_t)0x80020003)
#define ORBIS_KERNEL_ERROR_EINTR        ((int32_t)0x80020004)
#define ORBIS_KERNEL_ERROR_EIO          ((int32_t)0x80020005)
#define ORBIS_KERNEL_ERROR_EBADF        ((int32_t)0x80020009)
#define ORBIS_KERNEL_ERROR_EDEADLK      ((int32_t)0x8002000B)
#define ORBIS_KERNEL_ERROR_ENOMEM       ((int32_t)0x8002000C)
#define ORBIS_KERNEL_ERROR_EACCES       ((int32_t)0x8002000D)
#define ORBIS_KERNEL_ERROR_EFAULT       ((int32_t)0x8002000E)
#define ORBIS_KERNEL_ERROR_EBUSY        ((int32_t)0x80020010)
#define ORBIS_KERNEL_ERROR_EEXIST       ((int32_t)0x80020011)
#define ORBIS_KERNEL_ERROR_ENOTDIR      ((int32_t)0x80020014)
#define ORBIS_KERNEL_ERROR_EISDIR       ((int32_t)0x80020015)
#define ORBIS_KERNEL_ERROR_EINVAL       ((int32_t)0x80020016)
#define ORBIS_KERNEL_ERROR_EMFILE       ((int32_t)0x80020018)
#define ORBIS_KERNEL_ERROR_ENOSPC       ((int32_t)0x8002001C)
#define ORBIS_KERNEL_ERROR_EROFS        ((int32_t)0x8002001E)
#define ORBIS_KERNEL_ERROR_EAGAIN       ((int32_t)0x80020023)
#define ORBIS_KERNEL_ERROR_EOPNOTSUPP   ((int32_t)0x8002002D)
#define ORBIS_KERNEL_ERROR_ETIMEDOUT    ((int32_t)0x8002003C)
#define ORBIS_KERNEL_ERROR_ENAMETOOLONG ((int32_t)0x8002003F)
#define ORBIS_KERNEL_ERROR_ENOTEMPTY    ((int32_t)0x80020042)
#define ORBIS_KERNEL_ERROR_ENOSYS       ((int32_t)0x8002004E)
#define ORBIS_KERNEL_ERROR_ECANCELED    ((int32_t)0x80020055)
#define ORBIS_KERNEL_ERROR_EOVERFLOW    ((int32_t)0x80020054)

/* FreeBSD POSIX errno values (guest-visible) */
#define ORBIS_POSIX_EPERM        1
#define ORBIS_POSIX_ENOENT       2
#define ORBIS_POSIX_ESRCH        3
#define ORBIS_POSIX_EINTR        4
#define ORBIS_POSIX_EIO          5
#define ORBIS_POSIX_EBADF        9
#define ORBIS_POSIX_EDEADLK      11
#define ORBIS_POSIX_ENOMEM       12
#define ORBIS_POSIX_EACCES       13
#define ORBIS_POSIX_EFAULT       14
#define ORBIS_POSIX_EBUSY        16
#define ORBIS_POSIX_EEXIST       17
#define ORBIS_POSIX_ENOTDIR      20
#define ORBIS_POSIX_EISDIR       21
#define ORBIS_POSIX_EINVAL       22
#define ORBIS_POSIX_EMFILE       24
#define ORBIS_POSIX_ENOSPC       28
#define ORBIS_POSIX_EROFS        30
#define ORBIS_POSIX_EAGAIN       35
#define ORBIS_POSIX_EOPNOTSUPP   45
#define ORBIS_POSIX_ETIMEDOUT    60
#define ORBIS_POSIX_ENAMETOOLONG 63
#define ORBIS_POSIX_ENOTEMPTY    66
#define ORBIS_POSIX_ENOSYS       78
#define ORBIS_POSIX_ECANCELED    85
#define ORBIS_POSIX_EOVERFLOW    84

int32_t orbis_errno_from_host(int host_errno);
int32_t orbis_kernel_err_from_host(int host_errno);
const char *orbis_error_name(int32_t code);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_ORBIS_ERROR_H */
