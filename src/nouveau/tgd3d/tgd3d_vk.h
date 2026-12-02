/* SPDX-License-Identifier: MIT
 *
 * Vulkan entry points used by the native D3D10 UMD. The UMD talks to the
 * Vulkan driver through its API and paired Mesa-internal structures for
 * runtime-owned memory, queue/fence transport, pitch and embedded admission.
 */
#ifndef TGD3D_VK_H
#define TGD3D_VK_H

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <windows.h>
#include <vulkan/vulkan.h>
#include <stdint.h>
#include "vulkan/util/vk_wsi_win32_runtime.h"
#include "vulkan/util/vk_internal_exts.h"

struct disk_cache;

namespace tgd3d {

#define TGD3D_VK_INSTANCE_FUNCS(X) \
   X(DestroyInstance) \
   X(EnumeratePhysicalDevices) \
   X(GetPhysicalDeviceProperties2) \
   X(GetPhysicalDeviceFeatures2) \
   X(GetPhysicalDeviceMemoryProperties) \
   X(GetPhysicalDeviceQueueFamilyProperties) \
   X(GetPhysicalDeviceFormatProperties) \
   X(GetPhysicalDeviceImageFormatProperties2) \
   X(EnumerateDeviceExtensionProperties) \
   X(CreateDevice) \
   X(GetDeviceProcAddr)

#define TGD3D_VK_DEVICE_FUNCS(X) \
   X(DestroyDevice) \
   X(GetDeviceQueue) \
   X(DeviceWaitIdle) \
   X(CreateCommandPool) \
   X(DestroyCommandPool) \
   X(AllocateCommandBuffers) \
   X(FreeCommandBuffers) \
   X(BeginCommandBuffer) \
   X(EndCommandBuffer) \
   X(ResetCommandBuffer) \
   X(QueueSubmit2) \
   X(CreateSemaphore) \
   X(DestroySemaphore) \
   X(GetSemaphoreCounterValue) \
   X(WaitSemaphores) \
   X(SignalSemaphore) \
   X(CreateBuffer) \
   X(DestroyBuffer) \
   X(GetBufferMemoryRequirements) \
   X(CreateImage) \
   X(DestroyImage) \
   X(GetImageMemoryRequirements) \
   X(GetImageSubresourceLayout) \
   X(AllocateMemory) \
   X(FreeMemory) \
   X(BindBufferMemory) \
   X(BindImageMemory) \
   X(MapMemory) \
   X(UnmapMemory) \
   X(CreateImageView) \
   X(DestroyImageView) \
   X(CreateBufferView) \
   X(DestroyBufferView) \
   X(CreateSampler) \
   X(DestroySampler) \
   X(CreateDescriptorSetLayout) \
   X(DestroyDescriptorSetLayout) \
   X(CreatePipelineLayout) \
   X(DestroyPipelineLayout) \
   X(CmdPushConstants) \
   X(CreateDescriptorPool) \
   X(DestroyDescriptorPool) \
   X(ResetDescriptorPool) \
   X(AllocateDescriptorSets) \
   X(UpdateDescriptorSets) \
   X(CreateShadersEXT) \
   X(GetShaderBinaryDataEXT) \
   X(DestroyShaderEXT) \
   X(CreateQueryPool) \
   X(DestroyQueryPool) \
   X(GetQueryPoolResults) \
   X(ResetQueryPool) \
   X(CmdBindShadersEXT) \
   X(CmdBeginRendering) \
   X(CmdEndRendering) \
   X(CmdClearAttachments) \
   X(CmdPipelineBarrier2) \
   X(CmdCopyBuffer) \
   X(CmdCopyImage) \
   X(CmdResolveImage2) \
   X(CmdCopyBufferToImage) \
   X(CmdCopyImageToBuffer) \
   X(CmdBlitImage) \
   X(CmdDispatch) \
   X(CmdDispatchIndirect) \
   X(CmdFillBuffer) \
   X(CmdDraw) \
   X(CmdDrawIndexed) \
   X(CmdDrawIndirect) \
   X(CmdDrawIndexedIndirect) \
   X(CmdBindVertexBuffers2) \
   X(CmdBindIndexBuffer) \
   X(CmdBindDescriptorSets) \
   X(CmdBeginQuery) \
   X(CmdEndQuery) \
   X(CmdWriteTimestamp) \
   X(CmdSetViewportWithCount) \
   X(CmdSetScissorWithCount) \
   X(CmdSetPrimitiveTopology) \
   X(CmdSetPrimitiveRestartEnable) \
   X(CmdSetRasterizerDiscardEnable) \
   X(CmdSetCullMode) \
   X(CmdSetFrontFace) \
   X(CmdSetDepthBiasEnable) \
   X(CmdSetDepthBias) \
   X(CmdSetLineWidth) \
   X(CmdSetDepthTestEnable) \
   X(CmdSetDepthWriteEnable) \
   X(CmdSetDepthCompareOp) \
   X(CmdSetDepthBoundsTestEnable) \
   X(CmdSetStencilTestEnable) \
   X(CmdSetStencilOp) \
   X(CmdSetStencilCompareMask) \
   X(CmdSetStencilWriteMask) \
   X(CmdSetStencilReference) \
   X(CmdSetBlendConstants) \
   X(CmdSetVertexInputEXT) \
   X(CmdSetPolygonModeEXT) \
   X(CmdSetRasterizationSamplesEXT) \
   X(CmdSetSampleMaskEXT) \
   X(CmdSetAlphaToCoverageEnableEXT) \
   X(CmdSetAlphaToOneEnableEXT) \
   X(CmdSetLogicOpEXT) \
   X(CmdSetLogicOpEnableEXT) \
   X(CmdSetColorBlendEnableEXT) \
   X(CmdSetColorBlendEquationEXT) \
   X(CmdSetColorWriteMaskEXT) \
   X(CmdSetDepthClampEnableEXT) \
   X(CmdSetDepthClipEnableEXT)

/* Loaded only when the matching extension is enabled. */
#define TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X) \
   X(CmdSetLineRasterizationModeEXT) \
   X(CmdSetLineStippleEnableEXT) \
   X(CmdSetDepthBias2EXT) \
   X(CmdSetSampleLocationsEXT) \
   X(CmdSetSampleLocationsEnableEXT) \
   X(ImportSemaphoreWin32HandleKHR) \
   X(GetMemoryHostPointerPropertiesEXT) \
   X(CmdSetTessellationDomainOriginEXT) \
   X(CmdSetPatchControlPointsEXT) \
   X(CmdBindTransformFeedbackBuffersEXT) \
   X(CmdBeginTransformFeedbackEXT) \
   X(CmdEndTransformFeedbackEXT) \
   X(CmdDrawIndirectByteCountEXT) \
   X(CmdSetRasterizationStreamEXT)

struct VkInstanceApi {
#define X(n) PFN_vk##n n = nullptr;
   TGD3D_VK_INSTANCE_FUNCS(X)
#undef X
};

struct VkDeviceApi {
   PFN_nvk_tgd3d_set_raster_state SetRasterState = nullptr;
   PFN_nvk_tgd3d_set_state SetDepthStencilState = nullptr;
   PFN_nvk_tgd3d_set_state SetSingleBlendState = nullptr;
#define X(n) PFN_vk##n n = nullptr;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
};

/* D3D10 fixed stage order used for descriptor binding ranges. */
enum Stage : uint32_t { STAGE_VS = 0, STAGE_GS = 1, STAGE_PS = 2, STAGE_HS = 3, STAGE_DS = 4, GRAPHICS_STAGE_COUNT = 5,
                      STAGE_CS = GRAPHICS_STAGE_COUNT, STAGE_COUNT };

enum : uint32_t {
   D3D_CB_SLOTS = 14,       /* D3D10_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT */
   D3D_SAMPLER_SLOTS = 16,
   D3D_SRV_SLOTS = 128,
   D3D_UAV_SLOTS = 64,
   /* Set 0: uniform buffers, binding = stage * cbSlots + slot.
    * Set 1: stage * SET1_STRIDE + [0,16) samplers, + 16 + [0,128) sampled images.
    * Set 2: stage * 128 + slot, uniform texel buffers (Buffer<> SRVs). */
   SET_CB = 0,
   SET_TEX = 1,
   SET_TBUF = 2,
   SET_COUNT = 3, /* base graphics and internal blit layouts */
   SET_GRAPHICS_UAV = SET_COUNT,
   SET1_STRIDE = D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS,
};

inline VkShaderStageFlags graphics_stage_flag(uint32_t stage)
{
   constexpr VkShaderStageFlags flags[] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_GEOMETRY_BIT,
      VK_SHADER_STAGE_FRAGMENT_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT};
   return flags[stage];
}

inline uint32_t graphics_uav_binding(uint32_t stage, uint32_t slot, VkDescriptorType type)
{
   // The output merger binds one buffer view and one optional counter per
   // register. Only the image view depends on each stage's declared dimension.
   if (type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) return slot;
   if (type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) return D3D_UAV_SLOTS + slot;
   return (2 + stage) * D3D_UAV_SLOTS + slot;
}

struct VulkanCaps {
   uint32_t apiVersion = 0;
   uint32_t driverVersion = 0;
   uint8_t deviceUUID[VK_UUID_SIZE] = {}, driverUUID[VK_UUID_SIZE] = {};
   uint32_t queueFamily = 0;
   bool compute = false, downlevelCompute = false;
   VkShaderStageFlags graphicsUavStages = 0;
   uint32_t graphicsUavSlots = 0, maxFramebufferWidth = 0, maxFramebufferHeight = 0;
   uint32_t graphicsSetCount() const { return SET_COUNT + (graphicsUavSlots != 0); }
   VkDeviceSize storageTexelAlignment = 1, uniformTexelAlignment = 1;
   bool storageSingleTexel = false, uniformSingleTexel = false;
   uint32_t maxWorkgroups[3] = {};
   VkDeviceSize counterAlignment = 4;
   uint32_t maxTexelBufferElements = 0;
   uint32_t cbSlots = 0;            /* full D3D10 constant-buffer slots per stage */
   uint32_t maxImageDimension2D = 0;
   uint32_t maxImageDimension3D = 0;
   uint32_t maxImageArrayLayers = 0;
   uint32_t maxColorAttachments = 0;
   uint32_t maxViewports = 0;
   float viewportBoundsRange[2] = {};
   VkSampleCountFlags tirSamples = 0;
   VkSampleCountFlags tirColorSamples = 0;
   VkSampleCountFlags tirMsrtSamples = 0;
   VkSampleCountFlags colorSamples = VK_SAMPLE_COUNT_1_BIT;
   VkSampleCountFlags depthSamples = VK_SAMPLE_COUNT_1_BIT;
   bool sampleLocations = false, sampleRateShading = false, typedResolve = false;
   VkSampleCountFlags attachmentlessSamples = VK_SAMPLE_COUNT_1_BIT;
   float maxSamplerAnisotropy = 1.0f;
   float maxSamplerLodBias = 0.0f;
   float maxPointSize = 1.0f;
   bool pointClippingUserOnly = false;
   bool bresenhamLines = false;
   bool smoothLines = false;
   bool nonSeamlessCubeMap = false;
   bool exactUnormDepthBias = false;
   float timestampPeriod = 0.0f;
   uint32_t timestampValidBits = 0;
   VkDeviceSize minHostPointerAlignment = 0;
   VkDeviceSize minUniformBufferOffsetAlignment = 0;
   VkPhysicalDeviceMemoryProperties memory = {};
   /* Optional features that change the reported D3D capabilities. */
   bool geometryShader = false;
   bool logicOp = false;
   bool drawIndirectFirstInstance = false;
   bool depthClamp = false;
   bool alphaToOne = false;
   bool tessellationShader = false;
   bool graphicsStageSupported(uint32_t stage) const {
      if (stage == STAGE_GS) return geometryShader;
      if (stage == STAGE_HS || stage == STAGE_DS) return tessellationShader;
      return true;
   }
   bool transformFeedback = false;
   VkDeviceSize maxFeedbackBuffer = 0;
   bool pipelineStatistics = false;
   bool textureCompressionBC = false;
   bool instanceDivisor = false;
   bool instanceZeroDivisor = false;
   bool formatA4B4G4R4 = false;
   bool formatA4R4G4B4 = false;
   bool maintenance5 = false;
   bool formatA8 = false;
   bool externalSemaphoreWin32 = false;
   bool externalMemoryHost = false;
   bool occlusionQueryPrecise = false;
   bool scalarBlockLayout = false;
   /* Float controls the shader compiler may rely on. */
   bool roundRTE = false, roundRTZ = false;
   bool denormPreserve = false, denormFlush = false;
   bool zeroInfNanPreserve = false;
};

struct VulkanAdapter {
   HMODULE module = nullptr;
   PFN_vkGetInstanceProcAddr gipa = nullptr;
   VkInstance instance = VK_NULL_HANDLE;
   VkPhysicalDevice pdev = VK_NULL_HANDLE;
   VkInstanceApi vk;
   VulkanCaps caps;
   bool graphicsShaderShortcut = false;
   bool shaderProgramInterning = false;
   uint8_t shaderBinaryUUID[VK_UUID_SIZE] = {};
   uint32_t shaderBinaryVersion = 0;
   bool nativeShaderImport = true;
   disk_cache *shaderCache = nullptr;
   /* True for the Tegra NVK ICD: runtime-owned WDDM allocations are imported
    * through the owner callbacks and the queue fence is a shared monitored
    * fence. False only in the controlled test build, where host pointers and
    * a device-local timeline semaphore stand in for both. */
   bool nvk = false;
   char failure[160] = {};

   /* Opens the Vulkan driver and selects the physical device with this
    * adapter LUID. Fails closed when a required capability is missing. */
   HRESULT open(uint64_t luid);
   void close();
   VkResult createDevice(VkDevice *device, VkDeviceApi *api, VkQueue *queue,
                         const struct wsi_win32_runtime *runtime = nullptr) const;
   uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags required) const;
};

disk_cache *create_shader_cache(const VkPhysicalDeviceShaderObjectPropertiesEXT &properties);

}

#endif
