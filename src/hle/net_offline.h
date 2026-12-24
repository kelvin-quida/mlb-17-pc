#ifndef MLB17_HLE_NET_OFFLINE_H
#define MLB17_HLE_NET_OFFLINE_H

#include "loader/nid.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ORBIS_NET_ERROR_ENETUNREACH   ((int32_t)0x80410133)
#define ORBIS_NET_ERROR_ECONNREFUSED  ((int32_t)0x8041013D)
#define ORBIS_NET_ERROR_EBADF         ((int32_t)0x80410109)
#define ORBIS_NET_ERROR_EINVAL        ((int32_t)0x80410116)
#define ORBIS_HTTP_ERROR_NETWORK      ((int32_t)0x80431072)
#define ORBIS_NP_ERROR_SIGNED_OUT     ((int32_t)0x80550006)
#define ORBIS_NP_ERROR_INVALID_PARAM  ((int32_t)0x80550002)

/* Registers all 136 offline Network / SSL / HTTP / NP symbols imported by MLB 17. */
size_t hle_register_net_offline_symbols(NidRegistry *reg);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_HLE_NET_OFFLINE_H */
