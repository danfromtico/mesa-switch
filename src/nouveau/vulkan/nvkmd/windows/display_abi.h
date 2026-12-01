/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_DISPLAY_QUERY_ABI_H
#define TG_GPU_DISPLAY_QUERY_ABI_H
#include "nvdec_abi.h"
#define TG_DISPLAY_QUERY_ABI 0x00010001u
#define TG_DISPLAY_QUERY_DP_SST 1u
#define TG_DISPLAY_MODE_720P60 1u
#define TG_DISPLAY_MODE_1080P60 2u
/* Append-only capability trailer, consumed by KMD/tgd3d. The existing NVK
 * 48-byte base and its flag mask are unchanged. Zero-initialize this query:
 * old KMDs leave the new trailer untouched. Resources/software capability is
 * not evidence of a connected monitor, link training, or hardware acceptance. */
struct tg_gpu_display_info {uint32_t version,size,flags,modes;};
struct tg_gpu_adapter_display_info {
    struct tg_gpu_adapter_nvdec_clients_info engines;
    struct tg_gpu_display_info display;
};
_Static_assert(sizeof(struct tg_gpu_display_info)==16,"display trailer ABI");
_Static_assert(sizeof(struct tg_gpu_adapter_display_info)==168,"display query ABI");
#endif
