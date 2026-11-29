/* SPDX-License-Identifier: MIT */
#ifndef NVK_TGD3D_STATE_H
#define NVK_TGD3D_STATE_H
#include "vk_internal_exts.h"
struct vk_device;
VkBool32 VKAPI_CALL nvk_tgd3d_set_raster_state(
   VkDevice owner, VkCommandBuffer command, uint32_t size, const void *packet);
void nvk_tgd3d_negotiate_state(struct vk_device *device,
                             const struct nvk_tgd3d_state_query *query);
void nvk_tgd3d_negotiate_additional_state(struct vk_device *device,
                             const struct nvk_tgd3d_additional_state_query *query);
#endif
