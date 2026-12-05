/* SPDX-License-Identifier: MIT
 *
 * Draws and clears. Bound D3D state becomes Vulkan dynamic state; there are
 * no pipeline objects to build, look up or compile at draw time.
 */
#include "tgd3d.h"
#include "vulkan/util/vk_internal_exts.h"

#include <algorithm>
#include <cmath>
#include <string.h>

namespace tgd3d {

HRESULT device_layouts_create(Device *dev)
{
   const VulkanCaps &caps = *dev->caps;
   std::vector<VkDescriptorSetLayoutBinding> bindings[SET_GRAPHICS_UAV + 1];
   try {
      bindings[SET_CB].reserve(GRAPHICS_STAGE_COUNT * caps.cbSlots);
      bindings[SET_TEX].reserve(GRAPHICS_STAGE_COUNT * SET1_STRIDE);
      bindings[SET_TBUF].reserve(GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS);
      bindings[SET_GRAPHICS_UAV].reserve((2 + __builtin_popcount(caps.graphicsUavStages)) * caps.graphicsUavSlots);
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
   for (uint32_t slot = 0; slot < caps.graphicsUavSlots; ++slot) {
      for (auto type : {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER})
         bindings[SET_GRAPHICS_UAV].push_back({graphics_uav_binding(0, slot, type), type, 1, caps.graphicsUavStages, nullptr});
   }
   for (uint32_t stage = 0; stage < GRAPHICS_STAGE_COUNT; stage++) {
      if (!caps.graphicsStageSupported(stage))
         continue;
      const VkShaderStageFlags flags = graphics_stage_flag(stage);
      if (flags & caps.graphicsUavStages) {
         for (uint32_t slot = 0; slot < caps.graphicsUavSlots; ++slot) {
            const auto type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bindings[SET_GRAPHICS_UAV].push_back({graphics_uav_binding(stage, slot, type), type, 1, flags, nullptr});
         }
      }
      for (uint32_t i = 0; i < caps.cbSlots; i++)
         bindings[SET_CB].push_back({stage * caps.cbSlots + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                     1, flags, nullptr});
      for (uint32_t i = 0; i < D3D_SAMPLER_SLOTS; i++)
         bindings[SET_TEX].push_back({stage * SET1_STRIDE + i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, flags,
                                      nullptr});
      for (uint32_t i = 0; i < D3D_SRV_SLOTS; i++) {
         bindings[SET_TEX].push_back({stage * SET1_STRIDE + D3D_SAMPLER_SLOTS + i,
                                      VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, flags, nullptr});
         bindings[SET_TBUF].push_back({stage * D3D_SRV_SLOTS + i,
                                       VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, flags, nullptr});
      }
   }
   for (uint32_t set = 0; set < caps.graphicsSetCount(); set++) {
      VkDescriptorSetLayoutCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      /* An immutable set snapshot fits all 3 x 14 D3D10 constant buffers.
       * NVK's push descriptor limit is 32, below that DDI requirement. */
      info.bindingCount = (uint32_t)bindings[set].size();
      info.pBindings = bindings[set].data();
      const VkResult result = dev->vk.CreateDescriptorSetLayout(dev->vkdev, &info, nullptr, &dev->setLayouts[set]);
      if (result != VK_SUCCESS) return resource_result(result);
   }
   VkPipelineLayoutCreateInfo info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   info.setLayoutCount = caps.graphicsSetCount();
   info.pSetLayouts = dev->setLayouts;
   const VkResult result = dev->vk.CreatePipelineLayout(dev->vkdev, &info, nullptr, &dev->pipelineLayout);
   if (result != VK_SUCCESS) return resource_result(result);

   /* Direct3D 10 default sampler for a slot the application left empty. */
   VkSamplerCreateInfo sampler = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
   sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
   sampler.addressModeU = sampler.addressModeV = sampler.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   sampler.maxAnisotropy = 1.0f;
   sampler.maxLod = VK_LOD_CLAMP_NONE;
   sampler.compareOp = VK_COMPARE_OP_NEVER;
   if (dev->vk.CreateSampler(dev->vkdev, &sampler, nullptr, &dev->defaultSampler) != VK_SUCCESS)
      return E_OUTOFMEMORY;
   return S_OK;
}

void device_layouts_destroy(Device *dev)
{
   if (dev->defaultSampler)
      dev->vk.DestroySampler(dev->vkdev, dev->defaultSampler, nullptr);
   if (dev->pipelineLayout)
      dev->vk.DestroyPipelineLayout(dev->vkdev, dev->pipelineLayout, nullptr);
   for (auto &layout : dev->setLayouts)
      if (layout)
         dev->vk.DestroyDescriptorSetLayout(dev->vkdev, layout, nullptr);
}

/* ------------------------------------------------------------------ */

VkDescriptorSet descriptor_set_alloc(Device *dev, uint32_t set)
{
   return alloc_descriptor_snapshot(dev, dev->setLayouts[set]);
}

VkDescriptorSet alloc_descriptor_snapshot(Device *dev, VkDescriptorSetLayout layout)
{
   if (FAILED(dev->lost))
      return VK_NULL_HANDLE;
   for (int attempt = 0; attempt < 2; attempt++) {
      if (!dev->framePools.empty()) {
         VkDescriptorSetAllocateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
         info.descriptorPool = dev->framePools.back();
         info.descriptorSetCount = 1;
         info.pSetLayouts = &layout;
         VkDescriptorSet handle = VK_NULL_HANDLE;
         const VkResult result = dev->vk.AllocateDescriptorSets(dev->vkdev, &info, &handle);
         if (result == VK_SUCCESS)
            return handle;
         if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) {
            TG_ERROR(dev, resource_result(result));
            return VK_NULL_HANDLE;
         }
         if (attempt == 1)
            break;
      }
      VkDescriptorPool pool = VK_NULL_HANDLE;
      if (!dev->freePools.empty()) {
         pool = dev->freePools.back();
         dev->freePools.pop_back();
      } else {
         enum { SETS = 64 };
         const VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_SAMPLER, SETS * GRAPHICS_STAGE_COUNT * D3D_SAMPLER_SLOTS},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SETS * GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS},
            {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 8 * GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, SETS * GRAPHICS_STAGE_COUNT * D3D_CB_SLOTS},
            {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 8 * D3D_UAV_SLOTS},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8 * D3D_UAV_SLOTS},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8 * D3D_UAV_SLOTS},
         };
         VkDescriptorPoolCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
         info.maxSets = 2 * SETS + 8;
         info.poolSizeCount = dev->caps && (dev->caps->compute || dev->caps->graphicsUavSlots) ? std::size(sizes) : 4;
         info.pPoolSizes = sizes;
         const VkResult result = dev->vk.CreateDescriptorPool(dev->vkdev, &info, nullptr, &pool);
         if (result != VK_SUCCESS) {
            TG_ERROR(dev, resource_result(result));
            return VK_NULL_HANDLE;
         }
      }
      dev->framePools.push_back(pool);
   }
   TG_ERROR(dev, E_OUTOFMEMORY);
   return VK_NULL_HANDLE;
}

bool srv_matches(uint8_t kind, const View *view)
{
   /* dxbc_spv::ir::ResourceKind: 0-2 buffers, 3/4 1D, 5/6 2D,
    * 7/8 multisampled 2D, 9/10 cube, 11 3D. */
   const bool buffer = view->res->kind == ResKind::Buffer;
   if (kind <= 2)
      return buffer;
   if (buffer || view->res->kind != ResKind::Image)
      return false;
   switch (view->info.viewType) {
   case VK_IMAGE_VIEW_TYPE_1D: return kind == 3 || kind == 4;
   case VK_IMAGE_VIEW_TYPE_2D:
      return view->res->samples == VK_SAMPLE_COUNT_1_BIT ? kind == 5 || kind == 6 :
                                                         kind == 7 || kind == 8;
   case VK_IMAGE_VIEW_TYPE_CUBE: return kind == 9;
   case VK_IMAGE_VIEW_TYPE_3D: return kind == 11;
   default: return false;
   }
}

/* Makes every image a bound shader reads usable for sampling: initial layout
 * and ordering after an earlier write. May end the current render pass. */
static void prepare_reads(Device *dev)
{
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      const StageBindings &stage = dev->stage[s];
      const Shader *shader = stage.shader;
      if (!shader)
         continue;
      for (uint32_t word = 0; word < 4; word++) {
         uint32_t mask = shader->srvMask[word];
         while (mask) {
            const uint32_t bit = __builtin_ctz(mask);
            mask &= mask - 1;
            View *view = stage.srv[word * 32 + bit];
            if (!view)
               continue;
            Resource *res = view->res;
            if (res->kind == ResKind::Image) {
               image_use(dev, res->storage, false);
               barrier_for_read(dev, res->storage.writeSerial);
            } else if (res->kind == ResKind::Buffer) {
               res->sliceLastUse = dev->recordingSeq();
            }
         }
      }
   }
}

static bool bind_textures(Device *dev, VkCommandBuffer cmd)
{
   if (!(dev->dirty & (DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS)))
      return true;
   bool any = false, any_buffers = false;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
      const Shader *shader = dev->stage[s].shader;
      if (!shader)
         continue;
      any |= shader->samplerMask != 0;
      for (uint32_t word = 0; word < 4; word++)
         any |= (shader->srvMask[word] & ~shader->srvBufferMask[word]) != 0;
      any_buffers |= shader->usesTexelBuffers;
   }
   const bool textures_dirty = any && (dev->dirty & DIRTY_TEXTURES);
   const bool buffers_dirty = any_buffers && (dev->dirty & DIRTY_TEXEL_BUFFERS);
   if (!textures_dirty && !buffers_dirty)
      return true;

   auto &writes = dev->descriptorWrites;
   auto &images = dev->descriptorImages;
   auto &buffers = dev->descriptorBuffers;
   writes.clear(); images.clear(); buffers.clear();
   /* Reserve the bounded D3D slot maximum before publishing any pointers
    * into these arrays. Reuse only host update arguments, never an in-flight
    * descriptor set. Vulkan consumes them during UpdateDescriptorSets. */
   try {
      writes.reserve(GRAPHICS_STAGE_COUNT * (D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS));
      if (textures_dirty)
         images.reserve(GRAPHICS_STAGE_COUNT * (D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS));
      if (buffers_dirty)
         buffers.reserve(GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS);
   } catch (const std::bad_alloc &) {
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return false;
   }

   if (textures_dirty) {
      VkDescriptorSet set = descriptor_set_alloc(dev, SET_TEX);
      if (!set)
         return false;
      for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
         const StageBindings &stage = dev->stage[s];
         const Shader *shader = stage.shader;
         if (!shader)
            continue;
         for (uint32_t mask = shader->samplerMask; mask; mask &= mask - 1) {
            const uint32_t slot = __builtin_ctz(mask);
            const Sampler *sampler = stage.sampler[slot];
            images.push_back({sampler && sampler->sampler ? sampler->sampler : dev->defaultSampler,
                              VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
            VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = set;
            write.dstBinding = s * SET1_STRIDE + slot;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            write.pImageInfo = &images.back();
            writes.push_back(write);
         }
         for (uint32_t word = 0; word < 4; word++) {
            for (uint32_t mask = shader->srvMask[word] & ~shader->srvBufferMask[word]; mask;
                 mask &= mask - 1) {
               const uint32_t slot = word * 32 + __builtin_ctz(mask);
               View *view = stage.srv[slot];
               const uint8_t kind = shader->srvKind[slot];
               VkImageView handle = VK_NULL_HANDLE;
               /* An empty or mismatched slot reads zero, as Direct3D defines. */
               if (view && srv_matches(kind, view)) {
                  handle = view_get(view, kind == 4 || kind == 6 || kind == 8 || kind == 10);
                  if (!handle)
                     return false;
               }
               images.push_back({VK_NULL_HANDLE, handle, VK_IMAGE_LAYOUT_GENERAL});
               VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
               write.dstSet = set;
               write.dstBinding = s * SET1_STRIDE + D3D_SAMPLER_SLOTS + slot;
               write.descriptorCount = 1;
               write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
               write.pImageInfo = &images.back();
               writes.push_back(write);
            }
         }
      }
      dev->vk.UpdateDescriptorSets(dev->vkdev, (uint32_t)writes.size(), writes.data(), 0, nullptr);
      dev->vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipelineLayout,
                                    SET_TEX, 1, &set, 0, nullptr);
      dev->textureSet = set;
   }

   if (buffers_dirty) {
      VkDescriptorSet set = descriptor_set_alloc(dev, SET_TBUF);
      if (!set)
         return false;
      writes.clear();
      for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
         const StageBindings &stage = dev->stage[s];
         const Shader *shader = stage.shader;
         if (!shader)
            continue;
         for (uint32_t word = 0; word < 4; word++) {
            for (uint32_t mask = shader->srvBufferMask[word]; mask; mask &= mask - 1) {
               const uint32_t slot = word * 32 + __builtin_ctz(mask);
               View *view = stage.srv[slot];
               VkBufferView handle = VK_NULL_HANDLE;
               if (view && srv_matches(shader->srvKind[slot], view)) {
                  handle = view_get_buffer(view);
                  if (!handle)
                     return false;
               }
               buffers.push_back(handle);
               VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
               write.dstSet = set;
               write.dstBinding = s * D3D_SRV_SLOTS + slot;
               write.descriptorCount = 1;
               write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
               write.pTexelBufferView = &buffers.back();
               writes.push_back(write);
            }
         }
      }
      dev->vk.UpdateDescriptorSets(dev->vkdev, (uint32_t)writes.size(), writes.data(), 0, nullptr);
      dev->vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipelineLayout,
                                    SET_TBUF, 1, &set, 0, nullptr);
      dev->texelBufferSet = set;
   }
   return true;
}

static bool bind_constant_buffers(Device *dev, VkCommandBuffer cmd)
{
   bool dirty = false;
   for (UINT s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
      auto &stage = dev->stage[s];
      if (!stage.shader)
         continue;
      dirty |= (stage.cbDirty & stage.shader->cbMask) != 0;
      /* Every draw extends lifetime, even when its descriptor is reused. */
      for (uint32_t mask = stage.shader->cbMask; mask; mask &= mask - 1)
         if (Resource *res = stage.cb[__builtin_ctz(mask)])
            res->sliceLastUse = dev->recordingSeq();
   }
   if (!dirty)
      return true;
   VkDescriptorSet set = descriptor_set_alloc(dev, SET_CB);
   if (!set)
      return false;
   VkWriteDescriptorSet writes[GRAPHICS_STAGE_COUNT * D3D_CB_SLOTS];
   VkDescriptorBufferInfo infos[GRAPHICS_STAGE_COUNT * D3D_CB_SLOTS];
   uint32_t count = 0;
   const uint32_t slots = dev->caps->cbSlots;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      StageBindings &stage = dev->stage[s];
      const Shader *shader = stage.shader;
      if (!shader)
         continue;
      for (uint32_t mask = shader->cbMask; mask; mask &= mask - 1) {
         const uint32_t slot = __builtin_ctz(mask);
         if (slot >= slots)
            continue;
         Resource *res = stage.cb[slot];
         VkDescriptorBufferInfo &info = infos[count];
         const VkDeviceSize offset = stage.cbOffset[slot];
         const VkDeviceSize bytes = stage.cbBytes[slot];
         if (res && res->slice && offset < res->size && bytes) {
            info = {res->slice.buffer(), res->slice.offset + offset,
                    std::min(bytes, res->size - offset)};
            res->sliceLastUse = dev->recordingSeq();
         } else {
            info = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};   /* reads zero */
         }
         VkWriteDescriptorSet &write = writes[count++];
         write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
         write.dstSet = set;
         write.dstBinding = s * slots + slot;
         write.descriptorCount = 1;
         write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         write.pBufferInfo = &info;
      }
      stage.cbDirty &= ~shader->cbMask;
   }
   dev->vk.UpdateDescriptorSets(dev->vkdev, count, writes, 0, nullptr);
   dev->vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipelineLayout,
                                 SET_CB, 1, &set, 0, nullptr);
   return true;
}

/* ------------------------------------------------------------------ */

static bool begin_rendering(Device *dev, bool hasStorageOutput)
{
   uint32_t width = ~0u, height = ~0u, layers = ~0u, colors = 0;
   VkSampleCountFlagBits storageSamples = VK_SAMPLE_COUNT_1_BIT;
   bool haveSamples = false, centered = false;
   auto sample_state = [&](const View *view) {
      const auto *res = view->res;
      if (haveSamples && (storageSamples != res->samples || centered != res->centeredSamples))
         return false;
      storageSamples = res->samples;
      centered = res->centeredSamples;
      haveSamples = true;
      return true;
   };
   for (uint32_t i = 0; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
      if (View *view = dev->rtv[i]) {
         if (!sample_state(view)) { TG_ERROR(dev, E_INVALIDARG); return false; }
         colors = i + 1;
         width = view->width < width ? view->width : width;
         height = view->height < height ? view->height : height;
         layers = view->layers < layers ? view->layers : layers;
      }
   }
   if (View *view = dev->dsv) {
      if (!sample_state(view)) { TG_ERROR(dev, E_INVALIDARG); return false; }
      width = view->width < width ? view->width : width;
      height = view->height < height ? view->height : height;
      layers = view->layers < layers ? view->layers : layers;
   }
   if (width == ~0u) {
      if (!hasStorageOutput) return false;
      // Attachmentless rasterization is bounded by the viewport, independent
      // of the size and dimensionality of the resources a shader accesses.
      double right = 1, bottom = 1;
      for (UINT i = 0; i < dev->viewportCount; ++i) {
         const auto &vp = dev->viewports[i];
         right = std::max(right, double(vp.TopLeftX) + vp.Width);
         bottom = std::max(bottom, double(vp.TopLeftY) + vp.Height);
      }
      width = uint32_t(std::min(std::ceil(right), double(dev->caps->maxFramebufferWidth)));
      height = uint32_t(std::min(std::ceil(bottom), double(dev->caps->maxFramebufferHeight)));
      layers = 1;
   }

   if (dev->rasterizer && dev->rasterizer->forceSampleCount && haveSamples) {
      const auto forced = dev->rasterizer->samples;
      if (dev->dsv || (forced > 1 && storageSamples != VK_SAMPLE_COUNT_1_BIT) ||
          (forced == 1 && storageSamples > 1 && !(dev->caps->tirMsrtSamples & storageSamples))) {
         TG_ERROR(dev, DXGI_ERROR_UNSUPPORTED); return false;
      }
   }
   if (dev->renderSamples != storageSamples || dev->renderCenteredSamples != centered)
      dev->dirty |= DIRTY_RASTERIZER | DIRTY_SHADERS;
   dev->renderSamples = storageSamples;
   dev->renderCenteredSamples = centered;

   command_barrier(dev);
   for (uint32_t i = 0; i < colors; i++)
      if (dev->rtv[i])
         image_use(dev, dev->rtv[i]->res->storage, true);
   if (dev->dsv)
      image_use(dev, dev->dsv->res->storage, true);

   VkRenderingAttachmentInfo color[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
   VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
   VkRenderingAttachmentInfo stencil = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
   auto take_clear = [dev](View *view, VkImageAspectFlags aspect, VkRenderingAttachmentInfo *info) {
      info->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      for (size_t c = 0; c < dev->pendingClears.size(); c++) {
         PendingClear &clear = dev->pendingClears[c];
         if (clear.view != view || !(clear.aspects & aspect))
            continue;
         info->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
         info->clearValue = clear.value;
         clear.aspects &= ~aspect;
         if (!clear.aspects)
            dev->pendingClears.erase(dev->pendingClears.begin() + c);
         return;
      }
   };
   for (uint32_t i = 0; i < colors; i++) {
      color[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      color[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      color[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      if (View *view = dev->rtv[i]) {
         color[i].imageView = view_get(view);
         if (!color[i].imageView)
            return false;
         take_clear(view, VK_IMAGE_ASPECT_COLOR_BIT, &color[i]);
      }
   }
   VkRenderingInfo info = {VK_STRUCTURE_TYPE_RENDERING_INFO};
   nvk_tir_rendering_info tir = {VK_STRUCTURE_TYPE_NVK_TIR_RENDERING_INFO_MESA};
   const auto tir_samples = colors ? dev->caps->tirColorSamples : dev->caps->tirSamples;
   if (dev->rasterizer && (tir_samples & dev->rasterizer->samples)) {
      tir.rasterSamples = dev->rasterizer->samples;
      info.pNext = &tir;
   }
   if (dev->rasterizer && dev->rasterizer->forceSampleCount &&
       dev->rasterizer->samples == VK_SAMPLE_COUNT_1_BIT && storageSamples > 1) {
      tir.rasterSamples = VK_SAMPLE_COUNT_1_BIT;
      info.pNext = &tir;
   }
   info.renderArea = {{0, 0}, {width, height}};
   info.layerCount = layers;
   info.colorAttachmentCount = colors;
   info.pColorAttachments = color;
   if (View *view = dev->dsv) {
      depth.imageView = stencil.imageView = view_get(view);
      if (!depth.imageView)
         return false;
      depth.imageLayout = stencil.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      depth.storeOp = stencil.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      take_clear(view, VK_IMAGE_ASPECT_DEPTH_BIT, &depth);
      info.pDepthAttachment = &depth;
      if (view->formatFlags & FMT_STENCIL) {
         take_clear(view, VK_IMAGE_ASPECT_STENCIL_BIT, &stencil);
         info.pStencilAttachment = &stencil;
      }
   }
   VkCommandBuffer cmd = cmd_draw(dev);
   if (!cmd)
      return false;
   dev->vk.CmdBeginRendering(cmd, &info);
   dev->rendering = true;
   if (trace_timing_enabled()) ++dev->stats.renderPasses;
   query_pass_begin(dev, cmd);
   if (dev->renderWidth != width || dev->renderHeight != height || dev->boundColorCount != colors)
      dev->dirty |= DIRTY_SCISSORS | DIRTY_BLEND;
   dev->renderWidth = width;
   dev->renderHeight = height;
   dev->boundColorCount = colors;
   return true;
}

static UINT patch_points(D3D10_DDI_PRIMITIVE_TOPOLOGY topology)
{
   const UINT value = UINT(topology);
   if (value < D3D11_DDI_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST ||
       value > D3D11_DDI_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) return 0;
   return value - D3D11_DDI_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1;
}

static void emit_state(Device *dev, VkCommandBuffer cmd)
{
   const VulkanCaps &caps = *dev->caps;
   const uint32_t dirty = dev->dirty;
   const auto &vk = dev->vk;

   if (dirty & DIRTY_STATIC) {
      if (caps.tessellationShader)
         vk.CmdSetTessellationDomainOriginEXT(cmd, VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT);
      if (caps.transformFeedback) vk.CmdSetRasterizationStreamEXT(cmd, 0);
      vk.CmdSetLineWidth(cmd, 1.0f);
      if (caps.bresenhamLines) vk.CmdSetLineStippleEnableEXT(cmd, VK_FALSE);
      vk.CmdSetDepthBoundsTestEnable(cmd, VK_FALSE);
      vk.CmdSetAlphaToOneEnableEXT(cmd, VK_FALSE);
   }

   if (dirty & (DIRTY_STATIC | DIRTY_SHADERS | DIRTY_VIEWPORTS)) {
      const Shader *gs = dev->stage[STAGE_GS].shader;
      vk.CmdSetRasterizerDiscardEnable(cmd, gs && gs->so && (gs->so->discardRaster || (gs->so->stride && !dev->viewportCount)));
   }
   if (dirty & (DIRTY_RASTERIZER | DIRTY_BLEND | DIRTY_STATIC)) {
      const auto samples = dev->rasterizer ? dev->rasterizer->samples : VK_SAMPLE_COUNT_1_BIT;
      const auto tir_samples = dev->boundColorCount ? dev->caps->tirColorSamples : dev->caps->tirSamples;
      const auto targetSamples = dev->boundColorCount || dev->dsv ? dev->renderSamples :
         (tir_samples & samples ? VK_SAMPLE_COUNT_1_BIT : samples);
      vk.CmdSetRasterizationSamplesEXT(cmd, targetSamples);
      if (caps.sampleLocations) {
         const bool centered = dev->renderCenteredSamples ||
            (targetSamples > VK_SAMPLE_COUNT_1_BIT && dev->rasterizer && dev->rasterizer->legacyCenterSamples);
         vk.CmdSetSampleLocationsEnableEXT(cmd, centered);
         if (centered) {
            VkSampleLocationEXT locations[8];
            for (auto &location : locations) location = {0.5f, 0.5f};
            VkSampleLocationsInfoEXT info = {VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT};
            info.sampleLocationsPerPixel = targetSamples;
            info.sampleLocationGridSize = {1, 1};
            info.sampleLocationsCount = targetSamples;
            info.pSampleLocations = locations;
            vk.CmdSetSampleLocationsEXT(cmd, &info);
         }
      }
      // D3D11 ignores the output-merger sample mask for UAV-only rasterization.
      const VkSampleMask sample_mask = dev->boundColorCount || dev->dsv ? dev->sampleMask : ~0u;
      vk.CmdSetSampleMaskEXT(cmd, targetSamples, &sample_mask);
   }
   if (dirty & DIRTY_TOPOLOGY) {
      VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      bool strip = false;
      switch (dev->topology) {
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_POINTLIST: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP:
         topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; strip = true; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
         topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; strip = true; break;
      case legacy_triangle_fan: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
      case legacy_line_list: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
      case legacy_line_strip: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY; strip = true; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY; strip = true; break;
      default:
         if (UINT points = patch_points(dev->topology)) {
            topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
            vk.CmdSetPatchControlPointsEXT(cmd, points);
         }
         break;
      }
      vk.CmdSetPrimitiveTopology(cmd, topology);
      vk.CmdSetPrimitiveRestartEnable(cmd, strip);   /* strip-cut index, always on in D3D10 */
   }
   if (caps.bresenhamLines && (dirty & (DIRTY_TOPOLOGY | DIRTY_RASTERIZER))) {
      const bool legacy = dev->topology == legacy_line_list || dev->topology == legacy_line_strip;
      const bool smooth = legacy && dev->rasterizer && dev->rasterizer->legacySmoothLine;
      vk.CmdSetLineRasterizationModeEXT(cmd, smooth ? VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT :
         legacy ? VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT : VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
   }

   if (dirty & DIRTY_RASTERIZER) {
      static constexpr D3D10_DDI_RASTERIZER_DESC defaults = {
         D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE};
      static constexpr auto defaultState = RasterizerState::encode(defaults);
      nvk_tgd3d_raster_state scratch;
      const auto *packet = &defaultState;
      if (dev->rasterizer) {
         if (dev->rasterizer->encoded.version) {
            packet = &dev->rasterizer->encoded;
            // Reuse the packet directly on the normal capable device. The
            // capability decision stays here; never modify the owned template.
            if (!caps.depthClamp && packet->depth_clamp_enable) {
               scratch = *packet;
               scratch.depth_clamp_enable = VK_FALSE;
               packet = &scratch;
            }
         } else {
            scratch = RasterizerState::encode(dev->rasterizer->desc);
            scratch.depth_clamp_enable &= caps.depthClamp;
            if (dev->rasterizer->exactUnormBias) {
               scratch.depth_bias = dev->rasterizer->depthBiasUnorm;
               scratch.depth_bias_enable = scratch.depth_bias != 0.0f || scratch.slope_bias != 0.0f;
            }
            packet = &scratch;
         }
      }
      const auto &state = *packet;
      const bool packed = vk.SetRasterState &&
         vk.SetRasterState(dev->vkdev, cmd, sizeof(state), &state);
      if (!packed) {
         vk.CmdSetCullMode(cmd, state.cull_mode);
         vk.CmdSetFrontFace(cmd, VkFrontFace(state.front_face));
         vk.CmdSetPolygonModeEXT(cmd, VkPolygonMode(state.polygon_mode));
         vk.CmdSetDepthBiasEnable(cmd, state.depth_bias_enable);
         vk.CmdSetDepthBias(cmd, state.depth_bias, state.depth_bias_clamp, state.slope_bias);
         vk.CmdSetDepthClampEnableEXT(cmd, state.depth_clamp_enable);
         vk.CmdSetDepthClipEnableEXT(cmd, state.depth_clip_enable);
      }
      const bool exactBias = dev->rasterizer && dev->rasterizer->exactUnormBias;
      if (exactBias) {
         // Keep the existing packet ABI and fast emission of the other states.
         // Both packet and ordinary vkCmdSetDepthBias reset representation, so
         // changing back to D3D10/11 (or zero bias) cannot inherit this override.
         const VkDepthBiasRepresentationInfoEXT representation = {
            VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT, nullptr,
            VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT, VK_TRUE};
         const VkDepthBiasInfoEXT bias = {VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, &representation,
            state.depth_bias, state.depth_bias_clamp, state.slope_bias};
         vk.CmdSetDepthBias2EXT(cmd, &bias);
      }
      trace(TGD3D_TRACE_PACKED_STATE, S_OK, NVK_TGD3D_STATE_RASTER_BIT, (packed ? 1 : 7) + exactBias);
   }

   if (dirty & DIRTY_DEPTH_STENCIL) {
      static constexpr auto defaults = [] {
         D3D10_DDI_DEPTH_STENCIL_DESC d{};
         d.DepthEnable = TRUE;
         d.DepthWriteMask = D3D10_DDI_DEPTH_WRITE_MASK_ALL;
         d.DepthFunc = D3D10_DDI_COMPARISON_LESS;
         return DepthStencilState::encode(d);
      }();
      nvk_tgd3d_depth_stencil_state local;
      const auto *packet = &defaults;
      if (dev->depthStencil) {
         if (dev->depthStencil->encoded.version) {
            packet = &dev->depthStencil->encoded;
         } else {
            local = DepthStencilState::encode(dev->depthStencil->desc);
            packet = &local;
         }
      }
      const UINT readOnly = dev->dsv ? dev->dsv->dsvFlags : 0;
      if (dev->stencilRef || (readOnly & (D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH |
                                        D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL))) {
         if (packet != &local) local = *packet;
         if (readOnly & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH) local.depth_write = 0;
         if (readOnly & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL) local.write_mask = 0;
         local.reference = dev->stencilRef;
         packet = &local;
      }
      const auto &state = *packet;
      bool packed = false;
      if (vk.SetDepthStencilState)
         packed = vk.SetDepthStencilState(dev->vkdev, cmd, sizeof(state), &state);
      if (!packed) {
         vk.CmdSetDepthTestEnable(cmd, state.depth_test);
         vk.CmdSetDepthWriteEnable(cmd, state.depth_write);
         vk.CmdSetDepthCompareOp(cmd, (VkCompareOp)state.depth_compare);
         vk.CmdSetStencilTestEnable(cmd, state.stencil_test);
         vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)state.front[0],
                            (VkStencilOp)state.front[1], (VkStencilOp)state.front[2], (VkCompareOp)state.front[3]);
         vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)state.back[0],
                            (VkStencilOp)state.back[1], (VkStencilOp)state.back[2], (VkCompareOp)state.back[3]);
         vk.CmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, state.read_mask);
         vk.CmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, state.write_mask);
         vk.CmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, state.reference);
      }
      trace(TGD3D_TRACE_PACKED_STATE, S_OK, NVK_TGD3D_STATE_DEPTH_STENCIL_BIT, packed ? 1 : 9);
   }

   if (dirty & DIRTY_BLEND) {
      const BlendState *state = dev->blend;
      const bool logic = state && state->logicOpEnabled;
      const uint32_t count = dev->boundColorCount;
      VkBool32 enables[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
      VkColorBlendEquationEXT equations[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
      VkColorComponentFlags masks[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
      const VkColorBlendEquationEXT replace = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO,
         VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
      for (uint32_t i = 0; i < count; i++) {
         const View *view = dev->rtv[i];
         const uint16_t flags = view ? view->formatFlags : 0;
         /* Integer targets cannot blend; X8 targets never store alpha. */
         enables[i] = state && state->desc.BlendEnable[i] && !(flags & (FMT_UINT | FMT_SINT));
         equations[i] = state ? state->equations[i] : replace;
         masks[i] = state ? state->desc.RenderTargetWriteMask[i] : 0xf;
         if (flags & FMT_ALPHA_ONE)
            masks[i] &= ~VK_COLOR_COMPONENT_A_BIT;
      }
      const bool coverage = count && state && state->desc.AlphaToCoverageEnable;
      bool packed = false;
      if (count == 1 && vk.SetSingleBlendState) {
         const auto &eq = equations[0];
         nvk_tgd3d_single_blend_state packet = {
            NVK_TGD3D_STATE_VERSION, sizeof(packet), NVK_TGD3D_STATE_SINGLE_BLEND_BIT,
            logic, logic ? (uint32_t)state->logicOp : (uint32_t)VK_LOGIC_OP_COPY, coverage,
            {}, enables[0],
            {(uint32_t)eq.srcColorBlendFactor, (uint32_t)eq.dstColorBlendFactor, (uint32_t)eq.colorBlendOp,
             (uint32_t)eq.srcAlphaBlendFactor, (uint32_t)eq.dstAlphaBlendFactor, (uint32_t)eq.alphaBlendOp},
            masks[0],
         };
         memcpy(packet.constants, dev->blendFactor, sizeof(packet.constants));
         packed = vk.SetSingleBlendState(dev->vkdev, cmd, sizeof(packet), &packet);
      }
      if (!packed) {
         vk.CmdSetLogicOpEnableEXT(cmd, logic);
         if (logic)
            vk.CmdSetLogicOpEXT(cmd, state->logicOp);
         if (count) {
            vk.CmdSetColorBlendEnableEXT(cmd, 0, count, enables);
            vk.CmdSetColorBlendEquationEXT(cmd, 0, count, equations);
            vk.CmdSetColorWriteMaskEXT(cmd, 0, count, masks);
         }
         vk.CmdSetBlendConstants(cmd, dev->blendFactor);
         vk.CmdSetAlphaToCoverageEnableEXT(cmd, coverage);
      }
      trace(TGD3D_TRACE_PACKED_STATE, S_OK, NVK_TGD3D_STATE_SINGLE_BLEND_BIT,
            packed ? 1 : 3 + (logic ? 1 : 0) + (count ? 3 : 0));
   }

   const uint32_t viewport_count = std::max(1u, std::min(dev->viewportCount, caps.maxViewports));
   if (dirty & DIRTY_VIEWPORTS) {
      VkViewport viewports[16];
      for (uint32_t i = 0; i < viewport_count; i++) {
         if (!dev->viewportCount) { viewports[i] = {0, 0, 1, 1, 0, 1}; continue; }
         const D3D10_DDI_VIEWPORT &v = dev->viewports[i];
         /* Negative height: Direct3D clip space has +Y up. */
         viewports[i] = {(float)v.TopLeftX, (float)v.TopLeftY + (float)v.Height, (float)v.Width,
                         -(float)v.Height, v.MinDepth, v.MaxDepth};
      }
      vk.CmdSetViewportWithCount(cmd, viewport_count, viewports);
   }
   if (dirty & (DIRTY_SCISSORS | DIRTY_VIEWPORTS)) {
      VkRect2D rects[16];
      const bool enabled = dev->rasterizer && dev->rasterizer->desc.ScissorEnable;
      for (uint32_t i = 0; i < viewport_count; i++) {
         rects[i] = {{0, 0}, {dev->renderWidth, dev->renderHeight}};
         if (!dev->viewportCount) { rects[i].extent = {0, 0}; continue; }
         if (!enabled)
            continue;
         if (i >= dev->scissorCount) {
            rects[i].extent = {0, 0};
            continue;
         }
         const D3D10_DDI_RECT &r = dev->scissors[i];
         const LONG left = r.left < 0 ? 0 : r.left, top = r.top < 0 ? 0 : r.top;
         const LONG right = r.right > (LONG)dev->renderWidth ? (LONG)dev->renderWidth : r.right;
         const LONG bottom = r.bottom > (LONG)dev->renderHeight ? (LONG)dev->renderHeight : r.bottom;
         rects[i].offset = {left, top};
         rects[i].extent = {right > left ? (uint32_t)(right - left) : 0,
                            bottom > top ? (uint32_t)(bottom - top) : 0};
         if (right <= left || bottom <= top)
            rects[i].offset = {0, 0};
      }
      vk.CmdSetScissorWithCount(cmd, viewport_count, rects);
   }

   if (!(dirty & (DIRTY_VERTEX_INPUT | DIRTY_VERTEX_BUFFERS)))
      return;

   const ElementLayout *layout = dev->inputLayout;
   uint32_t slot_mask = 0;
   if (layout)
      for (UINT i = 0; i < layout->count; i++)
         slot_mask |= 1u << layout->elements[i].InputSlot;
   if (dirty & DIRTY_VERTEX_INPUT) {
      VkVertexInputBindingDescription2EXT bindings[16];
      VkVertexInputAttributeDescription2EXT attributes[32];
      uint32_t binding_count = 0, attribute_count = 0;
      uint32_t seen_bindings = 0;
      for (UINT i = 0; layout && i < layout->count; i++) {
         const auto &e = layout->elements[i];
         VkVertexInputAttributeDescription2EXT &a = attributes[attribute_count++];
         a = {VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
         a.location = e.InputRegister;
         a.binding = e.InputSlot;
         a.format = layout->vkFormat(i);
         a.offset = e.AlignedByteOffset;
         const uint32_t slot = 1u << e.InputSlot;
         if (seen_bindings & slot)
            continue;
         seen_bindings |= slot;
         VkVertexInputBindingDescription2EXT &b = bindings[binding_count++];
         b = {VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
         b.binding = e.InputSlot;
         b.stride = dev->vb[e.InputSlot].stride;
         b.divisor = 1;
         if (e.InputSlotClass == D3D10_DDI_INPUT_PER_INSTANCE_DATA) {
            b.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
            if (e.InstanceDataStepRate != 1 && caps.instanceDivisor &&
                (e.InstanceDataStepRate || caps.instanceZeroDivisor))
               b.divisor = e.InstanceDataStepRate;
         } else {
            b.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
         }
      }
      vk.CmdSetVertexInputEXT(cmd, binding_count, bindings, attribute_count, attributes);
   }
   if ((dirty & (DIRTY_VERTEX_BUFFERS | DIRTY_VERTEX_INPUT)) && slot_mask) {
      VkBuffer buffers[16];
      VkDeviceSize offsets[16], sizes[16], strides[16];
      const uint32_t count = 32 - __builtin_clz(slot_mask);
      for (uint32_t i = 0; i < count; i++) {
         const VertexBinding &vb = dev->vb[i];
         Resource *res = vb.buffer;
         if (res && res->slice && vb.offset < res->size) {
            buffers[i] = res->slice.buffer();
            offsets[i] = res->slice.offset + vb.offset;
            sizes[i] = res->size - vb.offset;
            res->sliceLastUse = dev->recordingSeq();
         } else {
            buffers[i] = VK_NULL_HANDLE;     /* an unbound stream reads zero */
            offsets[i] = 0;
            sizes[i] = VK_WHOLE_SIZE;
         }
         strides[i] = vb.stride;
      }
      auto &last = dev->emittedVB;
      const size_t handles = count * sizeof(*buffers), bytes = count * sizeof(*offsets);
      if (last.count != count || std::memcmp(last.buffers, buffers, handles) ||
          std::memcmp(last.offsets, offsets, bytes) || std::memcmp(last.sizes, sizes, bytes) ||
          std::memcmp(last.strides, strides, bytes)) {
         vk.CmdBindVertexBuffers2(cmd, 0, count, buffers, offsets, sizes, strides);
         last.count = count;
         std::memcpy(last.buffers, buffers, handles);
         std::memcpy(last.offsets, offsets, bytes);
         std::memcpy(last.sizes, sizes, bytes);
         std::memcpy(last.strides, strides, bytes);
         if (trace_timing_enabled()) ++dev->frame.vertexBinds;
      }
   }
}

static bool bind_shaders(Device *dev, VkCommandBuffer cmd)
{
   Shader *vs = dev->stage[STAGE_VS].shader;
   Shader *gs = dev->stage[STAGE_GS].shader;
   Shader *ps = dev->stage[STAGE_PS].shader;
   Shader *hs = dev->stage[STAGE_HS].shader;
   Shader *ds = dev->stage[STAGE_DS].shader;
   if (!vs)
      return false;
   uint32_t vs_key = 0;
   // Low16 encode output numeric classes, bit31 encodes dual-source. The
   // previously unused high bits distinguish the actual storage sample count.
   uint64_t ps_key = uint64_t(dev->renderSamples - 1) << 32;
   if (dev->renderSamples > VK_SAMPLE_COUNT_1_BIT && dev->rasterizer &&
       dev->rasterizer->forceSampleCount && dev->rasterizer->samples == VK_SAMPLE_COUNT_1_BIT)
      ps_key |= PS_FORCED_SINGLE_COVERAGE_BIT;
   if (dev->inputLayout) {
      for (uint32_t mask = vs->inputRegisters; mask; mask &= mask - 1) {
         const uint32_t reg = __builtin_ctz(mask);
         vs_key |= dev->inputLayout->numericClasses & (3u << (2 * reg));
      }
   }
   if (ps) {
      for (uint32_t mask = ps->outputRegisters; mask; mask &= mask - 1) {
         const uint32_t reg = __builtin_ctz(mask);
         const View *view = dev->rtv[reg];
         if (view)
            ps_key |= ((view->formatFlags & FMT_UINT) ? 1u : (view->formatFlags & FMT_SINT) ? 2u : 0u)
                      << (2 * reg);
      }
      if (blend_uses_dual_source(dev->blend))
         ps_key |= 1u << 31;
   }
   VkShaderEXT handles[GRAPHICS_STAGE_COUNT]{};
   const bool passthrough = gs && gs->soPassthrough;
   if (passthrough && !ds) handles[STAGE_VS] = shader_variant(vs, vs_key, gs->so);
   else handles[STAGE_VS] = shader_variant(vs, vs_key);
   if (gs && !passthrough) handles[STAGE_GS] = shader_variant(gs, 0);
   if (ps) handles[STAGE_PS] = shader_variant(ps, ps_key);
   if (hs && ds) {
      handles[STAGE_HS] = shader_variant(hs, 0);
      handles[STAGE_DS] = passthrough ? shader_variant(ds, hs->tessIoMask, gs->so) : shader_variant(ds, hs->tessIoMask);
   }
   if (!handles[STAGE_VS] || (gs && !passthrough && !handles[STAGE_GS]) || (ps && !handles[STAGE_PS]) ||
       (hs && (!handles[STAGE_HS] || !handles[STAGE_DS])))
      return false;
   VkShaderStageFlagBits stages[GRAPHICS_STAGE_COUNT];
   VkShaderEXT shaders[GRAPHICS_STAGE_COUNT];
   uint32_t count = 0;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      if (!dev->caps->graphicsStageSupported(s))
         continue;
      if (dev->stage[s].bound == handles[s] && !(dev->dirty & DIRTY_STATIC))
         continue;
      stages[count] = (VkShaderStageFlagBits)graphics_stage_flag(s);
      shaders[count++] = handles[s];
      dev->stage[s].bound = handles[s];
   }
   if (count)
      dev->vk.CmdBindShadersEXT(cmd, count, stages, shaders);
   return true;
}

/* Returns the command buffer positioned inside a render pass with all bound
 * state applied, or null when Direct3D defines the draw as a no-op. */
static VkCommandBuffer prepare_draw(Device *dev, bool indexed)
{
   if (FAILED(dev->lost) || !dev->stage[STAGE_VS].shader)
      return VK_NULL_HANDLE;
   const Shader *hs = dev->stage[STAGE_HS].shader, *ds = dev->stage[STAGE_DS].shader;
   const UINT points = patch_points(dev->topology);
   if (points || hs || ds) {
      if (!points || !hs || !ds || points != hs->inputControlPoints || hs->tessDomain != ds->tessDomain)
         return VK_NULL_HANDLE;
   }
   if (indexed && (!dev->indexBuffer || !dev->indexBuffer->slice))
      return VK_NULL_HANDLE;
   uint64_t slots = 0;
   for (UINT s = 0; s < GRAPHICS_STAGE_COUNT; ++s)
      if (const Shader *sh = dev->stage[s].shader) slots |= sh->uavMask;
   const Shader *gs = dev->stage[STAGE_GS].shader;
   const bool capturing = gs && gs->so && gs->so->stride && dev->soTargets[0];
   if (!dev->viewportCount && !slots && !capturing) return VK_NULL_HANDLE;
   flush_pending_clears(dev, dev->dsv ? dev->dsv : dev->rtv[0]);
   ImageStorage *writes[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT + 1 + D3D_UAV_SLOTS];
   UINT count = 0;
   for (UINT i = 0; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
      if (dev->rtv[i]) writes[count++] = &dev->rtv[i]->res->storage;
   if (dev->dsv) writes[count++] = &dev->dsv->res->storage;
   const UINT attachments = count;
   if (attachments && dev->rasterizer && dev->rasterizer->samples > VK_SAMPLE_COUNT_1_BIT &&
       (dev->dsv || !(dev->caps->tirColorSamples & dev->rasterizer->samples))) {
      // Older NVK and other Vulkan implementations retain the original
      // rejection. The separate private query proves the color-TIR contract.
      trace_message("Forced multisampling with an attachment is unsupported");
      return VK_NULL_HANDLE;
   }
   for (uint64_t mask = slots; mask; mask &= mask - 1) {
      const View *v = dev->graphicsUav[__builtin_ctzll(mask)];
      if (v && v->res->kind == ResKind::Image) writes[count++] = &v->res->storage;
   }
   if (!prepare_image_writes(dev, writes, count))
      return VK_NULL_HANDLE;
   prepare_reads(dev);
   // SO targets may have been read as vertex/indirect data in the preceding
   // draw. Order those reads as well as earlier SO writes before capturing.
   if (capturing) end_rendering(dev);
   if (slots) {
      // UAVs can read and write in the same draw, including after an SRV or
      // indirect read in the previous draw. Complete these uses before the pass.
      end_rendering(dev);
      for (UINT i = attachments; i < count; ++i)
         image_use(dev, *writes[i], false);
   } else if (!capturing) {
      barrier_for_read(dev, dev->bufferWriteSerial);
   }
   if (FAILED(dev->lost) || (!dev->rendering && !begin_rendering(dev, slots || capturing)))
      return VK_NULL_HANDLE;
   VkCommandBuffer cmd = cmd_draw(dev);
   if (!cmd)
      return VK_NULL_HANDLE;
   constexpr uint32_t shaderState = DIRTY_SHADERS | DIRTY_RASTERIZER | DIRTY_BLEND | DIRTY_VERTEX_INPUT | DIRTY_STATIC;
   if ((dev->dirty & shaderState) && !bind_shaders(dev, cmd))
      return VK_NULL_HANDLE;
   emit_state(dev, cmd);
   if (!bind_constant_buffers(dev, cmd))
      return VK_NULL_HANDLE;
   if (!bind_textures(dev, cmd))
      return VK_NULL_HANDLE;
   if (slots && (dev->dirty & DIRTY_GRAPHICS_UAVS) && !bind_graphics_uavs(dev, cmd))
      return VK_NULL_HANDLE;
   if (indexed && (dev->dirty & DIRTY_INDEX_BUFFER)) {
      Resource *res = dev->indexBuffer;
      const VkBuffer buffer = res->slice.buffer();
      const VkDeviceSize offset = res->slice.offset + dev->indexOffset;
      const auto type = dev->indexFormat == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
      if (buffer != dev->emittedIB || offset != dev->emittedIBOffset || type != dev->emittedIBType) {
         dev->vk.CmdBindIndexBuffer(cmd, buffer, offset, type);
         dev->emittedIB = buffer;
         dev->emittedIBOffset = offset;
         dev->emittedIBType = type;
         if (trace_timing_enabled()) ++dev->frame.indexBinds;
      }
      dev->dirty &= ~DIRTY_INDEX_BUFFER;
   }
   if (indexed)
      dev->indexBuffer->sliceLastUse = dev->recordingSeq();
   for (uint64_t mask = slots; mask; mask &= mask - 1) {
      View *v = dev->graphicsUav[__builtin_ctzll(mask)];
      if (!v) continue;
      if (v->res->kind == ResKind::Image) {
         image_use(dev, v->res->storage, true);
      } else {
         v->res->sliceLastUse = v->res->sliceLastWrite = dev->recordingSeq();
         buffer_written(dev);
      }
   }
   if (FAILED(dev->lost)) return VK_NULL_HANDLE;
   dev->dirty &= DIRTY_INDEX_BUFFER;
   if (trace_timing_enabled()) ++dev->stats.draws;
   return cmd;
}

/* Scope feedback to one draw. A pass split, failed state bind or internal
 * blit cannot leave feedback active. The next draw resumes the GPU cursor. */
template<typename DrawCommand>
static void record_draw(Device *dev, bool indexed, DrawCommand draw)
{
   VkCommandBuffer cmd = prepare_draw(dev, indexed);
   if (!cmd) return;
   Shader *gs = dev->stage[STAGE_GS].shader;
   Resource *target = dev->soTargets[0];
   if (!gs || !gs->so || !gs->so->stride || !target) {
      draw(cmd);
      return;
   }
   VkBuffer buffer = target->slice.buffer(), counter = target->soCounter.buffer();
   dev->vk.CmdBindTransformFeedbackBuffersEXT(cmd, 0, 1, &buffer, &target->slice.offset, &target->size);
   dev->vk.CmdBeginTransformFeedbackEXT(cmd, 0, 1, &counter, &target->soCounter.offset);
   draw(cmd);
   dev->vk.CmdEndTransformFeedbackEXT(cmd, 0, 1, &counter, &target->soCounter.offset);
   target->soVertexStride = gs->so->stride;
   target->soCounterLastUse = target->sliceLastUse = target->sliceLastWrite = dev->recordingSeq();
   buffer_written(dev);
}

static void APIENTRY Draw(D3D10DDI_HDEVICE hDevice, UINT count, UINT start)
{
   Device *dev = D(hDevice);
   RemovalOnlyErrorScope errors(dev);
   record_draw(dev, false, [&](VkCommandBuffer cmd) { dev->vk.CmdDraw(cmd, count, 1, start, 0); });
}

static void APIENTRY DrawIndexed(D3D10DDI_HDEVICE hDevice, UINT count, UINT start, INT base)
{
   Device *dev = D(hDevice);
   RemovalOnlyErrorScope errors(dev);
   record_draw(dev, true, [&](VkCommandBuffer cmd) { dev->vk.CmdDrawIndexed(cmd, count, 1, start, base, 0); });
}

static void APIENTRY DrawInstanced(D3D10DDI_HDEVICE hDevice, UINT count, UINT instances, UINT start,
                                   UINT start_instance)
{
   Device *dev = D(hDevice);
   RemovalOnlyErrorScope errors(dev);
   record_draw(dev, false, [&](VkCommandBuffer cmd) { dev->vk.CmdDraw(cmd, count, instances, start, start_instance); });
}

static void APIENTRY DrawIndexedInstanced(D3D10DDI_HDEVICE hDevice, UINT count, UINT instances,
                                          UINT start, INT base, UINT start_instance)
{
   Device *dev = D(hDevice);
   RemovalOnlyErrorScope errors(dev);
   record_draw(dev, true, [&](VkCommandBuffer cmd) { dev->vk.CmdDrawIndexed(cmd, count, instances, start, base, start_instance); });
}

static void draw_indirect(Device *dev, Resource *args, UINT offset, bool indexed)
{
   RemovalOnlyErrorScope errors(dev);
   if (FAILED(dev->lost))
      return;
   const VkDeviceSize bytes = indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
   if (!args || args->dev != dev || args->kind != ResKind::Buffer || !args->slice ||
       !(args->misc & D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS) ||
       (offset & 3) || offset > args->size || bytes > args->size - offset ||
       offset > args->slice.size || bytes > args->slice.size - offset ||
       runtime_is_offered(resource_runtime(args))) {
      TG_ERROR(dev, E_INVALIDARG);
      return;
   }
   if (!dev->caps->drawIndirectFirstInstance) {
      TG_ERROR(dev, DXGI_ERROR_UNSUPPORTED);
      return;
   }
   /* The argument buffer stays on the GPU. prepare_draw orders preceding
    * buffer writes before indirect reads; retirement follows the same real
    * completion sequence as vertex/index buffers, including after renaming. */
   record_draw(dev, indexed, [&](VkCommandBuffer cmd) {
      args->sliceLastUse = dev->recordingSeq();
      if (indexed)
         dev->vk.CmdDrawIndexedIndirect(cmd, args->slice.buffer(), args->slice.offset + offset, 1, bytes);
      else
         dev->vk.CmdDrawIndirect(cmd, args->slice.buffer(), args->slice.offset + offset, 1, bytes);
   });
}

void APIENTRY DrawIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset)
{
   draw_indirect(D(device), static_cast<Resource *>(args.pDrvPrivate), offset, false);
}

void APIENTRY DrawIndexedIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset)
{
   draw_indirect(D(device), static_cast<Resource *>(args.pDrvPrivate), offset, true);
}

static void APIENTRY DrawAuto(D3D10DDI_HDEVICE hDevice)
{
   Device *dev = D(hDevice);
   if (FAILED(dev->lost))
      return;
   RemovalOnlyErrorScope errors(dev);
   if (!dev->caps || !dev->caps->transformFeedback) { TG_ERROR(dev, E_NOTIMPL); return; }
   const VertexBinding &vb = dev->vb[0];
   Resource *source = vb.buffer;
   if (!source || !source->soCounter || !source->soVertexStride) return;
   record_draw(dev, false, [&](VkCommandBuffer cmd) {
      source->sliceLastUse = source->soCounterLastUse = dev->recordingSeq();
      dev->vk.CmdDrawIndirectByteCountEXT(cmd, 1, 0, source->soCounter.buffer(), source->soCounter.offset,
                                          vb.offset, source->soVertexStride);
   });
}

/* ------------------------------------------------------------------ */

static void clear_view(Device *dev, View *view, VkImageAspectFlags aspects, const VkClearValue &value)
{
   if (!view || view->res->kind != ResKind::Image)
      return;
   if (dev->rendering) {
      /* Clear inside the open pass when the view is one of its attachments. */
      VkClearAttachment attachment = {};
      attachment.aspectMask = aspects;
      attachment.clearValue = value;
      bool bound = view == dev->dsv;
      for (uint32_t i = 0; i < dev->boundColorCount && !bound; i++) {
         if (dev->rtv[i] == view) {
            attachment.colorAttachment = i;
            bound = true;
         }
      }
      if (bound && view->width == dev->renderWidth && view->height == dev->renderHeight) {
         const VkClearRect rect = {{{0, 0}, {dev->renderWidth, dev->renderHeight}}, 0, view->layers};
         dev->vk.CmdClearAttachments(dev->cmd, 1, &attachment, 1, &rect);
         return;
      }
      end_rendering(dev);
   }
   for (auto &clear : dev->pendingClears) {
      if (clear.view == view) {
         if (aspects & VK_IMAGE_ASPECT_COLOR_BIT)
            clear.value = value;
         if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
            clear.value.depthStencil.depth = value.depthStencil.depth;
         if (aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
            clear.value.depthStencil.stencil = value.depthStencil.stencil;
         clear.aspects |= aspects;
         return;
      }
   }
   dev->pendingClears.push_back({view, value, aspects});
}

static void APIENTRY ClearRenderTargetView(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRENDERTARGETVIEW hView,
                                           FLOAT color[4])
{
   Device *dev = D(hDevice);
   View *view = static_cast<View *>(hView.pDrvPrivate);
   VkClearValue value = {};
   if (view->formatFlags & FMT_UINT) {
      for (int i = 0; i < 4; i++)
         value.color.uint32[i] = color[i] <= 0.0f ? 0u : (uint32_t)color[i];
   } else if (view->formatFlags & FMT_SINT) {
      for (int i = 0; i < 4; i++)
         value.color.int32[i] = (int32_t)color[i];
   } else {
      memcpy(value.color.float32, color, sizeof(float) * 4);
      if (view->formatFlags & FMT_ALPHA_ONE)
         value.color.float32[3] = 1.0f;
   }
   clear_view(dev, view, VK_IMAGE_ASPECT_COLOR_BIT, value);
}

static void APIENTRY ClearDepthStencilView(D3D10DDI_HDEVICE hDevice, D3D10DDI_HDEPTHSTENCILVIEW hView,
                                           UINT flags, FLOAT depth, UINT8 stencil)
{
   Device *dev = D(hDevice);
   View *view = static_cast<View *>(hView.pDrvPrivate);
   VkImageAspectFlags aspects = 0;
   if ((flags & D3D10_DDI_CLEAR_DEPTH) && !(view->dsvFlags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH))
      aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
   if ((flags & D3D10_DDI_CLEAR_STENCIL) && (view->formatFlags & FMT_STENCIL) &&
       !(view->dsvFlags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL))
      aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
   if (!aspects)
      return;
   VkClearValue value = {};
   value.depthStencil = {depth, stencil};
   clear_view(dev, view, aspects, value);
}

void draw_fill_table(D3D10DDI_DEVICEFUNCS *t, CommonDdi mode)
{
   TGD3D_COMMON_ENTRY(t, pfnDraw, Draw, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawIndexed, DrawIndexed, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawInstanced, DrawInstanced, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawIndexedInstanced, DrawIndexedInstanced, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawAuto, DrawAuto, mode);
   TGD3D_COMMON_ENTRY(t, pfnClearRenderTargetView, ClearRenderTargetView, mode);
   TGD3D_COMMON_ENTRY(t, pfnClearDepthStencilView, ClearDepthStencilView, mode);
}

}
