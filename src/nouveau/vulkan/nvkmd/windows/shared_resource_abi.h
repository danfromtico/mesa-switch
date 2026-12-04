/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_SHARED_RESOURCE_ABI_H
#define TG_GPU_SHARED_RESOURCE_ABI_H
#include <dxgiformat.h>
#include "allocation_abi.h"

/* TGSR v1. VidMm retains the pointer-free image description for OpenResource.
 * The miniport interprets only the storage envelope. */
struct tg_gpu_shared_description {
    uint32_t width, height, pitch;
    DXGI_FORMAT format;
    uint32_t bind_flags, usage;
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_shared_description) == 24, "tg_gpu_shared_description size");
TG_GPU_ABI_OFFSET(tg_gpu_shared_description, width, 0);
TG_GPU_ABI_OFFSET(tg_gpu_shared_description, height, 4);
TG_GPU_ABI_OFFSET(tg_gpu_shared_description, pitch, 8);
TG_GPU_ABI_OFFSET(tg_gpu_shared_description, format, 12);
TG_GPU_ABI_OFFSET(tg_gpu_shared_description, bind_flags, 16);
TG_GPU_ABI_OFFSET(tg_gpu_shared_description, usage, 20);

struct tg_gpu_shared_metadata_v1 {
    struct tg_gpu_resource_request storage;
    uint32_t magic, version;
    struct tg_gpu_shared_description description;
    uint32_t reserved[2];
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_shared_metadata_v1) == 72, "tg_gpu_shared_metadata_v1 size");
TG_GPU_ABI_OFFSET(tg_gpu_shared_metadata_v1, storage, 0);
TG_GPU_ABI_OFFSET(tg_gpu_shared_metadata_v1, magic, 32);
TG_GPU_ABI_OFFSET(tg_gpu_shared_metadata_v1, version, 36);
TG_GPU_ABI_OFFSET(tg_gpu_shared_metadata_v1, description, 40);
TG_GPU_ABI_OFFSET(tg_gpu_shared_metadata_v1, reserved, 64);
#endif
