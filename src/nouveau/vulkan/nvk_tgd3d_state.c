/* SPDX-License-Identifier: MIT */
#include "nvk_tgd3d_state.h"
#include "vk_command_buffer.h"
#include "vk_device.h"
#include "vk_graphics_state.h"
#include <math.h>
#include <string.h>

VkBool32 VKAPI_CALL
nvk_tgd3d_set_raster_state(VkDevice owner, VkCommandBuffer command,
                         uint32_t size, const void *packet)
{
   STATIC_ASSERT(sizeof(struct nvk_tgd3d_raster_state) == 48);
   if (!owner || !command || !packet || size != sizeof(struct nvk_tgd3d_raster_state))
      return VK_FALSE;
   VK_FROM_HANDLE(vk_device, dev, owner);
   VK_FROM_HANDLE(vk_command_buffer, cmd, command);
   struct nvk_tgd3d_raster_state snapshot;
   memcpy(&snapshot, packet, sizeof(snapshot));
   const struct nvk_tgd3d_raster_state *s = &snapshot;
   if (cmd->base.device != dev || cmd->state != MESA_VK_COMMAND_BUFFER_STATE_RECORDING ||
       s->version != NVK_TGD3D_STATE_VERSION || s->size != size ||
       s->groups != NVK_TGD3D_STATE_RASTER_BIT ||
       s->cull_mode > VK_CULL_MODE_FRONT_AND_BACK || s->front_face > VK_FRONT_FACE_CLOCKWISE ||
       s->polygon_mode > VK_POLYGON_MODE_LINE || s->depth_bias_enable > 1 ||
       s->depth_clamp_enable > 1 || s->depth_clip_enable > 1 ||
       (s->depth_clamp_enable && !dev->enabled_features.depthClamp) ||
       (s->polygon_mode == VK_POLYGON_MODE_LINE && !dev->enabled_features.fillModeNonSolid) ||
       (s->depth_bias_clamp != 0.0f && !dev->enabled_features.depthBiasClamp) ||
       !isfinite(s->depth_bias) || !isfinite(s->depth_bias_clamp) || !isfinite(s->slope_bias))
      return VK_FALSE;

   /* Updating this fixed group uses the common setters' exact dirty rules
    * without walking unrelated vertex, attachment or descriptor state. */
   struct vk_rasterization_state state;
   state.cull_mode = s->cull_mode;
   state.front_face = s->front_face;
   state.polygon_mode = s->polygon_mode;
   state.depth_clamp_enable = s->depth_clamp_enable;
   state.depth_clip_enable = s->depth_clip_enable ?
      VK_MESA_DEPTH_CLIP_ENABLE_TRUE : VK_MESA_DEPTH_CLIP_ENABLE_FALSE;
   state.depth_bias.enable = s->depth_bias_enable;
   state.depth_bias.constant_factor = s->depth_bias;
   state.depth_bias.clamp = s->depth_bias_clamp;
   state.depth_bias.slope_factor = s->slope_bias;
   state.depth_bias.representation =
      VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORMAT_EXT;
   state.depth_bias.exact = false;
   vk_cmd_set_rasterization_state(cmd, &state);
   return VK_TRUE;
}

void
nvk_tgd3d_negotiate_state(struct vk_device *dev,
                        const struct nvk_tgd3d_state_query *query)
{
   if (!query || !query->api || query->api->version != NVK_TGD3D_STATE_VERSION ||
       query->api->size != sizeof(*query->api))
      return;
   query->api->groups = NVK_TGD3D_STATE_RASTER_BIT;
   query->api->owner = vk_device_to_handle(dev);
   query->api->set_raster = nvk_tgd3d_set_raster_state;
}

void
nvk_tgd3d_negotiate_additional_state(struct vk_device *dev,
                           const struct nvk_tgd3d_additional_state_query *query)
{
   if (!query || !query->api || query->api->version != NVK_TGD3D_STATE_VERSION ||
       query->api->size != sizeof(*query->api))
      return;
   /* A fixed-clock comparison did not establish a win for I386, nor for
    * general MRT blending. Advertise only the measured admission subsets. */
   (void)dev;
#ifdef _WIN64
   query->api->groups = NVK_TGD3D_STATE_DEPTH_STENCIL_BIT;
   query->api->owner = vk_device_to_handle(dev);
   query->api->set_depth_stencil = vk_cmd_set_tgd3d_depth_stencil_state;
#if defined(__arm64ec__) || defined(_M_ARM64EC)
   query->api->groups |= NVK_TGD3D_STATE_SINGLE_BLEND_BIT;
   query->api->set_single_blend = vk_cmd_set_tgd3d_single_blend_state;
#endif
#endif
}
