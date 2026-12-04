/* SPDX-License-Identifier: MIT
 * CPU controls of the production DDI code. No Vulkan driver is loaded.
 */
#include "tgd3d.h"
#include "vulkan/util/vk_internal_exts.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <thread>
#include <type_traits>
#include <d3dcompiler.h>
#include "submodules/spirv_headers/include/spirv/unified1/spirv.h"
#include "gallium/targets/d3d10umd/tests/tri_vs_4_0.h"
#include "gallium/targets/d3d10umd/tests/tri_ps_4_0.h"

using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
template<typename T> static T handle(uintptr_t n) { return (T)n; }
template<typename T> struct Stub;
template<typename R, typename... A> struct Stub<R(VKAPI_PTR *)(A...)> {
   static R VKAPI_CALL call(A...) { if constexpr (!std::is_void_v<R>) return R{}; }
};
static uint64_t completedValue;
static unsigned signals, submissions, gates, cpuWaits, cpuSignals, barriers, viewsDestroyed;
static unsigned failAt, layouts, descriptorSets, updates, setErrorCalls;
static HRESULT lastError;
static std::vector<unsigned> events;
static std::vector<std::vector<uint32_t>> writtenBatches;
static std::vector<uint32_t> cbBindings;
static VkDeviceSize cbOffsets[3];
static VkDeviceSize cbRanges[3];
static VkBuffer cbBuffers[3];
static const char *shaderOutput;
static Shader *failedShader;
static void *shaderAllocations[3];
static unsigned shaderAllocationFrees;
static VkResult shaderFailure;
static unsigned shaderBackendCalls;

/* Fault injection surrounds the actual production submission path. */
static bool failNextNew, countNewAfterSubmit;
static unsigned newAfterSubmit;
static bool countTextureAllocations;
static unsigned textureAllocations;
static thread_local int programFailNewAfter = -1;
void program_fail_new_after(int count) { programFailNewAfter = count; }
void shader_cache_fail_next_new() { failNextNew = true; }
void *operator new(size_t bytes)
{
   if (programFailNewAfter == 0) throw std::bad_alloc();
   if (programFailNewAfter > 0) --programFailNewAfter;
   if (failNextNew) { failNextNew = false; throw std::bad_alloc(); }
   if (countNewAfterSubmit) ++newAfterSubmit;
   if (countTextureAllocations) ++textureAllocations;
   if (void *p = std::malloc(bytes ? bytes : 1)) return p;
   throw std::bad_alloc();
}

/* Observe the real vector deallocations of a failed CreateShader. Do not
 * inspect its private storage after its C++ lifetime has ended. */
void operator delete(void *p) noexcept
{
   for (void *&allocation : shaderAllocations) {
      if (p && allocation == p) {
         allocation = nullptr;
         ++shaderAllocationFrees;
      }
   }
   std::free(p);
}

void operator delete(void *p, size_t) noexcept { ::operator delete(p); }

static void init_device(Device &dev, Adapter *adapter)
{
   dev.adapter = adapter;
   adapter->vk.caps.cbSlots = D3D_CB_SLOTS;
   adapter->vk.caps.geometryShader = true;
   adapter->vk.caps.drawIndirectFirstInstance = true;
   adapter->vk.caps.maxViewports = 16;
   dev.caps = &adapter->vk.caps;
   dev.vkdev = handle<VkDevice>(1);
   dev.queue = handle<VkQueue>(2);
   dev.fence = handle<VkSemaphore>(3);
#ifndef TGD3D_CPU_SYNC_CONTROL
   dev.ingress = handle<VkSemaphore>(4);
   dev.runtimeFence = 0x20;
   dev.runtimeIngress = 0x21;
#endif
   dev.hContext = handle<HANDLE>(0x3000);
   dev.hRTDevice.handle = handle<HANDLE>(0x4000);
#define X(n) dev.vk.n = Stub<PFN_vk##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++setErrorCalls; lastError = hr; };
   dev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
      *out = handle<VkCommandBuffer>(0x100); return VK_SUCCESS;
   };
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
      *out = completedValue; return VK_SUCCESS;
   };
   dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *info, uint64_t) VKAPI_CALL {
      ++cpuWaits; completedValue = *info->pValues; return VK_SUCCESS;
   };
   dev.vk.SignalSemaphore = [](VkDevice, const VkSemaphoreSignalInfo *) VKAPI_CALL {
      ++cpuSignals; return VK_SUCCESS;
   };
   dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer cmd, const VkDependencyInfo *info) VKAPI_CALL {
      CHECK(cmd && (info->memoryBarrierCount || info->imageMemoryBarrierCount)); ++barriers;
   };
   dev.kt.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE device,
         const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *info) APIENTRY -> HRESULT {
      CHECK(device == handle<HANDLE>(0x4000) && info->hContext == handle<HANDLE>(0x3000));
      CHECK(info->ObjectCount == 1 && info->ObjectHandleArray[0] == 0x21);
      CHECK(info->MonitoredFenceValueArray[0] == submissions + 1);
      ++signals; events.push_back(1); return failAt == 1 ? E_FAIL : S_OK;
   };
   dev.vk.QueueSubmit2 = [](VkQueue, uint32_t count, const VkSubmitInfo2 *info, VkFence) VKAPI_CALL {
      CHECK(count == 1 && info->commandBufferInfoCount == 1 && info->signalSemaphoreInfoCount == 1);
      CHECK(info->pSignalSemaphoreInfos[0].value == submissions + 1);
      CHECK(info->pSignalSemaphoreInfos[0].semaphore == handle<VkSemaphore>(3));
      if (info->pNext) {
         const auto *written = static_cast<const wsi_win32_written_primaries *>(info->pNext);
         CHECK(written->sType == VK_STRUCTURE_TYPE_WSI_WIN32_WRITTEN_PRIMARIES_MESA &&
               written->version == 1 && written->count && written->count <= 16 && !written->pNext);
         writtenBatches.emplace_back(written->allocations, written->allocations + written->count);
      }
#ifdef TGD3D_CPU_SYNC_CONTROL
      CHECK(info->waitSemaphoreInfoCount == (submissions ? 1u : 0u));
#else
      CHECK(info->waitSemaphoreInfoCount == (submissions ? 2u : 1u));
#endif
      if (submissions) {
         CHECK(info->pWaitSemaphoreInfos[0].semaphore == handle<VkSemaphore>(3));
         CHECK(info->pWaitSemaphoreInfos[0].value == submissions);
      }
#ifndef TGD3D_CPU_SYNC_CONTROL
      const auto &wait = info->pWaitSemaphoreInfos[info->waitSemaphoreInfoCount - 1];
      CHECK(wait.semaphore == handle<VkSemaphore>(4) && wait.value == submissions + 1);
      CHECK(wait.stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
#endif
      ++submissions; events.push_back(2);
      return failAt == 2 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
   };
   dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE,
         const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *info) APIENTRY -> HRESULT {
      CHECK(info->hContext == handle<HANDLE>(0x3000) && info->ObjectCount == 1);
      CHECK(info->ObjectHandleArray[0] == 0x20 && info->MonitoredFenceValueArray[0] == submissions);
      ++gates; events.push_back(3); return failAt == 3 ? E_FAIL : S_OK;
   };
   dev.vk.DestroyImageView = [](VkDevice, VkImageView, const VkAllocationCallbacks *) VKAPI_CALL {
      ++viewsDestroyed; events.push_back(4);
   };
   dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL { events.push_back(5); };
   dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL { events.push_back(6); };
}

static void reset_device(Device &dev, Adapter *adapter)
{
   dev.~Device();
   new (&dev) Device;
   init_device(dev, adapter);
}

static void reset()
{
   completedValue = 0;
   signals = submissions = gates = cpuWaits = cpuSignals = barriers = viewsDestroyed = 0;
   failAt = layouts = descriptorSets = updates = setErrorCalls = 0;
   lastError = S_OK; events.clear(); cbBindings.clear(); writtenBatches.clear();
}

static void displayable_write_batches()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Resource resources[33]; View views[33];
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                              const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL -> VkResult {
      *out = (VkImageView)info->image; return VK_SUCCESS;
   };
   for (UINT i = 0; i < 33; ++i) {
      auto &res = resources[i]; res.dev = &dev; res.kind = ResKind::Image;
      res.storage.image = handle<VkImage>(0x1000 + i); res.storage.layoutReady = true;
      res.storage.writtenAllocation = 200 + i;
      auto &view = views[i]; view.dev = &dev; view.res = &res; view.type = ViewType::RTV;
      view.width = view.height = 32; view.layers = 1;
      dev.pendingClears.push_back({&view, {}, VK_IMAGE_ASPECT_COLOR_BIT});
   }
   CHECK(flush(&dev, false) == S_OK && dev.pendingClears.empty() && !dev.writtenCount);
   CHECK(writtenBatches.size() == 3 && submissions == 3 && !cpuSignals && !cpuWaits);
   CHECK(writtenBatches[0].size() == 16 && writtenBatches[1].size() == 16 && writtenBatches[2].size() == 1);
   for (UINT i = 0; i < 33; ++i) {
      CHECK(writtenBatches[i / 16][i % 16] == 200 + i);
      CHECK(resources[i].storage.lastUse == i / 16 + 1);
   }
   /* Read-only use is absent; identity moves preserve the backing's handle;
    * repeated writes are deduplicated without changing the GPU fence. */
   reset(); reset_device(dev, &adapter);
   ImageStorage image; image.image = handle<VkImage>(0x6000); image.layoutReady = true;
   image.writtenAllocation = 500;
   CHECK(cmd_begin(&dev)); image_use(&dev, image, false);
   CHECK(flush(&dev, false) == S_OK && writtenBatches.empty());
   ImageStorage moved = image; image = {};
   CHECK(cmd_begin(&dev, &moved)); image_use(&dev, moved, true); image_use(&dev, moved, true);
   CHECK(flush(&dev, false) == S_OK && writtenBatches.size() == 1 &&
         writtenBatches[0] == std::vector<uint32_t>({500}) && moved.lastUse == 2);
   CHECK(!cpuSignals && !cpuWaits);
   std::puts("PASS: displayable writes split 33 deferred clears into 16/16/1, exclude reads, deduplicate and follow backing identity without CPU completion");
}

static void shared_ownership_contract()
{
   static std::vector<VkImageMemoryBarrier2> transitions;
   for (bool imported : {false, true}) {
      Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
      adapter.vk.caps.queueFamily = 2; transitions.clear();
      dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer cmd, const VkDependencyInfo *info) VKAPI_CALL {
         CHECK(cmd);
         for (UINT i = 0; i < info->imageMemoryBarrierCount; ++i)
            transitions.push_back(info->pImageMemoryBarriers[i]);
      };
      ImageStorage image;
      image.image = handle<VkImage>(0x123); image.externalShared = true; image.layoutReady = imported;
      image_use(&dev, image, true);
      image_use(&dev, image, false); // same command recording acquires it once
      CHECK(transitions.size() == 1 && dev.sharedImages.size() == 1 && image.acquireSeq == 1);
      const auto &acquire = transitions[0];
      CHECK(acquire.image == image.image && acquire.newLayout == VK_IMAGE_LAYOUT_GENERAL &&
            acquire.oldLayout == (imported ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED));
      CHECK(acquire.srcQueueFamilyIndex == (imported ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED) &&
            acquire.dstQueueFamilyIndex == (imported ? 2u : VK_QUEUE_FAMILY_IGNORED));
      CHECK(acquire.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
      // Move the backing exactly as RotateResourceIdentities does. Release
      // must still name the acquired image, not the logical Resource address.
      ImageStorage moved = image; image = {};
      CHECK(flush(&dev, false) == S_OK && transitions.size() == 2 && dev.sharedImages.empty());
      const auto &release = transitions[1];
      CHECK(release.image == moved.image && release.oldLayout == VK_IMAGE_LAYOUT_GENERAL &&
            release.newLayout == VK_IMAGE_LAYOUT_GENERAL && release.srcQueueFamilyIndex == 2 &&
            release.dstQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL);
      CHECK(release.srcStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT &&
            (release.srcAccessMask & VK_ACCESS_2_MEMORY_WRITE_BIT) && !release.dstStageMask);
      CHECK((events == std::vector<unsigned>{1, 2, 3}) && dev.submitted == 1 && dev.completed() == 0);
      image_use(&dev, moved, false);
      CHECK(transitions.size() == 3 && transitions[2].oldLayout == VK_IMAGE_LAYOUT_GENERAL &&
            transitions[2].srcQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL && moved.acquireSeq == 2);
      CHECK(flush(&dev, false) == S_OK && transitions.size() == 4 && dev.submitted == 2 &&
            !dev.completed() && !cpuWaits && !cpuSignals);
      // CPU-only fixture: model completions for command-buffer retirement.
      completedValue = dev.submitted; retire(&dev); cmd_destroy(&dev);
   }
   for (UINT failure : {1u, 2u, 3u}) {
      Adapter adapter; reset(); Device dev; init_device(dev, &adapter); failAt = failure;
      ImageStorage image; image.image = handle<VkImage>(0x124);
      image.externalShared = image.layoutReady = true;
      image_use(&dev, image, true);
      CHECK(FAILED(flush(&dev, false)) && FAILED(dev.lost) && !dev.completed() && !cpuSignals);
      CHECK(dev.submitted == (failure == 3 ? 1u : 0u));
      CHECK(dev.sharedImages.empty() == (failure == 3));
      // No real command buffers or memory exist in this substitute device.
      dev.cmd = VK_NULL_HANDLE; dev.cmdHasWork = false; dev.submittedCommands.clear();
      dev.sharedImages.clear();
   }
   std::puts("PASS: optimal shared images acquire/release external ownership in GENERAL per submission, survive identity moves, and preserve real Fence/error ordering without CPU completion (CPU control)");
}

static void clear_view_contract()
{
   Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   static struct {
      unsigned begins, ends, batches, views;
      VkAttachmentLoadOp load;
      VkClearValue value;
      std::vector<VkClearRect> rects;
   } seen;
   seen = {};
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                              const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
      CHECK(info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
            info->subresourceRange.baseMipLevel == 1 &&
            info->subresourceRange.baseArrayLayer == 2 &&
            info->subresourceRange.layerCount == 3);
      *out = handle<VkImageView>(0x1000 + ++seen.views); return VK_SUCCESS;
   };
   dev.vk.CmdBeginRendering = [](VkCommandBuffer cmd, const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(cmd && info->colorAttachmentCount == 1 && info->layerCount == 3 &&
            !info->renderArea.offset.x && !info->renderArea.offset.y &&
            info->renderArea.extent.width == 65 && info->renderArea.extent.height == 17);
      const auto &a = info->pColorAttachments[0];
      CHECK(a.imageLayout == VK_IMAGE_LAYOUT_GENERAL && a.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
      seen.load = a.loadOp; seen.value = a.clearValue; ++seen.begins;
   };
   dev.vk.CmdClearAttachments = [](VkCommandBuffer, UINT count, const VkClearAttachment *a,
                                   UINT rectCount, const VkClearRect *rects) VKAPI_CALL {
      CHECK(count == 1 && a->aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && !a->colorAttachment);
      CHECK(rectCount && rectCount <= 32);
      seen.value = a->clearValue; ++seen.batches;
      for (UINT i = 0; i < rectCount; ++i) {
         CHECK(!rects[i].baseArrayLayer && rects[i].layerCount == 3);
         seen.rects.push_back(rects[i]);
      }
   };
   dev.vk.CmdEndRendering = [](VkCommandBuffer) VKAPI_CALL { ++seen.ends; };
   dev.vk.CmdBeginQuery = [](VkCommandBuffer, VkQueryPool, UINT, VkQueryControlFlags) VKAPI_CALL { CHECK(false); };
   dev.vk.CmdEndQuery = [](VkCommandBuffer, VkQueryPool, UINT) VKAPI_CALL { CHECK(false); };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT, UINT, UINT, UINT) VKAPI_CALL { CHECK(false); };
   Resource res; res.dev = &dev; res.kind = ResKind::Image;
   res.imageType = VK_IMAGE_TYPE_2D; res.storage.image = handle<VkImage>(0x800);
   res.storage.preinitialized = true; // imported pixels outside rectangles must survive
   View view; view.dev = &dev; view.res = &res; view.type = ViewType::RTV;
   view.width = 65; view.height = 17; view.layers = 3;
   view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
   view.info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
   view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 2, 3};
   view.format = DXGI_FORMAT_B8G8R8X8_UNORM;
   view.formatFlags = FMT_ALPHA_ONE; view.info.format = VK_FORMAT_B8G8R8A8_UNORM;
   dev.views.push_back(&view);
   const FLOAT color[4] = {.25f, .5f, .75f, 0};
   auto clear = [&](const FLOAT *c, const RECT *rects, UINT count) {
      table.pfnClearView({&dev}, D3D10DDI_HT_RENDERTARGETVIEW, &view, c, rects, count);
   };
   const RECT empty[] = {{2, 3, 2, 8}, {-9, -9, -1, -1}, {65, 17, 90, 20}};
   clear(color, empty, 3); clear(color, empty, 0);
   CHECK(!dev.cmdHasWork && !seen.views && !barriers && !seen.begins);
   const RECT clipped[] = {{-2, 3, 9, 30}, {60, -8, 99, 8}, {2, 2, 2, 9}};
   clear(color, clipped, 3);
   CHECK(seen.begins == 1 && seen.ends == 1 && seen.batches == 1 && seen.rects.size() == 2);
   CHECK(seen.load == VK_ATTACHMENT_LOAD_OP_LOAD && seen.value.color.float32[3] == 1);
   CHECK(seen.rects[0].rect.offset.x == 0 && seen.rects[0].rect.offset.y == 3 &&
         seen.rects[0].rect.extent.width == 9 && seen.rects[0].rect.extent.height == 14);
   CHECK(seen.rects[1].rect.offset.x == 60 && seen.rects[1].rect.offset.y == 0 &&
         seen.rects[1].rect.extent.width == 5 && seen.rects[1].rect.extent.height == 8);
   CHECK(barriers >= 2 && res.storage.layoutReady && res.storage.lastUse == dev.recordingSeq());
   RECT many[65]; for (auto &r : many) r = {1, 2, 3, 4};
   const unsigned priorBatches = seen.batches;
   clear(color, many, 65);
   CHECK(seen.batches == priorBatches + 3 && seen.rects.size() == 67 && seen.views == 1);
   View numeric[7]; unsigned next = 0;
   const auto all = [&](DXGI_FORMAT format, const FLOAT *c) {
      CHECK(next < 7);
      View &v = numeric[next++];
      v.dev = &dev; v.res = &res; v.type = ViewType::RTV;
      v.width = view.width; v.height = view.height; v.layers = view.layers;
      v.info = view.info; v.format = format; v.formatFlags = format_info(format)->flags;
      v.info.format = resource_vk_format(&dev, format, D3D10_DDI_BIND_RENDER_TARGET);
      dev.views.push_back(&v);
      const unsigned batches = seen.batches;
      table.pfnClearView({&dev}, D3D10DDI_HT_RENDERTARGETVIEW, &v, c, nullptr, 123);
      CHECK(seen.load == VK_ATTACHMENT_LOAD_OP_CLEAR && seen.batches == batches);
   };
   const FLOAT extremes[4] = {std::numeric_limits<float>::quiet_NaN(),
      std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), 9.75f};
   all(DXGI_FORMAT_R10G10B10A2_UINT, extremes);
   CHECK(seen.value.color.uint32[0] == 0 && seen.value.color.uint32[1] == 1023 &&
         seen.value.color.uint32[2] == 0 && seen.value.color.uint32[3] == 3);
   all(DXGI_FORMAT_R8G8B8A8_SINT, extremes);
   CHECK(seen.value.color.int32[0] == 0 && seen.value.color.int32[1] == 127 &&
         seen.value.color.int32[2] == -128 && seen.value.color.int32[3] == 9);
   all(DXGI_FORMAT_R32G32B32A32_UINT, extremes);
   CHECK(seen.value.color.uint32[1] == UINT32_MAX);
   all(DXGI_FORMAT_R32G32B32A32_SINT, extremes);
   CHECK(seen.value.color.int32[1] == INT32_MAX && seen.value.color.int32[2] == INT32_MIN);
   all(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, color);
   CHECK(seen.value.color.float32[0] == .25f && seen.value.color.float32[2] == .75f);
   all(DXGI_FORMAT_R8G8B8A8_SNORM, extremes);
   CHECK(seen.value.color.float32[0] == 0 && seen.value.color.float32[1] == 1 &&
         seen.value.color.float32[2] == -1);
   const FLOAT alpha[4] = {.9f, .8f, .7f, .125f};
   all(DXGI_FORMAT_A8_UNORM, alpha);
   CHECK(numeric[6].info.format == VK_FORMAT_R8_UNORM && seen.value.color.float32[0] == .125f);
   CHECK(seen.begins == seen.ends && !dev.rendering && !setErrorCalls &&
         !cpuWaits && !cpuSignals && !submissions && !gates);
   // No recorded use or cached view may retire before real queue completion.
   storage_destroy(&dev, res.storage, false); retire(&dev); CHECK(!viewsDestroyed);
   completedValue = dev.recordingSeq(); retire(&dev); CHECK(viewsDestroyed == seen.views);
   cmd_destroy(&dev); dev.views.clear();

   reset(); reset_device(dev, &adapter); res.dev = &dev;
   res.storage.image = handle<VkImage>(0x800); view.dev = &dev;
   const RECT invalid[] = {{0, 0, 5, 5}, {9, 0, 3, 4}};
   clear(color, invalid, 2);
   CHECK(!dev.cmdHasWork && !res.storage.lastUse && setErrorCalls == 1 &&
         lastError == D3DDDIERR_DEVICEREMOVED);
   std::puts("PASS: ClearView clips rectangles/all array slices, preserves outside pixels in command encoding, batches boundedly, converts integer/alpha formats, and retains in-flight backing (CPU only)");
}

static void clear_view_dimensions_contract()
{
   static bool depth;
   static UINT height, begins, rectangles;
   static VkImageViewType viewType;
   for (UINT variant = 0; variant < 3; ++variant) {
      Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
      depth = variant != 0; height = variant == 2 ? 3 : 1; begins = rectangles = 0;
      viewType = height == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      D3DWDDM2_0DDI_DEVICEFUNCS table = {}; device_fill_table20(&table);
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                                 const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         CHECK(info->viewType == viewType && info->subresourceRange.layerCount == 2);
         *out = handle<VkImageView>(0x410); return VK_SUCCESS;
      };
      dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
         CHECK(info->layerCount == 2 && info->renderArea.extent.width == 13 && info->renderArea.extent.height == height);
         const auto *a = depth ? info->pDepthAttachment : info->pColorAttachments;
         CHECK(a && !info->pStencilAttachment && info->colorAttachmentCount == (depth ? 0u : 1u));
         CHECK(a->loadOp == (begins ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD));
         CHECK(a->storeOp == VK_ATTACHMENT_STORE_OP_STORE);
         if (depth) CHECK(a->clearValue.depthStencil.depth == (begins ? 0.0f : 1.0f));
         ++begins;
      };
      dev.vk.CmdClearAttachments = [](VkCommandBuffer, UINT count, const VkClearAttachment *a,
                                     UINT n, const VkClearRect *r) VKAPI_CALL {
         CHECK(count == 1 && n == 1 && a->aspectMask == (depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT));
         CHECK(r->rect.offset.x == 1 && r->rect.offset.y == 0 && r->rect.extent.width == 7 &&
               r->rect.extent.height == height && r->layerCount == 2);
         if (depth) CHECK(a->clearValue.depthStencil.depth == 1.0f);
         ++rectangles;
      };
      Resource res; res.dev = &dev; res.kind = ResKind::Image;
      res.imageType = height == 1 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
      res.aspects = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
      res.storage.image = handle<VkImage>(0x420); res.storage.aspects = res.aspects;
      View view; view.dev = &dev; view.res = &res; view.type = depth ? ViewType::DSV : ViewType::RTV;
      view.width = 13; view.height = height; view.layers = 2;
      view.format = depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
      view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; view.info.viewType = viewType;
      view.info.format = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
      view.info.subresourceRange = {res.aspects, 0, 1, 0, 2}; dev.views.push_back(&view);
      FLOAT color[4] = {std::numeric_limits<float>::infinity(), .25f, .5f, .75f};
      RECT rect = {1,0,8,4};
      const auto type = depth ? D3D10DDI_HT_DEPTHSTENCILVIEW : D3D10DDI_HT_RENDERTARGETVIEW;
      table.pfnClearView({&dev}, type, &view, color, &rect, 1);
      color[0] = std::numeric_limits<float>::quiet_NaN();
      table.pfnClearView({&dev}, type, &view, color, nullptr, 0);
      CHECK(begins == 2 && rectangles == 1 && !setErrorCalls && !cpuWaits && !cpuSignals);
      CHECK(flush(&dev, false) == S_OK);
      storage_destroy(&dev, res.storage, false); CHECK(!viewsDestroyed);
      completedValue = dev.submitted; retire(&dev); CHECK(viewsDestroyed == 1);
      cmd_destroy(&dev); dev.views.clear();
   }
   std::puts("PASS: ClearView handles 1D color/array and depth-only 1D/2D views, clipped rectangles, depth NaN/INF conversion and GPU-gated retirement (CPU control)");
}

static void legacy_depth_rect_clear_contract()
{
   Adapter adapter;reset();Device dev;init_device(dev,&adapter);
   static struct { UINT flags,begins,ends,batches,rectangles;bool full; } expected;
   expected={};
   dev.vk.CreateImageView=[](VkDevice,const VkImageViewCreateInfo *info,const VkAllocationCallbacks *,VkImageView *out) VKAPI_CALL {
      CHECK(info->subresourceRange.aspectMask==(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT));
      *out=handle<VkImageView>(0x944);return VK_SUCCESS;
   };
   dev.vk.CmdBeginRendering=[](VkCommandBuffer,const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(!info->colorAttachmentCount && info->pDepthAttachment && info->pStencilAttachment && info->layerCount==1);
      const auto &d=*info->pDepthAttachment,&s=*info->pStencilAttachment;
      CHECK(d.imageView==s.imageView && d.imageLayout==VK_IMAGE_LAYOUT_GENERAL && s.imageLayout==d.imageLayout);
      CHECK(d.storeOp==VK_ATTACHMENT_STORE_OP_STORE && s.storeOp==VK_ATTACHMENT_STORE_OP_STORE);
      CHECK(d.loadOp==((expected.full && (expected.flags&D3D10_DDI_CLEAR_DEPTH))?VK_ATTACHMENT_LOAD_OP_CLEAR:VK_ATTACHMENT_LOAD_OP_LOAD));
      CHECK(s.loadOp==((expected.full && (expected.flags&D3D10_DDI_CLEAR_STENCIL))?VK_ATTACHMENT_LOAD_OP_CLEAR:VK_ATTACHMENT_LOAD_OP_LOAD));
      CHECK(d.clearValue.depthStencil.depth==.25f && s.clearValue.depthStencil.stencil==0xa5);
      ++expected.begins;
   };
   dev.vk.CmdClearAttachments=[](VkCommandBuffer,UINT count,const VkClearAttachment *a,UINT n,const VkClearRect *rects) VKAPI_CALL {
      CHECK(!expected.full && count==1 && n && n<=32);
      const UINT aspects=((expected.flags&D3D10_DDI_CLEAR_DEPTH)?VK_IMAGE_ASPECT_DEPTH_BIT:0)|
         ((expected.flags&D3D10_DDI_CLEAR_STENCIL)?VK_IMAGE_ASPECT_STENCIL_BIT:0);
      CHECK(a->aspectMask==aspects && a->clearValue.depthStencil.depth==.25f && a->clearValue.depthStencil.stencil==0xa5);
      for(UINT i=0;i<n;++i) CHECK(rects[i].rect.offset.x==0 && rects[i].rect.offset.y==2 &&
         rects[i].rect.extent.width==7 && rects[i].rect.extent.height==6 && rects[i].layerCount==1);
      ++expected.batches;expected.rectangles+=n;
   };
   dev.vk.CmdEndRendering=[](VkCommandBuffer) VKAPI_CALL {++expected.ends;};
   Resource resource;resource.dev=&dev;resource.kind=ResKind::Image;resource.imageType=VK_IMAGE_TYPE_2D;
   resource.aspects=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
   resource.storage.image=handle<VkImage>(0x945);resource.storage.aspects=resource.aspects;resource.storage.preinitialized=true;
   View view;view.dev=&dev;view.res=&resource;view.type=ViewType::DSV;view.format=DXGI_FORMAT_D24_UNORM_S8_UINT;
   view.formatFlags=FMT_DEPTH|FMT_STENCIL;view.width=16;view.height=8;view.layers=1;
   view.info={VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};view.info.viewType=VK_IMAGE_VIEW_TYPE_2D;
   view.info.format=VK_FORMAT_D24_UNORM_S8_UINT;view.info.subresourceRange={resource.aspects,0,1,0,1};dev.views.push_back(&view);
   RECT rects[65];for(auto &r:rects) r={-3,2,7,19};
   for(UINT flags:{UINT(D3D10_DDI_CLEAR_DEPTH),UINT(D3D10_DDI_CLEAR_STENCIL),UINT(D3D10_DDI_CLEAR_DEPTH|D3D10_DDI_CLEAR_STENCIL)}) {
      expected.flags=flags;expected.full=false;const UINT batches=expected.batches,rectangles=expected.rectangles;
      clear_depth_stencil_rects(&dev,&view,flags,.25f,0xa5,rects,65);
      CHECK(expected.batches==batches+3 && expected.rectangles==rectangles+65);
      expected.full=true;clear_depth_stencil_rects(&dev,&view,flags,.25f,0xa5,nullptr,0);
   }
   const UINT begins=expected.begins;view.dsvFlags=D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH|D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL;
   clear_depth_stencil_rects(&dev,&view,D3D10_DDI_CLEAR_DEPTH|D3D10_DDI_CLEAR_STENCIL,.25f,0xa5,nullptr,0);
   CHECK(expected.begins==begins && begins==expected.ends && !setErrorCalls && !cpuWaits && !cpuSignals);
   CHECK(resource.storage.lastUse==dev.recordingSeq());storage_destroy(&dev,resource.storage,false);retire(&dev);CHECK(!viewsDestroyed);
   completedValue=dev.recordingSeq();retire(&dev);CHECK(viewsDestroyed==1);cmd_destroy(&dev);dev.views.clear();
   std::puts("PASS: legacy depth/stencil rectangle/full clears preserve the unselected plane, bound batches and real retirement (CPU transport)");
}

static void submission_record_contract()
{
#ifndef TGD3D_CPU_SYNC_CONTROL
   for (unsigned fail = 0; fail < 2; ++fail) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev));
      dev.framePools.push_back(handle<VkDescriptorPool>(200));
      dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL {
         return VK_SUCCESS;
      };
      dev.kt.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE,
            const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT {
         ++signals; return S_OK;
      };
      dev.vk.QueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) VKAPI_CALL {
         ++submissions; countNewAfterSubmit = true; return VK_SUCCESS;
      };
      dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE,
            const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT {
         countNewAfterSubmit = false; ++gates; return S_OK;
      };
      if (fail) dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL {
         failNextNew = true; return VK_SUCCESS;
      };
      newAfterSubmit = 0;
      HRESULT hr = E_FAIL; bool escaped = false;
      try { hr = flush(&dev, false); }
      catch (const std::bad_alloc &) { escaped = true; }
      failNextNew = countNewAfterSubmit = false;
      CHECK(!escaped && !newAfterSubmit);
      if (fail) {
         CHECK(FAILED(hr) && FAILED(dev.lost) && !signals && !submissions && !gates);
         CHECK(!dev.submitted && dev.submittedCommands.empty());
         CHECK(dev.cmd && dev.framePools.size() == 1);
      } else {
         CHECK(hr == S_OK && signals == 1 && submissions == 1 && gates == 1);
         CHECK(dev.submitted == 1 && dev.submittedCommands.size() == 1);
         CHECK(!dev.cmd && dev.framePools.empty());
         CHECK(dev.submittedCommands.front().pools.size() == 1);
         CHECK(dev.submittedCommands.front().pools[0] == handle<VkDescriptorPool>(200));
      }
      cmd_destroy(&dev);
   }
   std::puts("PASS: submission ownership allocates before callbacks; publication after GPU acceptance cannot allocate (CPU control)");
#endif
}

static void recycle_failure_contract()
{
   static unsigned mode, commands, pools, destroyed, freed;
   for (mode = 0; mode < 6; ++mode) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      dev.cmdPool = handle<VkCommandPool>(8);
      const auto cmd = handle<VkCommandBuffer>(9);
      dev.submitted = 7;
      dev.submittedCommands.push_back({cmd, 7, {handle<VkDescriptorPool>(10),
                                                handle<VkDescriptorPool>(11)}});
      commands = pools = destroyed = freed = 0;
      dev.vk.ResetCommandBuffer = [](VkCommandBuffer, VkCommandBufferResetFlags) VKAPI_CALL {
         ++commands;
         return mode == 1 ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
      };
      dev.vk.ResetDescriptorPool = [](VkDevice, VkDescriptorPool, VkDescriptorPoolResetFlags) VKAPI_CALL {
         ++pools;
         if (mode == 4 && pools == 2) failNextNew = true;
         if (mode == 5 && pools == 2) return VK_ERROR_DEVICE_LOST;
         return mode == pools + 1 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
      };
      dev.vk.FreeCommandBuffers = [](VkDevice, VkCommandPool, uint32_t count, const VkCommandBuffer *buffers) VKAPI_CALL {
         CHECK(count == 1 && buffers[0] == handle<VkCommandBuffer>(9)); ++freed;
      };
      dev.vk.DestroyDescriptorPool = [](VkDevice, VkDescriptorPool, const VkAllocationCallbacks *) VKAPI_CALL {
         ++destroyed;
      };
      completedValue = 6; retire(&dev);
      CHECK(!commands && !pools && !dev.submittedCommands.empty());
      completedValue = 7; retire(&dev);
      CHECK(!failNextNew);
      if (mode > 0 && mode < 4) {
         CHECK(SUCCEEDED(dev.lost) && dev.submittedCommands.empty());
         CHECK(dev.freeCommands.empty() && dev.freePools.empty() && freed == 1 && destroyed == 2);
         CHECK(commands == 1 && pools == mode - 1);
      } else if (mode == 5) {
         CHECK(FAILED(dev.lost) && dev.freeCommands.empty() && dev.freePools.empty());
         CHECK(dev.submittedCommands.size() == 1 && dev.submittedCommands.front().pools.size() == 2);
         CHECK(!freed && !destroyed && commands == 1 && pools == 2);
      } else {
         CHECK(SUCCEEDED(dev.lost) && dev.submittedCommands.empty());
         CHECK(dev.freeCommands.size() == 1 && dev.freeCommands[0] == cmd);
         CHECK(dev.freePools.size() == (mode == 4 ? 0u : 2u));
      }
      const unsigned previous = pools;
      retire(&dev, true);
      CHECK(commands == 1 && pools == previous);
      cmd_destroy(&dev);
      CHECK(destroyed == 2);
   }
   std::puts("PASS: fence-gated resets, atomic publication to reuse caches and exactly-once pool disposal");
}

static void residency_scan_contract()
{
   Device dev;
   dev.submitted = 8;
   Resource image, buffer, staging, idle;
   image.kind = ResKind::Image; image.storage.lastUse = 9;
   buffer.sliceLastUse = 8; buffer.sliceLastWrite = 9;
   staging.kind = ResKind::Staging; staging.sliceLastUse = 7;
   idle.sliceLastWrite = 8;
   dev.resources = &image; image.next = &buffer; buffer.next = &staging; staging.next = &idle;
   ResidencyScan scan;
   CHECK(prepare_resource_residency(&dev, &scan) == S_OK && scan.scanned == 4 && scan.used == 2);
   CHECK(prepare_resource_residency(&dev) == S_OK);
   dev.submitted = 9; scan = {};
   CHECK(prepare_resource_residency(&dev, &scan) == S_OK && scan.scanned == 4 && !scan.used);
   dev.resources = nullptr; scan = {};
   CHECK(prepare_resource_residency(&dev, &scan) == S_OK && !scan.scanned && !scan.used);
   std::puts("PASS: residency scan counts visited DDI resources and current-sequence uses");
}

static void ambiguous_submit_idle_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   dev.nvk = true; dev.submitted = 7; dev.uncertainSubmit = true;
   dev.vk.DeviceWaitIdle = [](VkDevice) VKAPI_CALL {return VK_SUCCESS;};
   CHECK(!cleanup_idle(&dev)); /* missing native completion evidence */
   uint64_t observed = 7; dev.runtimeFenceValue = &observed;
   CHECK(!cleanup_idle(&dev));
   observed = UINT64_MAX;
   CHECK(!cleanup_idle(&dev));
   observed = 8;
   CHECK(cleanup_idle(&dev));
   std::puts("PASS: a potentially partial native submit requires real non-removal progress beyond the previously committed value");
}

static void final_quiesce_contract()
{
   static unsigned idleCalls, destroys;
   reset(); Adapter adapter;
   Device *dev = new Device();
   init_device(*dev, &adapter);
   dev->nvk = true; dev->submitted = 3; dev->cmdPool = handle<VkCommandPool>(8);
   dev->lost = DXGI_ERROR_DEVICE_REMOVED;
   dev->submittedCommands.push_back({handle<VkCommandBuffer>(9), 3, {handle<VkDescriptorPool>(10)}});
   defer(dev, DeferredType::ImageView, 11, 3);
   idleCalls = destroys = 0;
   dev->vk.DeviceWaitIdle = [](VkDevice) VKAPI_CALL {++idleCalls; return VK_ERROR_OUT_OF_DEVICE_MEMORY;};
   dev->vk.DestroyDescriptorPool = [](VkDevice, VkDescriptorPool, const VkAllocationCallbacks *) VKAPI_CALL {++destroys;};
   dev->vk.DestroyCommandPool = [](VkDevice, VkCommandPool, const VkAllocationCallbacks *) VKAPI_CALL {++destroys;};
   dev->vk.DestroyDevice = [](VkDevice, const VkAllocationCallbacks *) VKAPI_CALL {++destroys;};
   D3D10DDI_DEVICEFUNCS table = {}; device_fill_table(&table);
   DeviceSlot slot{dev};
   table.pfnDestroyDevice({&slot});
   CHECK(!slot.state && adapter.undrainedDevices == dev && idleCalls == 1 && !destroys);
   CHECK(dev->submittedCommands.size() == 1 && !dev->deferred.empty() && !viewsDestroyed);
   Device replacement; slot.state = &replacement;
   CHECK(adapter.undrainedDevices->vkdev == handle<VkDevice>(1) && D({&slot}) == &replacement);
   /* Only the test owns this substitute. No GPU was launched; no production
    * retry is permitted after the device DDI ends. */
   adapter.undrainedDevices = nullptr;
   delete dev;
   std::puts("PASS: inconclusive final idle keeps independent device/adapter ownership; no forced retirement or stale runtime-private slot");
}

static void submission_contract()
{
   Adapter adapter;
   reset(); Device dev; init_device(dev, &adapter);
#ifdef TGD3D_CPU_SYNC_CONTROL
   dev.nvk = true;
   dev.vk.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo *info,
                               const VkAllocationCallbacks *, VkSemaphore *out) {
      const auto *type = static_cast<const VkSemaphoreTypeCreateInfo *>(info->pNext);
      CHECK(type && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE);
      *out = handle<VkSemaphore>(3); return VK_SUCCESS;
   };
   /* No runtime create/import callbacks are supplied. The diagnostic path
    * must not need them even for the native adapter. */
   CHECK(SUCCEEDED(sync_create(&dev)));
   CHECK(dev.fence && !dev.ingress && !dev.runtimeFence && !dev.runtimeIngress);
   for (unsigned i = 0; i < 4; i++) {
      CHECK(cmd_begin(&dev)); CHECK(SUCCEEDED(flush(&dev, false)));
   }
   CHECK(dev.submitted == 4 && !dev.gated && !cpuWaits && !signals && !gates);
   CHECK(events == std::vector<unsigned>({2,2,2,2}));
   CHECK(SUCCEEDED(flush(&dev, true)) && cpuWaits == 1 && completedValue == 4);
   CHECK(dev.submittedCommands.empty() && !cpuSignals && !signals && !gates);
   reset(); reset_device(dev, &adapter); failAt = 2;
   D3D10DDI_DEVICEFUNCS devTable = {}; device_fill_table(&devTable);
   CHECK(cmd_begin(&dev)); devTable.pfnFlush({&dev});
   CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED);
   CHECK(FAILED(dev.lost) && !cpuWaits && !cpuSignals && !signals && !gates);
   std::puts("PASS: CPU sync control has no cross-context fence; ordinary Flush completes, polling does not block");
#else
   for (unsigned i = 0; i < 4; i++) {
      CHECK(cmd_begin(&dev));
      CHECK(SUCCEEDED(flush(&dev, false)));
   }
   CHECK(dev.submitted == 4 && dev.gated == 4 && !cpuWaits && !cpuSignals);
   CHECK(events == std::vector<unsigned>({1,2,3,1,2,3,1,2,3,1,2,3}));
   CHECK(barriers >= 8);
   completedValue = 4; retire(&dev);
   CHECK(dev.submittedCommands.empty());
   D3D10DDI_DEVICEFUNCS devTable = {}; device_fill_table(&devTable);
   for (unsigned failure = 1; failure <= 3; failure++) {
      reset(); reset_device(dev, &adapter); failAt = failure;
      CHECK(cmd_begin(&dev)); devTable.pfnFlush({&dev});
      CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(FAILED(dev.lost) && !cpuSignals);
      CHECK(submissions == (failure >= 2) && gates == (failure == 3));
      CHECK(dev.submitted == (failure == 3));
      const unsigned previous = signals;
      devTable.pfnFlush({&dev});
      CHECK(signals == previous && setErrorCalls == 2 && lastError == D3DDDIERR_DEVICEREMOVED);
   }
   std::puts("PASS: every submit is bidirectional; failures never fabricate completion");
#endif
}

static void nonblocking_map()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
   Chunk chunk; uint8_t bytes[64] = {}; chunk.cpu = bytes;
   Resource res; res.dev = &dev; res.size = sizeof(bytes); res.slice = {&chunk, 0, sizeof(bytes)};
   CHECK(cmd_begin(&dev)); res.sliceLastWrite = res.sliceLastUse = 1;
   D3D10DDI_MAPPED_SUBRESOURCE out = {};
   table.pfnStagingResourceMap({&dev}, {&res}, 0, D3D10_DDI_MAP_READ,
                              D3D10_DDI_MAP_FLAG_DONOTWAIT, &out);
   CHECK(!out.pData && lastError == DXGI_DDI_ERR_WASSTILLDRAWING);
   CHECK(!cpuWaits && dev.submitted == 1 && SUCCEEDED(dev.lost));
   completedValue = 1; lastError = S_OK;
   table.pfnStagingResourceMap({&dev}, {&res}, 0, D3D10_DDI_MAP_READ,
                              D3D10_DDI_MAP_FLAG_DONOTWAIT, &out);
   CHECK(out.pData == bytes && out.RowPitch == sizeof(bytes) && lastError == S_OK);
   std::puts("PASS: DONOTWAIT submits progress without a CPU wait");
}

static void amortized_processing_contract()
{
   /* 1. Negotiated UM callback table read with guard pages: DDI10 must not read
    * beyond D3D10DDI_CORELAYER_DEVICECALLBACKS, while DDI11.1 and WDDM2.0 must
    * capture pfnPerformAmortizedProcessingCb. */
   SYSTEM_INFO sys{};
   GetSystemInfo(&sys);
   auto *page = static_cast<unsigned char *>(VirtualAlloc(nullptr, sys.dwPageSize * 2,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   CHECK(page);
   DWORD oldProtect = 0;
   CHECK(VirtualProtect(page + sys.dwPageSize, sys.dwPageSize, PAGE_NOACCESS, &oldProtect));

   static unsigned amortizedCalls;
   static DWORD entryThreadId;
   static Device *activeAmortizedDev;
   static D3D11_1DDI_DEVICEFUNCS *activeTable11;
   static D3D10DDI_HDEVICE activeHandle;
   static D3D10DDI_HSAMPLER reentrantSampler;
   static bool doReentrantDestroy, doNestedFlush, checkUnlockedFromOtherThread;
   static bool otherThreadSawUnlocked, sameThreadMatched;

   auto make_adapter = [](Adapter &adapter) {
      adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
      adapter.vk.caps.maxViewports = 16;
      adapter.vk.vk.GetPhysicalDeviceFeatures2 = [](VkPhysicalDevice, VkPhysicalDeviceFeatures2 *) VKAPI_CALL {};
      adapter.vk.vk.CreateDevice = [](VkPhysicalDevice, const VkDeviceCreateInfo *,
                                      const VkAllocationCallbacks *, VkDevice *out) VKAPI_CALL {
         *out = handle<VkDevice>(0x100);
         return VK_SUCCESS;
      };
      static VkDeviceApi api;
#define X(n) api.n = Stub<PFN_vk##n>::call;
      TGD3D_VK_DEVICE_FUNCS(X)
      TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
      api.GetDeviceQueue = [](VkDevice, UINT, UINT, VkQueue *out) VKAPI_CALL { *out = handle<VkQueue>(0x200); };
      api.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *out) VKAPI_CALL {
         *out = handle<VkSemaphore>(3); return VK_SUCCESS;
      };
      api.CreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *out) VKAPI_CALL {
         *out = handle<VkCommandPool>(4); return VK_SUCCESS;
      };
      api.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
         *out = handle<VkDescriptorSetLayout>(5); return VK_SUCCESS;
      };
      api.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
         *out = handle<VkPipelineLayout>(6); return VK_SUCCESS;
      };
      api.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(7); return VK_SUCCESS;
      };
      api.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
         *out = completedValue; return VK_SUCCESS;
      };
      adapter.vk.vk.GetDeviceProcAddr = [](VkDevice, const char *name) VKAPI_CALL -> PFN_vkVoidFunction {
#define X(n) if (!std::strcmp(name, "vk" #n)) return reinterpret_cast<PFN_vkVoidFunction>(api.n);
         TGD3D_VK_DEVICE_FUNCS(X)
         TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
         return nullptr;
      };
   };

   auto make_runtime_callbacks = [](D3DDDI_DEVICECALLBACKS &kt) {
      /* CreateDevice always establishes the runtime context and paging queue,
       * including this CPU Vulkan substitute. Supply the same required
       * callback contract as the existing device-construction controls. */
      static UINT64 pagingValue;
      pagingValue = 0;
      kt.pfnCreateContextVirtualCb = [](HANDLE h, D3DDDICB_CREATECONTEXTVIRTUAL *ctx) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && ctx->EngineAffinity == 1);
         ctx->hContext = handle<HANDLE>(0x3000); return S_OK;
      };
      kt.pfnDestroyContextCb = [](HANDLE h, const D3DDDICB_DESTROYCONTEXT *ctx) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && ctx->hContext == handle<HANDLE>(0x3000));
         return S_OK;
      };
      kt.pfnCreatePagingQueueCb = [](HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *queue) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && queue->Priority == D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL);
         queue->hPagingQueue = 0x600; queue->hSyncObject = 0x601;
         queue->FenceValueCPUVirtualAddress = &pagingValue; return S_OK;
      };
      kt.pfnDestroyPagingQueueCb = [](HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *queue) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && queue->hPagingQueue == 0x600);
         return S_OK;
      };
      kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnEvictCb = [](HANDLE, D3DDDICB_EVICT *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnMapGpuVirtualAddressCb = [](HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnFreeGpuVirtualAddressCb = [](HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnLock2Cb = [](HANDLE, D3DDDICB_LOCK2 *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnUnlock2Cb = [](HANDLE, const D3DDDICB_UNLOCK2 *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   };

   const auto amortizedCb = [](D3D10DDI_HRTCORELAYER h) APIENTRY {
      CHECK(h.handle == handle<HANDLE>(0x7777));
      ++amortizedCalls;
      sameThreadMatched = GetCurrentThreadId() == entryThreadId;
      if (checkUnlockedFromOtherThread && activeAmortizedDev) {
         std::thread probe([&] {
            if (TryEnterCriticalSection(&activeAmortizedDev->ddiMutex.section)) {
               otherThreadSawUnlocked = true;
               LeaveCriticalSection(&activeAmortizedDev->ddiMutex.section);
            }
         });
         probe.join();
      }
      if (doReentrantDestroy && activeTable11 && activeHandle.pDrvPrivate) {
         if (reentrantSampler.pDrvPrivate) {
            activeTable11->pfnDestroySampler(activeHandle, reentrantSampler);
            reentrantSampler.pDrvPrivate = nullptr;
         }
      }
      if (doNestedFlush && activeTable11 && activeHandle.pDrvPrivate)
         CHECK(activeTable11->pfnFlush(activeHandle, 0));
   };

   for (UINT iface : {D3D10_0_7_DDI_INTERFACE_VERSION, D3D11_1_DDI_INTERFACE_VERSION,
                      D3DWDDM2_0_DDI_INTERFACE_VERSION}) {
      Adapter adapter;
      make_adapter(adapter);
      D3DDDI_DEVICECALLBACKS kt{};
      make_runtime_callbacks(kt);
      DeviceSlot slot{};
      D3D10DDIARG_CREATEDEVICE args{};
      args.hDrvDevice.pDrvPrivate = &slot;
      args.hRTDevice.handle = handle<HANDLE>(0x4000);
      args.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      args.pKTCallbacks = &kt;
      DXGI_DDI_BASE_CALLBACKS dxgiCb{};
      DXGI1_4_DDI_BASE_FUNCTIONS dxgi14{};
      DXGI1_2_DDI_BASE_FUNCTIONS dxgi12{};
      DXGI1_1_DDI_BASE_FUNCTIONS dxgi11{};
      D3D10DDI_DEVICEFUNCS t10{};
      D3D11_1DDI_DEVICEFUNCS t11{};
      D3DWDDM2_0DDI_DEVICEFUNCS t20{};
      PFND3D10DDI_RETRIEVESUBOBJECT retrieve = nullptr;
      args.Interface = iface;
      args.Version = iface == D3DWDDM2_0_DDI_INTERFACE_VERSION ?
         (UINT(D3DWDDM2_0_DDI_BUILD_VERSION) << 16) : 0;
      args.DXGIBaseDDI.pDXGIBaseCallbacks = &dxgiCb;
      if (iface == D3D10_0_7_DDI_INTERFACE_VERSION) {
         auto *um10 = reinterpret_cast<D3D10DDI_CORELAYER_DEVICECALLBACKS *>(
            page + sys.dwPageSize - sizeof(D3D10DDI_CORELAYER_DEVICECALLBACKS));
         std::memset(um10, 0, sizeof(*um10));
         um10->pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
         args.pUMCallbacks = um10;
         args.pDeviceFuncs = &t10;
         args.DXGIBaseDDI.pDXGIDDIBaseFunctions2 = &dxgi11;
         CHECK(CreateDevice({&adapter}, &args) == S_OK);
         CHECK(slot.state && !slot.state->performAmortizedProcessing);
         t10.pfnFlush({&slot});
         t10.pfnDestroyDevice({&slot});
         CHECK(!slot.state);
      } else if (iface == D3D11_1_DDI_INTERFACE_VERSION) {
         auto *um11 = reinterpret_cast<D3D11DDI_CORELAYER_DEVICECALLBACKS *>(
            page + sys.dwPageSize - sizeof(D3D11DDI_CORELAYER_DEVICECALLBACKS));
         std::memset(um11, 0, sizeof(*um11));
         um11->pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
         um11->pfnPerformAmortizedProcessingCb = amortizedCb;
         args.p11UMCallbacks = um11;
         args.p11_1DeviceFuncs = &t11;
         args.DXGIBaseDDI.pDXGIDDIBaseFunctions3 = &dxgi12;
         args.ppfnRetrieveSubObject = &retrieve;
         CHECK(CreateDevice({&adapter}, &args) == S_OK);
         CHECK(slot.state && slot.state->performAmortizedProcessing == amortizedCb);
         t11.pfnDestroyDevice({&slot});
         CHECK(!slot.state);
      } else {
         auto *um20 = reinterpret_cast<D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS *>(
            page + sys.dwPageSize - sizeof(D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS));
         std::memset(um20, 0, sizeof(*um20));
         um20->pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
         um20->pfnPerformAmortizedProcessingCb = amortizedCb;
         um20->pfnCreateContextVirtualCb = [](D3D10DDI_HRTCORELAYER,
            D3DWDDM2_0DDICB_CREATECONTEXTVIRTUAL *ctx) APIENTRY -> HRESULT {
            ctx->hContext = handle<HANDLE>(0x3000); return S_OK;
         };
         args.pWDDM2_0UMCallbacks = um20;
         args.pWDDM2_0DeviceFuncs = &t20;
         args.DXGIBaseDDI.pDXGIDDIBaseFunctions5 = &dxgi14;
         args.ppfnRetrieveSubObject = &retrieve;
         CHECK(CreateDevice({&adapter}, &args) == S_OK);
         CHECK(slot.state && slot.state->performAmortizedProcessing == amortizedCb);
         t20.pfnDestroyDevice({&slot});
         CHECK(!slot.state);
      }
   }
   CHECK(VirtualFree(page, 0, MEM_RELEASE));

   /* 2. Same-thread, outside-lock, reentrant DestroySampler, nested DDI11->DDI10
    * Flush single-shot, empty Flush, non-Present submit, Present/Present1, and
    * failed submit exclusion. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
      dev.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      dev.performAmortizedProcessing = amortizedCb;
      static unsigned samplersDestroyed;
      samplersDestroyed = 0;
      dev.vk.DestroySampler = [](VkDevice, VkSampler, const VkAllocationCallbacks *) VKAPI_CALL {
         ++samplersDestroyed;
      };
      D3D11_1DDI_DEVICEFUNCS t11{}; device_fill_table11(&t11);
      D3DWDDM2_0DDI_DEVICEFUNCS t20{}; device_fill_table20(&t20);
      DXGI1_4_DDI_BASE_FUNCTIONS dxgi14{}; dxgi_fill_presentation14(&dxgi14);
      static HRESULT presentCbResult;
      presentCbResult = S_OK;
      DXGI_DDI_BASE_CALLBACKS dxgiCb{};
      dxgiCb.pfnPresentCb = [](HANDLE, DXGIDDICB_PRESENT *) APIENTRY -> HRESULT { return presentCbResult; };
      dev.dxgi = &dxgiCb;

      Sampler sampler{&dev, handle<VkSampler>(0x900)};
      /* Give DestroySampler an actual in-flight sequence. An unused sampler
       * has sequence zero and the nested empty Flush may retire it at once. */
      CHECK(cmd_begin(&dev) && flush(&dev, false) == S_OK);
      CHECK(submissions == 1 && completedValue == 0);
      amortizedCalls = 0;
      entryThreadId = GetCurrentThreadId();
      activeAmortizedDev = &dev;
      activeTable11 = &t11;
      activeHandle = {&dev};
      reentrantSampler = {&sampler};
      doReentrantDestroy = true;
      doNestedFlush = true;
      checkUnlockedFromOtherThread = true;
      otherThreadSawUnlocked = false;
      sameThreadMatched = false;

      /* Nested DDI11 -> DDI10 Flush with no recorded work still triggers once,
       * outside the lock, on the same thread; reentrant DestroySampler + nested
       * Flush inside the callback do not recursively re-fire the callback. */
      CHECK(t11.pfnFlush({&dev}, 0));
      CHECK(amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);
      CHECK(dev.deferred.size() == 1 && samplersDestroyed == 0);
      completedValue = 1;
      /* WDDM2.0 Flush -> DDI11 Flush -> DDI10 Flush with recorded work: single shot. */
      CHECK(cmd_begin(&dev));
      amortizedCalls = 0;
      doReentrantDestroy = false;
      doNestedFlush = false;
      otherThreadSawUnlocked = false;
      CHECK(t20.pfnFlush({&dev}, D3DWDDM2_0DDI_CONTEXTTYPE_3D, 0));
      CHECK(amortizedCalls == 1 && submissions == 2 && sameThreadMatched && otherThreadSawUnlocked);
      CHECK(dev.deferred.empty() && samplersDestroyed == 1);

      /* Non-Present, non-Flush actual submission (QueryGetData flushing a pending query). */
      Query q{}; q.dev = &dev; q.type = D3D10DDI_QUERY_EVENT; q.state = QueryState::Ended;
      CHECK(cmd_begin(&dev));
      q.seq = dev.recordingSeq();
      amortizedCalls = 0;
      otherThreadSawUnlocked = false;
      BOOL queryDone = FALSE;
      t11.pfnQueryGetData({&dev}, {&q}, &queryDone, sizeof(queryDone), 0);
      CHECK(submissions == 3 && amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);

      /* DXGI Present and Present1 (single-shot outside lock). */
      RuntimeResource *rt = nullptr;
      Resource primary{}; primary.dev = &dev; primary.kind = ResKind::Image;
      primary.storage.image = handle<VkImage>(0x10);
      D3D10DDIARG_CREATERESOURCE resDesc{};
      D3D10DDI_MIPINFO mip{720, 1280, 1, 720, 1280, 1};
      DXGI_DDI_PRIMARY_DESC pdesc{};
      pdesc.ModeDesc.Width = 720;
      pdesc.ModeDesc.Height = 1280;
      pdesc.ModeDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      pdesc.ModeDesc.RefreshRate = {60, 1};
      pdesc.ModeDesc.ScanlineOrdering = DXGI_DDI_MODE_SCANLINE_ORDER_PROGRESSIVE;
      pdesc.ModeDesc.Rotation = DXGI_DDI_MODE_ROTATION_IDENTITY;
      resDesc.pPrimaryDesc = &pdesc; resDesc.pMipInfoList = &mip;
      resDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      resDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; resDesc.MipLevels = resDesc.ArraySize = 1;
      resDesc.SampleDesc.Count = 1;
      dev.pagingQueue = 0x600;
      dev.kt.pfnMakeResidentCb = [](HANDLE h, D3DDDI_MAKERESIDENT *resident) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && resident->hPagingQueue == 0x600 &&
               resident->NumAllocations == 1 && resident->AllocationList[0] == 0x55);
         resident->PagingFenceValue = 0; return S_OK;
      };
      dev.kt.pfnSetDisplayModeCb = [](HANDLE, D3DDDICB_SETDISPLAYMODE *) APIENTRY -> HRESULT { return S_OK; };
      dev.kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
         a->pAllocationInfo2[0].hAllocation = 0x55;
         a->hKMResource = 0x56;
         return S_OK;
      };
      dev.kt.pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *) APIENTRY -> HRESULT { return S_OK; };
      CHECK(runtime_primary_create(&dev, &resDesc, {handle<HANDLE>(0x88)}, &rt,
         &primary.width, &primary.height, &primary.pitch) == S_OK);
      primary.storage.runtime = rt;

      DXGI_DDI_ARG_PRESENT present{};
      present.hDevice = reinterpret_cast<DXGI_DDI_HDEVICE>(&dev);
      present.hSurfaceToPresent = reinterpret_cast<DXGI_DDI_HRESOURCE>(&primary);
      present.Flags.Flip = 1;
      present.FlipInterval = DXGI_DDI_FLIP_INTERVAL_ONE;
      amortizedCalls = 0; otherThreadSawUnlocked = false;
      CHECK(dxgi14.pfnPresent(&present) == S_OK);
      CHECK(amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);

      DXGI_DDI_ARG_PRESENTSURFACE surf{present.hSurfaceToPresent, 0};
      DXGI_DDI_ARG_PRESENT1 present1{};
      present1.hDevice = present.hDevice;
      present1.phSurfacesToPresent = &surf;
      present1.SurfacesToPresent = 1;
      present1.Flags.Flip = 1;
      present1.FlipInterval = DXGI_DDI_FLIP_INTERVAL_ONE;
      amortizedCalls = 0; otherThreadSawUnlocked = false;
      CHECK(dxgi14.pfnPresent1(&present1) == S_OK);
      CHECK(amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);

      /* Failed PresentCb (device removed) and failed submit must not call amortized cb. */
      amortizedCalls = 0;
      presentCbResult = DXGI_ERROR_DEVICE_REMOVED;
      CHECK(dxgi14.pfnPresent(&present) == DXGI_ERROR_DEVICE_REMOVED);
      CHECK(amortizedCalls == 0 && FAILED(dev.lost));
      CHECK(!t11.pfnFlush({&dev}, 0) && amortizedCalls == 0);

      CHECK(runtime_destroy(rt) == S_OK);
      cmd_destroy(&dev);

      /* Failed QueueSubmit2 must not invoke amortized processing. */
      reset(); reset_device(dev, &adapter);
      dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
      dev.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      dev.performAmortizedProcessing = amortizedCb;
      failAt = 2; amortizedCalls = 0;
      CHECK(cmd_begin(&dev));
      CHECK(!t11.pfnFlush({&dev}, 0));
      CHECK(FAILED(dev.lost) && amortizedCalls == 0);
      cmd_destroy(&dev);
   }

   /* 3. Device lifetime retention: cross-thread DestroyDevice waits until callback
    * finishes without deadlocking reentrant DDIs, and same-thread DestroyDevice
    * inside callback defers `delete dev` until callback returns. */
   for (bool sameThreadDestroy : {false, true}) {
      Adapter adapter; make_adapter(adapter);
      D3DDDI_DEVICECALLBACKS kt{};
      make_runtime_callbacks(kt);
      D3D11_1DDI_DEVICEFUNCS t11{};
      DXGI1_2_DDI_BASE_FUNCTIONS dxgi12{};
      DXGI_DDI_BASE_CALLBACKS dxgiCb{};
      PFND3D10DDI_RETRIEVESUBOBJECT retrieve = nullptr;
      DeviceSlot slot{};
      static std::atomic<bool> destroyReturned;
      static std::thread destroyer;
      static D3D11_1DDI_DEVICEFUNCS *sTable;
      static DeviceSlot *sSlot;
      static bool sSameThread;
      destroyReturned = false;
      sTable = &t11; sSlot = &slot; sSameThread = sameThreadDestroy;
      amortizedCalls = 0;

      D3D11DDI_CORELAYER_DEVICECALLBACKS um11{};
      um11.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
      um11.pfnPerformAmortizedProcessingCb = [](D3D10DDI_HRTCORELAYER) APIENTRY {
         ++amortizedCalls;
         Sampler s{sSlot->state, handle<VkSampler>(0x91)};
         if (sSameThread) {
            sTable->pfnDestroySampler({sSlot}, {&s});
            sTable->pfnDestroyDevice({sSlot});
            CHECK(!sSlot->state);
         } else {
            destroyer = std::thread([&] {
               sTable->pfnDestroyDevice({sSlot});
               destroyReturned = true;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            CHECK(!destroyReturned && sSlot->state);
            sTable->pfnDestroySampler({sSlot}, {&s});
         }
      };
      D3D10DDIARG_CREATEDEVICE args{};
      args.hDrvDevice.pDrvPrivate = &slot;
      args.hRTDevice.handle = handle<HANDLE>(0x4000);
      args.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      args.pKTCallbacks = &kt;
      args.p11UMCallbacks = &um11;
      args.p11_1DeviceFuncs = &t11;
      args.DXGIBaseDDI.pDXGIBaseCallbacks = &dxgiCb;
      args.DXGIBaseDDI.pDXGIDDIBaseFunctions3 = &dxgi12;
      args.ppfnRetrieveSubObject = &retrieve;
      args.Interface = D3D11_1_DDI_INTERFACE_VERSION;
      CHECK(CreateDevice({&adapter}, &args) == S_OK);
      CHECK(t11.pfnFlush({&slot}, 0));
      if (!sameThreadDestroy) destroyer.join();
      CHECK(amortizedCalls == 1 && !slot.state);
   }
   activeAmortizedDev = nullptr; activeTable11 = nullptr;
   doReentrantDestroy = doNestedFlush = checkUnlockedFromOtherThread = false;
   std::puts("PASS: pfnPerformAmortizedProcessingCb negotiated read, same-thread/unlocked/reentrant/nested single-shot, Flush/Present/submit/fail and device lifetime (CPU controls)");
}

static void retirement_oom_contract()
{
   const auto init_retirement_device = [](Device &dev, Adapter &adapter) {
      init_device(dev, &adapter);
      adapter.vk.caps.memory.memoryTypeCount = 1;
      adapter.vk.caps.memory.memoryTypes[0].propertyFlags =
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   };
   /* 1. Creation-time reservation allows zero-allocation retirement under OOM,
    * preserving exact lastUse/seq, slice refs, and View-before-Image order. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_retirement_device(dev, adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      state_fill_table(&t10);
      query_fill_table(&t10);
      static unsigned imagesCreated, imagesDestroyed, memoriesDestroyed, samplersDestroyed, poolsDestroyed;
      imagesCreated = imagesDestroyed = memoriesDestroyed = samplersDestroyed = poolsDestroyed = 0;
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
         *out = handle<VkImage>(0x100 + ++imagesCreated); return VK_SUCCESS;
      };
      dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *req) VKAPI_CALL {
         req->size = 4096; req->alignment = 256; req->memoryTypeBits = 1;
      };
      dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
         *out = handle<VkDeviceMemory>(0x200); return VK_SUCCESS;
      };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         *out = handle<VkImageView>(0x300); return VK_SUCCESS;
      };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(0x400); return VK_SUCCESS;
      };
      dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
         *out = handle<VkBuffer>(0x500); return VK_SUCCESS;
      };
      dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *req) VKAPI_CALL {
         req->size = 4096; req->alignment = 256; req->memoryTypeBits = 1;
      };
      static uint8_t chunkMem[4096];
      dev.vk.MapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **out) VKAPI_CALL {
         *out = chunkMem; return VK_SUCCESS;
      };
      dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL {
         ++imagesDestroyed; events.push_back(5);
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL {
         ++memoriesDestroyed; events.push_back(6);
      };
      dev.vk.DestroySampler = [](VkDevice, VkSampler, const VkAllocationCallbacks *) VKAPI_CALL {
         ++samplersDestroyed;
      };
      dev.vk.DestroyQueryPool = [](VkDevice, VkQueryPool, const VkAllocationCallbacks *) VKAPI_CALL {
         ++poolsDestroyed;
      };
      dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
         *out = handle<VkQueryPool>(0x600); return VK_SUCCESS;
      };

      /* The DDI constructs and destroys these objects in runtime-owned bytes;
       * avoid a second C++ destructor on scope exit after DestroyResource. */
      alignas(Resource) BYTE imgBytes[sizeof(Resource)]{}, bufBytes[sizeof(Resource)]{};
      D3D10DDI_MIPINFO imgMip{32, 32, 1, 32, 32, 1};
      D3D10DDIARG_CREATERESOURCE imgDesc{};
      imgDesc.pMipInfoList = &imgMip; imgDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      imgDesc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE; imgDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      imgDesc.MipLevels = imgDesc.ArraySize = 1; imgDesc.SampleDesc.Count = 1;
      t10.pfnCreateResource({&dev}, &imgDesc, {imgBytes}, {});
      CHECK(SUCCEEDED(dev.lost));
      auto &imgRes = *std::launder(reinterpret_cast<Resource *>(imgBytes));
      CHECK(SUCCEEDED(dev.lost) && imgRes.storage.image);

      alignas(View) BYTE viewBytes[sizeof(View)]{};
      D3D10DDIARG_CREATESHADERRESOURCEVIEW srvDesc{};
      srvDesc.hDrvResource = {&imgRes}; srvDesc.Format = imgRes.format;
      srvDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      srvDesc.Tex2D = {0, 0, 1, 1};
      t10.pfnCreateShaderResourceView({&dev}, &srvDesc, {viewBytes}, {});
      CHECK(SUCCEEDED(dev.lost));
      CHECK(view_get(std::launder(reinterpret_cast<View *>(viewBytes))) != VK_NULL_HANDLE);

      Sampler sampMem{};
      D3D10_DDI_SAMPLER_DESC sampDesc{};
      sampDesc.AddressU = sampDesc.AddressV = sampDesc.AddressW = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
      t10.pfnCreateSampler({&dev}, &sampDesc, {&sampMem}, {});

      alignas(Query) BYTE queryBytes[sizeof(Query)]{};
      D3D10DDIARG_CREATEQUERY queryDesc{D3D10DDI_QUERY_OCCLUSION, 0};
      t10.pfnCreateQuery({&dev}, &queryDesc, {queryBytes}, {});

      D3D10DDI_MIPINFO bufMip{256, 1, 1, 256, 1, 1};
      D3D10DDIARG_CREATERESOURCE bufDesc{};
      bufDesc.pMipInfoList = &bufMip; bufDesc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
      bufDesc.Usage = D3D10_DDI_USAGE_DYNAMIC; bufDesc.BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;
      bufDesc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE; bufDesc.MipLevels = bufDesc.ArraySize = 1;
      bufDesc.SampleDesc.Count = 1;
      t10.pfnCreateResource({&dev}, &bufDesc, {bufBytes}, {});
      CHECK(SUCCEEDED(dev.lost));
      auto &bufRes = *std::launder(reinterpret_cast<Resource *>(bufBytes));
      Chunk *bufChunk = bufRes.slice.chunk;
      CHECK(bufChunk && bufChunk->live == 1);

      dev.submitted = 3;
      imgRes.storage.lastUse = 3;
      bufRes.sliceLastUse = 3;
      completedValue = 2;

      bool escaped = false;
      program_fail_new_after(0);
      try {
         t10.pfnDestroyShaderResourceView({&dev}, {viewBytes});
         t10.pfnDestroyResource({&dev}, {&imgRes});
         t10.pfnDestroySampler({&dev}, {&sampMem});
         t10.pfnDestroyQuery({&dev}, {queryBytes});
         t10.pfnDestroyResource({&dev}, {&bufRes});
      } catch (const std::bad_alloc &) {
         escaped = true;
      }
      program_fail_new_after(-1);
      CHECK(!escaped && SUCCEEDED(dev.lost));
      CHECK(!viewsDestroyed && !imagesDestroyed && !memoriesDestroyed && !samplersDestroyed && !poolsDestroyed);
      CHECK(bufChunk->live == 1 && dev.deferred.size() == 5 && dev.deferredSlices.size() == 1);

      retire(&dev);
      CHECK(!viewsDestroyed && !imagesDestroyed && dev.deferred.size() == 5 && dev.deferredSlices.size() == 1);

      completedValue = 3;
      events.clear();
      retire(&dev);
      CHECK(viewsDestroyed == 1 && imagesDestroyed == 1 && memoriesDestroyed == 1 &&
            samplersDestroyed == 1 && poolsDestroyed == 1);
      CHECK(dev.deferred.empty() && dev.deferredSlices.empty() && !bufChunk->live);
      CHECK(events == std::vector<unsigned>({4, 5, 6}));
      upload_destroy(&dev);
      cmd_destroy(&dev);
   }

   /* 2. Direct/unreserved defer() OOM during view_destroy and storage_destroy:
    * partial enqueued + unqueued GPU handles retain ownership, exception does
    * not escape, device is marked lost and retained on undrainedDevices. */
   {
      reset();
      Adapter adapter;
      Device *dev = new Device();
      init_device(*dev, &adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      device_fill_table(&t10);
      static unsigned imagesDestroyed, memoriesDestroyed, bufferViewsDestroyed, vkDeviceDestroys;
      imagesDestroyed = memoriesDestroyed = bufferViewsDestroyed = vkDeviceDestroys = 0;
      dev->vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL { ++imagesDestroyed; };
      dev->vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL { ++memoriesDestroyed; };
      dev->vk.DestroyBufferView = [](VkDevice, VkBufferView, const VkAllocationCallbacks *) VKAPI_CALL { ++bufferViewsDestroyed; };
      dev->vk.DestroyDevice = [](VkDevice, const VkAllocationCallbacks *) VKAPI_CALL { ++vkDeviceDestroys; };

      alignas(Resource) unsigned char resBytes[sizeof(Resource)]{};
      Resource *res = new (resBytes) Resource();
      res->dev = dev; res->kind = ResKind::Image;
      res->storage.image = handle<VkImage>(0x10);
      res->storage.memory = handle<VkDeviceMemory>(0x20);
      res->storage.lastUse = 2;
      dev->resources = res;
      alignas(View) unsigned char viewBytes[sizeof(View)]{};
      View *view = new (viewBytes) View();
      view->dev = dev; view->res = res; view->next = nullptr;
      res->views = view;
      dev->views.push_back(view);
      view->cache[0] = {res->storage.image, handle<VkImageView>(0x30), false};
      view->cache[1] = {res->storage.image, handle<VkImageView>(0x31), true};
      view->bufferView = handle<VkBufferView>(0x40);
      dev->submitted = 2;
      completedValue = 1;

      /* Let the 1st defer() allocate & enqueue, then fail all subsequent news. */
      bool escaped = false;
      program_fail_new_after(1);
      try {
         t10.pfnDestroyShaderResourceView({dev}, {view});
         t10.pfnDestroyResource({dev}, {res});
      } catch (const std::bad_alloc &) {
         escaped = true;
      }
      program_fail_new_after(-1);
      CHECK(!escaped && dev->views.empty() && !dev->resources);
      CHECK(dev->deferred.size() == 1 && dev->deferred.front().seq == 2);
      CHECK(!viewsDestroyed && !imagesDestroyed && !memoriesDestroyed && !bufferViewsDestroyed);
      /* DestroyResource's removal-only DDI scope records the D3D status as
       * well as reporting it through SetErrorCb. */
      CHECK(dev->lost == D3DDDIERR_DEVICEREMOVED && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(dev->unqueuedDeferredHandles);

      /* Advancing completedValue after removal must not retire deferred items. */
      completedValue = 2;
      retire(dev, false);
      CHECK(dev->deferred.size() == 1 && !viewsDestroyed && !imagesDestroyed && !memoriesDestroyed);

      /* DestroyDevice retains dev in adapter.undrainedDevices without DestroyDevice. */
      DeviceSlot slot{dev};
      t10.pfnDestroyDevice({&slot});
      CHECK(!slot.state && adapter.undrainedDevices == dev && !vkDeviceDestroys);
      CHECK(!viewsDestroyed && !imagesDestroyed && !memoriesDestroyed);
      adapter.undrainedDevices = nullptr;
      delete dev;
   }

   /* 3. Direct/unreserved defer() OOM when seq is already idle (seq == 0 or
    * sequence_done): disposes immediately without error or leaking handles. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      completedValue = 5;
      dev.submitted = 5;
      program_fail_new_after(0);
      defer(&dev, DeferredType::ImageView, 0x77, 5, handle<VkImage>(0x10));
      defer(&dev, DeferredType::ImageView, 0x78, 0, handle<VkImage>(0x10));
      program_fail_new_after(-1);
      CHECK(SUCCEEDED(dev.lost) && !dev.unqueuedDeferredHandles && viewsDestroyed == 2 && dev.deferred.empty());
   }

   /* 4. Direct/unreserved slice_release() OOM retains Chunk::live & unqueuedSeq,
    * does not escape DDI or retire prematurely, and cleans up on idle teardown. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      Chunk *chunk = new Chunk();
      chunk->live = 2;
      chunk->reuseOwner = reinterpret_cast<Resource *>(0x1234);
      dev.chunks.push_back(chunk);
      dev.submitted = 4;
      completedValue = 3;

      alignas(Resource) unsigned char bufBytes[sizeof(Resource)]{};
      Resource *buf = new (bufBytes) Resource();
      buf->dev = &dev; buf->kind = ResKind::Buffer; buf->size = 64;
      buf->slice = {chunk, 0, 64}; buf->sliceLastUse = 4;
      dev.resources = buf;
      chunk->reuseOwner = buf;

      bool escaped = false;
      program_fail_new_after(0);
      try {
         t10.pfnDestroyResource({&dev}, {buf});
      } catch (const std::bad_alloc &) {
         escaped = true;
      }
      program_fail_new_after(-1);
      CHECK(!escaped && !dev.resources && dev.deferredSlices.empty());
      CHECK(chunk->live == 2 && chunk->unqueuedDeferred == 1 && chunk->unqueuedSeq == 4);
      CHECK(!chunk->reuseOwner);
      CHECK(dev.lost == D3DDDIERR_DEVICEREMOVED && lastError == D3DDDIERR_DEVICEREMOVED);

      completedValue = 4;
      retire(&dev, false);
      CHECK(chunk->live == 2 && chunk->unqueuedDeferred == 1);

      retire(&dev, true);
      CHECK(chunk->live == 1 && !chunk->unqueuedDeferred);
      upload_destroy(&dev);
   }

   /* 5. R1 balanced reservation: repeated image_create, view_get, compile,
    * CreateSampler, and CreateQuery failures leave deferredReserved and
    * freeDeferred node count stable without GPU child leaks. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_retirement_device(dev, adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      state_fill_table(&t10);
      query_fill_table(&t10);
      shader_fill_table(&t10);

      static unsigned liveImages, liveMemories, liveImageViews, liveSamplers, livePools, liveShaders;
      static int failMode;
      liveImages = liveMemories = liveImageViews = liveSamplers = livePools = liveShaders = 0;
      failMode = 0;
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
         if (failMode == 1) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         *out = handle<VkImage>(0x1100 + ++liveImages);
         return VK_SUCCESS;
      };
      dev.vk.DestroyImage = [](VkDevice, VkImage img, const VkAllocationCallbacks *) VKAPI_CALL {
         if (img) --liveImages;
      };
      dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *req) VKAPI_CALL {
         req->size = 4096; req->alignment = 256; req->memoryTypeBits = 1;
      };
      dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
         if (failMode == 2) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         *out = handle<VkDeviceMemory>(0x1200 + ++liveMemories);
         return VK_SUCCESS;
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory mem, const VkAllocationCallbacks *) VKAPI_CALL {
         if (mem) --liveMemories;
      };
      dev.vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) VKAPI_CALL {
         return failMode == 3 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
      };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         if (failMode == 4) return VK_ERROR_OUT_OF_HOST_MEMORY;
         *out = handle<VkImageView>(0x1300 + ++liveImageViews);
         return VK_SUCCESS;
      };
      dev.vk.DestroyImageView = [](VkDevice, VkImageView v, const VkAllocationCallbacks *) VKAPI_CALL {
         if (v) --liveImageViews;
      };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *) VKAPI_CALL {
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      };
      dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *) VKAPI_CALL {
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      };
      dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *, const VkAllocationCallbacks *, VkShaderEXT *) VKAPI_CALL {
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      };

      D3D10DDI_MIPINFO mip{32, 32, 1, 32, 32, 1};
      D3D10DDIARG_CREATERESOURCE imgDesc{};
      imgDesc.pMipInfoList = &mip; imgDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      imgDesc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE; imgDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      imgDesc.MipLevels = imgDesc.ArraySize = 1; imgDesc.SampleDesc.Count = 1;

      size_t peakFree = 0;
      for (int iter = 0; iter < 12; ++iter) {
         failMode = 1 + (iter % 3);
         Resource res{};
         res.dev = &dev; res.kind = ResKind::Image; res.imageType = VK_IMAGE_TYPE_2D;
         res.format = imgDesc.Format; res.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
         res.width = 32; res.height = 32; res.depth = 1; res.mips = 1; res.arraySize = 1; res.samples = VK_SAMPLE_COUNT_1_BIT;
         res.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
         CHECK(FAILED(image_create(&dev, &res)));
         CHECK(dev.deferredReserved == 0 && !liveImages && !liveMemories);
         if (!iter) peakFree = dev.freeDeferred.size();
         CHECK(dev.freeDeferred.size() == peakFree);
      }

      failMode = 0;
      Resource okImg{};
      okImg.dev = &dev; okImg.kind = ResKind::Image; okImg.imageType = VK_IMAGE_TYPE_2D;
      okImg.format = imgDesc.Format; okImg.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
      okImg.width = 32; okImg.height = 32; okImg.depth = 1; okImg.mips = 1; okImg.arraySize = 1; okImg.samples = VK_SAMPLE_COUNT_1_BIT;
      okImg.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      CHECK(SUCCEEDED(image_create(&dev, &okImg)));
      CHECK(dev.deferredReserved == 2 && liveImages == 1 && liveMemories == 1);

      View view{};
      view.dev = &dev; view.res = &okImg; view.type = ViewType::SRV;
      view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.info.format = VK_FORMAT_R8G8B8A8_UNORM;
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      failMode = 4;
      for (int iter = 0; iter < 6; ++iter) {
         CHECK(view_get(&view) == VK_NULL_HANDLE);
         CHECK(dev.deferredReserved == 2 && !liveImageViews);
         CHECK(dev.freeDeferred.size() == 3);
      }

      for (int iter = 0; iter < 4; ++iter) {
         dev.lost = S_OK;
         Sampler samp{};
         D3D10_DDI_SAMPLER_DESC sd{};
         sd.AddressU = sd.AddressV = sd.AddressW = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
         t10.pfnCreateSampler({&dev}, &sd, {&samp}, {});
         dev.lost = S_OK;
         alignas(Query) BYTE queryBytes[sizeof(Query)]{};
         D3D10DDIARG_CREATEQUERY qd{D3D10DDI_QUERY_OCCLUSION, 0};
         t10.pfnCreateQuery({&dev}, &qd, {queryBytes}, {});
         CHECK(dev.deferredReserved == 2 && dev.freeDeferred.size() == 3);
      }

      const auto u32_le = [](const BYTE *p) {
         UINT v = 0;
         std::memcpy(&v, p, sizeof(v));
         return v;
      };
      std::vector<UINT> vsTokens;
      std::vector<D3D10DDIARG_SIGNATURE_ENTRY> vsIn, vsOut;
      for (UINT c = 0; c < u32_le(g_VS + 28); ++c) {
         const BYTE *chunk = g_VS + u32_le(g_VS + 32 + 4 * c);
         const BYTE *data = chunk + 8;
         if (!std::memcmp(chunk, "SHDR", 4) || !std::memcmp(chunk, "SHEX", 4)) {
            vsTokens.resize(u32_le(chunk + 4) / 4);
            std::memcpy(vsTokens.data(), data, u32_le(chunk + 4));
         } else if (!std::memcmp(chunk, "ISGN", 4) || !std::memcmp(chunk, "OSGN", 4)) {
            auto &entries = chunk[0] == 'I' ? vsIn : vsOut;
            for (UINT i = 0; i < u32_le(data); ++i) {
               const BYTE *e = data + 8 + 24 * i;
               entries.push_back({(D3D10_SB_NAME)u32_le(e + 8), u32_le(e + 16), e[20]});
            }
         }
      }
      D3D10DDIARG_STAGE_IO_SIGNATURES vsSig{vsIn.data(), (UINT)vsIn.size(), vsOut.data(), (UINT)vsOut.size()};
      const UINT badTokens[2] = {(uint32_t(D3D10_SB_VERTEX_SHADER) << 16) | 0x0050u, 2u};
      D3D10DDIARG_STAGE_IO_SIGNATURES emptySig{};
      for (int iter = 0; iter < 4; ++iter) {
         dev.lost = S_OK;
         alignas(Shader) BYTE badMem[sizeof(Shader)];
         t10.pfnCreateVertexShader({&dev}, badTokens, {badMem}, {}, &emptySig);
         dev.lost = S_OK;
         alignas(Shader) BYTE vsMem[sizeof(Shader)];
         t10.pfnCreateVertexShader({&dev}, vsTokens.data(), {vsMem}, {}, &vsSig);
         CHECK(dev.deferredReserved == 2 && !liveShaders && dev.freeDeferred.size() == 3);
      }

      completedValue = 0;
      storage_destroy(&dev, okImg.storage, true);
      CHECK(dev.deferredReserved == 0 && !liveImages && !liveMemories);
      dev.freeDeferred.clear();
      cmd_destroy(&dev);
   }

   /* 6. R2 completion-advancing defer() OOM preserves View -> Image -> Memory order. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      static unsigned imagesDestroyed, memoriesDestroyed;
      imagesDestroyed = memoriesDestroyed = 0;
      dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(viewsDestroyed == 1 && memoriesDestroyed == 0);
         ++imagesDestroyed;
         events.push_back(5);
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(viewsDestroyed == 1 && imagesDestroyed == 1);
         ++memoriesDestroyed;
         events.push_back(6);
      };

      const VkImage img = handle<VkImage>(0x2100);
      const VkImageView view = handle<VkImageView>(0x2200);
      const VkDeviceMemory mem = handle<VkDeviceMemory>(0x2300);
      dev.submitted = 7;
      completedValue = 6;
      defer(&dev, DeferredType::ImageView, (uint64_t)view, 7, img);
      CHECK(dev.deferred.size() == 1 && dev.freeDeferred.empty() && !viewsDestroyed);

      completedValue = 7;
      program_fail_new_after(0);
      defer(&dev, DeferredType::Image, (uint64_t)img, 7);
      defer(&dev, DeferredType::Memory, (uint64_t)mem, 7);
      program_fail_new_after(-1);
      retire(&dev, false);
      CHECK(SUCCEEDED(dev.lost) && !dev.unqueuedDeferredHandles);
      CHECK(viewsDestroyed == 1 && imagesDestroyed == 1 && memoriesDestroyed == 1);
      CHECK(events == std::vector<unsigned>({4, 5, 6}) && dev.deferred.empty());

      /* If an earlier dependent ImageView cannot drain (ResetCommandBuffer
       * fails inside retire(false) on completed=8), Memory/Image must retain
       * rather than destroying ahead of the pending View. */
      viewsDestroyed = imagesDestroyed = memoriesDestroyed = 0;
      events.clear();
      dev.freeDeferred.clear(); /* Force the intended record-allocation OOM. */
      submissions = 7; /* Match the existing submitted timeline in the stubs. */
      CHECK(cmd_begin(&dev));
      CHECK(SUCCEEDED(flush(&dev, false))); /* submitted == 8 */
      CHECK(dev.submitted == 8 && submissions == 8);
      completedValue = 7;
      defer(&dev, DeferredType::ImageView, (uint64_t)view, 8, img);
      completedValue = 8;
      dev.vk.ResetCommandBuffer = [](VkCommandBuffer, VkCommandBufferResetFlags) VKAPI_CALL {
         return VK_ERROR_DEVICE_LOST;
      };
      program_fail_new_after(0);
      defer(&dev, DeferredType::Image, (uint64_t)img, 8);
      program_fail_new_after(-1);
      CHECK(dev.lost == DXGI_ERROR_DEVICE_REMOVED && dev.unqueuedDeferredHandles);
      CHECK(!viewsDestroyed && !imagesDestroyed && dev.deferred.size() == 1);
      cmd_destroy(&dev);
   }
   std::puts("PASS: retirement OOM reservation/fallback preserves ownership, seq/slice refs, retirement order and no DDI exception escape (CPU controls)");
}

static void recording_and_frame_boundaries()
{
   Adapter adapter;
   reset(); Device dev; init_device(dev, &adapter);
   static unsigned reads;
   reads = 0;
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *value) VKAPI_CALL {
      ++reads; *value = completedValue; return VK_SUCCESS;
   };
   dev.barrierDedup = true;
   CHECK(!sequence_done(&dev, 1) && sequence_done(&dev, 0) && reads == 0);
   command_barrier(&dev);
   CHECK(barriers == 1);
   command_barrier(&dev);
   CHECK(barriers == 1);
   CHECK(cmd_begin(&dev));
   command_barrier(&dev);
   CHECK(barriers == 2);
   ImageStorage img; img.image = handle<VkImage>(730); img.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   image_use(&dev, img, false);
   CHECK(barriers == 3);
   command_barrier(&dev);
   command_barrier(&dev);
   CHECK(barriers == 4);
   image_use(&dev, img, true); // Already in GENERAL, no Vulkan work since the last barrier.
   CHECK(!dev.workSinceBarrier && img.writeSerial > dev.barrierSerial);
   barrier_for_read(&dev, img.writeSerial);
   CHECK(barriers == 5 && dev.barrierSerial == img.writeSerial);
   command_barrier(&dev);
   CHECK(barriers == 5);
   CHECK(flush(&dev, false) == S_OK);
   completedValue = 1;
   const unsigned before = reads;
   CHECK(sequence_done(&dev, 1) && sequence_done(&dev, 1) && reads == before + 1);
   CHECK(!sequence_done(&dev, 2) && reads == before + 1);
   cmd_destroy(&dev);
   // Each generated mip consumes the previous blit. No layout transition
   // intervenes on this ready image, so every level must re-arm the work bit.
   reset(); Device mips; init_device(mips, &adapter);
   Resource texture; texture.dev = &mips; texture.kind = ResKind::Image;
   texture.width = texture.height = 8; texture.depth = texture.arraySize = 1; texture.mips = 4;
   texture.storage.image = handle<VkImage>(731); texture.storage.layoutReady = true;
   View srv; srv.res = &texture; srv.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
   srv.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 4, 0, 1};
   static Device *recording;
   static UINT blits;
   recording = &mips; blits = 0;
   mips.vk.CmdBlitImage = [](VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout,
                             UINT count, const VkImageBlit *region, VkFilter) VKAPI_CALL {
      CHECK(count == 1 && recording->workSinceBarrier && region->srcSubresource.mipLevel == blits);
      CHECK(region->dstSubresource.mipLevel == blits + 1 && barriers == blits + 2);
      ++blits;
   };
   D3D10DDI_DEVICEFUNCS table{}; resource_fill_table(&table);
   table.pfnGenMips({&mips}, {&srv});
   barrier_for_read(&mips, texture.storage.writeSerial);
   CHECK(blits == 3 && barriers == 5);
   cmd_destroy(&mips);
   // The per-device fallback emits full dependencies even for an idle pair.
   reset(); Device fallback; init_device(fallback, &adapter);
   fallback.barrierDedup = false;
   command_barrier(&fallback); command_barrier(&fallback);
   CHECK(barriers == 2 && fallback.barrierSerial == fallback.writeSerial);
   cmd_destroy(&fallback);
#ifndef TGD3D_CPU_SYNC_CONTROL
   for (unsigned latency = 1; latency <= 4; ++latency) {
      reset(); Device frames; init_device(frames, &adapter);
      frames.presentLatency = latency;
      for (unsigned frame = 1; frame <= 9; ++frame) {
         for (unsigned i = 0; i < 3; ++i) {
            CHECK(cmd_begin(&frames));
            CHECK(flush(&frames, false) == S_OK);
         }
         CHECK(flush_present(&frames) == S_OK);
         CHECK(frames.submitted == frame * 3);
         CHECK(completedValue == (frame > latency ? (frame - latency) * 3 : 0));
      }
      cmd_destroy(&frames);
   }
   reset(); Device capped; init_device(capped, &adapter);
   for (unsigned i = 1; i <= 10; ++i) {
      CHECK(cmd_begin(&capped) && flush(&capped, true) == S_OK);
      CHECK(completedValue == (i > 8 ? i - 8 : 0));
   }
   cmd_destroy(&capped);
#endif
}

static void incomplete_fence_keeps_resources()
{
   Adapter adapter;
   for (VkResult result : {VK_TIMEOUT, VK_ERROR_DEVICE_LOST}) {
      reset(); Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev)); CHECK(SUCCEEDED(flush(&dev, false)));
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      if (result == VK_ERROR_DEVICE_LOST) {
         dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
            if (cpuWaits) return VK_ERROR_DEVICE_LOST;
            *out = completedValue; return VK_SUCCESS;
         };
      }
      dev.vk.WaitSemaphores = result == VK_TIMEOUT ?
         +[](VkDevice, const VkSemaphoreWaitInfo *, uint64_t timeout) VKAPI_CALL -> VkResult {
            CHECK(timeout == UINT64_C(1000000000)); ++cpuWaits; return VK_TIMEOUT;
         } : +[](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL -> VkResult {
            ++cpuWaits; return VK_ERROR_DEVICE_LOST;
         };
      CHECK(wait_sequence(&dev, 1, TGD3D_WAIT_DESTROY) == DXGI_ERROR_DEVICE_REMOVED);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(cpuWaits == (result == VK_TIMEOUT ? 30u : 1u));
      CHECK(!completedValue && !cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == 1 && dev.deferred.size() == 1);
      const unsigned previous = cpuWaits;
      CHECK(FAILED(wait_sequence(&dev, 1, TGD3D_WAIT_READBACK)) && cpuWaits == previous);
      CHECK(setErrorCalls == 1);
   }
   std::puts("PASS: timeout and device loss never complete or retire in-flight resources");
}

static void removed_fence_never_completes()
{
   Adapter adapter;
   for (unsigned mode = 0; mode < 3; ++mode) {
      reset(); Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev));
      if (mode) CHECK(flush(&dev, false) == S_OK);
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      if (mode == 2) {
         dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL -> VkResult {
            ++cpuWaits; completedValue = UINT64_MAX; return VK_SUCCESS;
         };
      } else {
         completedValue = UINT64_MAX;
      }
      const HRESULT hr = mode == 0 ? flush(&dev, false) :
         wait_sequence(&dev, 1, TGD3D_WAIT_READBACK);
      CHECK(hr == DXGI_ERROR_DEVICE_REMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(dev.submitted == 1 && submissions == 1 && !viewsDestroyed && !cpuSignals);
      CHECK(dev.submittedCommands.size() == 1 && dev.deferred.size() == 1);
      CHECK(cpuWaits == (mode == 2 ? 1u : 0u));
      retire(&dev);
      CHECK(!sequence_done(&dev, 1) && dev.completed() == 0);
      CHECK(flush(&dev, false) == hr && !viewsDestroyed && setErrorCalls == 1);
   }
   std::puts("PASS: all-ones render fence, including successful wait, never retires in-flight resources");
}

static unsigned completionReads, completionFailureRead;
static VkResult clearViewFailure;

static void completion_failure_propagates()
{
   Adapter adapter;
   auto hook_counter = [](Device &dev) {
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
         if (++completionReads >= completionFailureRead)
            return VK_ERROR_DEVICE_LOST;
         *out = completedValue;
         return VK_SUCCESS;
      };
   };
   auto verify_quiescent = [](Device &dev, HRESULT hr, unsigned reads) {
      retire(&dev);
      CHECK(!sequence_done(&dev, 1) && dev.completed() == 0);
      CHECK(flush(&dev, false) == hr);
      CHECK(wait_sequence(&dev, 1, TGD3D_WAIT_MODE_CHANGE) == hr);
      CHECK(completionReads == reads && setErrorCalls == 1 && !viewsDestroyed);
   };

   /* Active submission through flush(false): bidirectional GPU fence bridge
    * completes before retirement's completion sample reports device loss. */
   {
      reset(); Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev));
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      completionReads = 0; completionFailureRead = 1;
      hook_counter(dev);
      const HRESULT hr = flush(&dev, false);
      CHECK(hr == DXGI_ERROR_DEVICE_REMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(dev.submitted == 1 && submissions == 1 && completionReads == 1);
#ifndef TGD3D_CPU_SYNC_CONTROL
      CHECK(dev.gated == 1 && events == std::vector<unsigned>({1, 2, 3}));
#endif
      CHECK(!cpuWaits && !cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == 1 && dev.deferred.size() == 1);
      verify_quiescent(dev, hr, 1);
   }

   /* Real backpressure / sync-control flush(true) with > MAX_IN_FLIGHT queued
    * submissions: test every completion-read site without duplicate SetErrorCb
    * or post-failure retirement. */
#ifdef TGD3D_CPU_SYNC_CONTROL
   const unsigned flushReads = 4, waitStartRead = 3;
#else
   const unsigned flushReads = 5, waitStartRead = 4;
#endif
   D3D10DDI_DEVICEFUNCS devTable = {}; device_fill_table(&devTable);
   for (unsigned failRead = 1; failRead <= flushReads; ++failRead) {
      reset(); Device dev; init_device(dev, &adapter);
      for (unsigned s = 0; s < 9; ++s) {
         CHECK(cmd_begin(&dev)); CHECK(flush(&dev, false) == S_OK);
      }
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      completionReads = 0; completionFailureRead = failRead;
      hook_counter(dev);
      const HRESULT hr = flush(&dev, true);
      CHECK(hr == DXGI_ERROR_DEVICE_REMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(completionReads == failRead);
      CHECK(cpuWaits == (failRead >= waitStartRead ? 1u : 0u));
      CHECK(!cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == 9 && dev.deferred.size() == 1);
      verify_quiescent(dev, hr, failRead);
      devTable.pfnFlush({&dev});
      CHECK(setErrorCalls == 2 && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(completionReads == failRead && !viewsDestroyed);
   }

   /* wait_sequence: seq == 0 early-return trap, initial wait sample, post-wait
    * timing sample, and retirement after an already-completed sequence. */
   for (unsigned mode = 0; mode < 4; ++mode) {
      reset(); Device dev; init_device(dev, &adapter);
      if (mode) {
         CHECK(cmd_begin(&dev)); CHECK(flush(&dev, false) == S_OK);
      }
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      completionReads = 0;
      completionFailureRead = mode < 2 ? 1 : 2;
      completedValue = mode == 3 ? 1 : 0;
      hook_counter(dev);
      const HRESULT hr = wait_sequence(&dev, mode ? 1 : 0, TGD3D_WAIT_MODE_CHANGE);
      CHECK(hr == DXGI_ERROR_DEVICE_REMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(completionReads == completionFailureRead);
      CHECK(cpuWaits == (mode == 2 ? 1u : 0u) && !cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == (mode ? 1u : 0u) && dev.deferred.size() == 1);
      verify_quiescent(dev, hr, completionFailureRead);
   }

   /* Deferred clear materialization failure inside flush must set dev.lost and
    * report D3DDDIERR_DEVICEREMOVED rather than leaking OOM or S_OK. */
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            VK_ERROR_UNKNOWN, VK_ERROR_DEVICE_LOST}) {
      reset(); Device dev; init_device(dev, &adapter);
      clearViewFailure = failure;
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *,
                                  const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         *out = VK_NULL_HANDLE; return clearViewFailure;
      };
      Resource target; target.dev = &dev; target.kind = ResKind::Image;
      target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
      View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
      view.width = view.height = 32; view.layers = 1;
      dev.pendingClears.push_back({&view, {}, VK_IMAGE_ASPECT_COLOR_BIT});
      const HRESULT hr = flush(&dev, true);
      CHECK(hr == D3DDDIERR_DEVICEREMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1 && !submissions);
   }
   std::puts("PASS: completion-read failure propagates from Flush/wait/retirement; no further wait, submission or early resource release (CPU control)");
}

static void device_error_contract()
{
   Adapter adapter;
   for (HRESULT error : {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET,
                         D3DDDIERR_DEVICEREMOVED}) {
      reset(); Device dev; init_device(dev, &adapter);
      TG_ERROR(&dev, error);
      CHECK(dev.lost == error && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(!cmd_begin(&dev) && FAILED(flush(&dev, true)) && !submissions);
   }
   reset(); Device dev; init_device(dev, &adapter);
   TG_ERROR(&dev, E_INVALIDARG);
   CHECK(lastError == E_INVALIDARG && SUCCEEDED(dev.lost));
   std::puts("PASS: device loss uses the D3D DDI callback code and blocks new submissions");
}

static void rotated_views()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Resource a, b; a.dev = b.dev = &dev;
   a.kind = b.kind = ResKind::Image;
   a.storage.image = handle<VkImage>(10); b.storage.image = handle<VkImage>(11);
   a.storage.memory = handle<VkDeviceMemory>(20); b.storage.memory = handle<VkDeviceMemory>(21);
   a.storage.lastUse = b.storage.lastUse = 0;
   View va, vb; va.res = &a; vb.res = &b;
   va.cache[0] = {a.storage.image, handle<VkImageView>(30), false};
   vb.cache[0] = {a.storage.image, handle<VkImageView>(31), false};
   dev.views = {&va, &vb};
   defer(&dev, DeferredType::ImageView, 32, 0, a.storage.image);
   DXGI1_1_DDI_BASE_FUNCTIONS table = {}; dxgi_fill_table(&table, true);
   DXGI_DDI_HRESOURCE resources[2] = {(DXGI_DDI_HRESOURCE)&a, (DXGI_DDI_HRESOURCE)&b};
   DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES rotate = {};
   rotate.hDevice = (DXGI_DDI_HDEVICE)&dev; rotate.Resources = 2; rotate.pResources = resources;
   CHECK(SUCCEEDED(table.pfnRotateResourceIdentities(&rotate)));
   CHECK(b.storage.image == handle<VkImage>(10));
   storage_destroy(&dev, b.storage, true);
   CHECK(events == std::vector<unsigned>({4,4,4,5,6}) && dev.deferred.empty());
   CHECK(!va.cache[0].view && !vb.cache[0].view);
   events.clear();
   a.storage.lastUse = 2;
   va.cache[0] = {a.storage.image, handle<VkImageView>(33), false};
   storage_destroy(&dev, a.storage, false);
   CHECK(events.empty() && dev.deferred.size() == 3);
   completedValue = 1; retire(&dev); CHECK(events.empty());
   completedValue = 2; retire(&dev);
   CHECK(events == std::vector<unsigned>({4,5,6}) && dev.deferred.empty());
   std::puts("PASS: rotated cached/deferred views die before their image and memory");
}

static void graphics_storage_layout()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   constexpr VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
      VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
   adapter.vk.caps.tessellationShader = true;
   adapter.vk.caps.graphicsUavStages = stages;
   adapter.vk.caps.graphicsUavSlots = D3D_UAV_SLOTS;
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *info,
                                         const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      if (layouts == SET_GRAPHICS_UAV) {
         bool seen[(2 + GRAPHICS_STAGE_COUNT) * D3D_UAV_SLOTS]{};
         CHECK(info->bindingCount == std::size(seen));
         for (UINT i = 0; i < info->bindingCount; ++i) {
            const auto &b = info->pBindings[i];
            CHECK(b.binding < std::size(seen) && !seen[b.binding] && b.descriptorCount == 1);
            seen[b.binding] = true;
            const UINT range = b.binding / D3D_UAV_SLOTS;
            CHECK(b.stageFlags == (range < 2 ? stages : graphics_stage_flag(range - 2)));
            CHECK(b.descriptorType == (range == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER :
                                       range == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE));
         }
      }
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   CHECK(SUCCEEDED(device_layouts_create(&dev)) && layouts == SET_GRAPHICS_UAV + 1);
   Shader shaders[GRAPHICS_STAGE_COUNT];
   for (UINT s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
      dev.stage[s].shader = &shaders[s];
      for (auto type : {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}) {
         const UINT slot = type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? 5 : 63;
         shaders[s].bindings.push_back({graphics_uav_binding(s, slot, type), slot, type, 0});
      }
   }
   dev.framePools.push_back(handle<VkDescriptorPool>(200));
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(300); return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT count, const VkWriteDescriptorSet *w, UINT, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 2 + GRAPHICS_STAGE_COUNT);
      unsigned used = 0;
      for (UINT i = 0; i < count; ++i) {
         const UINT range = w[i].dstBinding / D3D_UAV_SLOTS;
         CHECK(range < 2 + GRAPHICS_STAGE_COUNT && w[i].dstBinding % D3D_UAV_SLOTS == (range < 2 ? 63u : 5u) && !(used & (1u << range)));
         used |= 1u << range;
         if (range == 0) CHECK(!*w[i].pTexelBufferView);
         else if (range == 1) CHECK(!w[i].pBufferInfo->buffer);
         else CHECK(!w[i].pImageInfo->imageView);
      }
      CHECK(used == (1u << (2 + GRAPHICS_STAGE_COUNT)) - 1); ++updates;
   };
   CHECK(bind_graphics_uavs(&dev, handle<VkCommandBuffer>(4)));
   auto *scratch = dev.shaderDescriptorData.data();
   for (auto &entry : dev.shaderDescriptorData) {
      entry.texel = handle<VkBufferView>(5);
      entry.image.imageView = handle<VkImageView>(6);
      entry.buffer.buffer = handle<VkBuffer>(7);
   }
   CHECK(bind_graphics_uavs(&dev, handle<VkCommandBuffer>(4)) && updates == 2 && dev.shaderDescriptorData.data() == scratch);
   device_layouts_destroy(&dev);
   std::puts("PASS: 448 graphics UAV layout bindings, seven unique writes for fifteen declarations in five stages, reusable null descriptor scratch (CPU control)");
}

static void state_rebind_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table = {};
   state_fill_table(&table);
   BlendState blend;
   DepthStencilState depth;
   RasterizerState rasterizer;
   ElementLayout layout;
   FLOAT factor[] = {0.25f, 0.5f, 0.75f, 1.0f};
   D3D10_DDI_VIEWPORT viewports[16] = {};
   D3D10_DDI_RECT scissors[16] = {};
   viewports[0].Width = viewports[0].Height = 32;
   scissors[0].right = scissors[0].bottom = 32;
   const D3D10DDI_HDEVICE h = {&dev};
   auto bind = [&]() {
      table.pfnSetBlendState(h, {&blend}, factor, 0x7fu);
      table.pfnSetDepthStencilState(h, {&depth}, 3);
      table.pfnSetRasterizerState(h, {&rasterizer});
      table.pfnIaSetInputLayout(h, {&layout});
      table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      table.pfnSetViewports(h, 1, 0, viewports);
      table.pfnSetScissorRects(h, 1, 0, scissors);
   };
   bind();
   /* Rebinding must leave both clean state and a pending command-buffer or
    * meta invalidation intact. Only an actual draw consumes dirty bits. */
   for (uint32_t pending : {0u, uint32_t(DIRTY_VERTEX_BUFFERS), uint32_t(DIRTY_ALL)}) {
      dev.dirty = pending;
      bind();
      CHECK(dev.dirty == pending);
   }
   dev.dirty = 0;
   factor[2] = 0.5f;
   table.pfnSetBlendState(h, {&blend}, factor, 0x7fu);
   CHECK(dev.dirty == (DIRTY_BLEND | DIRTY_SHADERS) && dev.blendFactor[2] == 0.5f);
   dev.dirty = 0;
   table.pfnSetBlendState(h, {&blend}, factor, 0x3fu);
   CHECK(dev.dirty == (DIRTY_BLEND | DIRTY_SHADERS) && dev.sampleMask == 0x3fu);
   dev.dirty = 0;
   table.pfnSetDepthStencilState(h, {&depth}, 7);
   CHECK(dev.dirty == DIRTY_DEPTH_STENCIL && dev.stencilRef == 7);
   dev.dirty = 0;
   table.pfnSetRasterizerState(h, {});
   CHECK(dev.dirty == (DIRTY_RASTERIZER | DIRTY_SCISSORS) && !dev.rasterizer);
   dev.dirty = 0;
   table.pfnIaSetInputLayout(h, {});
   CHECK(dev.dirty == (DIRTY_VERTEX_INPUT | DIRTY_SHADERS) && !dev.inputLayout);
   dev.dirty = 0;
   table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP);
   CHECK(dev.dirty == DIRTY_TOPOLOGY && dev.topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP);
   dev.dirty = 0;
   viewports[0].Width = 64;
   table.pfnSetViewports(h, 1, 0, viewports);
   CHECK(dev.dirty == (DIRTY_VIEWPORTS | DIRTY_SCISSORS) && dev.viewports[0].Width == 64);
   dev.dirty = 0;
   scissors[0].right = 64;
   table.pfnSetScissorRects(h, 1, 0, scissors);
   CHECK(dev.dirty == DIRTY_SCISSORS && dev.scissors[0].right == 64);
   /* The existing count clamp and empty bindings are part of the DDI
    * behavior, including callers with no array for an empty range. */
   table.pfnSetViewports(h, 17, 0, viewports);
   table.pfnSetScissorRects(h, 17, 0, scissors);
   CHECK(dev.viewportCount == 16 && dev.scissorCount == 16);
   dev.dirty = 0;
   table.pfnSetViewports(h, 16, 1, viewports);
   table.pfnSetScissorRects(h, 16, 1, scissors);
   CHECK(!dev.dirty);
   table.pfnSetViewports(h, 0, 16, nullptr);
   table.pfnSetScissorRects(h, 0, 16, nullptr);
   CHECK(!dev.viewportCount && !dev.scissorCount &&
         dev.dirty == (DIRTY_VIEWPORTS | DIRTY_SCISSORS));
   dev.dirty = 0;
   table.pfnSetViewports(h, 0, 0, nullptr);
   table.pfnSetScissorRects(h, 0, 0, nullptr);
   CHECK(!dev.dirty);
   std::puts("PASS: redundant state bindings preserve clean and pending state, changed values and empty ranges invalidate correctly");
}

static void msaa_srv_binding_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.caps.compute = true;
   for (auto &limit : adapter.vk.caps.maxWorkgroups) limit = 65535;
   static VkImageView expectedView;
   static unsigned descriptorWrites, draws, dispatches, imageViews;
   descriptorWrites = draws = dispatches = imageViews = 0;
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *,
                                   const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
      *out = handle<VkPipelineLayout>(200); return VK_SUCCESS;
   };
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                   const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
      *out = handle<VkDescriptorPool>(300); return VK_SUCCESS;
   };
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(400 + descriptorSets++); return VK_SUCCESS;
   };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                              const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
      const uintptr_t index = (uintptr_t)info->image - 800;
      CHECK(index < 4 && (info->viewType == VK_IMAGE_VIEW_TYPE_2D || info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY));
      const bool arrayed = info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      CHECK(info->subresourceRange.layerCount == (arrayed ? 2u : 1u));
      *out = handle<VkImageView>(900 + index * 2 + arrayed); ++imageViews; return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT count, const VkWriteDescriptorSet *writes,
                                   UINT, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 1 && writes[0].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
      CHECK(writes[0].pImageInfo && writes[0].pImageInfo->imageView == expectedView &&
            writes[0].pImageInfo->imageLayout == VK_IMAGE_LAYOUT_GENERAL);
      ++descriptorWrites;
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT n, UINT instances, UINT, UINT) VKAPI_CALL {
      CHECK(n == 3 && instances == 1); ++draws;
   };
   dev.vk.CmdDispatch = [](VkCommandBuffer, UINT x, UINT y, UINT z) VKAPI_CALL {
      CHECK(x == 1 && y == 1 && z == 1); ++dispatches;
   };
   CHECK(SUCCEEDED(device_layouts_create(&dev)));
   Shader vs, ps, cs;
   vs.dev = ps.dev = cs.dev = &dev;
   vs.stage = STAGE_VS; ps.stage = STAGE_PS; cs.stage = STAGE_CS;
   vs.variants.push_back({0, handle<VkShaderEXT>(600)});
   ps.variants.push_back({0, handle<VkShaderEXT>(601)});
   cs.variants.push_back({0, handle<VkShaderEXT>(602)});
   ps.srvMask[0] = 1;
   cs.computeSet = handle<VkDescriptorSetLayout>(700); cs.computeLayout = handle<VkPipelineLayout>(701);
   cs.bindings.push_back({0, 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7});
   dev.stage[STAGE_VS].shader = &vs; dev.stage[STAGE_PS].shader = &ps; dev.stage[STAGE_CS].shader = &cs;
   Resource target; target.dev = &dev; target.kind = ResKind::Image;
   target.storage.image = handle<VkImage>(750); target.storage.layoutReady = true;
   View rtv; rtv.dev = &dev; rtv.res = &target; rtv.type = ViewType::RTV;
   rtv.width = rtv.height = 32; rtv.layers = 1;
   rtv.cache[0] = {target.storage.image, handle<VkImageView>(751), false};
   dev.rtv[0] = &rtv; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
   Resource images[4]; View views[4];
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   for (UINT i = 0; i < 4; ++i) {
      Resource &image = images[i]; View &view = views[i];
      image.dev = &dev; image.kind = ResKind::Image; image.samples = VkSampleCountFlagBits(1u << i);
      image.storage.image = handle<VkImage>(800 + i); image.storage.layoutReady = true;
      view.dev = &dev; view.res = &image; view.type = ViewType::SRV;
      view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; view.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
      for (uint8_t kind : {5, 6, 7, 8}) {
         const bool match = i ? kind >= 7 : kind <= 6;
         expectedView = match ? handle<VkImageView>(900 + i * 2 + (kind == 6 || kind == 8)) : VK_NULL_HANDLE;
         ps.srvKind[0] = kind; cs.bindings[0].kind = kind;
         dev.stage[STAGE_PS].srv[0] = dev.stage[STAGE_CS].srv[0] = &view;
         dev.dirty = DIRTY_ALL;
         table.pfnDraw({&dev}, 3, 0);
         table.pfnDispatch({&dev}, 1, 1, 1);
         CHECK(!setErrorCalls && SUCCEEDED(dev.lost));
         if (match) CHECK(image.storage.lastUse == dev.recordingSeq());
      }
   }
   expectedView = VK_NULL_HANDLE;
   dev.stage[STAGE_PS].srv[0] = dev.stage[STAGE_CS].srv[0] = nullptr; dev.dirty = DIRTY_ALL;
   table.pfnDraw({&dev}, 3, 0); table.pfnDispatch({&dev}, 1, 1, 1);
   CHECK(draws == 17 && dispatches == 17 && descriptorWrites == 34 && imageViews == 8);
   CHECK(descriptorSets == 34 && !cpuWaits && !cpuSignals && !setErrorCalls);
   end_rendering(&dev); cmd_destroy(&dev); device_layouts_destroy(&dev);
   std::puts("PASS: graphics/compute 1/2/4/8-sample SRV snapshots, 2D/MS array shape, mismatched/null views and image lifetime references (CPU control)");
}

static void descriptor_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *info,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      CHECK(!(info->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR));
      if (!layouts) CHECK(info->bindingCount == 42);
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                   const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
      *out = handle<VkDescriptorPool>(200); return VK_SUCCESS;
   };
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet *writes,
                                   uint32_t, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 3); cbBindings.clear(); ++updates;
      for (unsigned i = 0; i < count; i++) {
         CHECK(writes[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
         cbBindings.push_back(writes[i].dstBinding); cbOffsets[i] = writes[i].pBufferInfo->offset;
         cbRanges[i] = writes[i].pBufferInfo->range; cbBuffers[i] = writes[i].pBufferInfo->buffer;
      }
   };
   CHECK(SUCCEEDED(device_layouts_create(&dev)) && layouts == 3);
   Shader shaders[3]; Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
   Resource cb[3];
   for (unsigned i = 0; i < 3; i++) {
      shaders[i].dev = &dev; shaders[i].stage = (Stage)i;
      shaders[i].cbMask = 1 << 13; shaders[i].variants.push_back({0, handle<VkShaderEXT>(600 + i)});
      dev.stage[i].shader = &shaders[i];
      cb[i].dev = &dev; cb[i].kind = ResKind::Buffer;
      cb[i].slice = {&chunk, i * 256, 64}; cb[i].size = 64;
      const D3D10DDI_HRESOURCE binding = {&cb[i]};
      set_constant_buffers(&dev, (Stage)i, 13, 1, &binding);
   }
   Resource target; target.dev = &dev; target.kind = ResKind::Image;
   target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
   View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
   view.width = view.height = 32; view.layers = 1;
   view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
   dev.rtv[0] = &view; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
   D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 1 && cbBindings == std::vector<uint32_t>({13,27,41}));
   CHECK(cbOffsets[0] == 0 && cbOffsets[1] == 256 && cbOffsets[2] == 512);
   textureAllocations = 0; countTextureAllocations = true;
   table.pfnDraw({&dev}, 3, 0);
   countTextureAllocations = false;
   std::printf("Steady descriptor draw allocations: %u\n", textureAllocations);
   CHECK(updates == 1 && textureAllocations == 0);
   cb[0].slice.offset = 768; dev.stage[0].cbDirty = 1 << 13;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 2 && cbOffsets[0] == 768 && cbOffsets[1] == 256 && cbOffsets[2] == 512);
   D3D11_1DDI_DEVICEFUNCS modern = {}; device_fill_table11(&modern);
   cb[0].size = cb[0].slice.size = 896;
   const D3D10DDI_HRESOURCE binding = {&cb[0]};
   UINT first = 48, constants = 16;
   modern.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding, &first, &constants);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 3 && cbBuffers[0] == chunk.buffer && cbOffsets[0] == 1536 && cbRanges[0] == 128);
   first = UINT32_MAX & ~15u;
   modern.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding, &first, &constants);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 4 && cbBuffers[0] == VK_NULL_HANDLE && cbRanges[0] == VK_WHOLE_SIZE);
   first = 0; constants = 0;
   modern.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding, &first, &constants);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 5 && cbBuffers[0] == VK_NULL_HANDLE);
   state_fill_table(&table);
   table.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 6 && cbBuffers[0] == chunk.buffer && cbOffsets[0] == 768 && cbRanges[0] == 896);
   static unsigned vertexUpdates, streamUpdates;
   static std::vector<VkVertexInputBindingDescription2EXT> vertexBindings;
   static std::vector<VkVertexInputAttributeDescription2EXT> vertexAttributes;
   vertexUpdates = streamUpdates = 0;
   dev.vk.CmdSetVertexInputEXT = [](VkCommandBuffer, uint32_t count,
         const VkVertexInputBindingDescription2EXT *bindings, uint32_t attributes,
         const VkVertexInputAttributeDescription2EXT *inputs) VKAPI_CALL {
      ++vertexUpdates;
      vertexBindings.assign(bindings, bindings + count);
      vertexAttributes.assign(inputs, inputs + attributes);
   };
   dev.vk.CmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t first, uint32_t count,
         const VkBuffer *, const VkDeviceSize *, const VkDeviceSize *, const VkDeviceSize *) VKAPI_CALL {
      CHECK(first == 0 && count == 16);
      ++streamUpdates;
   };
   ElementLayout input = {};
   input.count = 4;
   const UINT slots[] = {7, 2, 7, 15};
   for (UINT i = 0; i < input.count; ++i) {
      auto &element = input.elements[i];
      element.InputRegister = i;
      element.InputSlot = slots[i];
      element.Format = DXGI_FORMAT_R32_FLOAT;
      element.AlignedByteOffset = i * 4;
      element.InputSlotClass = D3D10_DDI_INPUT_PER_VERTEX_DATA;
   }
   table.pfnIaSetInputLayout({&dev}, {&input});
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 1 && streamUpdates == 1 &&
         vertexBindings.size() == 3 && vertexAttributes.size() == 4);
   CHECK(vertexBindings[0].binding == 7 && vertexBindings[1].binding == 2 &&
         vertexBindings[2].binding == 15 && vertexAttributes[2].binding == 7);
   dev.dirty |= DIRTY_BLEND;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 1 && streamUpdates == 1);
   dev.dirty |= DIRTY_VERTEX_BUFFERS;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 1 && streamUpdates == 1);
   dev.dirty = DIRTY_ALL;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 2 && streamUpdates == 1);
   static unsigned indexBinds, indexedDraws;
   indexBinds = indexedDraws = 0;
   dev.vk.CmdBindIndexBuffer = [](VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType) VKAPI_CALL { ++indexBinds; };
   dev.vk.CmdDrawIndexed = [](VkCommandBuffer, UINT, UINT, UINT, INT, UINT) VKAPI_CALL { ++indexedDraws; };
   table.pfnIaSetIndexBuffer({&dev}, {&cb[0]}, DXGI_FORMAT_R16_UINT, 0);
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   cb[0].sliceLastUse = 0;
   table.pfnIaSetIndexBuffer({&dev}, {&cb[0]}, DXGI_FORMAT_R16_UINT, 0);
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   CHECK(indexBinds == 1 && indexedDraws == 2 && cb[0].sliceLastUse == dev.recordingSeq());
   table.pfnIaSetIndexBuffer({&dev}, {&cb[0]}, DXGI_FORMAT_R32_UINT, 4);
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   CHECK(indexBinds == 2 && indexedDraws == 3);
   // A probe error in a clean shader must not be consulted on a VB-only draw.
   // Once a variant input changes, failed evaluation keeps the dirty bit for retry.
   shaders[0].error = E_OUTOFMEMORY;
   dev.dirty |= DIRTY_VERTEX_BUFFERS;
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   CHECK(indexedDraws == 4);
   for (auto bit : {DIRTY_RASTERIZER, DIRTY_VERTEX_INPUT, DIRTY_BLEND, DIRTY_SHADERS, DIRTY_STATIC}) {
      dev.dirty |= bit;
      table.pfnDrawIndexed({&dev}, 3, 0, 0);
      CHECK(indexedDraws == 4 && (dev.dirty & bit));
   }
   shaders[0].error = S_OK;
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   CHECK(indexedDraws == 5 && !dev.dirty);
   table.pfnIaSetInputLayout({&dev}, {});
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 4 && streamUpdates == 1 &&
         vertexBindings.empty() && vertexAttributes.empty());
   static VkPrimitiveTopology emittedTopology;
   static VkBool32 emittedRestart;
   static UINT topologyWrites;
   topologyWrites=0;
   dev.vk.CmdSetPrimitiveTopology=[](VkCommandBuffer,VkPrimitiveTopology topology) VKAPI_CALL {
      emittedTopology=topology; ++topologyWrites;
   };
   dev.vk.CmdSetPrimitiveRestartEnable=[](VkCommandBuffer,VkBool32 enabled) VKAPI_CALL { emittedRestart=enabled; };
   for (auto topology : {legacy_triangle_fan,D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,legacy_triangle_fan,
                         D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST}) {
      const UINT writes=topologyWrites;
      table.pfnIaSetTopology({&dev},topology); table.pfnDraw({&dev},4,0);
      CHECK(topologyWrites==writes+1);
      CHECK(emittedTopology==(topology==legacy_triangle_fan ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN :
         topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
      CHECK(emittedRestart==(topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP));
      table.pfnIaSetTopology({&dev},topology); table.pfnDraw({&dev},4,0);
      CHECK(topologyWrites==writes+1 && vertexUpdates==4 && streamUpdates==1);
   }
   static VkLineRasterizationModeEXT lineMode;
   static UINT lineWrites,stippleWrites;
   lineWrites=stippleWrites=0;
   adapter.vk.caps.bresenhamLines=true;
   dev.vk.CmdSetLineRasterizationModeEXT=[](VkCommandBuffer,VkLineRasterizationModeEXT mode) VKAPI_CALL {
      lineMode=mode;++lineWrites;
   };
   dev.vk.CmdSetLineStippleEnableEXT=[](VkCommandBuffer,VkBool32 enabled) VKAPI_CALL {
      CHECK(!enabled);++stippleWrites;
   };
   dev.dirty|=DIRTY_STATIC;
   for(auto topology:{legacy_line_list,legacy_line_strip,D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP,
                     legacy_line_strip,legacy_triangle_fan,D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST}) {
      const UINT before=lineWrites;
      table.pfnIaSetTopology({&dev},topology);table.pfnDraw({&dev},4,0);
      const bool legacy=topology==legacy_line_list || topology==legacy_line_strip;
      CHECK(lineWrites==before+1 && stippleWrites==1);
      CHECK(lineMode==(legacy?VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT:VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT));
      CHECK(emittedRestart==(topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP));
      CHECK(emittedTopology==(topology==legacy_triangle_fan?VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
         topology==legacy_line_strip || topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP?
         VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:VK_PRIMITIVE_TOPOLOGY_LINE_LIST));
      table.pfnIaSetTopology({&dev},topology);table.pfnDraw({&dev},4,0);
      CHECK(lineWrites==before+1);
   }
   adapter.vk.caps.smoothLines=true;
   RasterizerState smooth{};smooth.legacySmoothLine=true;
   table.pfnSetRasterizerState({&dev},{&smooth});table.pfnIaSetTopology({&dev},legacy_line_list);
   table.pfnDraw({&dev},4,0);
   CHECK(lineMode==VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT && !emittedRestart);
   const UINT smoothWrites=lineWrites;
   table.pfnSetRasterizerState({&dev},{&smooth});table.pfnDraw({&dev},4,0);
   CHECK(lineWrites==smoothWrites);
   smooth.legacySmoothLine=false;dev.dirty|=DIRTY_RASTERIZER;table.pfnDraw({&dev},4,0);
   CHECK(lineMode==VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT && lineWrites==smoothWrites+1);
   smooth.legacySmoothLine=true;dev.dirty|=DIRTY_RASTERIZER;
   table.pfnIaSetTopology({&dev},D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST);table.pfnDraw({&dev},4,0);
   CHECK(lineMode==VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
   table.pfnSetRasterizerState({&dev},{});
   adapter.vk.caps.bresenhamLines=false;
   const UINT before=lineWrites;
   table.pfnIaSetTopology({&dev},D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);table.pfnDraw({&dev},4,0);
   CHECK(lineWrites==before);
   std::puts("PASS: all 42 constant-buffer slots; immutable full snapshots after one-slot changes");
   std::puts("PASS: sparse and repeated vertex slots preserve order, clean and unrelated draws skip vertex updates, full invalidation rebuilds state");
}

static unsigned scratchImages, scratchBuffers, scratchCalls;
static void descriptor_scratch_contract()
{
   for (unsigned mode = 0; mode < 3; ++mode) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      adapter.vk.caps.tessellationShader = true;
      dev.topology = D3D11_DDI_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST;
      dev.defaultSampler = handle<VkSampler>(777);
      dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                      const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
         *out = handle<VkDescriptorPool>(200); return VK_SUCCESS;
      };
      dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
      };
      dev.vk.UpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet *writes,
                                      uint32_t, const VkCopyDescriptorSet *) VKAPI_CALL {
         ++scratchCalls;
         const bool texel = writes[0].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
         CHECK(count == (texel ? scratchBuffers : scratchImages));
         bool seen[GRAPHICS_STAGE_COUNT * SET1_STRIDE] = {};
         for (unsigned i = 0; i < count; ++i) {
            const auto &w = writes[i];
            CHECK(w.descriptorCount == 1 && w.dstArrayElement == 0);
            CHECK(w.dstBinding < GRAPHICS_STAGE_COUNT * SET1_STRIDE && !seen[w.dstBinding]);
            seen[w.dstBinding] = true;
            if (texel) {
               CHECK(w.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER);
               CHECK(w.pTexelBufferView && *w.pTexelBufferView == VK_NULL_HANDLE);
            } else if (w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
               CHECK(w.pImageInfo && w.pImageInfo->sampler == handle<VkSampler>(777));
            } else {
               CHECK(w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && w.pImageInfo);
               CHECK(!w.pImageInfo->imageView && w.pImageInfo->imageLayout == VK_IMAGE_LAYOUT_GENERAL);
            }
         }
      };
      Shader shaders[GRAPHICS_STAGE_COUNT];
      shaders[STAGE_HS].inputControlPoints = 3;
      for (unsigned i = 0; i < GRAPHICS_STAGE_COUNT; ++i) {
         shaders[i].dev = &dev; shaders[i].stage = (Stage)i;
         shaders[i].variants.push_back({0, handle<VkShaderEXT>(600 + i)});
         shaders[i].samplerMask = mode == 1 ? 0 : 0xffffu;
         shaders[i].usesTexelBuffers = mode != 0;
         for (unsigned w = 0; w < 4; ++w) {
            shaders[i].srvMask[w] = UINT32_MAX;
            shaders[i].srvBufferMask[w] = mode == 0 ? 0 : mode == 1 ? UINT32_MAX : 0xaaaaaaaau;
         }
         dev.stage[i].shader = &shaders[i];
      }
      scratchImages = mode == 1 ? 0 : GRAPHICS_STAGE_COUNT * (D3D_SAMPLER_SLOTS + (mode == 0 ? 128 : 64));
      scratchBuffers = mode == 0 ? 0 : GRAPHICS_STAGE_COUNT * (mode == 1 ? 128 : 64);
      Resource target; target.dev = &dev; target.kind = ResKind::Image;
      target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
      View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
      view.width = view.height = 32; view.layers = 1;
      view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
      dev.rtv[0] = &view; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
      D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table);
      scratchCalls = 0;
      table.pfnDraw({&dev}, 3, 0); CHECK(SUCCEEDED(dev.lost));
      const unsigned batches = mode == 2 ? 2 : 1;
      CHECK(scratchCalls == batches);
      textureAllocations = 0; countTextureAllocations = true;
      for (unsigned repeat = 0; repeat < 8; ++repeat) {
         dev.dirty |= DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS;
         table.pfnDraw({&dev}, 3, 0);
      }
      countTextureAllocations = false;
      std::printf("Repeated dirty descriptor mode %u: %u allocations\n", mode, textureAllocations);
      CHECK(!textureAllocations && scratchCalls == batches * 9 && SUCCEEDED(dev.lost));
      CHECK(descriptorSets == batches * 9); /* still fresh GPU sets per update */
      /* Failure before first scratch allocation must not escape the DDI or
       * issue a descriptor update/draw, and must report removal. */
      std::vector<VkWriteDescriptorSet>().swap(dev.descriptorWrites);
      dev.dirty |= DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS;
      const unsigned priorCalls = scratchCalls, priorSets = descriptorSets;
      failNextNew = true; bool escaped = false;
      try { table.pfnDraw({&dev}, 3, 0); }
      catch (const std::bad_alloc &) { escaped = true; }
      failNextNew = false;
      CHECK(!escaped && FAILED(dev.lost) && scratchCalls == priorCalls && descriptorSets == priorSets);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED);
      cmd_destroy(&dev);
   }
   std::puts("PASS: bounded scratch reuse for full image, texel and mixed descriptors; payloads and new set ownership preserved; allocation failure contained (CPU control)");
}

static VkResult drawFailure;
static unsigned drawFailureAt, poolCreates, setAllocates, imageViews, drawCalls;

static void draw_error_contract()
{
   D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table);
   D3D11_1DDI_DEVICEFUNCS modern = {}; device_fill_table11(&modern);
   for (unsigned entry = 0; entry < 6; entry++)
   for (unsigned where = 0; where < 3; where++)
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            VK_ERROR_DEVICE_LOST}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      drawFailure = failure; drawFailureAt = where;
      poolCreates = setAllocates = imageViews = drawCalls = 0;
      dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                      const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
         ++poolCreates; *out = VK_NULL_HANDLE;
         CHECK(drawFailureAt == 0); return drawFailure;
      };
      dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         ++setAllocates; *out = VK_NULL_HANDLE;
         CHECK(drawFailureAt == 1); return drawFailure;
      };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *,
                                 const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         ++imageViews; *out = VK_NULL_HANDLE;
         CHECK(drawFailureAt == 2); return drawFailure;
      };
      dev.vk.CmdDraw = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) VKAPI_CALL { ++drawCalls; };
      dev.vk.CmdDrawIndexed = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) VKAPI_CALL { ++drawCalls; };
      dev.vk.CmdDrawIndirect = dev.vk.CmdDrawIndexedIndirect =
         [](VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) VKAPI_CALL { ++drawCalls; };
      if (where == 1) dev.framePools.push_back(handle<VkDescriptorPool>(200));
      Shader vs; vs.dev = &dev; vs.stage = STAGE_VS; vs.cbMask = 1;
      vs.variants.push_back({0, handle<VkShaderEXT>(600)}); dev.stage[STAGE_VS].shader = &vs;
      Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
      Resource buffer; buffer.dev = &dev; buffer.slice = {&chunk, 0, 64}; buffer.size = 64;
      buffer.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      dev.stage[STAGE_VS].cb[0] = dev.indexBuffer = &buffer;
      Resource target; target.dev = &dev; target.kind = ResKind::Image;
      target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
      View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
      view.width = view.height = 32;
      if (where != 2) view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
      dev.rtv[0] = &view; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
      auto draw = [&] {
         switch (entry) {
         case 0: table.pfnDraw({&dev}, 3, 0); break;
         case 1: table.pfnDrawIndexed({&dev}, 3, 0, 0); break;
         case 2: table.pfnDrawInstanced({&dev}, 3, 2, 0, 0); break;
         case 3: table.pfnDrawIndexedInstanced({&dev}, 3, 2, 0, 0, 0); break;
         case 4: modern.pfnDrawInstancedIndirect({&dev}, {&buffer}, 0); break;
         case 5: modern.pfnDrawIndexedInstancedIndirect({&dev}, {&buffer}, 0); break;
         }
      };
      draw();
      CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(dev.lost == D3DDDIERR_DEVICEREMOVED && !drawCalls);
      CHECK(poolCreates + setAllocates + imageViews == 1);
      draw();
      CHECK(setErrorCalls == 1 && !drawCalls && poolCreates + setAllocates + imageViews == 1);
   }
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   /* A no-op Draw must leave the ordinary allocation error contract intact. */
   table.pfnDraw({&dev}, 0, 0);
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                   const VkAllocationCallbacks *, VkDescriptorPool *) VKAPI_CALL {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   };
   CHECK(!descriptor_set_alloc(&dev, 0) && lastError == E_OUTOFMEMORY && SUCCEEDED(dev.lost));
   setErrorCalls = 0;
   table.pfnDrawAuto({&dev});
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && dev.lost == D3DDDIERR_DEVICEREMOVED);
   table.pfnDrawAuto({&dev}); CHECK(setErrorCalls == 1);
   for (VkResult full : {VK_ERROR_OUT_OF_POOL_MEMORY, VK_ERROR_FRAGMENTED_POOL}) {
      reset(); Adapter a; Device d; init_device(d, &a);
      drawFailure = full; poolCreates = setAllocates = 0;
      d.framePools.push_back(handle<VkDescriptorPool>(200));
      d.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         if (++setAllocates == 1) { *out = VK_NULL_HANDLE; return drawFailure; }
         *out = handle<VkDescriptorSet>(300); return VK_SUCCESS;
      };
      d.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                    const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
         ++poolCreates; *out = handle<VkDescriptorPool>(201); return VK_SUCCESS;
      };
      CHECK(descriptor_set_alloc(&d, 0) == handle<VkDescriptorSet>(300));
      CHECK(setAllocates == 2 && poolCreates == 1 && !setErrorCalls && SUCCEEDED(d.lost));
   }
   std::puts("PASS: all Draw DDIs report only removal on allocation/view failure and stop further work; non-Draw OOM remains recoverable (CPU control)");
}

static void draw_fixture(Device &dev, Shader &vs, Resource &target, View &view)
{
   vs.dev = &dev; vs.stage = STAGE_VS;
   vs.variants.push_back({0, handle<VkShaderEXT>(600)});
   dev.stage[STAGE_VS].shader = &vs;
   target.dev = &dev; target.kind = ResKind::Image;
   target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
   view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
   view.width = view.height = 32;
   view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
   dev.rtv[0] = &view; dev.viewportCount = 1;
   dev.viewports[0].Width = dev.viewports[0].Height = 32;
}

static void packed_raster_contract()
{
   static unsigned oldCalls, packedCalls;
   static bool accept;
   static nvk_tgd3d_raster_state observed;
   for (unsigned mode = 0; mode < 3; mode++) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      D3D10DDI_DEVICEFUNCS table; draw_fill_table(&table);
      oldCalls = packedCalls = 0; accept = mode == 2;
      dev.vk.CmdSetCullMode = [](VkCommandBuffer, VkCullModeFlags) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetFrontFace = [](VkCommandBuffer, VkFrontFace) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetPolygonModeEXT = [](VkCommandBuffer, VkPolygonMode) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthBiasEnable = [](VkCommandBuffer, VkBool32) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthBias = [](VkCommandBuffer, float, float, float) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthClampEnableEXT = [](VkCommandBuffer, VkBool32) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthClipEnableEXT = [](VkCommandBuffer, VkBool32) VKAPI_CALL { ++oldCalls; };
      if (mode) dev.vk.SetRasterState = [](VkDevice device, VkCommandBuffer cmd, uint32_t size, const void *p) VKAPI_CALL -> VkBool32 {
         CHECK(device == handle<VkDevice>(1) && cmd && size == sizeof(observed));
         memcpy(&observed, p, sizeof(observed)); ++packedCalls;
         CHECK(observed.version == NVK_TGD3D_STATE_VERSION && observed.size == sizeof(observed) &&
               observed.groups == NVK_TGD3D_STATE_RASTER_BIT);
         return accept;
      };
      table.pfnDraw({&dev}, 3, 0);
      CHECK(!setErrorCalls && oldCalls == (accept ? 0u : 7u) && packedCalls == (mode ? 1u : 0u));
      if (mode) CHECK(observed.cull_mode == VK_CULL_MODE_BACK_BIT && observed.front_face == VK_FRONT_FACE_CLOCKWISE &&
                      !observed.depth_bias_enable && !observed.depth_clamp_enable && observed.depth_clip_enable);
      table.pfnDraw({&dev}, 3, 0);
      CHECK(oldCalls == (accept ? 0u : 7u) && packedCalls == (mode ? 1u : 0u));
      RasterizerState raster{}; raster.desc.CullMode = D3D10_DDI_CULL_NONE;
      raster.desc.FillMode = D3D10_DDI_FILL_WIREFRAME; raster.desc.DepthClipEnable = FALSE;
      raster.desc.DepthBias = 3; raster.desc.SlopeScaledDepthBias = 0.5f;
      dev.rasterizer = &raster; dev.dirty = DIRTY_RASTERIZER; adapter.vk.caps.depthClamp = true;
      table.pfnDraw({&dev}, 3, 0);
      CHECK(oldCalls == (accept ? 0u : 14u) && packedCalls == (mode ? 2u : 0u));
      if (mode) CHECK(observed.cull_mode == VK_CULL_MODE_NONE && observed.polygon_mode == VK_POLYGON_MODE_LINE &&
                      observed.depth_bias_enable && observed.depth_bias == 3.0f && observed.slope_bias == 0.5f &&
                      observed.depth_clamp_enable && !observed.depth_clip_enable);
      adapter.vk.caps.depthClamp = false; dev.dirty = DIRTY_ALL;
      table.pfnDraw({&dev}, 3, 0);
      CHECK(oldCalls == (accept ? 0u : 21u) && packedCalls == (mode ? 3u : 0u));
      if (mode) CHECK(!observed.depth_clamp_enable);
      dev.rasterizer = nullptr;
   }
   std::puts("PASS: raster dispatch 7 to 1, clean draws, legacy fallback, rejection fallback, full invalidation and caps");
}

static void color_tir_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table); draw_fill_table(&table);
   static UINT expected, begins, ends, draws, mask;
   expected = begins = ends = draws = 0; mask = ~0u;
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(info->colorAttachmentCount == 1 && !info->pDepthAttachment && !info->pStencilAttachment);
      const auto *tir = static_cast<const nvk_tir_rendering_info *>(info->pNext);
      if (expected == 1) CHECK(!tir);
      else CHECK(tir && tir->sType == VK_STRUCTURE_TYPE_NVK_TIR_RENDERING_INFO_MESA &&
                 UINT(tir->rasterSamples) == expected);
      ++begins;
   };
   dev.vk.CmdEndRendering = [](VkCommandBuffer) VKAPI_CALL { ++ends; };
   dev.vk.CmdSetRasterizationSamplesEXT = [](VkCommandBuffer, VkSampleCountFlagBits samples) VKAPI_CALL {
      CHECK(samples == VK_SAMPLE_COUNT_1_BIT);
   };
   dev.vk.CmdSetSampleMaskEXT = [](VkCommandBuffer, VkSampleCountFlagBits samples, const VkSampleMask *value) VKAPI_CALL {
      CHECK(samples == VK_SAMPLE_COUNT_1_BIT && *value == mask);
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT, UINT, UINT, UINT) VKAPI_CALL { ++draws; };
   RasterizerState raster[5]{};
   const UINT samples[] = {16, 4, 8, 1, 16};
   // Old backend: absent color query keeps the prior safe rejection.
   raster[0].samples = VK_SAMPLE_COUNT_16_BIT;
   table.pfnSetRasterizerState({&dev}, {&raster[0]});
   table.pfnDraw({&dev}, 3, 0);
   CHECK(!draws && !begins && !setErrorCalls);
   adapter.vk.caps.tirColorSamples = VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT | VK_SAMPLE_COUNT_16_BIT;
   for (unsigned i = 0; i < std::size(samples); ++i) {
      expected = samples[i]; raster[i].samples = VkSampleCountFlagBits(expected);
      table.pfnSetRasterizerState({&dev}, {&raster[i]});
      table.pfnDraw({&dev}, 3, 0);
      CHECK(begins == i + 1 && ends == i && draws == 2 * i + 1);
      table.pfnSetRasterizerState({&dev}, {&raster[i]});
      table.pfnDraw({&dev}, 3, 0);
      CHECK(begins == i + 1 && ends == i && draws == 2 * i + 2);
   }
   for (UINT value : {0u, 2u, 1u, ~0u}) {
      mask = value; dev.sampleMask = value; dev.dirty |= DIRTY_BLEND;
      table.pfnDraw({&dev}, 3, 0);
      CHECK(begins == 5 && ends == 4);
   }
   end_rendering(&dev);
   const UINT before = draws;
   View depth; dev.dsv = &depth; depth.res = &target;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(draws == before && begins == 5 && !dev.rendering);
   dev.dsv = nullptr; dev.rtv[0] = nullptr; dev.rasterizer = nullptr;
   std::puts("PASS: private color TIR capability, 16/4/8/1 transitions, output mask forwarding and depth rejection (CPU only)");
}

static void immutable_raster_contract()
{
   static nvk_tgd3d_raster_state observed;
   static const void *packet, *ownedPacket;
   static unsigned oldCalls, packedCalls, directUses;
   static bool accept;
   const D3D10_DDI_RASTERIZER_DESC descriptions[] = {
      {D3D10_DDI_FILL_WIREFRAME, D3D10_DDI_CULL_FRONT, TRUE, -17, 0.25f, -0.5f, FALSE, FALSE, FALSE, FALSE},
      {D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE},
      {D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_NONE, 2, 7, -0.25f, 0.0f, 2, FALSE, FALSE, FALSE},
   };
   const nvk_tgd3d_raster_state expected[] = {
      {1, 48, 1, VK_CULL_MODE_FRONT_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_POLYGON_MODE_LINE, 1, 1, 0, -17, 0.25f, -0.5f},
      {1, 48, 1, VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_CLOCKWISE, VK_POLYGON_MODE_FILL, 0, 0, 1, 0, 0, 0},
      {1, 48, 1, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_POLYGON_MODE_FILL, 1, 0, 1, 7, -0.25f, 0},
   };
   static_assert(sizeof(observed) == 48, "raster v1 packet size");
   directUses = 0;
   for (unsigned mode = 0; mode < 3; mode++) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table); draw_fill_table(&table);
      accept = mode == 2;
      dev.vk.CmdSetCullMode = [](VkCommandBuffer, VkCullModeFlags v) VKAPI_CALL { observed.cull_mode = v; ++oldCalls; };
      dev.vk.CmdSetFrontFace = [](VkCommandBuffer, VkFrontFace v) VKAPI_CALL { observed.front_face = v; ++oldCalls; };
      dev.vk.CmdSetPolygonModeEXT = [](VkCommandBuffer, VkPolygonMode v) VKAPI_CALL { observed.polygon_mode = v; ++oldCalls; };
      dev.vk.CmdSetDepthBiasEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_bias_enable = v; ++oldCalls; };
      dev.vk.CmdSetDepthBias = [](VkCommandBuffer, float bias, float clamp, float slope) VKAPI_CALL {
         observed.depth_bias = bias; observed.depth_bias_clamp = clamp; observed.slope_bias = slope; ++oldCalls;
      };
      dev.vk.CmdSetDepthClampEnableEXT = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_clamp_enable = v; ++oldCalls; };
      dev.vk.CmdSetDepthClipEnableEXT = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_clip_enable = v; ++oldCalls; };
      if (mode) dev.vk.SetRasterState = [](VkDevice, VkCommandBuffer, uint32_t size, const void *p) VKAPI_CALL -> VkBool32 {
         CHECK(size == sizeof(observed)); memcpy(&observed, p, size); packet = p; ++packedCalls;
         if (p == ownedPacket) ++directUses;
         return accept;
      };
      auto draw = [&](nvk_tgd3d_raster_state want, uint32_t dirty, bool direct) {
         want.depth_clamp_enable &= adapter.vk.caps.depthClamp;
         observed = {1, 48, 1}; packet = nullptr; oldCalls = packedCalls = 0;
         dev.dirty |= dirty; table.pfnDraw({&dev}, 3, 0);
         CHECK(!setErrorCalls && !memcmp(&observed, &want, sizeof(want)));
         CHECK(oldCalls == (accept ? 0u : 7u) && packedCalls == (mode ? 1u : 0u));
         if (mode && ownedPacket) CHECK((packet == ownedPacket) == direct);
      };
      for (unsigned i = 0; i < 3; i++) {
         alignas(RasterizerState) BYTE memory[sizeof(RasterizerState)];
         CHECK(table.pfnCalcPrivateRasterizerStateSize({&dev}, &descriptions[i]) == sizeof(memory));
         table.pfnCreateRasterizerState({&dev}, &descriptions[i], {memory}, {});
         auto *state = reinterpret_cast<RasterizerState *>(memory);
         CHECK(state->encoded.version && !memcmp(&state->encoded, &expected[i], sizeof(observed)));
         ownedPacket = &state->encoded;
         table.pfnSetRasterizerState({&dev}, {memory});
         // Poison only fields owned by this immutable translation. A repeated
         // draw must consume the original packet, not re-translate desc.
         state->desc.CullMode = D3D10_DDI_CULL_NONE;
         state->desc.FillMode = D3D10_DDI_FILL_SOLID;
         state->desc.FrontCounterClockwise = FALSE;
         state->desc.DepthBias = 1234; state->desc.DepthClipEnable = TRUE;
         for (bool cap : {true, false, true}) {
            adapter.vk.caps.depthClamp = cap;
            draw(expected[i], DIRTY_ALL, cap || !expected[i].depth_clamp_enable);
            CHECK(!memcmp(&state->encoded, &expected[i], sizeof(observed)));
         }
         for (unsigned replay = 0; replay < 32; replay++) draw(expected[i], DIRTY_RASTERIZER, true);
         table.pfnDestroyRasterizerState({&dev}, {memory});
         CHECK(!dev.rasterizer && (dev.dirty & DIRTY_RASTERIZER));
         ownedPacket = nullptr; draw(expected[1], DIRTY_ALL, false);
      }
      RasterizerState mutableState{};
      mutableState.desc = descriptions[0]; CHECK(!mutableState.encoded.version);
      dev.rasterizer = &mutableState; ownedPacket = &mutableState.encoded;
      draw(expected[0], DIRTY_ALL, false);
      mutableState.desc = descriptions[2];
      draw(expected[2], DIRTY_RASTERIZER, false);
      static unsigned exactCalls;
      exactCalls = 0;
      adapter.vk.caps.exactUnormDepthBias = true;
      dev.vk.CmdSetDepthBias2EXT = [](VkCommandBuffer, const VkDepthBiasInfoEXT *bias) VKAPI_CALL {
         CHECK(bias && bias->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT);
         auto *representation = static_cast<const VkDepthBiasRepresentationInfoEXT *>(bias->pNext);
         CHECK(representation && representation->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT);
         CHECK(representation->depthBiasRepresentation == VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT);
         CHECK(representation->depthBiasExact && !representation->pNext);
         CHECK(bias->depthBiasConstantFactor == observed.depth_bias && bias->depthBiasClamp == observed.depth_bias_clamp &&
               bias->depthBiasSlopeFactor == observed.slope_bias);
         ++exactCalls;
      };
      mutableState.desc = descriptions[1];
      mutableState.exactUnormBias = true;
      for (float factor : {-8192.0f, 2097152.0f, -2097152.0f}) {
         mutableState.depthBiasUnorm = factor;
         auto biased = expected[1]; biased.depth_bias = factor; biased.depth_bias_enable = true;
         draw(biased, DIRTY_RASTERIZER, false);
      }
      CHECK(exactCalls == 3);
      dev.dirty = 0; table.pfnDraw({&dev}, 3, 0);
      CHECK(exactCalls == 3); // Warm draw needs no representation command.
      mutableState.exactUnormBias = false;
      draw(expected[1], DIRTY_RASTERIZER, false);
      CHECK(exactCalls == 3); // Zero/default restores the ordinary packet path.
      mutableState.desc = descriptions[0];
      draw(expected[0], DIRTY_RASTERIZER, false);
      CHECK(exactCalls == 3); // D3D10 integer units still use the original path.
      dev.rasterizer = nullptr; ownedPacket = nullptr;
   }
   CHECK(directUses > 192);
   std::printf("PASS: immutable raster templates %u direct packet reuses; descriptor poison, caps patch, legacy/rejected fallback, DIRTY_ALL and mutable descriptors (CPU substitutes)\n", directUses);
}

static void immutable_depth_contract()
{
   static nvk_tgd3d_depth_stencil_state observed;
   static const void *packet, *ownedPacket;
   static unsigned oldCalls, packedCalls, directUses, patchedUses;
   static bool accept;
   D3D10_DDI_DEPTH_STENCIL_DESC descriptions[3]{};
   auto &a = descriptions[0];
   a.DepthEnable = TRUE; a.DepthWriteMask = D3D10_DDI_DEPTH_WRITE_MASK_ALL;
   a.DepthFunc = D3D10_DDI_COMPARISON_LESS;
   auto &b = descriptions[1]; b = a;
   b.DepthFunc = D3D10_DDI_COMPARISON_GREATER;
   b.StencilEnable = b.FrontEnable = b.BackEnable = TRUE;
   b.StencilReadMask = 0xa5; b.StencilWriteMask = 0x5a;
   b.FrontFace.StencilFailOp = D3D10_DDI_STENCIL_OP_REPLACE;
   b.FrontFace.StencilPassOp = D3D10_DDI_STENCIL_OP_INCR;
   b.FrontFace.StencilDepthFailOp = D3D10_DDI_STENCIL_OP_DECR;
   b.FrontFace.StencilFunc = D3D10_DDI_COMPARISON_EQUAL;
   b.BackFace.StencilFailOp = D3D10_DDI_STENCIL_OP_ZERO;
   b.BackFace.StencilPassOp = D3D10_DDI_STENCIL_OP_INVERT;
   b.BackFace.StencilDepthFailOp = D3D10_DDI_STENCIL_OP_KEEP;
   b.BackFace.StencilFunc = D3D10_DDI_COMPARISON_NOT_EQUAL;
   auto &c = descriptions[2]; c = b;
   c.DepthEnable = c.FrontEnable = FALSE; c.DepthFunc = D3D10_DDI_COMPARISON_FUNC(0);
   c.BackFace.StencilFailOp = D3D10_DDI_STENCIL_OP(0);
   c.BackFace.StencilPassOp = D3D10_DDI_STENCIL_OP(9);
   c.BackFace.StencilDepthFailOp = D3D10_DDI_STENCIL_OP(0);
   c.BackFace.StencilFunc = D3D10_DDI_COMPARISON_FUNC(9);
   c.StencilReadMask = c.StencilWriteMask = 0xff;
   const nvk_tgd3d_depth_stencil_state expected[] = {
      {1, 72, 2, 1, 1, VK_COMPARE_OP_LESS, 0,
       {0, 0, 0, VK_COMPARE_OP_ALWAYS}, {0, 0, 0, VK_COMPARE_OP_ALWAYS}, 0, 0, 0},
      {1, 72, 2, 1, 1, VK_COMPARE_OP_GREATER, 1,
       {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP, VK_COMPARE_OP_EQUAL},
       {VK_STENCIL_OP_ZERO, VK_STENCIL_OP_INVERT, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_NOT_EQUAL}, 0xa5, 0x5a, 0},
      {1, 72, 2, 0, 0, VK_COMPARE_OP_ALWAYS, 1,
       {0, 0, 0, VK_COMPARE_OP_ALWAYS}, {0, 0, 0, VK_COMPARE_OP_ALWAYS}, 0xff, 0xff, 0},
   };
   static_assert(sizeof(observed) == 72);
   directUses = patchedUses = 0;
   for (unsigned mode = 0; mode < 3; ++mode) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table); draw_fill_table(&table);
      Resource depth; depth.dev = &dev; depth.kind = ResKind::Image;
      depth.storage.image = handle<VkImage>(800); depth.storage.layoutReady = true;
      View dsv; dsv.dev = &dev; dsv.res = &depth; dsv.type = ViewType::DSV;
      dsv.formatFlags = FMT_DEPTH | FMT_STENCIL; dsv.width = dsv.height = 32;
      dsv.cache[0] = {depth.storage.image, handle<VkImageView>(801), false};
      dev.dsv = &dsv; accept = mode == 2;
      dev.vk.CmdSetDepthTestEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_test = v; ++oldCalls; };
      dev.vk.CmdSetDepthWriteEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_write = v; ++oldCalls; };
      dev.vk.CmdSetDepthCompareOp = [](VkCommandBuffer, VkCompareOp v) VKAPI_CALL { observed.depth_compare = v; ++oldCalls; };
      dev.vk.CmdSetStencilTestEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.stencil_test = v; ++oldCalls; };
      dev.vk.CmdSetStencilOp = [](VkCommandBuffer, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass, VkStencilOp depthFail, VkCompareOp compare) VKAPI_CALL {
         auto *values = face == VK_STENCIL_FACE_FRONT_BIT ? observed.front : observed.back;
         values[0] = fail; values[1] = pass; values[2] = depthFail; values[3] = compare; ++oldCalls;
      };
      dev.vk.CmdSetStencilCompareMask = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t v) VKAPI_CALL { observed.read_mask = v; ++oldCalls; };
      dev.vk.CmdSetStencilWriteMask = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t v) VKAPI_CALL { observed.write_mask = v; ++oldCalls; };
      dev.vk.CmdSetStencilReference = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t v) VKAPI_CALL { observed.reference = v; ++oldCalls; };
      if (mode) dev.vk.SetDepthStencilState = [](VkDevice, VkCommandBuffer, uint32_t size, const void *p) VKAPI_CALL -> VkBool32 {
         CHECK(size == sizeof(observed)); memcpy(&observed, p, size); packet = p; ++packedCalls;
         if (ownedPacket) { if (p == ownedPacket) ++directUses; else ++patchedUses; }
         return accept;
      };
      auto draw = [&](nvk_tgd3d_depth_stencil_state want, UINT flags, UINT reference, uint32_t dirty, bool direct) {
         dsv.dsvFlags = flags; dev.stencilRef = reference;
         if (flags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH) want.depth_write = 0;
         if (flags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL) want.write_mask = 0;
         want.reference = reference;
         observed = {1, 72, 2}; packet = nullptr; oldCalls = packedCalls = 0;
         dev.dirty |= dirty; table.pfnDraw({&dev}, 3, 0);
         CHECK(!setErrorCalls && !memcmp(&observed, &want, sizeof(want)));
         CHECK(oldCalls == (accept ? 0u : 9u) && packedCalls == (mode ? 1u : 0u));
         if (mode && ownedPacket) CHECK((packet == ownedPacket) == direct);
      };
      for (unsigned i = 0; i < 3; ++i) {
         alignas(DepthStencilState) BYTE memory[sizeof(DepthStencilState)];
         CHECK(table.pfnCalcPrivateDepthStencilStateSize({&dev}, &descriptions[i]) == sizeof(memory));
         table.pfnCreateDepthStencilState({&dev}, &descriptions[i], {memory}, {});
         auto *state = reinterpret_cast<DepthStencilState *>(memory);
         CHECK(!memcmp(&state->encoded, &expected[i], sizeof(observed)));
         table.pfnSetDepthStencilState({&dev}, {memory}, 0); ownedPacket = &state->encoded;
         memset(&state->desc, 0xa5, sizeof(state->desc));
         for (UINT flags : {0u, 1u, 2u, 3u, 0u}) {
            for (UINT reference : {0u, 0x1234u, 0xffffffffu, 0u})
               draw(expected[i], flags, reference, DIRTY_ALL, !flags && !reference);
            CHECK(!memcmp(&state->encoded, &expected[i], sizeof(observed)));
         }
         for (unsigned repeat = 0; repeat < 32; ++repeat)
            draw(expected[i], 0, 0, DIRTY_DEPTH_STENCIL, true);
         table.pfnDestroyDepthStencilState({&dev}, {memory});
         CHECK(!dev.depthStencil && (dev.dirty & DIRTY_DEPTH_STENCIL));
         ownedPacket = nullptr; draw(expected[0], 0, 0x1234, DIRTY_ALL, false);
      }
      DepthStencilState mutableState{}; mutableState.desc = descriptions[1];
      dev.depthStencil = &mutableState; ownedPacket = nullptr;
      draw(expected[1], 3, 1, DIRTY_ALL, false);
      mutableState.desc = descriptions[2]; draw(expected[2], 0, 0, DIRTY_DEPTH_STENCIL, false);
      dev.depthStencil = nullptr; dev.dsv = nullptr;
   }
   CHECK(directUses == 216 && patchedUses == 96);
   std::printf("PASS: immutable depth templates %u direct/%u dynamically patched packets, golden enums, descriptor poison, readonly/ref changes, absent/rejected fallback, DIRTY_ALL and mutable descriptors (CPU substitutes)\n", directUses, patchedUses);
}

static void immutable_blend_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table);
   const D3D10_DDI_BLEND factors[] = {
      D3D10_DDI_BLEND_ZERO, D3D10_DDI_BLEND_ONE, D3D10_DDI_BLEND_SRC_ALPHA,
      D3D10_DDI_BLEND_SRC1_COLOR, D3D10_DDI_BLEND_INV_SRC1_COLOR,
      D3D10_DDI_BLEND_SRC1_ALPHA, D3D10_DDI_BLEND_INV_SRC1_ALPHA,
   };
   unsigned checks = 0;
   for (unsigned mask = 0; mask < 256; ++mask) {
      for (unsigned slot = 0; slot < 4; ++slot) {
         for (unsigned choice = 0; choice < std::size(factors); ++choice) {
            D3D10_DDI_BLEND_DESC desc{};
            desc.SrcBlend = desc.SrcBlendAlpha = D3D10_DDI_BLEND_ONE;
            desc.DestBlend = desc.DestBlendAlpha = D3D10_DDI_BLEND_ZERO;
            desc.BlendOp = desc.BlendOpAlpha = D3D10_DDI_BLEND_OP_ADD;
            for (unsigned i = 0; i < 8; ++i) desc.BlendEnable[i] = (mask >> i) & 1;
            D3D10_DDI_BLEND *fields[] = {&desc.SrcBlend, &desc.DestBlend, &desc.SrcBlendAlpha, &desc.DestBlendAlpha};
            *fields[slot] = factors[choice];
            alignas(BlendState) BYTE memory[sizeof(BlendState)];
            CHECK(table.pfnCalcPrivateBlendStateSize({&dev}, &desc) == sizeof(memory));
            table.pfnCreateBlendState({&dev}, &desc, {memory}, {});
            auto *state = reinterpret_cast<BlendState *>(memory);
            const bool expected = mask && choice >= 3;
            CHECK(state->dualSourceEncoded && blend_uses_dual_source(state) == expected);
            // Force the opposite descriptor result after immutable creation.
            // Both cached true and cached false must remain independent of it.
            memset(&state->desc, 0, sizeof(state->desc));
            if (!expected) {
               state->desc.BlendEnable[7] = TRUE;
               state->desc.SrcBlend = D3D10_DDI_BLEND_SRC1_COLOR;
            }
            CHECK(blend_uses_dual_source(state) == expected); ++checks;
            table.pfnDestroyBlendState({&dev}, {memory});
         }
      }
   }
   CHECK(!blend_uses_dual_source(nullptr));
   BlendState mutableState{};
   mutableState.desc.SrcBlend = D3D10_DDI_BLEND_SRC1_ALPHA;
   CHECK(!blend_uses_dual_source(&mutableState));
   mutableState.desc.BlendEnable[4] = TRUE;
   CHECK(blend_uses_dual_source(&mutableState));
   mutableState.desc.SrcBlend = D3D10_DDI_BLEND_ONE;
   CHECK(!blend_uses_dual_source(&mutableState));
   CHECK(!setErrorCalls);
   std::printf("PASS: immutable blend dual-source %u cached descriptor-independent checks, all enable masks/factor positions, null/recreation and mutable fallback (CPU substitutes)\n", checks);
}

static void packed_additional_contract()
{
   static unsigned oldDepth, oldBlend, packedDepth, packedBlend;
   static bool accept;
   static nvk_tgd3d_depth_stencil_state ds;
   static nvk_tgd3d_single_blend_state bs;
   for (unsigned mode=0;mode<3;mode++) {
      reset(); Adapter adapter; Device dev; init_device(dev,&adapter);
      Shader vs; Resource target; View view; draw_fixture(dev,vs,target,view);
      D3D10DDI_DEVICEFUNCS t;draw_fill_table(&t);
      oldDepth=oldBlend=packedDepth=packedBlend=0;accept=mode==2;
      dev.vk.CmdSetDepthTestEnable=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetDepthWriteEnable=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetDepthCompareOp=[](VkCommandBuffer,VkCompareOp) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilTestEnable=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilOp=[](VkCommandBuffer,VkStencilFaceFlags,VkStencilOp,VkStencilOp,VkStencilOp,VkCompareOp) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilCompareMask=[](VkCommandBuffer,VkStencilFaceFlags,uint32_t) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilWriteMask=[](VkCommandBuffer,VkStencilFaceFlags,uint32_t) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilReference=[](VkCommandBuffer,VkStencilFaceFlags,uint32_t) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetLogicOpEnableEXT=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetLogicOpEXT=[](VkCommandBuffer,VkLogicOp) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetColorBlendEnableEXT=[](VkCommandBuffer,uint32_t,uint32_t,const VkBool32 *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetColorBlendEquationEXT=[](VkCommandBuffer,uint32_t,uint32_t,const VkColorBlendEquationEXT *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetColorWriteMaskEXT=[](VkCommandBuffer,uint32_t,uint32_t,const VkColorComponentFlags *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetBlendConstants=[](VkCommandBuffer,const float *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetAlphaToCoverageEnableEXT=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldBlend++;};
      if (mode) {
         dev.vk.SetDepthStencilState=[](VkDevice d,VkCommandBuffer c,uint32_t size,const void *p) VKAPI_CALL -> VkBool32 {
            CHECK(d==handle<VkDevice>(1)&&c&&size==sizeof(ds));memcpy(&ds,p,size);packedDepth++;
            CHECK(ds.version==1&&ds.size==sizeof(ds)&&ds.groups==2);return accept;
         };
         dev.vk.SetSingleBlendState=[](VkDevice d,VkCommandBuffer c,uint32_t size,const void *p) VKAPI_CALL -> VkBool32 {
            CHECK(d==handle<VkDevice>(1)&&c&&size==sizeof(bs));memcpy(&bs,p,size);packedBlend++;
            CHECK(bs.version==1&&bs.size==sizeof(bs)&&bs.groups==4);return accept;
         };
      }
      t.pfnDraw({&dev},3,0);
      CHECK(!setErrorCalls&&oldDepth==(accept?0u:9u)&&oldBlend==(accept?0u:6u));
      CHECK(packedDepth==(mode?1u:0u)&&packedBlend==(mode?1u:0u));
      if(mode) CHECK(ds.depth_test&&ds.depth_write&&ds.depth_compare==VK_COMPARE_OP_LESS&&!ds.stencil_test&&
                     !bs.logic_enable&&!bs.blend_enable&&!bs.coverage_enable&&bs.write_mask==15);
      t.pfnDraw({&dev},3,0);
      CHECK(oldDepth==(accept?0u:9u)&&oldBlend==(accept?0u:6u)&&packedDepth==(mode?1u:0u)&&packedBlend==(mode?1u:0u));
      DepthStencilState depth={};depth.desc.DepthEnable=depth.desc.StencilEnable=TRUE;
      depth.desc.DepthWriteMask=D3D10_DDI_DEPTH_WRITE_MASK_ALL;depth.desc.DepthFunc=D3D10_DDI_COMPARISON_GREATER;
      depth.desc.FrontEnable=depth.desc.BackEnable=TRUE;
      depth.desc.FrontFace={D3D10_DDI_STENCIL_OP_REPLACE,D3D10_DDI_STENCIL_OP_INCR,D3D10_DDI_STENCIL_OP_DECR,D3D10_DDI_COMPARISON_EQUAL};
      depth.desc.BackFace={D3D10_DDI_STENCIL_OP_ZERO,D3D10_DDI_STENCIL_OP_INVERT,D3D10_DDI_STENCIL_OP_KEEP,D3D10_DDI_COMPARISON_NOT_EQUAL};
      depth.desc.StencilReadMask=0xa5;depth.desc.StencilWriteMask=0x5a;
      dev.depthStencil=&depth;dev.stencilRef=0x1234;dev.dirty=DIRTY_DEPTH_STENCIL;
      t.pfnDraw({&dev},3,0);CHECK(oldDepth==(accept?0u:18u)&&packedDepth==(mode?2u:0u));
      if(mode) CHECK(ds.depth_compare==VK_COMPARE_OP_GREATER&&ds.stencil_test&&ds.reference==0x1234&&ds.read_mask==0xa5&&ds.write_mask==0x5a&&ds.front[0]==VK_STENCIL_OP_REPLACE&&ds.back[0]==VK_STENCIL_OP_ZERO);
      BlendState blend={};blend.logicOpEnabled=true;blend.logicOp=VK_LOGIC_OP_XOR;
      blend.desc.BlendEnable[0]=TRUE;blend.desc.RenderTargetWriteMask[0]=0xd;blend.desc.AlphaToCoverageEnable=TRUE;
      blend.equations[0]={VK_BLEND_FACTOR_SRC_ALPHA,VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,VK_BLEND_OP_ADD,VK_BLEND_FACTOR_ONE,VK_BLEND_FACTOR_ZERO,VK_BLEND_OP_MAX};
      dev.blend=&blend;dev.blendFactor[0]=0.25f;view.formatFlags=FMT_UINT|FMT_ALPHA_ONE;dev.dirty=DIRTY_BLEND;
      t.pfnDraw({&dev},3,0);CHECK(oldBlend==(accept?0u:13u)&&packedBlend==(mode?2u:0u));
      if(mode) CHECK(bs.logic_enable&&bs.logic_op==VK_LOGIC_OP_XOR&&!bs.blend_enable&&bs.write_mask==5&&bs.coverage_enable&&bs.constants[0]==0.25f&&bs.equation[0]==VK_BLEND_FACTOR_SRC_ALPHA);
      dev.rtv[1]=&view;dev.boundColorCount=2;dev.dirty=DIRTY_BLEND;
      const unsigned beforeMrt=oldBlend;t.pfnDraw({&dev},3,0);
      CHECK(oldBlend==beforeMrt+7&&packedBlend==(mode?2u:0u));
      dev.boundColorCount=0;dev.dirty=DIRTY_BLEND;
      const unsigned beforeZero=oldBlend;t.pfnDraw({&dev},3,0);
      CHECK(oldBlend==beforeZero+4&&packedBlend==(mode?2u:0u));
      dev.rtv[1]=nullptr;dev.boundColorCount=1;dev.dirty=DIRTY_ALL;
      t.pfnDraw({&dev},3,0);
      CHECK(!setErrorCalls&&packedDepth==(mode?3u:0u)&&packedBlend==(mode?3u:0u));
      dev.depthStencil=nullptr;dev.blend=nullptr;
   }
   std::puts("PASS: depth 9 to 1 and single-blend 6/7 to 1, defaults/changes/clean/rejection, integer/X8 masks, MRT/zero fallback and full invalidation");
}

static void independent_blend_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   D3D11_1DDI_DEVICEFUNCS table; device_fill_table11(&table);
   static VkColorBlendEquationEXT emitted[8];
   static VkBool32 enables[8];
   static VkColorComponentFlags masks[8];
   static unsigned calls, count;
   calls = count = 0;
   dev.vk.CmdSetColorBlendEquationEXT = [](VkCommandBuffer, UINT first, UINT n, const VkColorBlendEquationEXT *p) VKAPI_CALL {
      CHECK(!first && n <= 8); count = n; ++calls; memcpy(emitted, p, n * sizeof(*p));
   };
   dev.vk.CmdSetColorBlendEnableEXT = [](VkCommandBuffer, UINT first, UINT n, const VkBool32 *p) VKAPI_CALL {
      CHECK(!first && n <= 8); memcpy(enables, p, n * sizeof(*p));
   };
   dev.vk.CmdSetColorWriteMaskEXT = [](VkCommandBuffer, UINT first, UINT n, const VkColorComponentFlags *p) VKAPI_CALL {
      CHECK(!first && n <= 8); memcpy(masks, p, n * sizeof(*p));
   };
   D3D11_1_DDI_BLEND_DESC desc = {};
   desc.IndependentBlendEnable = TRUE;
   for (UINT i = 0; i < 8; ++i) {
      auto &t = desc.RenderTarget[i];
      t.BlendEnable = i != 3;
      t.SrcBlend = i & 1 ? D3D10_DDI_BLEND_SRC_ALPHA : D3D10_DDI_BLEND_BLEND_FACTOR;
      t.DestBlend = D3D10_DDI_BLEND_ONE;
      t.BlendOp = i & 1 ? D3D10_DDI_BLEND_OP_ADD : D3D10_DDI_BLEND_OP_SUBTRACT;
      t.SrcBlendAlpha = D3D10_DDI_BLEND_ONE;
      t.DestBlendAlpha = D3D10_DDI_BLEND_ZERO;
      t.BlendOpAlpha = D3D10_DDI_BLEND_OP_MAX;
      t.RenderTargetWriteMask = i + 1;
      dev.rtv[i] = &view;
   }
   dev.boundColorCount = 8;
   alignas(BlendState) unsigned char memory[sizeof(BlendState)];
   table.pfnCreateBlendState({&dev}, &desc, {memory}, {});
   const FLOAT factors[4] = {.25f, .5f, .75f, 1.f};
   table.pfnSetBlendState({&dev}, {memory}, factors, ~0u);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(!setErrorCalls && count == 8 && calls == 1);
   for (UINT i = 0; i < 8; ++i) {
      CHECK(enables[i] == (i != 3) && masks[i] == i + 1);
      CHECK(emitted[i].srcColorBlendFactor == (i & 1 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR));
      CHECK(emitted[i].colorBlendOp == (i & 1 ? VK_BLEND_OP_ADD : VK_BLEND_OP_SUBTRACT));
      CHECK(emitted[i].alphaBlendOp == VK_BLEND_OP_MAX);
   }
   // Same immutable state retains the clean-draw fast path. Changing the
   // target count must emit that target's own equation again.
   table.pfnDraw({&dev}, 3, 0); CHECK(calls == 1);
   dev.boundColorCount = 1; dev.dirty |= DIRTY_BLEND;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(calls == 2 && count == 1 && emitted[0].srcColorBlendFactor == VK_BLEND_FACTOR_CONSTANT_COLOR);
   table.pfnDestroyBlendState({&dev}, {memory});
   CHECK(!dev.blend && (dev.dirty & DIRTY_BLEND));
   table.pfnDraw({&dev}, 3, 0);
   CHECK(calls == 3 && !enables[0] && masks[0] == 15 && emitted[0].srcColorBlendFactor == VK_BLEND_FACTOR_ONE);
   CHECK(!setErrorCalls);
   std::puts("PASS: independent MRT DDI creation/bind/draw, eight equations/enables/masks, clean reuse, count change and destroyed-state defaults (CPU substitutes)");
}

static void msaa_resolve_write_batches()
{
   for (bool failSplit : {false, true}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      D3D11_1DDI_DEVICEFUNCS table; device_fill_table11(&table);
      Resource src, dst[17];
      src.dev = &dev; src.kind = ResKind::Image;
      src.width = src.height = 16; src.samples = VK_SAMPLE_COUNT_4_BIT;
      src.format = DXGI_FORMAT_R8G8B8A8_UNORM; src.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
      src.storage.image = handle<VkImage>(0x900); src.storage.layoutReady = true;
      for (UINT i = 0; i < 17; ++i) {
         dst[i].dev = &dev; dst[i].kind = ResKind::Image; dst[i].width = dst[i].height = 16;
         dst[i].format = src.format; dst[i].vkFormat = src.vkFormat;
         dst[i].storage.image = handle<VkImage>(0x1000 + i); dst[i].storage.layoutReady = true;
         dst[i].storage.writtenAllocation = 200 + i;
      }
      static UINT resolves;
      resolves = 0;
      dev.vk.CmdResolveImage2 = [](VkCommandBuffer, const VkResolveImageInfo2 *r) VKAPI_CALL {
         CHECK(r->srcImage == handle<VkImage>(0x900) && r->regionCount == 1 && !r->pNext);
         CHECK(r->pRegions[0].extent.width == 16 && r->pRegions[0].extent.height == 16);
         ++resolves;
      };
      auto resolve = [&](UINT i) {
         table.pfnResourceResolveSubresource({&dev}, {&dst[i]}, 0, {&src}, 0, src.format);
      };
      for (UINT i = 0; i < 16; ++i) resolve(i);
      CHECK(resolves == 16 && !submissions && dev.writtenCount == 16 && !setErrorCalls);
      failAt = failSplit ? 2 : 0;
      resolve(16);
      CHECK(submissions == 1 && writtenBatches.size() == 1 && writtenBatches[0].size() == 16);
      for (UINT i = 0; i < 16; ++i)
         CHECK(writtenBatches[0][i] == 200 + i && dst[i].storage.lastUse == 1);
      CHECK(!completedValue && !cpuWaits && !cpuSignals);
      if (failSplit) {
         CHECK(FAILED(dev.lost) && setErrorCalls && resolves == 16 && !dst[16].storage.lastUse);
         CHECK(src.storage.lastUse == 1);
      } else {
         CHECK(!setErrorCalls && resolves == 17 && dev.writtenCount == 1 && dev.writtenAllocations[0] == 216);
         CHECK(src.storage.lastUse == 2 && dst[16].storage.lastUse == 2);
         resolve(16); // The same backing consumes no second write-list entry.
         CHECK(resolves == 18 && dev.writtenCount == 1);
         CHECK(flush(&dev, false) == S_OK && submissions == 2 && writtenBatches.size() == 2);
         CHECK(writtenBatches[1] == std::vector<uint32_t>({216}) && !dev.writtenCount);
         CHECK(!completedValue && !cpuWaits && !cpuSignals);
      }
   }
   std::puts("PASS: MSAA resolves split displayable writes16/1 before source-use publication, deduplicate backing and stop on failed prefix submission without fake completion (CPU substitutes)");
}

static void msaa_draw_resolve_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   auto &caps = adapter.vk.caps;
   caps.sampleLocations = true; caps.tirMsrtSamples = 14; caps.typedResolve = true;
   D3D11_1DDI_DEVICEFUNCS t; device_fill_table11(&t);
   Shader ps; ps.dev = &dev; ps.stage = STAGE_PS;
   const uint64_t fourKey = UINT64_C(3) << 32;
   ps.variants.push_back({fourKey, handle<VkShaderEXT>(910)});
   ps.variants.push_back({fourKey | PS_FORCED_SINGLE_COVERAGE_BIT, handle<VkShaderEXT>(911)});
   dev.stage[STAGE_PS].shader = &ps;
   static VkShaderEXT expectedPs;
   expectedPs = handle<VkShaderEXT>(910);
   dev.vk.CmdBindShadersEXT = [](VkCommandBuffer, UINT n, const VkShaderStageFlagBits *stages,
                               const VkShaderEXT *shaders) VKAPI_CALL {
      for (UINT i = 0; i < n; ++i)
         if (stages[i] == VK_SHADER_STAGE_FRAGMENT_BIT) CHECK(shaders[i] == expectedPs);
   };
   static UINT rasterSamples, outputMask, forced, locationCount, resolves, destroyed;
   static bool locationEnable, typed;
   rasterSamples = outputMask = forced = locationCount = resolves = destroyed = 0;
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      const auto *p = static_cast<const nvk_tir_rendering_info *>(info->pNext);
      forced = p ? p->rasterSamples : 0;
   };
   dev.vk.CmdSetRasterizationSamplesEXT = [](VkCommandBuffer, VkSampleCountFlagBits n) VKAPI_CALL {rasterSamples = n;};
   dev.vk.CmdSetSampleMaskEXT = [](VkCommandBuffer, VkSampleCountFlagBits n, const VkSampleMask *mask) VKAPI_CALL {CHECK(n == rasterSamples); outputMask = *mask;};
   dev.vk.CmdSetSampleLocationsEnableEXT = [](VkCommandBuffer, VkBool32 b) VKAPI_CALL {locationEnable = b;};
   dev.vk.CmdSetSampleLocationsEXT = [](VkCommandBuffer, const VkSampleLocationsInfoEXT *info) VKAPI_CALL {
      CHECK(info->sampleLocationGridSize.width == 1 && info->sampleLocationGridSize.height == 1);
      locationCount = info->sampleLocationsCount;
      for (UINT i = 0; i < locationCount; ++i) CHECK(info->pSampleLocations[i].x == .5f && info->pSampleLocations[i].y == .5f);
   };
   target.samples = VK_SAMPLE_COUNT_4_BIT;
   t.pfnDraw({&dev}, 3, 0); CHECK(!setErrorCalls && rasterSamples == 4 && !forced && !locationEnable);
   RasterizerState legacy{}; legacy.legacyCenterSamples = true;
   t.pfnSetRasterizerState({&dev}, {&legacy});
   t.pfnDraw({&dev}, 3, 0); CHECK(!setErrorCalls && locationEnable && locationCount == 4 && !target.centeredSamples);
   legacy.legacyCenterSamples = false; dev.dirty |= DIRTY_RASTERIZER;
   t.pfnDraw({&dev}, 3, 0); CHECK(!locationEnable && !forced && rasterSamples == 4);
   t.pfnSetRasterizerState({&dev}, {});
   end_rendering(&dev); target.centeredSamples = true;
   t.pfnDraw({&dev}, 3, 0); CHECK(locationEnable && locationCount == 4);
   RasterizerState rs; rs.forceSampleCount = true;
   t.pfnSetRasterizerState({&dev}, {&rs});
   FLOAT factors[4]{};t.pfnSetBlendState({&dev}, {}, factors, 2);
   expectedPs = handle<VkShaderEXT>(911);
   t.pfnDraw({&dev}, 3, 0); CHECK(!setErrorCalls && rasterSamples == 4 && forced == 1 && outputMask == 2);
   CHECK(dev.stage[STAGE_PS].bound == expectedPs);
   t.pfnSetRasterizerState({&dev}, {});
   expectedPs = handle<VkShaderEXT>(910);
   t.pfnDraw({&dev}, 3, 0); CHECK(!forced && rasterSamples == 4);
   CHECK(dev.stage[STAGE_PS].bound == expectedPs);
   dev.vk.CmdResolveImage2 = [](VkCommandBuffer, const VkResolveImageInfo2 *r) VKAPI_CALL {
      ++resolves;CHECK(r->srcImage == handle<VkImage>(800) && r->dstImage == handle<VkImage>(801));
      CHECK(r->regionCount == 1 && r->pRegions[0].srcSubresource.baseArrayLayer == 1 &&
            r->pRegions[0].dstSubresource.baseArrayLayer == 0 && r->pRegions[0].extent.width == 16 && r->pRegions[0].extent.height == 16);
      const auto *f = static_cast<const nvk_resolve_format_info *>(r->pNext);typed = f != nullptr;
      if (f) CHECK(f->sType == VK_STRUCTURE_TYPE_NVK_RESOLVE_FORMAT_INFO_MESA && f->format == VK_FORMAT_R8G8B8A8_SRGB);
   };
   Resource src, dst;src.dev = dst.dev = &dev;src.kind = dst.kind = ResKind::Image;
   src.width = src.height = dst.width = dst.height = 16;src.arraySize = 2;
   src.samples = VK_SAMPLE_COUNT_4_BIT;src.format = dst.format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
   src.vkFormat = dst.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
   src.aspects = dst.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   src.storage.image = handle<VkImage>(800);dst.storage.image = handle<VkImage>(801);
   src.storage.layoutReady = dst.storage.layoutReady = true;
   const unsigned errorsBefore = setErrorCalls;
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 0, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
   CHECK(resolves == 1 && !typed && setErrorCalls == errorsBefore);
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 0, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
   CHECK(resolves == 2 && typed && src.storage.lastUse == dev.recordingSeq() && dst.storage.lastUse == dev.recordingSeq());
   CHECK(src.storage.lastUse && dst.storage.writeSerial && !cpuWaits && !cpuSignals);
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 1, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
   CHECK(resolves == 2 && setErrorCalls == errorsBefore + 1);
   caps.typedResolve = false;
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 0, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
   CHECK(resolves == 2 && setErrorCalls == errorsBefore + 2);
   t.pfnResourceCopy({&dev}, {&dst}, {&src});CHECK(resolves == 2 && setErrorCalls == errorsBefore + 3);
   D3D10DDI_MAPPED_SUBRESOURCE map{};
   t.pfnStagingResourceMap({&dev}, {&src}, 0, D3D10_DDI_MAP_READ, 0, &map);
   CHECK(!map.pData && setErrorCalls == errorsBefore + 4);
   dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL {++destroyed;};
   storage_destroy(&dev, src.storage, false);storage_destroy(&dev, dst.storage, false);
   CHECK(!destroyed);completedValue = dev.recordingSeq();retire(&dev);CHECK(destroyed == 2);
   // Draw's existing void-DDI contract reports only device removal. Keep
   // this failure last; subsequent valid operations need a different device.
   Resource mismatch; mismatch.dev = &dev; mismatch.kind = ResKind::Image;
   mismatch.samples = VK_SAMPLE_COUNT_8_BIT; mismatch.storage.image = handle<VkImage>(802);
   View other = view; other.res = &mismatch;
   end_rendering(&dev);dev.rtv[1] = &other;
   const unsigned errorsBeforeDraw = setErrorCalls;
   t.pfnDraw({&dev}, 3, 0);
   CHECK(setErrorCalls == errorsBeforeDraw + 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !dev.rendering);
   std::puts("PASS: MSAA draw/center/Forced1 state transitions and full output mask, typed resolve subresources, mismatches, map rejection and real completion-owned retirement (CPU substitutes)");
}

static void indirect_draw_contract()
{
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   for (bool indexed : {false, true}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      Chunk chunk; chunk.buffer = handle<VkBuffer>(500); chunk.size = 512; chunk.live = 1;
      Resource args; args.dev = &dev; args.size = 64; args.slice = {&chunk, 256, 64};
      args.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      dev.indexBuffer = &args;
      /* Deliberately no CPU mapping: any argument readback would be invalid. */
      drawCalls = 0;
      dev.vk.CmdDrawIndirect = [](VkCommandBuffer, VkBuffer b, VkDeviceSize offset, UINT count, UINT stride) VKAPI_CALL {
         CHECK(b == handle<VkBuffer>(500) && offset == 304 && count == 1 && stride == 16 && barriers);
         ++drawCalls;
      };
      dev.vk.CmdDrawIndexedIndirect = [](VkCommandBuffer, VkBuffer b, VkDeviceSize offset, UINT count, UINT stride) VKAPI_CALL {
         CHECK(b == handle<VkBuffer>(500) && offset == 300 && count == 1 && stride == 20 && barriers);
         ++drawCalls;
      };
      dev.vk.MapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **) VKAPI_CALL {
         CHECK(false); return VK_ERROR_MEMORY_MAP_FAILED;
      };
      CHECK(cmd_draw(&dev)); buffer_written(&dev);
      auto draw = indexed ? t.pfnDrawIndexedInstancedIndirect : t.pfnDrawInstancedIndirect;
      draw({&dev}, {&args}, indexed ? 44 : 48);
      CHECK(drawCalls == 1 && !setErrorCalls && !cpuWaits && !cpuSignals && args.sliceLastUse == 1);
      CHECK(dev.barrierSerial >= dev.bufferWriteSerial);
      slice_release(&dev, args.slice, args.sliceLastUse); args.slice = {};
      retire(&dev); CHECK(chunk.live == 1 && dev.deferredSlices.size() == 1);
      dev.submitted = completedValue = 1;
      retire(&dev); CHECK(!chunk.live && dev.deferredSlices.empty() && !cpuWaits);
   }
   for (unsigned invalid = 0; invalid < 8; ++invalid) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
      Resource args; args.dev = &dev; args.size = 64; args.slice = {&chunk, 0, 64};
      args.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      UINT offset = 0;
      switch (invalid) {
      case 0: offset = 1; break;
      case 1: offset = 52; break;
      case 2: offset = UINT32_MAX - 3; break;
      case 3: args.misc = 0; break;
      case 4: args.dev = nullptr; break;
      case 5: args.slice = {}; break;
      case 6: args.slice.size = 12; break;
      case 7: adapter.vk.caps.drawIndirectFirstInstance = false; break;
      }
      t.pfnDrawInstancedIndirect({&dev}, {&args}, offset);
      CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && !dev.cmd && !args.sliceLastUse);
      t.pfnDrawInstancedIndirect({&dev}, {&args}, 0);
      CHECK(setErrorCalls == 1 && !cpuWaits);
   }
   std::puts("PASS: indirect draw uses GPU-only arguments with bounds/flags/features checked, write ordering and completion-based retirement; no CPU readback (CPU control)");
}

static void readonly_depth_contract(bool packed=false)
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   Resource depth; depth.dev = &dev; depth.kind = ResKind::Image;
   depth.storage.image = handle<VkImage>(800); depth.storage.layoutReady = true;
   DepthStencilState state = {};
   state.desc.DepthEnable = state.desc.StencilEnable = TRUE;
   state.desc.DepthWriteMask = D3D10_DDI_DEPTH_WRITE_MASK_ALL;
   state.desc.StencilWriteMask = 0x5a; dev.depthStencil = &state;
   static VkBool32 depthWrites;
   static uint32_t stencilWrites;
   static unsigned stateChanges;
   stateChanges = 0;
   dev.vk.CmdSetDepthWriteEnable = [](VkCommandBuffer, VkBool32 value) VKAPI_CALL { depthWrites = value; ++stateChanges; };
   dev.vk.CmdSetStencilWriteMask = [](VkCommandBuffer, VkStencilFaceFlags, UINT value) VKAPI_CALL { stencilWrites = value; };
   if (packed) dev.vk.SetDepthStencilState=[](VkDevice,VkCommandBuffer,uint32_t size,const void *p) VKAPI_CALL -> VkBool32 {
      CHECK(size==sizeof(nvk_tgd3d_depth_stencil_state));
      nvk_tgd3d_depth_stencil_state state;memcpy(&state,p,size);
      CHECK(state.version==1&&state.size==size&&state.groups==2&&state.depth_test&&state.stencil_test);
      depthWrites=state.depth_write;stencilWrites=state.write_mask;stateChanges++;return VK_TRUE;
   };

   View dsv[4];
   for (UINT flags = 0; flags < 4; ++flags) {
      dsv[flags].dev = &dev; dsv[flags].res = &depth; dsv[flags].type = ViewType::DSV;
      dsv[flags].dsvFlags = flags; dsv[flags].formatFlags = FMT_DEPTH | FMT_STENCIL;
      dsv[flags].width = dsv[flags].height = 32;
      dsv[flags].cache[0] = {depth.storage.image, handle<VkImageView>(801), false};
   }
   for (UINT flags : {0u, 1u, 2u, 3u, 0u}) {
      D3D10DDI_HRENDERTARGETVIEW rtv = {&view};
      const UINT previous = stateChanges;
      t.pfnSetRenderTargets({&dev}, &rtv, 1, 0, {&dsv[flags]}, nullptr, nullptr, 0, 0, 0, 0);
      t.pfnDraw({&dev}, 3, 0);
      CHECK(!setErrorCalls && stateChanges == previous + 1);
      CHECK(depthWrites == !(flags & 1) && stencilWrites == ((flags & 2) ? 0 : 0x5a));
      end_rendering(&dev);
      t.pfnClearDepthStencilView({&dev}, {&dsv[flags]}, D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL, 0.5f, 7);
      const VkImageAspectFlags expected = ((flags & 1) ? 0 : VK_IMAGE_ASPECT_DEPTH_BIT) |
                                         ((flags & 2) ? 0 : VK_IMAGE_ASPECT_STENCIL_BIT);
      if (expected) CHECK(dev.pendingClears.size() == 1 && dev.pendingClears[0].aspects == expected);
      else CHECK(dev.pendingClears.empty());
      dev.pendingClears.clear();
   }
   CHECK(!cpuWaits);
   std::puts("PASS: read-only depth/stencil views suppress matching writes/clears, and switching back restores writable state (CPU control)");
}

static unsigned regionCopies;
static VkImageCopy regionImage;
static VkBufferImageCopy regionTransfer;

static void empty_box_contract()
{
   const D3D10_DDI_BOX boxes[] = {
      {8,0,0,4,1,1}, {4,0,0,4,1,1},
      {0,5,0,1,3,1}, {0,3,0,1,3,1},
      {0,0,1,1,1,0}, {0,0,1,1,1,1}, {0,0,0,0,0,0},
   };
   const ResKind kinds[][2] = {
      {ResKind::Image, ResKind::Image}, {ResKind::Image, ResKind::Staging},
      {ResKind::Staging, ResKind::Image}, {ResKind::Staging, ResKind::Staging},
      {ResKind::Buffer, ResKind::Buffer},
   };
   D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
   for (const auto &kind : kinds) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      regionCopies = 0;
      dev.submitted = dev.gated = 1; /* Existing work must remain untouched by a no-op. */
      dev.vk.CmdCopyImage = [](VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout,
                              uint32_t count, const VkImageCopy *r) VKAPI_CALL {
         CHECK(count == 1); ++regionCopies; regionImage = *r;
      };
      dev.vk.CmdCopyImageToBuffer = [](VkCommandBuffer, VkImage, VkImageLayout, VkBuffer,
                                      uint32_t count, const VkBufferImageCopy *r) VKAPI_CALL {
         CHECK(count == 1); ++regionCopies; regionTransfer = *r;
      };
      dev.vk.CmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer, VkImage, VkImageLayout,
                                      uint32_t count, const VkBufferImageCopy *r) VKAPI_CALL {
         CHECK(count == 1); ++regionCopies; regionTransfer = *r;
      };
      dev.vk.CmdCopyBuffer = [](VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *) VKAPI_CALL {
         ++regionCopies;
      };
      std::vector<uint8_t> source(9216, 0x19), destination(9216, 0xa5), upload(8840, 0x3c);
      Chunk sc, dc; sc.cpu = source.data(); dc.cpu = destination.data();
      sc.buffer = handle<VkBuffer>(100); dc.buffer = handle<VkBuffer>(101);
      Resource src, dst;
      auto init = [&](Resource &r, ResKind k, Chunk *chunk, uintptr_t image) {
         r.dev = &dev; r.kind = k; r.dim = k == ResKind::Buffer ? D3D10DDIRESOURCE_BUFFER : D3D10DDIRESOURCE_TEXTURE3D;
         r.format = DXGI_FORMAT_B8G8R8A8_UNORM; r.width = 65; r.height = 17; r.depth = 2;
         r.storage.image = handle<VkImage>(image); r.storage.layoutReady = true;
         r.storage.lastUse = r.sliceLastUse = r.sliceLastWrite = 1;
         r.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
         r.slice = {chunk, 16, 8840}; r.size = 8840;
         r.layout.push_back({0, 260, 4420, 65, 17, 2}); r.maps.resize(1);
      };
      init(src, kind[0], &sc, 200); init(dst, kind[1], &dc, 201);
      for (const auto &box : boxes) {
         table.pfnResourceCopyRegion({&dev}, {&dst}, 0, 0, 0, 0, {&src}, 0, &box);
         CHECK(!regionCopies && !dev.cmd && !setErrorCalls && !cpuWaits && !submissions);
         table.pfnResourceUpdateSubresourceUP({&dev}, {&dst}, 0, &box, upload.data(), 260, 4420);
         CHECK(!regionCopies && !dev.cmd && !setErrorCalls && !cpuWaits && !submissions);
         CHECK(destination == std::vector<uint8_t>(9216, 0xa5));
         CHECK(dev.submitted == 1 && !completedValue && dev.deferredSlices.empty());
         CHECK(!dev.stats.copyBytes && !dev.stats.uploadBytes);
      }
      /* NULL still means the full nonempty source, not an empty box. */
      completedValue = 1;
      table.pfnResourceCopyRegion({&dev}, {&dst}, 0, 0, 0, 0, {&src}, 0, nullptr);
      if (kind[0] == ResKind::Staging && kind[1] == ResKind::Staging) {
         CHECK(!regionCopies);
         for (size_t i = 0; i < destination.size(); i++)
            CHECK(destination[i] == (i >= 16 && i < 8856 ? 0x19 : 0xa5));
      } else {
         CHECK(regionCopies == 1);
         if (kind[0] == ResKind::Image && kind[1] == ResKind::Image)
            CHECK(regionImage.extent.width == 65 && regionImage.extent.height == 17 && regionImage.extent.depth == 2);
         else if (kind[0] != ResKind::Buffer)
            CHECK(regionTransfer.imageExtent.width == 65 && regionTransfer.imageExtent.height == 17 &&
                  regionTransfer.imageExtent.depth == 2 && regionTransfer.bufferOffset == 16 &&
                  regionTransfer.bufferRowLength == 65 && regionTransfer.bufferImageHeight == 17);
      }
      CHECK(!setErrorCalls);
      if (kind[0] == ResKind::Staging && kind[1] == ResKind::Staging) {
         D3D11_1DDI_DEVICEFUNCS modern = {};
         device_fill_table11(&modern);
         D3D10_DDI_BOX pair = {0, 0, 0, 2, 1, 1};
         auto expected = destination;
         std::fill_n(source.begin() + 16, 8, 0x7a);
         modern.pfnResourceCopyRegion({&dev}, {&dst}, 0, 8, 0, 0, {&src}, 0, &pair,
                                      D3D11_1DDI_COPY_TILEABLE);
         std::fill_n(expected.begin() + 16 + 8 * 4, 8, 0x7a);
         CHECK(!setErrorCalls && destination == expected);
         modern.pfnResourceUpdateSubresourceUP({&dev}, {&dst}, 0, &pair, upload.data(), 8, 8,
                                              D3D11_1DDI_COPY_TILEABLE | D3D11_1DDI_COPY_DISCARD);
         std::fill_n(expected.begin() + 16, 8, 0x3c);
         CHECK(!setErrorCalls && destination == expected);
         modern.pfnResourceCopyRegion({&dev}, {&dst}, 0, 0, 0, 0, {&src}, 0, &pair, 0x80000000u);
         CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && destination == expected);
      }
   }
   std::puts("PASS: tileable DDI copy/update preserve the requested range and reject unknown flags");
   std::puts("PASS: empty/inverted copy and update boxes touch no commands, waits or memory; NULL full 65x17x2 copies retain exact layout (CPU control)");
}

static uint32_t read32(const BYTE *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void query_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table = {}; query_fill_table(&table);
   dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *,
                               const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
      static uintptr_t next = 1; *out = handle<VkQueryPool>(next++); return VK_SUCCESS;
   };
   dev.vk.GetQueryPoolResults = [](VkDevice, VkQueryPool, uint32_t, uint32_t count,
                                   size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags) VKAPI_CALL {
      CHECK(size == count * 8 && stride == 8);
      for (uint32_t i = 0; i < count; i++) static_cast<uint64_t *>(data)[i] = 1;
      return VK_SUCCESS;
   };
   alignas(Query) BYTE storage[sizeof(Query)]; D3D10DDIARG_CREATEQUERY desc = {};
   desc.Query = D3D10DDI_QUERY_OCCLUSION;
   table.pfnCreateQuery({&dev}, &desc, {storage}, {});
   table.pfnQueryBegin({&dev}, {storage});
   VkCommandBuffer cmd = cmd_draw(&dev);
   for (unsigned i = 0; i < 129; i++) { query_pass_begin(&dev, cmd); query_pass_end(&dev, cmd); }
   table.pfnQueryEnd({&dev}, {storage});
   uint64_t value = 0;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
   CHECK(lastError == DXGI_DDI_ERR_WASSTILLDRAWING && !submissions && !cpuWaits);
   lastError = S_OK;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == DXGI_DDI_ERR_WASSTILLDRAWING && submissions == 1 && !cpuWaits);
   completedValue = 1; lastError = S_OK;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == S_OK && value == 129);
   /* A second End without Begin describes a fresh empty interval. */
   table.pfnQueryEnd({&dev}, {storage});
   value = UINT64_MAX;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == S_OK && value == 0);
   table.pfnDestroyQuery({&dev}, {storage}); retire(&dev);
   CHECK(dev.deferred.empty());
   std::puts("PASS: nonblocking query polling; all 129 render passes counted across pool rollover");
}

static unsigned queryPoolCalls, queryFailPoolCall, queryResultCalls, queryBeginCalls, timestampCalls;
static VkResult queryPoolFailure, queryReadResult;

static void query_backend(Device &dev)
{
   queryPoolCalls = queryFailPoolCall = queryResultCalls = queryBeginCalls = timestampCalls = 0;
   queryPoolFailure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   queryReadResult = VK_NOT_READY;
   dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *,
                               const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
      ++queryPoolCalls;
      if (queryPoolCalls == queryFailPoolCall) {
         *out = VK_NULL_HANDLE;
         return queryPoolFailure;
      }
      *out = handle<VkQueryPool>(queryPoolCalls);
      return VK_SUCCESS;
   };
   dev.vk.CmdBeginQuery = [](VkCommandBuffer, VkQueryPool pool, uint32_t slot, VkQueryControlFlags) VKAPI_CALL {
      CHECK(pool && slot < QUERY_SLOTS); ++queryBeginCalls;
   };
   dev.vk.CmdWriteTimestamp = [](VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool pool, uint32_t) VKAPI_CALL {
      CHECK(pool); ++timestampCalls;
   };
   dev.vk.GetQueryPoolResults = [](VkDevice, VkQueryPool, uint32_t, uint32_t,
                                   size_t, void *, VkDeviceSize, VkQueryResultFlags) VKAPI_CALL {
      ++queryResultCalls; return queryReadResult;
   };
}

static void query_failure_contract()
{
   D3D10DDI_DEVICEFUNCS table = {}; query_fill_table(&table);
   D3D10DDIARG_CREATEQUERY desc = {}; desc.Query = D3D10DDI_QUERY_OCCLUSION;
   alignas(Query) BYTE storage[sizeof(Query)];
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_UNKNOWN}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      queryFailPoolCall = 1; queryPoolFailure = failure;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      const bool oom = failure != VK_ERROR_UNKNOWN;
      CHECK(lastError == (oom ? E_OUTOFMEMORY : D3DDDIERR_DEVICEREMOVED));
      CHECK(FAILED(dev.lost) == !oom && queryPoolCalls == 1 && dev.deferred.empty());
      /* The failed handle is invalid: runtime does not call DestroyQuery. */
      if (oom) {
         lastError = S_OK;
         table.pfnCreateQuery({&dev}, &desc, {storage}, {});
         CHECK(lastError == S_OK && queryPoolCalls == 2);
         table.pfnDestroyQuery({&dev}, {storage}); retire(&dev);
      }
   }
   for (D3D10DDI_QUERY type : {D3D10DDI_QUERY_STREAMOUTPUTSTATS, D3D10DDI_QUERY_TIMESTAMP,
                              D3D10DDI_QUERY_PIPELINESTATS}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      desc.Query = type;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !queryPoolCalls);
   }
   /* Pool replacement during Begin, timestamp End, and pass rollover must
    * keep old GPU ownership while stopping the failed command stream. */
   for (unsigned mode = 0; mode < 3; mode++) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      adapter.vk.caps.timestampValidBits = 64;
      desc.Query = mode == 1 ? D3D10DDI_QUERY_TIMESTAMP : D3D10DDI_QUERY_OCCLUSION;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      CHECK(lastError == S_OK);
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
         CHECK(hr == D3DDDIERR_DEVICEREMOVED); ++setErrorCalls; lastError = hr;
      };
      queryFailPoolCall = 2;
      if (mode == 1) {
         table.pfnQueryEnd({&dev}, {storage});
         table.pfnQueryEnd({&dev}, {storage});
      } else {
         table.pfnQueryBegin({&dev}, {storage});
         VkCommandBuffer cmd = cmd_draw(&dev);
         const unsigned count = mode == 2 ? QUERY_SLOTS : 1;
         for (unsigned i = 0; i < count; i++) { query_pass_begin(&dev, cmd); query_pass_end(&dev, cmd); }
         if (mode == 2) query_pass_begin(&dev, cmd);
         else {
            table.pfnQueryEnd({&dev}, {storage});
            table.pfnQueryBegin({&dev}, {storage});
         }
      }
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
      Query *q = reinterpret_cast<Query *>(storage);
      CHECK(q->pool == handle<VkQueryPool>(1) && q->fullPools.empty());
      const unsigned begins = queryBeginCalls, timestamps = timestampCalls;
      table.pfnQueryBegin({&dev}, {storage});
      table.pfnQueryEnd({&dev}, {storage});
      query_pass_begin(&dev, dev.cmd);
      uint64_t value = UINT64_MAX;
      table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
      CHECK(value == UINT64_MAX && !queryResultCalls && queryPoolCalls == 2);
      CHECK(queryBeginCalls == begins && timestampCalls == timestamps);
      CHECK(FAILED(flush(&dev, false)) && !submissions && !cpuWaits && !cpuSignals);
      table.pfnDestroyQuery({&dev}, {storage}); retire(&dev);
      CHECK(!dev.deferred.empty()); /* failed device does not fake completion */
      retire(&dev, true); /* fixture teardown: no GPU was ever executed */
   }
   for (VkResult result : {VK_NOT_READY, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_DEVICE_LOST}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      desc.Query = D3D10DDI_QUERY_OCCLUSION;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      table.pfnQueryBegin({&dev}, {storage});
      VkCommandBuffer cmd = cmd_draw(&dev);
      query_pass_begin(&dev, cmd); query_pass_end(&dev, cmd);
      table.pfnQueryEnd({&dev}, {storage}); CHECK(SUCCEEDED(flush(&dev, false)));
      completedValue = dev.submitted; queryReadResult = result;
      uint64_t value = UINT64_MAX;
      table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
      CHECK(value == UINT64_MAX && queryResultCalls == 1 && !cpuWaits);
      CHECK(lastError == (result == VK_NOT_READY ? DXGI_DDI_ERR_WASSTILLDRAWING : D3DDDIERR_DEVICEREMOVED));
      CHECK(FAILED(dev.lost) == (result != VK_NOT_READY));
      table.pfnDestroyQuery({&dev}, {storage}); retire(&dev, true);
   }
   /* Completion failure must not be overwritten by WASSTILLDRAWING. */
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
   desc.Query = D3D10DDI_QUERY_EVENT;
   table.pfnCreateQuery({&dev}, &desc, {storage}, {});
   CHECK(cmd_draw(&dev)); table.pfnQueryEnd({&dev}, {storage});
   CHECK(SUCCEEDED(flush(&dev, false)));
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *) VKAPI_CALL { return VK_ERROR_DEVICE_LOST; };
   uint64_t value = UINT64_MAX;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && value == UINT64_MAX && !queryResultCalls);
   table.pfnDestroyQuery({&dev}, {storage}); retire(&dev, true);

   /* Timestamp recording also reaches the command-buffer allocator. */
   reset(); Adapter timestampAdapter; Device timestampDev; init_device(timestampDev, &timestampAdapter);
   query_backend(timestampDev); timestampAdapter.vk.caps.timestampValidBits = 64;
   desc.Query = D3D10DDI_QUERY_TIMESTAMP;
   table.pfnCreateQuery({&timestampDev}, &desc, {storage}, {});
   timestampDev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
      CHECK(hr == D3DDDIERR_DEVICEREMOVED); lastError = hr;
   };
   timestampDev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *) VKAPI_CALL {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   };
   table.pfnQueryEnd({&timestampDev}, {storage});
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && !timestampCalls && FAILED(timestampDev.lost));
   table.pfnDestroyQuery({&timestampDev}, {storage}); retire(&timestampDev, true);
   std::puts("PASS: query failures obey DDI error classes, preserve output/ownership and stop recording; End without Begin resets results");
}

static void shader_contract(const BYTE *dxbc, bool vertex, const char *outputPath,
                            bool sampled = false, bool exportOnly = false)
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   shaderOutput = outputPath;
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1 && info->codeSize > 20 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT);
      CHECK(static_cast<const uint32_t *>(info->pCode)[0] == 0x07230203);
      FILE *file = fopen(shaderOutput, "wb"); CHECK(file);
      CHECK(fwrite(info->pCode, 1, info->codeSize, file) == info->codeSize); CHECK(!fclose(file));
      *out = handle<VkShaderEXT>(1); return VK_SUCCESS;
   };
   std::vector<D3D10DDIARG_SIGNATURE_ENTRY> input, output;
   std::vector<UINT> tokens;
   for (UINT c = 0; c < read32(dxbc + 28); c++) {
      const BYTE *chunk = dxbc + read32(dxbc + 32 + 4 * c);
      const BYTE *data = chunk + 8;
      if (!memcmp(chunk, "SHDR", 4) || !memcmp(chunk, "SHEX", 4)) {
         tokens.resize(read32(chunk + 4) / 4); memcpy(tokens.data(), data, read32(chunk + 4));
      } else if (!memcmp(chunk, "ISGN", 4) || !memcmp(chunk, "OSGN", 4)) {
         auto &entries = chunk[0] == 'I' ? input : output;
         for (UINT i = 0; i < read32(data); i++) {
            const BYTE *entry = data + 8 + 24 * i;
            entries.push_back({(D3D10_SB_NAME)read32(entry + 8), read32(entry + 16), entry[20]});
         }
      }
   }
   CHECK(!tokens.empty());
   D3D10DDIARG_STAGE_IO_SIGNATURES sig = {input.data(), (UINT)input.size(), output.data(), (UINT)output.size()};
   D3D10DDI_DEVICEFUNCS table = {}; shader_fill_table(&table);
   alignas(Shader) BYTE storage[sizeof(Shader)];
   auto create = vertex ? table.pfnCreateVertexShader : table.pfnCreatePixelShader;
   create({&dev}, tokens.data(), {storage}, {}, &sig);
   CHECK(SUCCEEDED(lastError) && reinterpret_cast<Shader *>(storage)->variants.size() == 1);
   if (sampled) {
      const Shader *shader = reinterpret_cast<Shader *>(storage);
      CHECK(shader->cbMask == (1u << 13) && shader->srvMask[0] == 1 && shader->samplerMask == 1);
   }
   if (exportOnly) {
      table.pfnDestroyShader({&dev}, {storage});
      retire(&dev, true);
      std::puts("PASS: supplied SM4 DXBC converted through the production DDI; no GPU execution");
      return;
   }
   /* A lazily compiled variant can discover removal after base creation.
    * The base handle must not make the device look usable again. */
   shaderBackendCalls = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      ++shaderBackendCalls; *out = VK_NULL_HANDLE; return VK_ERROR_DEVICE_LOST;
   };
   Shader *created = reinterpret_cast<Shader *>(storage);
   CHECK(!shader_variant(created, 1u << 16));
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
   CHECK(created->error == D3DDDIERR_DEVICEREMOVED && shaderBackendCalls == 1);
   CHECK(!shader_variant(created, 0) && !shader_variant(created, 1u << 17));
   CHECK(shaderBackendCalls == 1);
   table.pfnDestroyShader({&dev}, {storage}); retire(&dev, true);
   dev.lost = S_OK;
   std::puts(vertex ? "PASS: real SM4 VS DDI-to-SPIR-V conversion" : "PASS: real SM4 PS DDI-to-SPIR-V conversion");

   /* The runtime does not call DestroyShader after a creation error. Test
    * that the production callback frees its arrays before reporting it. */
   failedShader = reinterpret_cast<Shader *>(storage);
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      shaderAllocations[0] = failedShader->tokens.data();
      shaderAllocations[1] = failedShader->inputs.data();
      shaderAllocations[2] = failedShader->outputs.data();
      CHECK(shaderAllocations[0] && shaderAllocations[1] && shaderAllocations[2]);
      *out = VK_NULL_HANDLE;
      return shaderFailure;
   };
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
      CHECK(shaderAllocationFrees == 3);
      lastError = hr;
   };
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            VK_ERROR_UNKNOWN, VK_ERROR_DEVICE_LOST}) {
      shaderFailure = failure;
      shaderAllocationFrees = 0;
      lastError = S_OK;
      create({&dev}, tokens.data(), {storage}, {}, &sig);
      const HRESULT expected = failure == VK_ERROR_DEVICE_LOST ? D3DDDIERR_DEVICEREMOVED :
         failure == VK_ERROR_UNKNOWN ? E_FAIL : E_OUTOFMEMORY;
      CHECK(lastError == expected && shaderAllocationFrees == 3 && dev.deferred.empty());
      CHECK(FAILED(dev.lost) == (failure == VK_ERROR_DEVICE_LOST));
   }
   failedShader = nullptr;
   /* Even an existing cached variant cannot be reused after device loss. */
   Shader cached; cached.dev = &dev; cached.variants.push_back({0, handle<VkShaderEXT>(1)});
   CHECK(shader_variant(&cached, 0) == VK_NULL_HANDLE);
   CHECK(!cmd_begin(&dev) && FAILED(flush(&dev, true)) && !submissions);
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *) VKAPI_CALL -> VkResult {
      CHECK(false); return VK_ERROR_UNKNOWN;
   };
   create({&dev}, tokens.data(), {storage}, {}, &sig);
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED);
   std::puts("PASS: shader failure preserves OOM/device-loss status and cleans before SetErrorCb");
}

#include "native/compute_sources.h"

#include "native/shader_signature.h"
#include "native/tess_cases.h"

static void stream_output_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   auto &caps = adapter.vk.caps;
   caps.transformFeedback = true; caps.maxFeedbackBuffer = UINT_MAX;
   caps.maxFramebufferWidth = caps.maxFramebufferHeight = 1024;
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   const D3D10DDI_HDEVICE device{&dev};
   const char source[] =
      "struct Vertex {float4 p:SV_Position;}; [maxvertexcount(3)] void main(triangle Vertex v[3],"
      "inout TriangleStream<Vertex> stream) { [unroll] for(uint i=0;i<3;++i) stream.Append(v[i]); }";
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));
   ID3DBlob *blob = nullptr, *error = nullptr;
   CHECK(compile && SUCCEEDED(compile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "main", "gs_5_0",
                                       0, 0, &blob, &error)));
   Signature sig(static_cast<const UINT *>(blob->GetBufferPointer()), blob->GetBufferSize() / 4);
   CHECK(sig.code && sig.outputs.size() == 1);
   const UINT stride = 16;
   D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY entries[] = {
      {0, 0, D3D10_SO_DDI_REGISTER_INDEX_DENOTING_GAP, 1}, {0, 0, sig.outputs[0].Register, 6}};
   D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT so{sig.code, entries, 2, &stride, 1, UINT_MAX};
   alignas(Shader) BYTE storage[sizeof(Shader)]{};
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                                 const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && info->stage == VK_SHADER_STAGE_GEOMETRY_BIT && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT);
      FILE *f = std::fopen(shaderOutput, "wb"); CHECK(f);
      CHECK(std::fwrite(info->pCode, 1, info->codeSize, f) == info->codeSize && !std::fclose(f));
      *out = handle<VkShaderEXT>(801); return VK_SUCCESS;
   };
   // Unsupported declarations must fail before constructing a backend shader.
   entries[1].OutputSlot = 1;
   table.pfnCreateGeometryShaderWithStreamOutput(device, &so, {storage}, {}, &sig.io);
   CHECK(setErrorCalls == 1 && lastError == DXGI_ERROR_UNSUPPORTED);
   entries[1].OutputSlot = 0;
   const UINT shortStride = 8;
   so.BufferStridesInBytes = &shortStride;
   table.pfnCreateGeometryShaderWithStreamOutput(device, &so, {storage}, {}, &sig.io);
   CHECK(setErrorCalls == 2 && lastError == E_INVALIDARG);
   so.BufferStridesInBytes = &stride;
   lastError = S_OK; setErrorCalls = 0;
   for (UINT raster : {0u, UINT_MAX}) {
      so.RasterizedStream = raster;
      shaderOutput = raster ? "tgd3d-so-discard.spv" : "tgd3d-so-raster.spv";
      table.pfnCreateGeometryShaderWithStreamOutput(device, &so, {storage}, {}, &sig.io);
      CHECK(!setErrorCalls);
      if (!raster) table.pfnDestroyShader(device, {storage});
   }
   shaderOutput = nullptr;
   if (error) error->Release();
   blob->Release(); FreeLibrary(module);
   table.pfnGsSetShader(device, {storage});
   Shader vs; vs.dev = &dev; vs.variants.push_back({0, handle<VkShaderEXT>(802)});
   dev.stage[STAGE_VS].shader = &vs;
   Chunk chunk; chunk.buffer = handle<VkBuffer>(803);
   Resource data; data.dev = &dev; data.bind = D3D10_DDI_BIND_STREAM_OUTPUT | D3D10_DDI_BIND_VERTEX_BUFFER;
   data.slice = {&chunk, 64, 256}; data.size = 256; data.soCounter = {&chunk, 384, 4};
   dev.vk.CmdFillBuffer = [](VkCommandBuffer, VkBuffer b, VkDeviceSize off, VkDeviceSize size, UINT value) VKAPI_CALL {
      CHECK(b == handle<VkBuffer>(803) && off == 384 && size == 4 && value == 16); events.push_back(10);
   };
   dev.vk.CmdBindTransformFeedbackBuffersEXT = [](VkCommandBuffer, UINT slot, UINT n, const VkBuffer *b,
                                                    const VkDeviceSize *off, const VkDeviceSize *size) VKAPI_CALL {
      CHECK(!slot && n == 1 && *b == handle<VkBuffer>(803) && *off == 64 && *size == 256); events.push_back(11);
   };
   dev.vk.CmdBeginTransformFeedbackEXT = [](VkCommandBuffer, UINT slot, UINT n, const VkBuffer *b, const VkDeviceSize *off) VKAPI_CALL {
      CHECK(!slot && n == 1 && *b == handle<VkBuffer>(803) && *off == 384); events.push_back(12);
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT n, UINT instances, UINT start, UINT) VKAPI_CALL {
      CHECK(n == 3 && instances == 1 && !start); events.push_back(13);
   };
   dev.vk.CmdEndTransformFeedbackEXT = [](VkCommandBuffer, UINT slot, UINT n, const VkBuffer *b, const VkDeviceSize *off) VKAPI_CALL {
      CHECK(!slot && n == 1 && *b == handle<VkBuffer>(803) && *off == 384); events.push_back(14);
   };
   dev.vk.CmdDrawIndirectByteCountEXT = [](VkCommandBuffer, UINT n, UINT first, VkBuffer b, VkDeviceSize at,
                                           UINT subtract, UINT vertexStride) VKAPI_CALL {
      CHECK(n == 1 && !first && b == handle<VkBuffer>(803) && at == 384 && subtract == 16 && vertexStride == 16);
      events.push_back(15);
   };
   D3D10DDI_HRESOURCE target{&data};
   UINT offset = 15;
   table.pfnSoSetTargets(device, 1, 0, &target, &offset);
   CHECK(setErrorCalls == 1 && lastError == E_INVALIDARG && !dev.soTargets[0] && events.empty());
   setErrorCalls = 0; lastError = S_OK;
   offset = 16;
   table.pfnSoSetTargets(device, 1, 0, &target, &offset);
   table.pfnDraw(device, 3, 0);
   CHECK(data.soVertexStride == stride && data.sliceLastWrite == dev.recordingSeq());
   table.pfnSoSetTargets(device, 0, 1, nullptr, nullptr);
   offset = UINT_MAX;
   table.pfnSoSetTargets(device, 1, 0, &target, &offset);
   const unsigned previousBarriers = barriers;
   table.pfnDraw(device, 3, 0);
   CHECK(barriers > previousBarriers);
   table.pfnSoSetTargets(device, 0, 1, nullptr, nullptr);
   table.pfnGsSetShader(device, {});
   Resource image; image.dev = &dev; image.kind = ResKind::Image;
   image.storage.image = handle<VkImage>(804); image.storage.layoutReady = true;
   View view; view.dev = &dev; view.res = &image; view.type = ViewType::RTV; view.width = view.height = view.layers = 1;
   view.cache[0] = {image.storage.image, handle<VkImageView>(805), false};
   end_rendering(&dev); dev.rtv[0] = &view; dev.viewportCount = 1;
   dev.viewports[0].Width = dev.viewports[0].Height = 1;
   dev.vb[0] = {&data, 32, 16};
   table.pfnDrawAuto(device);
   CHECK(events == std::vector<unsigned>({10,11,12,13,14,11,12,13,14,15}));
   CHECK(!setErrorCalls && !cpuWaits && !cpuSignals);
   table.pfnDestroyShader(device, {storage}); retire(&dev, true); cmd_destroy(&dev);
   std::puts("PASS: GS stream output via DDI, gap and component mask, GPU cursor reset/append and DrawAuto replay (CPU control)");
}

static void so_producer_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   auto &caps = adapter.vk.caps;
   caps.transformFeedback = caps.tessellationShader = true;
   caps.graphicsUavSlots = D3D_UAV_SLOTS;
   caps.graphicsUavStages = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   const D3D10DDI_HDEVICE h{&dev};
   static unsigned calls;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                                const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && (info->stage == VK_SHADER_STAGE_VERTEX_BIT || info->stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT));
      if (shaderOutput) {
         FILE *f = std::fopen(shaderOutput, "wb"); CHECK(f);
         CHECK(std::fwrite(info->pCode, 1, info->codeSize, f) == info->codeSize && !std::fclose(f));
      }
      *out = handle<VkShaderEXT>(900 + ++calls); return VK_SUCCESS;
   };
   for (bool domain : {false, true}) {
      Signature sig(domain ? line_ds : line_replay_vs, domain ? std::size(line_ds) : std::size(line_replay_vs));
      CHECK(sig.code && sig.outputs.size() == 2);
      alignas(Shader) BYTE producerMemory[sizeof(Shader)]{}, soMemory[sizeof(Shader)]{};
      const D3D10DDI_HSHADER prod{producerMemory}, so{soMemory};
      if (domain) table.pfnCreateDomainShader(h, sig.code, prod, {}, &sig.tess);
      else table.pfnCreateVertexShader(h, sig.code, prod, {}, &sig.io);
      CHECK(!setErrorCalls);
      Shader *producer = reinterpret_cast<Shader *>(producerMemory);
      UINT stride = 20;
      D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY fields[] = {
         {0, 0, sig.outputs[0].Register, 15}, {0, 0, sig.outputs[1].Register, 1}};
      D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT args{nullptr, fields, 2, &stride, 1, 0};
      const uint64_t key = domain ? producer->tessIoMask : 0;
      const VkShaderEXT ordinary = shader_variant(producer, key);
      VkShaderEXT first = VK_NULL_HANDLE;
      for (UINT i = 0; i < 3; ++i) {
         // Recreate the object in the same private memory. Only the third
         // declaration changes the byte layout. The cached variant owns it.
         args.pShaderCode = i ? sig.code : nullptr;
         if (i == 2) stride = 24;
         const unsigned before = calls;
         table.pfnCreateGeometryShaderWithStreamOutput(h, &args, so, {}, i ? &sig.io : nullptr);
         auto *state = reinterpret_cast<Shader *>(soMemory);
         CHECK(!setErrorCalls && state->soPassthrough && state->variants.empty() && calls == before);
         shaderOutput = i == 0 ? (domain ? "tgd3d-so-ds.spv" : "tgd3d-so-vs.spv") : nullptr;
         VkShaderEXT capture = shader_variant(producer, key, state->so);
         CHECK(capture && capture != ordinary && calls == before + (i != 1));
         if (i == 0) first = capture;
         if (i == 1) CHECK(first == capture);
         if (i == 2) CHECK(first != capture);
         shaderOutput = nullptr;
         table.pfnDestroyShader(h, so);
         CHECK(shader_variant(producer, key) == ordinary);
      }
      table.pfnDestroyShader(h, prod); retire(&dev, true);
   }
   std::puts("PASS: signature-only SO compiles on VS/DS, shares equivalent declarations and separates strides and ordinary shaders");
}

static void tess_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   auto &caps = adapter.vk.caps;
   caps.tessellationShader = true; caps.graphicsUavSlots = D3D_UAV_SLOTS;
   caps.graphicsUavStages = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   static UINT compiled;
   compiled = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT count, const VkShaderCreateInfoEXT *info,
                                 const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && info->codeSize > 20);
      CHECK(info->stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT ? info->nextStage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT :
            info->stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT && info->nextStage == (VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT));
      FILE *f = std::fopen(shaderOutput, "wb"); CHECK(f);
      CHECK(std::fwrite(info->pCode, 1, info->codeSize, f) == info->codeSize); std::fclose(f);
      *out = handle<VkShaderEXT>(0x500 + ++compiled); return VK_SUCCESS;
   };
   alignas(Shader) BYTE storage[sizeof(Shader)]{};
   uint64_t outputs[std::size(tess_test::hulls)]{};
   auto check = [&](const tess_test::Blob &blob, UINT index, bool hull) {
      Signature sig(blob.code, blob.words);
      CHECK(sig.code && !sig.patch.empty() && table.pfnCalcPrivateTessellationShaderSize({&dev}, sig.code, &sig.tess) == sizeof(Shader));
      char file[64]; std::snprintf(file, sizeof(file), "tgd3d-tess-%s-%u.spv", hull ? "hs" : "ds", index);
      shaderOutput = file;
      D3D10DDI_HSHADER h{storage}; lastError = S_OK;
      (hull ? table.pfnCreateHullShader : table.pfnCreateDomainShader)({&dev}, sig.code, h, {}, &sig.tess);
      CHECK(SUCCEEDED(lastError));
      auto *sh = reinterpret_cast<Shader *>(storage);
      CHECK(sh->stage == (hull ? STAGE_HS : STAGE_DS) && sh->patchConstants.size() == sig.patch.size() && sh->tessIoMask);
      CHECK(sh->uavMask == (UINT64_C(1) << (hull ? 62 : 63)) && sh->samplerMask == (1u << 3) && sh->cbMask == (1u << 13));
      if (hull) {
         outputs[index] = sh->tessIoMask;
         CHECK(sh->inputControlPoints > 0 && sh->inputControlPoints <= 32);
      } else if (index == tess_test::Triangle) {
         CHECK(outputs[tess_test::Tri] != outputs[tess_test::Wide]);
         shaderOutput = "tgd3d-tess-ds-wide.spv";
         CHECK(shader_variant(sh, outputs[tess_test::Wide]));
         const UINT before = compiled;
         CHECK(shader_variant(sh, outputs[tess_test::Wide]) && compiled == before);
      }
      table.pfnDestroyShader({&dev}, h); retire(&dev, true);
   };
   for (UINT i = 0; i < std::size(tess_test::hulls); ++i) check(tess_test::hulls[i], i, true);
   for (UINT i = 0; i < std::size(tess_test::domains); ++i) check(tess_test::domains[i], i, false);
   shaderOutput = nullptr;
   std::puts("PASS: SM5 hull/domain DDI creation, patch constants, sparse producer linkage, SRV/CB/sampler and UAV slots (CPU control)");
}

static void compute_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.caps.compute = true;
   adapter.vk.shaderProgramInterning = true;
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *info,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      CHECK(info->bindingCount > 0 && info->bindingCount <= D3D_CB_SLOTS+D3D_SAMPLER_SLOTS+D3D_SRV_SLOTS+2*D3D_UAV_SLOTS);
      bool seen[D3D_CB_SLOTS+D3D_SAMPLER_SLOTS+D3D_SRV_SLOTS+2*D3D_UAV_SLOTS]{};
      for (UINT i=0;i<info->bindingCount;++i) {
         const auto &b=info->pBindings[i];
         CHECK(b.binding < std::size(seen) && !seen[b.binding] && b.descriptorCount == 1 &&
               b.stageFlags == VK_SHADER_STAGE_COMPUTE_BIT);
         seen[b.binding]=true;
      }
      *out=handle<VkDescriptorSetLayout>(0xc0); return VK_SUCCESS;
   };
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *info,
                                   const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
      CHECK(info->setLayoutCount == 1 && *info->pSetLayouts == handle<VkDescriptorSetLayout>(0xc0));
      *out=handle<VkPipelineLayout>(0xc1); return VK_SUCCESS;
   };
   dev.vk.CreateShadersEXT = [](VkDevice,UINT count,const VkShaderCreateInfoEXT *info,
                                const VkAllocationCallbacks *,VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1 && info->stage == VK_SHADER_STAGE_COMPUTE_BIT && !info->nextStage &&
            info->setLayoutCount == 1 && *info->pSetLayouts == handle<VkDescriptorSetLayout>(0xc0) &&
            info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && info->codeSize >= 20);
      ++shaderBackendCalls;
      FILE *file = fopen(shaderOutput,"wb"); CHECK(file);
      CHECK(fwrite(info->pCode,1,info->codeSize,file)==info->codeSize && !fclose(file));
      *out=handle<VkShaderEXT>(0xc2);return VK_SUCCESS;
   };
   dev.vk.DestroyDescriptorSetLayout=[](VkDevice,VkDescriptorSetLayout h,const VkAllocationCallbacks *) VKAPI_CALL{CHECK(h==handle<VkDescriptorSetLayout>(0xc0));};
   dev.vk.DestroyPipelineLayout=[](VkDevice,VkPipelineLayout h,const VkAllocationCallbacks *) VKAPI_CALL{CHECK(h==handle<VkPipelineLayout>(0xc1));};
   dev.vk.DestroyShaderEXT=[](VkDevice,VkShaderEXT h,const VkAllocationCallbacks *) VKAPI_CALL{CHECK(h==handle<VkShaderEXT>(0xc2));};
   D3D11_1DDI_DEVICEFUNCS t{};device_fill_table11(&t);
   struct Case { const char *source, *profile, *file; UINT bindings; };
   const Case cases[] = {
      {compute_produce, "cs_5_0", "tgd3d-cs-produce.spv", 11},
      {compute_consume, "cs_5_0", "tgd3d-cs-consume.spv", 6},
      {compute_downlevel, "cs_4_0", "tgd3d-cs40.spv", 4},
      {compute_downlevel, "cs_4_1", "tgd3d-cs41.spv", 4},
   };
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));
   CHECK(compile);
   for (const auto &item : cases) {
      ID3DBlob *blob = nullptr, *error = nullptr;
      HRESULT hr = compile(item.source, strlen(item.source), nullptr, nullptr, nullptr, "main",
                           item.profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &error);
      if (error) {
         std::fwrite(error->GetBufferPointer(), 1, error->GetBufferSize(), stderr);
         error->Release();
      }
      CHECK(SUCCEEDED(hr) && blob);
      dxbc_spv::dxbc::Container container(blob->GetBufferPointer(), blob->GetBufferSize());
      auto program = container.getCodeChunk();
      CHECK(program && program.getSize() >= 16);
      shaderOutput=item.file;
      alignas(Shader) BYTE storage[sizeof(Shader)], duplicate[sizeof(Shader)];
      D3D10DDI_HSHADER handle{storage};
      shaderBackendCalls = 0;
      t.pfnCreateComputeShader({&dev}, static_cast<const UINT *>(program.getData(8)), handle, {});
      t.pfnCreateComputeShader({&dev}, static_cast<const UINT *>(program.getData(8)), {duplicate}, {});
      blob->Release();
      auto *sh=reinterpret_cast<Shader *>(storage);
      CHECK(SUCCEEDED(lastError) && sh->stage==STAGE_CS && sh->variants.size()==1 &&
            sh->bindings.size()==item.bindings);
      auto *other = reinterpret_cast<Shader *>(duplicate);
      CHECK(other->variants.size() == 1 && sh->variants[0].program &&
            sh->variants[0].program == other->variants[0].program && shaderBackendCalls == 1);
      t.pfnCsSetShader({&dev},handle);
      CHECK(dev.stage[STAGE_CS].shader==sh && !dev.stage[STAGE_PS].shader);
      t.pfnDestroyShader({&dev},handle);
      CHECK(!dev.stage[STAGE_CS].shader);
      retire(&dev,true);
      CHECK(shader_variant(other, 0) == (VkShaderEXT)(uintptr_t)0xc2);
      t.pfnDestroyShader({&dev}, {duplicate});
      retire(&dev,true);
   }
   FreeLibrary(module);
   std::puts("PASS: four compute shader translations, typed register layouts, independent stage binding and retired shader/layout objects");
}

static void sampled_shader_contract(const char *source, const char *outputPath)
{
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));
   CHECK(compile);
   ID3DBlob *code = nullptr, *error = nullptr;
   HRESULT hr = compile(source, strlen(source), "tgd3d-control", nullptr, nullptr,
                        "main", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error);
   if (error) { std::fwrite(error->GetBufferPointer(), 1, error->GetBufferSize(), stderr); error->Release(); }
   CHECK(SUCCEEDED(hr) && code);
   shader_contract(static_cast<const BYTE *>(code->GetBufferPointer()), false, outputPath, true);
   code->Release(); FreeLibrary(module);
   std::puts("PASS: SM4 sampled image, sampler and constant buffer 13 reflection and SPIR-V");
}

static void msaa_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.shaderProgramInterning = adapter.vk.graphicsShaderShortcut = false;
   static UINT expected, calls;
   expected = 1; calls = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && info->stage == VK_SHADER_STAGE_FRAGMENT_BIT);
      const auto *p = static_cast<const UINT *>(info->pCode);
      const size_t words = info->codeSize / 4;
      float fp = float(expected); UINT bits;memcpy(&bits, &fp, sizeof(bits));
      bool constant = false;
      for (size_t i = 5; i < words;) {
         const UINT length = p[i] >> 16, op = p[i] & 0xffff;
         CHECK(length && i + length <= words);
         if (op == 43 && length == 4 && (p[i + 3] == expected || p[i + 3] == bits)) constant = true;
         // MSAA high key bits must not accidentally turn SV_Target1 into
         // dual-source Index1 at Location0.
         if (op == 71 && length == 4 && p[i + 2] == 32) CHECK(p[i + 3] != 1);
         i += length;
      }
      CHECK(constant);*out = handle<VkShaderEXT>(1200 + ++calls);return VK_SUCCESS;
   };
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));CHECK(compile);
   const char *source = "struct O{float4 a:SV_Target0;float4 b:SV_Target1;};"
      "O main(){O o;o.a=(float)GetRenderTargetSampleCount();o.b=float4(.2,.3,.6,.7);return o;}";
   ID3DBlob *code = nullptr, *errors = nullptr;
   HRESULT hr = compile(source, strlen(source), nullptr, nullptr, nullptr, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if(errors){std::fwrite(errors->GetBufferPointer(),1,errors->GetBufferSize(),stderr);errors->Release();}
   CHECK(SUCCEEDED(hr) && code);
   Signature sig(static_cast<const UINT *>(code->GetBufferPointer()), code->GetBufferSize()/4);
   D3D11_1DDI_DEVICEFUNCS t;device_fill_table11(&t);
   alignas(Shader) BYTE memory[sizeof(Shader)];t.pfnCreatePixelShader({&dev},sig.code,{memory},{},&sig.io);
   CHECK(!setErrorCalls && calls == 1);auto *shader = reinterpret_cast<Shader *>(memory);
   VkShaderEXT four = VK_NULL_HANDLE;
   for (UINT samples : {4u,8u,4u,1u}) {
      expected = samples;auto handle = shader_variant(shader, UINT64_C(1) * (samples-1) << 32);CHECK(handle);
      if(samples==4){if(four)CHECK(handle==four);else four=handle;}
   }
   CHECK(calls == 3 && shader->variants.size() == 3 && !setErrorCalls);
   expected = 4;
   CHECK(shader_variant(shader, (UINT64_C(3) << 32) | PS_FORCED_SINGLE_COVERAGE_BIT));
   CHECK(calls == 4 && shader->variants.size() == 4 && !setErrorCalls);
   t.pfnDestroyShader({&dev},{memory});retire(&dev,true);code->Release();FreeLibrary(module);
   std::puts("PASS: PS storage sample-count1/4/8 specialization, full high-bit variant reuse and independent MRT output decoration (CPU translation)");
}

/* Check the emitted shader's data flow, not just the presence of an opcode:
 * output color is either the raw input mask or (mask != 0 ? 1 : 0), while
 * output SV_Coverage remains the explicitly requested mask2 in both modes. */
static void check_coverage_spirv(const UINT *p, size_t words, bool single)
{
   CHECK(words >= 5 && p[0] == SpvMagicNumber && p[3] && p[3] < 65536);
   const UINT bound = p[3];
   std::vector<UINT> literal(bound), base(bound), storage(bound, UINT_MAX);
   std::vector<bool> constant(bound), maskBuiltin(bound), location0(bound);
   for (size_t i = 5; i < words;) {
      const UINT n = p[i] >> 16, op = p[i] & 0xffff; CHECK(n && i + n <= words);
      if (op == SpvOpConstant && n == 4) { constant[p[i+2]] = true; literal[p[i+2]] = p[i+3]; }
      if (op == SpvOpVariable && n >= 4) { base[p[i+2]] = p[i+2]; storage[p[i+2]] = p[i+3]; }
      if (op == SpvOpDecorate && n == 4) {
         if (p[i+2] == SpvDecorationBuiltIn && p[i+3] == SpvBuiltInSampleMask) maskBuiltin[p[i+1]] = true;
         if (p[i+2] == SpvDecorationLocation && p[i+3] == 0) location0[p[i+1]] = true;
      }
      i += n;
   }
   UINT input = 0, output = 0, target = 0;
   for (UINT i = 1; i < bound; ++i) {
      if (maskBuiltin[i] && storage[i] == SpvStorageClassInput) input = i;
      if (maskBuiltin[i] && storage[i] == SpvStorageClassOutput) output = i;
      if (location0[i] && storage[i] == SpvStorageClassOutput) target = i;
   }
   CHECK(input && output && target);
   std::vector<bool> raw(bound), nonzero(bound), normalized(bound);
   bool targetStored = false, maskStored = false;
   auto isConstant = [&](UINT id, UINT value) { return id < bound && constant[id] && literal[id] == value; };
   for (size_t i = 5; i < words;) {
      const UINT n = p[i] >> 16, op = p[i] & 0xffff;
      if ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) && n >= 5)
         base[p[i+2]] = base[p[i+3]];
      if (op == SpvOpLoad && n >= 4 && base[p[i+3]] == input) raw[p[i+2]] = true;
      if (op == SpvOpINotEqual && n == 5)
         nonzero[p[i+2]] = (raw[p[i+3]] && isConstant(p[i+4], 0)) ||
                           (raw[p[i+4]] && isConstant(p[i+3], 0));
      if (op == SpvOpSelect && n == 6)
         normalized[p[i+2]] = nonzero[p[i+3]] && isConstant(p[i+4], 1) && isConstant(p[i+5], 0);
      if ((op == SpvOpBitcast || op == SpvOpCopyObject || op == SpvOpCompositeConstruct) && n >= 4) {
         raw[p[i+2]] = raw[p[i+3]]; normalized[p[i+2]] = normalized[p[i+3]];
         if (op != SpvOpCompositeConstruct) {
            constant[p[i+2]] = constant[p[i+3]]; literal[p[i+2]] = literal[p[i+3]];
            base[p[i+2]] = base[p[i+3]];
         }
      }
      if (op == SpvOpStore && n >= 3) {
         if (base[p[i+1]] == output) { CHECK(isConstant(p[i+2], 2)); maskStored = true; }
         if (base[p[i+1]] == target) {
            CHECK(single ? normalized[p[i+2]] : raw[p[i+2]]); targetStored = true;
         }
      }
      i += n;
   }
   CHECK(targetStored && maskStored);
}

static void forced1_coverage_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.shaderProgramInterning = true; adapter.vk.graphicsShaderShortcut = false;
   static bool single;
   static UINT calls;
   single = false; calls = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && info->stage == VK_SHADER_STAGE_FRAGMENT_BIT && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT);
      check_coverage_spirv(static_cast<const UINT *>(info->pCode), info->codeSize / 4, single);
      *out = handle<VkShaderEXT>(1500 + ++calls); return VK_SUCCESS;
   };
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile"))); CHECK(compile);
   const char *source = "struct O{uint value:SV_Target0;uint mask:SV_Coverage;};"
      "O main(uint coverage:SV_Coverage){O o;o.value=coverage;o.mask=2;return o;}";
   ID3DBlob *code = nullptr, *errors = nullptr;
   HRESULT hr = compile(source, strlen(source), nullptr, nullptr, nullptr, "main", "ps_5_0",
                        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if (errors) { std::fwrite(errors->GetBufferPointer(), 1, errors->GetBufferSize(), stderr); errors->Release(); }
   CHECK(SUCCEEDED(hr) && code);
   Signature sig(static_cast<const UINT *>(code->GetBufferPointer()), code->GetBufferSize() / 4);
   D3D11_1DDI_DEVICEFUNCS t; device_fill_table11(&t);
   alignas(Shader) BYTE a[sizeof(Shader)], b[sizeof(Shader)];
   t.pfnCreatePixelShader({&dev}, sig.code, {a}, {}, &sig.io);
   t.pfnCreatePixelShader({&dev}, sig.code, {b}, {}, &sig.io);
   CHECK(!setErrorCalls && calls == 1);
   auto *first = reinterpret_cast<Shader *>(a), *second = reinterpret_cast<Shader *>(b);
   const uint64_t ordinaryKey = (UINT64_C(3) << 32) | 1;
   VkShaderEXT ordinary = shader_variant(first, ordinaryKey); CHECK(ordinary && calls == 2);
   CHECK(shader_variant(second, ordinaryKey) == ordinary && calls == 2);
   single = true;
   VkShaderEXT forced = shader_variant(first, ordinaryKey | PS_FORCED_SINGLE_COVERAGE_BIT);
   CHECK(forced && forced != ordinary && calls == 3);
   CHECK(shader_variant(second, ordinaryKey | PS_FORCED_SINGLE_COVERAGE_BIT) == forced && calls == 3);
   CHECK(shader_variant(first, ordinaryKey) == ordinary && calls == 3);
   t.pfnDestroyShader({&dev}, {a}); t.pfnDestroyShader({&dev}, {b}); retire(&dev, true);
   code->Release(); FreeLibrary(module);
   CHECK(!setErrorCalls);
   std::puts("PASS: Forced1 input coverage nonzero normalization/helper zero, unchanged output mask2, distinct full-key programs and duplicate reuse (CPU translation)");
}

static void presentation_rotation_contract()
{
#ifdef TGD3D_RED_PRIMARY_CONTROL
   Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
   static unsigned clears, redViews;
   clears = redViews = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *) {
      CHECK(false); return VK_ERROR_UNKNOWN;
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT, UINT, UINT, UINT) { CHECK(false); };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT, const VkWriteDescriptorSet *,
                                    UINT, const VkCopyDescriptorSet *) { CHECK(false); };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                               const VkAllocationCallbacks *, VkImageView *view) {
      CHECK(info->image == handle<VkImage>(0x200) && info->format == VK_FORMAT_B8G8R8A8_UNORM);
      CHECK(!info->subresourceRange.baseMipLevel && !info->subresourceRange.baseArrayLayer &&
            info->subresourceRange.levelCount == 1 && info->subresourceRange.layerCount == 1);
      ++redViews; *view = handle<VkImageView>(0x400); return VK_SUCCESS;
   };
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) {
      CHECK(info->colorAttachmentCount == 1 && info->layerCount == 1);
      CHECK(!info->renderArea.offset.x && !info->renderArea.offset.y &&
            info->renderArea.extent.width == 720 && info->renderArea.extent.height == 1280);
      const auto &a = info->pColorAttachments[0];
      CHECK(a.imageLayout == VK_IMAGE_LAYOUT_GENERAL && a.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR &&
            a.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
      CHECK(a.clearValue.color.float32[0] == 1 && a.clearValue.color.float32[1] == 0 &&
            a.clearValue.color.float32[2] == 0 && a.clearValue.color.float32[3] == 1);
      ++clears;
   };
   Resource src, dst;
   src.dev = dst.dev = &dev; src.kind = dst.kind = ResKind::Image;
   src.bind = dst.bind = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
   src.format = dst.format = DXGI_FORMAT_B8G8R8A8_UNORM;
   src.width = dst.height = 1280; src.height = dst.width = 720;
   src.storage.image = handle<VkImage>(0x100); dst.storage.image = handle<VkImage>(0x200);
   src.aspects = dst.aspects = src.storage.aspects = dst.storage.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   DXGI1_1_DDI_BASE_FUNCTIONS table = {}; dxgi_fill_table(&table, true);
   DXGI_DDI_ARG_BLT args = {};
   args.hDevice = (DXGI_DDI_HDEVICE)&dev; args.hSrcResource = (DXGI_DDI_HRESOURCE)&src;
   args.hDstResource = (DXGI_DDI_HRESOURCE)&dst; args.DstRight = 720; args.DstBottom = 1280;
   for (UINT angle : {1u, 2u, 3u}) {
      args.Rotate = (DXGI_DDI_MODE_ROTATION)(DXGI_DDI_MODE_ROTATION_IDENTITY + angle);
      CHECK(table.pfnBlt(&args) == S_OK && clears == angle);
   }
   CHECK(redViews == 1 && !src.storage.lastUse && dst.storage.lastUse == dev.recordingSeq());
   CHECK(!cpuWaits && !cpuSignals && !submissions && !descriptorSets);
   DXGI_DDI_ARG_SETDISPLAYMODE mode = {};
   mode.hDevice = args.hDevice; mode.hResource = args.hDstResource;
   /* No runtime owner in this fixture: only the final callback rejects it.
    * The clear must still be submitted and actually waited before that call. */
   CHECK(table.pfnSetDisplayMode(&mode) == DXGI_ERROR_UNSUPPORTED);
   CHECK(clears == 4 && submissions == 1 && cpuWaits == 1 && completedValue == 1 && !cpuSignals);
   dst.width = 1280;
   CHECK(red_primary_clear(&dev, &dst, 0) == DXGI_ERROR_UNSUPPORTED && clears == 4);
   dst.width = 720;
   CHECK(red_primary_clear(&dev, &dst, 1) == DXGI_ERROR_UNSUPPORTED && clears == 4);
   dev.lost = D3DDDIERR_DEVICEREMOVED;
   CHECK(red_primary_clear(&dev, &dst, 0) == dev.lost && clears == 4);
   storage_destroy(&dev, dst.storage, true); cmd_destroy(&dev);
   std::puts("PASS: diagnostic portrait red clear, no rotation shader/source sampling/draw, real wait before modeset (CPU control; not display acceptance)");
#else
   Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
   for (UINT i = 0; i < SET_COUNT; ++i) dev.setLayouts[i] = handle<VkDescriptorSetLayout>(0x10+i);
   dev.pipelineLayout = handle<VkPipelineLayout>(0x20);
   dev.defaultSampler = handle<VkSampler>(0x30);
   static struct {
      UINT shaderCalls, viewCalls, draws, angle, width, height, layoutCalls, copies;
      float uv[4]; bool scaled;
   } observed;
   observed = {};
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *info,
                                    const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
      CHECK(info->setLayoutCount == SET_COUNT && info->pushConstantRangeCount == 1 &&
            info->pPushConstantRanges[0].stageFlags == VK_SHADER_STAGE_VERTEX_BIT &&
            !info->pPushConstantRanges[0].offset && info->pPushConstantRanges[0].size == 16);
      ++observed.layoutCalls; *out = handle<VkPipelineLayout>(0x21); return VK_SUCCESS;
   };
   dev.vk.CmdPushConstants = [](VkCommandBuffer, VkPipelineLayout layout,
                                 VkShaderStageFlags stages, UINT offset, UINT size, const void *data) VKAPI_CALL {
      CHECK(layout == handle<VkPipelineLayout>(0x21) && stages == VK_SHADER_STAGE_VERTEX_BIT &&
            !offset && size == sizeof(observed.uv));
      std::memcpy(observed.uv, data, size);
   };
   dev.vk.CreateShadersEXT = [](VkDevice, UINT count, const VkShaderCreateInfoEXT *info,
                              const VkAllocationCallbacks *, VkShaderEXT *shader) VKAPI_CALL {
      CHECK(count == 1 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT &&
            info->setLayoutCount == SET_COUNT && info->codeSize > 20);
      CHECK(info->pushConstantRangeCount == 1 && info->pPushConstantRanges[0].size == 16 &&
            info->pPushConstantRanges[0].stageFlags == VK_SHADER_STAGE_VERTEX_BIT);
      ++observed.shaderCalls;
      if (info->stage == VK_SHADER_STAGE_VERTEX_BIT) {
         const auto *c = info->pSpecializationInfo;
         CHECK(c && c->mapEntryCount == 1 && c->dataSize == sizeof(UINT));
         CHECK(c->pMapEntries[0].constantID == 0 && !c->pMapEntries[0].offset);
         const UINT angle = *static_cast<const UINT *>(c->pData);
         CHECK(angle >= 1 && angle <= 3);
         *shader = handle<VkShaderEXT>(0x1000+angle);
      } else {
         CHECK(info->stage == VK_SHADER_STAGE_FRAGMENT_BIT);
         *shader = handle<VkShaderEXT>(0x2000);
      }
      return VK_SUCCESS;
   };
   dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *info,
                             const VkAllocationCallbacks *, VkSampler *sampler) VKAPI_CALL {
      CHECK(info->minFilter == VK_FILTER_NEAREST && info->magFilter == VK_FILTER_NEAREST);
      *sampler = handle<VkSampler>(0x31); return VK_SUCCESS;
   };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                               const VkAllocationCallbacks *, VkImageView *view) VKAPI_CALL {
      ++observed.viewCalls;
      CHECK(info->viewType == VK_IMAGE_VIEW_TYPE_2D && info->subresourceRange.layerCount == 1);
      if (info->image == handle<VkImage>(0x100)) {
         CHECK(info->format == VK_FORMAT_B8G8R8A8_UNORM && info->components.a == VK_COMPONENT_SWIZZLE_ONE);
         CHECK(info->subresourceRange.baseMipLevel == 1 && info->subresourceRange.baseArrayLayer == 1);
      } else {
         CHECK(info->image == handle<VkImage>(0x200) && info->format == VK_FORMAT_R8G8B8A8_UNORM);
         CHECK(!info->subresourceRange.baseMipLevel && !info->subresourceRange.baseArrayLayer);
      }
      *view = handle<VkImageView>(0x400+observed.viewCalls); return VK_SUCCESS;
   };
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                    const VkAllocationCallbacks *, VkDescriptorPool *pool) VKAPI_CALL {
      *pool = handle<VkDescriptorPool>(0x500); return VK_SUCCESS;
   };
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *set) VKAPI_CALL {
      *set = handle<VkDescriptorSet>(0x600); return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT count, const VkWriteDescriptorSet *write,
                                   UINT, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 2 && write[0].dstBinding == 288 && write[1].dstBinding == 304);
      CHECK(write[0].pImageInfo->sampler == handle<VkSampler>(observed.scaled ? 0x30 : 0x31));
      CHECK(write[1].pImageInfo->imageLayout == VK_IMAGE_LAYOUT_GENERAL);
   };
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(info->colorAttachmentCount == 1 && info->layerCount == 1);
      CHECK(info->renderArea.offset.x == 7 && info->renderArea.offset.y == 11);
      CHECK(info->renderArea.extent.width == observed.width && info->renderArea.extent.height == observed.height);
      CHECK(info->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
            info->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
   };
   dev.vk.CmdBindShadersEXT = [](VkCommandBuffer, UINT count, const VkShaderStageFlagBits *stages,
                                 const VkShaderEXT *shaders) VKAPI_CALL {
      CHECK(count == 3 && stages[0] == VK_SHADER_STAGE_VERTEX_BIT &&
            stages[1] == VK_SHADER_STAGE_FRAGMENT_BIT && stages[2] == VK_SHADER_STAGE_GEOMETRY_BIT);
      CHECK(shaders[0] == handle<VkShaderEXT>(0x1000+observed.angle) &&
            shaders[1] == handle<VkShaderEXT>(0x2000) && !shaders[2]);
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT vertices, UINT instances, UINT first, UINT base) VKAPI_CALL {
      CHECK(vertices == 3 && instances == 1 && !first && !base); ++observed.draws;
   };
   Resource src, dst;
   src.dev = dst.dev = &dev; src.kind = dst.kind = ResKind::Image;
   src.bind = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
   dst.bind = D3D10_DDI_BIND_RENDER_TARGET;
   src.format = DXGI_FORMAT_B8G8R8X8_UNORM; dst.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   src.vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
   dst.vkFormat = VK_FORMAT_R8G8B8A8_SRGB;
   adapter.vk.vk.GetPhysicalDeviceFormatProperties =
      [](VkPhysicalDevice, VkFormat, VkFormatProperties *p) VKAPI_CALL {
         *p = {};
         p->optimalTilingFeatures = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
      };
   src.width = 34; src.height = 18; src.mips = src.arraySize = 2;
   dst.width = dst.height = 64;
   src.storage.image = handle<VkImage>(0x100); dst.storage.image = handle<VkImage>(0x200);
   src.storage.memory = handle<VkDeviceMemory>(0x700); dst.storage.memory = handle<VkDeviceMemory>(0x800);
   src.aspects = dst.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   DXGI1_1_DDI_BASE_FUNCTIONS table = {}; dxgi_fill_table(&table, true);
   DXGI_DDI_ARG_BLT args = {};
   args.hDevice = (DXGI_DDI_HDEVICE)&dev; args.hSrcResource = (DXGI_DDI_HRESOURCE)&src;
   args.hDstResource = (DXGI_DDI_HRESOURCE)&dst; args.SrcSubresource = 3;
   args.DstLeft = 7; args.DstTop = 11;
   for (UINT angle : {1u, 2u, 3u, 1u}) {
      observed.angle = angle; observed.scaled = false;
      observed.width = angle & 1 ? 9 : 17; observed.height = angle & 1 ? 17 : 9;
      args.DstRight = 7+observed.width; args.DstBottom = 11+observed.height;
      args.Rotate = (DXGI_DDI_MODE_ROTATION)(DXGI_DDI_MODE_ROTATION_IDENTITY+angle);
      CHECK(table.pfnBlt(&args) == S_OK && dev.dirty == DIRTY_ALL && !dev.rendering);
      CHECK(src.storage.lastUse == dev.recordingSeq() && dst.storage.lastUse == dev.recordingSeq());
      CHECK(observed.uv[0] == 0 && observed.uv[1] == 0 && observed.uv[2] == 1 && observed.uv[3] == 1);
   }
   CHECK(observed.shaderCalls == 4 && observed.viewCalls == 2 && observed.draws == 4);
   observed.angle = 1; observed.scaled = true; observed.width = 13; observed.height = 7;
   args.DstRight = 20; args.DstBottom = 18;
   CHECK(table.pfnBlt(&args) == S_OK && observed.draws == 5);
   args.Rotate = (DXGI_DDI_MODE_ROTATION)99;
   CHECK(table.pfnBlt(&args) == E_INVALIDARG && observed.draws == 5);
   DXGI1_3_DDI_BASE_FUNCTIONS modern = {}; dxgi_fill_presentation13(&modern);
   DXGI_DDI_ARG_BLT1 sub = {};
   sub.hDevice = args.hDevice; sub.hSrcResource = args.hSrcResource; sub.hDstResource = args.hDstResource;
   sub.SrcSubresource = 3; sub.SrcLeft = 3; sub.SrcTop = 1; sub.SrcRight = 15; sub.SrcBottom = 7;
   sub.DstLeft = 7; sub.DstTop = 11;
   for (UINT angle : {1u, 2u, 3u}) {
      observed.angle = angle; observed.scaled = false;
      observed.width = angle & 1 ? 6 : 12; observed.height = angle & 1 ? 12 : 6;
      sub.DstRight = sub.DstLeft + observed.width; sub.DstBottom = sub.DstTop + observed.height;
      sub.Rotate = (DXGI_DDI_MODE_ROTATION)(DXGI_DDI_MODE_ROTATION_IDENTITY + angle);
      CHECK(modern.pfnBlt1(&sub) == S_OK);
      CHECK(observed.uv[0] == 3.0f / 17 && observed.uv[1] == 1.0f / 9 &&
            observed.uv[2] == 12.0f / 17 && observed.uv[3] == 6.0f / 9);
   }
   CHECK(observed.draws == 8 && observed.shaderCalls == 4 && observed.layoutCalls == 1);
   dev.vk.CmdBlitImage = [](VkCommandBuffer, VkImage src, VkImageLayout sl, VkImage dst,
                            VkImageLayout dl, UINT count, const VkImageBlit *blit, VkFilter filter) VKAPI_CALL {
      CHECK(src == handle<VkImage>(0x100) && dst == handle<VkImage>(0x200) &&
            sl == VK_IMAGE_LAYOUT_GENERAL && dl == VK_IMAGE_LAYOUT_GENERAL && count == 1);
      CHECK(blit->srcSubresource.mipLevel == 1 && blit->srcSubresource.baseArrayLayer == 1);
      CHECK(blit->srcOffsets[0].x == 3 && blit->srcOffsets[0].y == 1 &&
            blit->srcOffsets[1].x == 15 && blit->srcOffsets[1].y == 7);
      CHECK(blit->dstOffsets[0].x == 7 && blit->dstOffsets[0].y == 11 &&
            blit->dstOffsets[1].x == 19 && blit->dstOffsets[1].y == 17 && filter == VK_FILTER_NEAREST);
      ++observed.copies;
   };
   sub.Rotate = DXGI_DDI_MODE_ROTATION_IDENTITY; sub.DstRight = 19; sub.DstBottom = 17;
   CHECK(modern.pfnBlt1(&sub) == S_OK && observed.copies == 1);
   const unsigned beforeInvalid = barriers;
   sub.SrcRight = 18; CHECK(modern.pfnBlt1(&sub) == E_INVALIDARG);
   sub.SrcRight = UINT_MAX; CHECK(modern.pfnBlt1(&sub) == E_INVALIDARG);
   sub.SrcRight = sub.SrcLeft; CHECK(modern.pfnBlt1(&sub) == E_INVALIDARG);
   CHECK(barriers == beforeInvalid && observed.draws == 8 && observed.copies == 1);
   CHECK(!cpuWaits && !cpuSignals && !submissions); // copy only records GPU work
   storage_destroy(&dev, src.storage, false); storage_destroy(&dev, dst.storage, false);
   CHECK(!viewsDestroyed);
   retire(&dev); CHECK(!viewsDestroyed); // unfinished draw keeps its views/backing
   completedValue = dev.recordingSeq(); retire(&dev);
   CHECK(viewsDestroyed == 2);
   blit_destroy(&dev); cmd_destroy(&dev);

   reset(); reset_device(dev, &adapter);
   dev.vk.CreateShadersEXT = [](VkDevice, UINT, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *) VKAPI_CALL { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
   src.dev = dst.dev = &dev; src.storage.image = handle<VkImage>(1); dst.storage.image = handle<VkImage>(2);
   args.Rotate = DXGI_DDI_MODE_ROTATION_ROTATE90;
   CHECK(table.pfnBlt(&args) == E_OUTOFMEMORY && setErrorCalls == 1 && !dev.cmdHasWork);
   std::puts("PASS: GPU rotated-Blt command/state, nonzero rectangle, subresources, sRGB/XRGB views, caching, OOM and in-flight retirement (CPU control; no pixels rendered)");
#endif
}

void runtime_contracts();
void runtime_queue_contracts();
void resource_creation_contracts();
void shader_cache_contracts(bool child);
void shader_program_contracts();

/* Reproduce compiler issues with real application shaders without executing
 * them or installing a driver. This D3D10 control accepts standalone SM4.0
 * VS/PS containers with the corresponding D3D10 signature chunks. */
static void export_dxbc(const char *inputPath, const char *outputPath)
{
   FILE *file = std::fopen(inputPath, "rb"); CHECK(file);
   CHECK(!std::fseek(file, 0, SEEK_END));
   const long size = std::ftell(file); CHECK(size >= 32);
   std::rewind(file);
   std::vector<BYTE> bytes((size_t)size);
   CHECK(std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size());
   CHECK(!std::fclose(file));
   const BYTE *data = bytes.data();
   CHECK(!std::memcmp(data, "DXBC", 4) && read32(data + 20) == 1);
   CHECK(read32(data + 24) == bytes.size());
   const UINT chunks = read32(data + 28);
   CHECK(chunks && chunks <= (bytes.size() - 32) / 4);
   unsigned programs = 0, inputs = 0, outputs = 0;
   UINT stage = ~0u;
   for (UINT i = 0; i < chunks; ++i) {
      const UINT offset = read32(data + 32 + 4 * i);
      CHECK(offset >= 32 + 4 * chunks && offset <= bytes.size() - 8);
      const BYTE *chunk = data + offset;
      const UINT length = read32(chunk + 4);
      CHECK(length <= bytes.size() - offset - 8);
      if (!std::memcmp(chunk, "SHDR", 4) || !std::memcmp(chunk, "SHEX", 4)) {
         CHECK(length >= 8 && !(length & 3) && read32(chunk + 12) == length / 4);
         const UINT version = read32(chunk + 8);
         CHECK((version & 0xffff) == 0x40 && (version >> 16) <= 1);
         stage = version >> 16;
         ++programs;
      } else if (!std::memcmp(chunk, "ISGN", 4) || !std::memcmp(chunk, "OSGN", 4)) {
         CHECK(length >= 8 && read32(chunk + 8) <= (length - 8) / 24);
         (chunk[0] == 'I' ? inputs : outputs)++;
      }
   }
   CHECK(programs == 1 && inputs == 1 && outputs == 1);
   shader_contract(data, stage == 1, outputPath, false, true);
}

void ddi11_contracts();
void device_contracts();
void legacy9_blend_contracts();
void legacy9_blend_ddi_contracts();
void legacy9_shader_contracts();
void legacy9_shader_ddi_contracts();
void overlap_contracts();
void offer_contracts();
void video_contracts();
void frame_pacing_contracts();

int main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "--legacy9-integration-only")) {
      legacy9_shader_ddi_contracts();
      runtime_contracts();
      return 0;
   }
   if (argc == 2 && !strcmp(argv[1], "--legacy9-shader-only")) {
      legacy9_shader_contracts();
      legacy9_shader_ddi_contracts();
      return 0;
   }
   device_contracts();
   video_contracts();
   clear_view_dimensions_contract();
   legacy_depth_rect_clear_contract();
   if (argc == 4 && !strcmp(argv[1], "--export-dxbc")) {
      export_dxbc(argv[2], argv[3]);
      return 0;
   }
   if (argc == 2 && !strcmp(argv[1], "--shader-cache-child")) {
      shader_cache_contracts(true);
      return 0;
   }
   legacy9_blend_contracts();
   legacy9_blend_ddi_contracts();
   legacy9_shader_contracts();
   legacy9_shader_ddi_contracts();
   frame_pacing_contracts();
   submission_record_contract();
   recycle_failure_contract();
   residency_scan_contract();
   ambiguous_submit_idle_contract();
   final_quiesce_contract();
   recording_and_frame_boundaries();
   submission_contract(); nonblocking_map(); incomplete_fence_keeps_resources();
   amortized_processing_contract();
   retirement_oom_contract();
   completion_failure_propagates(); removed_fence_never_completes(); displayable_write_batches();
   shared_ownership_contract();
   ddi11_contracts();
   overlap_contracts();
   clear_view_contract();
   device_error_contract();
   rotated_views(); graphics_storage_layout(); state_rebind_contract(); descriptor_contract(); descriptor_scratch_contract(); draw_error_contract(); empty_box_contract();
   packed_raster_contract(); immutable_raster_contract(); immutable_depth_contract(); immutable_blend_contract(); packed_additional_contract(); indirect_draw_contract(); readonly_depth_contract(); readonly_depth_contract(true);
   color_tir_contract();
   independent_blend_contract();
   msaa_draw_resolve_contract();
   msaa_resolve_write_batches();
   msaa_srv_binding_contract();
   msaa_shader_contract();
   forced1_coverage_shader_contract();
   query_contract();
   query_failure_contract();
   stream_output_contract();
   so_producer_contract();
   compute_shader_contract();
   tess_shader_contract();
   shader_contract(g_VS, true, "tgd3d-vs.spv"); shader_contract(g_PS, false, "tgd3d-ps.spv");
   sampled_shader_contract(
      "Texture2D<float4> tex:register(t0); SamplerState samp:register(s0);"
      "cbuffer C:register(b13){float4 color;}"
      "float4 main(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target {"
      "return tex.Sample(samp,uv)*color;}", "tgd3d-sample.spv");
   /* Exercise uniform-controlled loop bounds and dynamic constant-buffer
    * indexing in a sampled pixel shader. A simple triangle omits both. */
   sampled_shader_contract(
      "Texture2D<float4> tex:register(t0); SamplerState samp:register(s0);"
      "cbuffer C:register(b13){uint taps; float threshold; float2 step; float4 weights[16];}"
      "float4 main(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target {"
      "float4 sum=0; [loop] for(uint i=0;i<min(taps,16u);++i)"
      "sum+=tex.SampleLevel(samp,uv+step*i,0)*weights[i];"
      "clip(sum.a-threshold); return sum;}", "tgd3d-loop.spv");
   presentation_rotation_contract();
   runtime_contracts();
   runtime_queue_contracts();
   resource_creation_contracts();
   offer_contracts();
   shader_cache_contracts(false);
   shader_program_contracts();
   std::puts("CPU controls passed; no GPU execution, WDDM runtime or physical display tested.");
}
