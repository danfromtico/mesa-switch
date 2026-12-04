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

/* TGSR versions 2 and 4 share this tiled layout. The UMD validates the
 * retained image identity and requirements when reopening its allocation. */
struct tg_gpu_shared_tiled_metadata {
    struct tg_gpu_resource_request storage;
    uint32_t magic, version;
    struct tg_gpu_shared_description description;
    uint32_t array_size, vk_format, image_flags, image_usage;
    uint64_t image_bytes, alignment;
    uint32_t memory_types, driver_version;
    uint8_t device_uuid[16], driver_uuid[16];
    uint64_t adapter_luid;
    uint32_t reserved[2];
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_shared_tiled_metadata) == 152, "optimal shared-image metadata size");
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, storage, 0);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, magic, 32);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, version, 36);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, description, 40);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, array_size, 64);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, vk_format, 68);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, image_flags, 72);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, image_usage, 76);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, image_bytes, 80);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, alignment, 88);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, memory_types, 96);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, driver_version, 100);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, device_uuid, 104);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, driver_uuid, 120);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, adapter_luid, 136);
TG_GPU_ABI_OFFSET(tg_gpu_shared_tiled_metadata, reserved, 144);
#endif
