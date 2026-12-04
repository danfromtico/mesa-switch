/* SPDX-License-Identifier: MIT
 * Exercise the production device constructor/destructor and negotiated tables.
 * Vulkan/runtime substitutes only: no physical device or display is opened.
 */
#include "tgd3d.h"
#include "tgd3d_legacy9.h"
#include <ddraw.h>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <type_traits>
#include <cstddef>

using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
namespace {
template<typename T> T H(uintptr_t v) { return (T)v; }
template<typename T> struct Stub;
template<typename R, typename... A> struct Stub<R(VKAPI_PTR *)(A...)> {
   static R VKAPI_CALL call(A...) { if constexpr (!std::is_void_v<R>) return R{}; }
};
static struct {
   UINT failure, coreCreates, ktCreates, contexts, queues, devices, objects, errors;
   UINT deadContexts, deadQueues, deadDevices, deadObjects;
   bool modern, maintenance5Requested;
   bool nonSeamlessQueried, nonSeamlessRequested, nonSeamlessEnabled;
   UINT64 paging;
} s;
static VkDeviceApi api;

static void init(Adapter *adapter, D3DDDI_DEVICECALLBACKS *kt,
                  D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS *core)
{
   adapter->vk.caps.cbSlots = D3D_CB_SLOTS;
   adapter->vk.vk.GetPhysicalDeviceFeatures2 = [](VkPhysicalDevice, VkPhysicalDeviceFeatures2 *info) VKAPI_CALL {
      s.nonSeamlessQueried = false;
      for (auto *p = static_cast<VkBaseOutStructure *>(info->pNext); p; p = p->pNext) {
         if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT) {
            reinterpret_cast<VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT *>(p)->nonSeamlessCubeMap = VK_TRUE;
            s.nonSeamlessQueried = true;
         }
      }
   };
   adapter->vk.vk.CreateDevice = [](VkPhysicalDevice, const VkDeviceCreateInfo *info,
                                   const VkAllocationCallbacks *, VkDevice *out) VKAPI_CALL {
      if (s.failure == 5) return VK_ERROR_OUT_OF_HOST_MEMORY;
      s.maintenance5Requested = false;
      s.nonSeamlessRequested = s.nonSeamlessEnabled = false;
      for (uint32_t i = 0; info && i < info->enabledExtensionCount; ++i) {
         if (info->ppEnabledExtensionNames[i] &&
             !std::strcmp(info->ppEnabledExtensionNames[i], VK_KHR_MAINTENANCE_5_EXTENSION_NAME))
            s.maintenance5Requested = true;
         if (info->ppEnabledExtensionNames[i] &&
             !std::strcmp(info->ppEnabledExtensionNames[i], VK_EXT_NON_SEAMLESS_CUBE_MAP_EXTENSION_NAME))
            s.nonSeamlessRequested = true;
      }
      for (auto *p = static_cast<const VkBaseInStructure *>(info->pNext); p; p = p->pNext) {
         if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT)
            s.nonSeamlessEnabled = reinterpret_cast<const VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT *>(p)->nonSeamlessCubeMap;
      }
      *out = H<VkDevice>(0x100); ++s.devices; return VK_SUCCESS;
   };
   adapter->vk.vk.GetDeviceProcAddr = [](VkDevice, const char *name) VKAPI_CALL -> PFN_vkVoidFunction {
#define X(n) if (!std::strcmp(name, "vk" #n)) return reinterpret_cast<PFN_vkVoidFunction>(api.n);
      TGD3D_VK_DEVICE_FUNCS(X)
      TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
      return nullptr;
   };
#define X(n) api.n = Stub<PFN_vk##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   api.DestroyDevice = [](VkDevice d, const VkAllocationCallbacks *) VKAPI_CALL {
      CHECK(d == H<VkDevice>(0x100)); ++s.deadDevices;
   };
   api.GetDeviceQueue = [](VkDevice, UINT, UINT, VkQueue *out) VKAPI_CALL { *out = H<VkQueue>(0x200); };
   api.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *out) VKAPI_CALL {
      if (s.failure == 6) return VK_ERROR_OUT_OF_HOST_MEMORY;
      *out = H<VkSemaphore>(++s.objects); return VK_SUCCESS;
   };
   api.CreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *out) VKAPI_CALL {
      if (s.failure == 7) return VK_ERROR_OUT_OF_HOST_MEMORY;
      *out = H<VkCommandPool>(++s.objects); return VK_SUCCESS;
   };
   api.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      if (s.failure == 8 && s.objects == 3) return VK_ERROR_OUT_OF_HOST_MEMORY;
      *out = H<VkDescriptorSetLayout>(++s.objects); return VK_SUCCESS;
   };
   api.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
      *out = H<VkPipelineLayout>(++s.objects); return VK_SUCCESS;
   };
   api.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
      *out = H<VkSampler>(++s.objects); return VK_SUCCESS;
   };
#define DESTROY(n, type) api.n = [](VkDevice, type object, const VkAllocationCallbacks *) VKAPI_CALL { if (object) ++s.deadObjects; }
   DESTROY(DestroySemaphore, VkSemaphore);
   DESTROY(DestroyCommandPool, VkCommandPool);
   DESTROY(DestroyDescriptorSetLayout, VkDescriptorSetLayout);
   DESTROY(DestroyPipelineLayout, VkPipelineLayout);
   DESTROY(DestroySampler, VkSampler);
#undef DESTROY
   api.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, UINT64 *out) VKAPI_CALL { *out = 0; return VK_SUCCESS; };
   core->pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { ++s.errors; };
   core->pfnCreateContextVirtualCb = [](D3D10DDI_HRTCORELAYER h,
                                       D3DWDDM2_0DDICB_CREATECONTEXTVIRTUAL *c) APIENTRY -> HRESULT {
      CHECK(s.modern && h.handle == H<HANDLE>(0x300) && !c->NodeOrdinal && c->EngineAffinity == 1);
      CHECK(c->ContextTypeFlags == (D3DWDDM2_0DDI_CONTEXTTYPE_3D | D3DWDDM2_0DDI_CONTEXTTYPE_COPY));
      CHECK(!c->Flags.Value && !c->PrivateDriverDataSize && !c->pPrivateDriverData);
      ++s.coreCreates;
      if (s.failure == 1) return E_OUTOFMEMORY;
      if (s.failure != 2) { c->hContext = H<HANDLE>(0x400); ++s.contexts; }
      return S_OK;
   };
   kt->pfnCreateContextVirtualCb = [](HANDLE h, D3DDDICB_CREATECONTEXTVIRTUAL *c) APIENTRY -> HRESULT {
      CHECK(!s.modern && h == H<HANDLE>(0x500));
      c->hContext = H<HANDLE>(0x400); ++s.ktCreates; ++s.contexts; return S_OK;
   };
   kt->pfnDestroyContextCb = [](HANDLE h, const D3DDDICB_DESTROYCONTEXT *c) APIENTRY -> HRESULT {
      CHECK(h == H<HANDLE>(0x500) && c->hContext == H<HANDLE>(0x400)); ++s.deadContexts; return S_OK;
   };
   kt->pfnCreatePagingQueueCb = [](HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *q) APIENTRY -> HRESULT {
      CHECK(h == H<HANDLE>(0x500) && q->Priority == D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL);
      if (s.failure == 3) return E_OUTOFMEMORY;
      q->hPagingQueue = 0x600; ++s.queues;
      if (s.failure != 4) q->hSyncObject = 0x601;
      q->FenceValueCPUVirtualAddress = &s.paging; return S_OK;
   };
   kt->pfnDestroyPagingQueueCb = [](HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *q) APIENTRY -> HRESULT {
      CHECK(h == H<HANDLE>(0x500) && q->hPagingQueue == 0x600); ++s.deadQueues; return S_OK;
   };
   kt->pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnEvictCb = [](HANDLE, D3DDDICB_EVICT *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnMapGpuVirtualAddressCb = [](HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnFreeGpuVirtualAddressCb = [](HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnLock2Cb = [](HANDLE, D3DDDICB_LOCK2 *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   kt->pfnUnlock2Cb = [](HANDLE, const D3DDDICB_UNLOCK2 *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
}
}

static void legacy9_bgra_blt_contract()
{
   using namespace legacy9;
   Device graphics{};
   Adapter adapter{};
   graphics.adapter = &adapter;
   graphics.caps = &adapter.vk.caps;
   adapter.vk.caps.maxImageDimension2D = 4096;
   adapter.vk.caps.sampleLocations = true;
   graphics.vk = api; // Explicit Vulkan substitutes initialized by init().
   graphics.cmd = H<VkCommandBuffer>(1);
   graphics.framePools.push_back(H<VkDescriptorPool>(2));
   LegacyDevice device{};
   device.slot.state = &graphics;
   D3DDDI_DEVICEFUNCS table{};
   install_resource_functions(&table);
   static struct {
      UINT draws, views, mask, sampleResets, barriers;
      Device *dev;
      ImageStorage *announceWrite;
      bool reverse;
      RECT source, target;
   } seen;
   seen = {};
   seen.dev = &graphics;
   graphics.barrierDedup = true;
   graphics.vk.CmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo *dep) VKAPI_CALL {
      seen.barriers += dep->memoryBarrierCount;
   };
   device.graphics.pfnCreateResource = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERESOURCE *desc,
         D3D10DDI_HRESOURCE out, D3D10DDI_HRTRESOURCE runtime) APIENTRY {
      const bool xrgb = desc->Format == DXGI_FORMAT_B8G8R8X8_UNORM;
      const bool texture = desc->Format == DXGI_FORMAT_B8G8R8X8_TYPELESS;
      const UINT bind = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
      CHECK(xrgb || texture || desc->Format == DXGI_FORMAT_B8G8R8A8_UNORM);
      CHECK(bool(runtime.handle) == !texture && desc->Usage == D3D10_DDI_USAGE_DEFAULT && desc->SampleDesc.Count == 1);
      if (texture) {
         CHECK(desc->BindFlags == (D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE) && !desc->MiscFlags);
      } else {
         CHECK(desc->BindFlags == (xrgb ? bind : bind | D3D10_DDI_BIND_SHADER_RESOURCE));
         CHECK(desc->MiscFlags == (xrgb ? D3D10_DDI_RESOURCE_MISC_SHARED : D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE));
      }
      auto *r = new(out.pDrvPrivate) Resource{};
      r->dev = D(h); r->kind = ResKind::Image; r->bind = desc->BindFlags; r->format = desc->Format;
      r->imageType = VK_IMAGE_TYPE_2D;
      r->mips = r->arraySize = r->depth = 1;
      r->samples = VK_SAMPLE_COUNT_1_BIT;
      r->vkFormat = format_info(r->format)->vk;
      r->width = desc->pMipInfoList->TexelWidth; r->height = desc->pMipInfoList->TexelHeight;
      r->storage.image = H<VkImage>(texture ? 11 : xrgb ? 10 : 20);
      r->storage.aspects = r->aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      r->storage.writtenAllocation = texture ? 0 : xrgb ? 10 : 20;
      CHECK(!resource_runtime(r) && !runtime_is_offered(resource_runtime(r)));
   };
   device.graphics.pfnCreateRenderTargetView = [](D3D10DDI_HDEVICE, const D3D10DDIARG_CREATERENDERTARGETVIEW *,
         D3D10DDI_HRENDERTARGETVIEW out,D3D10DDI_HRTRENDERTARGETVIEW) APIENTRY { new(out.pDrvPrivate) View{}; };
   device.graphics.pfnCreateShaderResourceView = [](D3D10DDI_HDEVICE, const D3D10DDIARG_CREATESHADERRESOURCEVIEW *,
         D3D10DDI_HSHADERRESOURCEVIEW out,D3D10DDI_HRTSHADERRESOURCEVIEW) APIENTRY { new(out.pDrvPrivate) View{}; };
   device.graphics.pfnDestroyRenderTargetView = [](D3D10DDI_HDEVICE,D3D10DDI_HRENDERTARGETVIEW v) APIENTRY { static_cast<View *>(v.pDrvPrivate)->~View(); };
   device.graphics.pfnDestroyShaderResourceView = [](D3D10DDI_HDEVICE,D3D10DDI_HSHADERRESOURCEVIEW v) APIENTRY { static_cast<View *>(v.pDrvPrivate)->~View(); };
   device.graphics.pfnDestroyResource = [](D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE r) APIENTRY { R(r)->~Resource(); };
   graphics.vk.CreatePipelineLayout = [](VkDevice,const VkPipelineLayoutCreateInfo *,const VkAllocationCallbacks *,VkPipelineLayout *out) VKAPI_CALL {
      *out = H<VkPipelineLayout>(30); return VK_SUCCESS;
   };
   graphics.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
      CHECK(info->format == VK_FORMAT_B8G8R8A8_UNORM && info->viewType == VK_IMAGE_VIEW_TYPE_2D);
      CHECK(!info->components.r && !info->components.g && !info->components.b);
      CHECK(info->components.a == (!seen.reverse && (info->image == H<VkImage>(10) || info->image == H<VkImage>(11)) ?
            VK_COMPONENT_SWIZZLE_ONE : VK_COMPONENT_SWIZZLE_IDENTITY));
      *out = H<VkImageView>(++seen.views); return VK_SUCCESS;
   };
   graphics.vk.CreateShadersEXT = [](VkDevice, UINT count, const VkShaderCreateInfoEXT *info,
                                     const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1);
      if (info->stage == VK_SHADER_STAGE_VERTEX_BIT)
         CHECK(info->pSpecializationInfo && *static_cast<const UINT *>(info->pSpecializationInfo->pData) == 0);
      *out = H<VkShaderEXT>(100 + info->stage); return VK_SUCCESS;
   };
   graphics.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *info, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
      CHECK(info->minFilter == VK_FILTER_NEAREST && info->magFilter == VK_FILTER_NEAREST);
      *out = H<VkSampler>(33); return VK_SUCCESS;
   };
   graphics.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = H<VkDescriptorSet>(44); return VK_SUCCESS;
   };
   graphics.vk.UpdateDescriptorSets = [](VkDevice, UINT n, const VkWriteDescriptorSet *w, UINT, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(n == 2 && w[0].pImageInfo->sampler == H<VkSampler>(33) && w[1].pImageInfo->imageView);
      if (seen.announceWrite) {
         // Exercise the inner source-read dependency after draw_blit acquired its cmd.
         image_use(seen.dev, *seen.announceWrite, true);
         seen.announceWrite = nullptr;
      }
   };
   graphics.vk.CmdPushConstants = [](VkCommandBuffer,VkPipelineLayout,VkShaderStageFlags,UINT offset,UINT size,const void *p) VKAPI_CALL {
      const auto *uv = static_cast<const float *>(p);
      const auto &a = seen.source;
      CHECK(!offset && size == 4*sizeof(float) && uv[0] == float(a.left)/1280 && uv[1] == float(a.top)/720);
      CHECK(uv[2] == float(a.right-a.left)/1280 && uv[3] == float(a.bottom-a.top)/720);
   };
   graphics.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      const auto &b = seen.target;
      CHECK(info->renderArea.offset.x == b.left && info->renderArea.offset.y == b.top);
      CHECK(info->renderArea.extent.width == UINT(b.right-b.left) && info->renderArea.extent.height == UINT(b.bottom-b.top));
      CHECK(info->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && info->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
   };
   graphics.vk.CmdSetColorWriteMaskEXT = [](VkCommandBuffer,UINT,UINT,const VkColorComponentFlags *mask) VKAPI_CALL { seen.mask = *mask; };
   graphics.vk.CmdSetSampleLocationsEnableEXT = [](VkCommandBuffer,VkBool32 enable) VKAPI_CALL { CHECK(!enable); ++seen.sampleResets; };
   graphics.vk.CmdDraw = [](VkCommandBuffer,UINT verts,UINT instances,UINT first,UINT base) VKAPI_CALL {
      CHECK(seen.dev->workSinceBarrier);
      CHECK(verts == 3 && instances == 1 && !first && !base && seen.mask == (seen.reverse ? 7u : 15u)); ++seen.draws;
   };
   D3DDDI_SURFACEINFO info{};
   info.Width = 1280; info.Height = 720; info.Depth = 1;
   D3DDDIARG_CREATERESOURCE2 create{};
   create.Pool = D3DDDIPOOL_LOCALVIDMEM; create.SurfCount = create.MipLevels = 1; create.pSurfList = &info;
   create.hResource = H<HANDLE>(1); create.Format = D3DDDIFMT_X8R8G8B8; create.Flags.Value = 0x1;
   CHECK(table.pfnCreateResource2(&device,&create) == S_OK);
   auto *x = static_cast<Surface *>(create.hResource);
   create.hResource = H<HANDLE>(2); create.Format = D3DDDIFMT_A8R8G8B8; create.Flags.Value = 0x10881; create.Flags2.Value = 8;
   CHECK(table.pfnCreateResource2(&device,&create) == S_OK);
   auto *a = static_cast<Surface *>(create.hResource);
   CHECK(x->target && x->lockable && !x->texture && a->target && a->texture && a->externallyWritable && !a->lockable);
   D3DDDIARG_BLT blt{};
   blt.hSrcResource = x; blt.hDstResource = a; blt.SrcRect = blt.DstRect = x->bounds();
   const auto run = [&](Surface *dst) {
      const UINT before = seen.draws;
      seen.source = blt.SrcRect; seen.target = blt.DstRect; dst->shadowCurrent = true;
      graphics.dirty = 0;
      graphics.stage[STAGE_PS].bound = H<VkShaderEXT>(8);
      graphics.stage[STAGE_PS].cbDirty = 0;
      graphics.textureSet = graphics.texelBufferSet = H<VkDescriptorSet>(9);
      CHECK(table.pfnBlt(&device,&blt) == S_OK && seen.draws == before+1 && seen.sampleResets == seen.draws && !dst->shadowCurrent);
      CHECK(R(dst->resource())->storage.lastUse == graphics.recordingSeq() && R(dst->resource())->storage.writeSerial);
      CHECK(graphics.dirty == DIRTY_ALL && !graphics.stage[STAGE_PS].bound && graphics.stage[STAGE_PS].cbDirty == ~0u);
      CHECK(!graphics.textureSet && !graphics.texelBufferSet);
   };
   run(a);
   CHECK(graphics.writtenCount == 1 && graphics.writtenAllocations[0] == 20 && seen.views == 2);
   CHECK(R(x->resource())->storage.lastUse == graphics.recordingSeq() && !R(x->resource())->storage.writeSerial);
   // Simulate attachment setup announcing a write after a barrier, then failing
   // before any Vulkan rendering command. Both images already have their layout.
   command_barrier(&graphics);
   const UINT before = seen.barriers;
   image_use(&graphics, R(x->resource())->storage, true);
   CHECK(!graphics.workSinceBarrier && graphics.writeSerial > graphics.barrierSerial);
   blt.Flags.Point = 1; blt.SrcRect = {7,9,30,22}; blt.DstRect = {42,53,65,66};
   run(a);
   CHECK(seen.barriers == before + 1 && graphics.workSinceBarrier);
   barrier_for_read(&graphics, R(a->resource())->storage.writeSerial);
   CHECK(seen.barriers == before + 2 && graphics.barrierSerial == graphics.writeSerial);
   CHECK(seen.views == 2 && graphics.stats.copyBytes == (1280*720+23*13)*4u);
   const auto reject = [&](HRESULT expected) {
      a->shadowCurrent = true;
      CHECK(table.pfnBlt(&device,&blt) == expected && a->shadowCurrent && seen.draws == 2);
   };
   ++blt.DstRect.right; reject(D3DERR_NOTAVAILABLE); --blt.DstRect.right;
   x->format = DXGI_FORMAT_B5G6R5_UNORM; reject(D3DERR_NOTAVAILABLE); x->format = DXGI_FORMAT_B8G8R8X8_UNORM;
   x->samples = 4; reject(D3DERR_NOTAVAILABLE); x->samples = 1;
   a->samples = 4; reject(D3DERR_NOTAVAILABLE); a->samples = 1;
   x->depthTarget = true; reject(D3DERR_NOTAVAILABLE); x->depthTarget = false;
   x->system = true; reject(D3DERR_NOTAVAILABLE); x->system = false;
   a->volume = true; reject(D3DERR_NOTAVAILABLE); a->volume = false;
   x->locked = true; reject(E_INVALIDARG); x->locked = false;
   blt.SrcSubResourceIndex = 1; reject(E_INVALIDARG); blt.SrcSubResourceIndex = 0;
   auto &targetStorage = R(a->resource())->storage;
   targetStorage.tiling = VK_IMAGE_TILING_LINEAR;
   reject(D3DERR_NOTAVAILABLE);
   targetStorage.win32ColorTarget = true;
   create.hResource = H<HANDLE>(3); create.Format = D3DDDIFMT_X8R8G8B8;
   create.Flags.Value = 0x10001; create.Flags2.Value = 0;
   CHECK(table.pfnCreateResource2(&device,&create) == S_OK);
   auto *texture = static_cast<Surface *>(create.hResource);
   CHECK(texture->target && texture->texture && R(texture->resource())->format == DXGI_FORMAT_B8G8R8X8_TYPELESS);
   seen.announceWrite = &R(texture->resource())->storage;
   blt.hSrcResource = texture; run(a);
   CHECK(seen.views == 3);
   seen.reverse = true; blt.hSrcResource = a; blt.hDstResource = x; run(x);
   CHECK(seen.views == 5 && graphics.writtenCount == 2 && graphics.dirty == DIRTY_ALL);
   CHECK(table.pfnDestroyResource(&device,texture) == S_OK);
   CHECK(table.pfnDestroyResource(&device,x) == S_OK && table.pfnDestroyResource(&device,a) == S_OK);
   std::puts("PASS: captured legacy9 XRGB/ARGB pfnBlt, point/full/offset draws, reverse, cache invalidation and rejection controls");
}

static void legacy9_depth_resources()
{
   using namespace legacy9;
   static struct {
      LegacyDevice *owner;
      std::unordered_map<Resource *,std::vector<BYTE>> data;
      UINT creates,destroys,views,viewDestroys,copies,maps,unmaps,clears,colorClears;
      UINT expectedSamples,resolves;
      UINT lastFlags,stencil;
      FLOAT depth;
      std::vector<View *> colorViews;
      bool failResource,failView,failMap,failResolve;
   } seen;
   seen={};
   seen.expectedSamples=1;
   Device graphics{};Adapter adapter{};graphics.adapter=&adapter;graphics.caps=&adapter.vk.caps;
   adapter.vk.caps.maxImageDimension2D=64;
   LegacyDevice device{};device.slot.state=&graphics;seen.owner=&device;
   state_fill_table(&device.graphics);
   D3DDDI_DEVICEFUNCS table{};install_resource_functions(&table);install_draw_functions(&table);
   device.graphics.pfnCreateResource=[](D3D10DDI_HDEVICE h,const D3D10DDIARG_CREATERESOURCE *desc,
         D3D10DDI_HRESOURCE output,D3D10DDI_HRTRESOURCE) APIENTRY {
      if(seen.failResource){seen.failResource=false;seen.owner->error=E_OUTOFMEMORY;return;}
      CHECK(desc->ResourceDimension==D3D10DDIRESOURCE_TEXTURE2D && desc->MipLevels==1 && desc->ArraySize==1 && desc->SampleDesc.Count==seen.expectedSamples);
      auto *r=new(output.pDrvPrivate) Resource{};r->dev=D(h);r->dim=desc->ResourceDimension;r->kind=ResKind::Image;
      r->width=desc->pMipInfoList[0].TexelWidth;r->height=desc->pMipInfoList[0].TexelHeight;
      r->mips=r->arraySize=r->depth=1;r->format=desc->Format;r->bind=desc->BindFlags;r->usage=desc->Usage;
      r->samples=VkSampleCountFlagBits(desc->SampleDesc.Count);
      CHECK(desc->Usage==D3D10_DDI_USAGE_STAGING ? !desc->BindFlags : (desc->BindFlags==D3D10_DDI_BIND_DEPTH_STENCIL || desc->BindFlags==D3D10_DDI_BIND_RENDER_TARGET));
      const UINT bytes=format_info(r->format)->bytes;seen.data[r].resize(r->width*r->height*bytes);
      if(desc->pInitialDataUP) for(UINT y=0;y<r->height;++y) std::memcpy(seen.data[r].data()+y*r->width*bytes,
         static_cast<const BYTE *>(desc->pInitialDataUP[0].pSysMem)+y*desc->pInitialDataUP[0].SysMemPitch,r->width*bytes);
      ++seen.creates;
   };
   device.graphics.pfnDestroyResource=[](D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE resource) APIENTRY {
      auto *r=R(resource);CHECK(seen.data.erase(r)==1);r->~Resource();++seen.destroys;
   };
   device.graphics.pfnCreateDepthStencilView=[](D3D10DDI_HDEVICE h,const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *desc,
         D3D10DDI_HDEPTHSTENCILVIEW output,D3D10DDI_HRTDEPTHSTENCILVIEW) APIENTRY {
      if(seen.failView){seen.failView=false;seen.owner->error=E_OUTOFMEMORY;return;}
      auto *r=R(desc->hDrvResource);CHECK(r->bind==D3D10_DDI_BIND_DEPTH_STENCIL && desc->Tex2D.ArraySize==1);
      auto *v=new(output.pDrvPrivate) View{};v->dev=D(h);v->res=r;v->type=ViewType::DSV;
      v->format=desc->Format;v->formatFlags=format_info(v->format)->flags;v->width=r->width;v->height=r->height;v->layers=1;++seen.views;
   };
   device.graphics.pfnDestroyDepthStencilView=[](D3D10DDI_HDEVICE h,D3D10DDI_HDEPTHSTENCILVIEW v) APIENTRY {
      CHECK(D(h)->dsv!=v.pDrvPrivate);static_cast<View *>(v.pDrvPrivate)->~View();++seen.viewDestroys;
   };
   device.graphics.pfnCreateRenderTargetView=[](D3D10DDI_HDEVICE h,const D3D10DDIARG_CREATERENDERTARGETVIEW *desc,
         D3D10DDI_HRENDERTARGETVIEW output,D3D10DDI_HRTRENDERTARGETVIEW) APIENTRY {
      auto *r=R(desc->hDrvResource);CHECK(r->bind==D3D10_DDI_BIND_RENDER_TARGET);
      auto *v=new(output.pDrvPrivate) View{};v->dev=D(h);v->res=r;v->type=ViewType::RTV;
      v->format=desc->Format;v->width=r->width;v->height=r->height;v->layers=1;++seen.views;
   };
   device.graphics.pfnDestroyRenderTargetView=[](D3D10DDI_HDEVICE h,D3D10DDI_HRENDERTARGETVIEW v) APIENTRY {
      CHECK(D(h)->rtv[0]!=v.pDrvPrivate);static_cast<View *>(v.pDrvPrivate)->~View();++seen.viewDestroys;
   };
   device.graphics.pfnResourceCopy=[](D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE dst,D3D10DDI_HRESOURCE src) APIENTRY {
      CHECK(seen.data.count(R(dst)) && seen.data.count(R(src)));seen.data.at(R(dst))=seen.data.at(R(src));++seen.copies;
   };
   device.graphics.pfnResourceCopyRegion=[](D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE dst,UINT sub,UINT x,UINT y,UINT z,
         D3D10DDI_HRESOURCE src,UINT subSrc,const D3D10_DDI_BOX *box) APIENTRY {
      auto *a=R(src),*b=R(dst);CHECK(!sub && !subSrc && !z && a->format==b->format);
      if (!box) {
         CHECK(a->samples>1 && a->samples==b->samples && !x && !y);
         seen.data.at(b)=seen.data.at(a);++seen.copies;return;
      }
      const UINT bytes=format_info(a->format)->bytes;
      for(UINT row=0;row<UINT(box->bottom-box->top);++row) std::memcpy(seen.data.at(b).data()+((y+row)*b->width+x)*bytes,
         seen.data.at(a).data()+((box->top+row)*a->width+box->left)*bytes,(box->right-box->left)*bytes);
      ++seen.copies;
   };
   device.graphics.pfnResourceMap=[](D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE h,UINT sub,D3D10_DDI_MAP,UINT,D3D10DDI_MAPPED_SUBRESOURCE *out) APIENTRY {
      if(seen.failMap){seen.failMap=false;seen.owner->error=DXGI_ERROR_WAS_STILL_DRAWING;return;}
      auto *r=R(h);CHECK(!sub && r->usage==D3D10_DDI_USAGE_STAGING);
      out->pData=seen.data.at(r).data();out->RowPitch=r->width*format_info(r->format)->bytes;out->DepthPitch=out->RowPitch*r->height;++seen.maps;
   };
   device.graphics.pfnResourceUnmap=[](D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE,UINT) APIENTRY {++seen.unmaps;};
   device.graphics.pfnClearDepthStencilView=[](D3D10DDI_HDEVICE,D3D10DDI_HDEPTHSTENCILVIEW h,UINT flags,FLOAT value,UINT8 stencil) APIENTRY {
      auto *v=static_cast<View *>(h.pDrvPrivate);CHECK(v->type==ViewType::DSV);
      seen.lastFlags=flags;seen.depth=value;seen.stencil=stencil;++seen.clears;
   };
   device.graphics.pfnClearRenderTargetView=[](D3D10DDI_HDEVICE,D3D10DDI_HRENDERTARGETVIEW h,FLOAT[4]) APIENTRY {
      ++seen.colorClears;seen.colorViews.push_back(static_cast<View *>(h.pDrvPrivate));
   };
   D3DDDI_SURFACEINFO info{};info.Width=32;info.Height=32;info.Depth=1;
   D3DDDIARG_CREATERESOURCE2 create{};create.Format=D3DDDIFMT_A8R8G8B8;create.Pool=D3DDDIPOOL_VIDEOMEMORY;
   create.SurfCount=create.MipLevels=1;create.pSurfList=&info;create.Flags.RenderTarget=1;
   CHECK(table.pfnCreateResource2(&device,&create)==S_OK);HANDLE color=create.hResource;
   D3DDDIARG_SETRENDERTARGET rt{};rt.hRenderTarget=color;CHECK(table.pfnSetRenderTarget(&device,&rt)==S_OK);
   for(auto format:{D3DDDIFMT_D16,D3DDDIFMT_D16_LOCKABLE,D3DDDIFMT_D24S8,D3DDDIFMT_D24X8,D3DDDIFMT_D32F_LOCKABLE}) {
      create.hResource=nullptr;create.Format=format;create.Flags.Value=0;create.Flags.ZBuffer=1;
      const UINT before=seen.creates;seen.failResource=true;
      CHECK(table.pfnCreateResource2(&device,&create)==E_OUTOFMEMORY && !create.hResource && seen.creates==before);
      seen.failView=true;const UINT dead=seen.destroys;
      CHECK(table.pfnCreateResource2(&device,&create)==E_OUTOFMEMORY && !create.hResource && seen.destroys==dead+1);
      CHECK(table.pfnCreateResource2(&device,&create)==S_OK);
      auto *depth=static_cast<Surface *>(create.hResource);CHECK(depth->depthTarget && !depth->target && depth->stencil==(format==D3DDDIFMT_D24S8));
      CHECK(bool(reinterpret_cast<View *>(depth->view)->formatFlags&FMT_STENCIL)==depth->stencil);
      D3DDDIARG_SETDEPTHSTENCIL ds{depth};CHECK(table.pfnSetDepthStencil(&device,&ds)==S_OK && graphics.dsv==reinterpret_cast<View *>(depth->view));
      CHECK(table.pfnSetRenderTarget(&device,&rt)==S_OK && graphics.dsv==reinterpret_cast<View *>(depth->view));
      D3DDDIARG_CLEAR clear{};clear.Flags=8|D3DCLEAR_ZBUFFER;clear.FillDepth=.25f;
      CHECK(table.pfnClear(&device,&clear,0,nullptr)==S_OK && seen.lastFlags==D3D10_DDI_CLEAR_DEPTH && seen.depth==.25f);
      clear.Flags=8|D3DCLEAR_TARGET|D3DCLEAR_STENCIL;clear.FillStencil=0x1a5;const UINT colorsBefore=seen.colorClears;
      CHECK(table.pfnClear(&device,&clear,0,nullptr)==(depth->stencil?S_OK:D3DERR_INVALIDCALL));
      CHECK(seen.colorClears==colorsBefore+UINT(depth->stencil));
      if(depth->stencil) CHECK(seen.stencil==0xa5 && seen.lastFlags==D3D10_DDI_CLEAR_STENCIL);
      clear.Flags=8|D3DCLEAR_ZBUFFER;clear.FillDepth=2;
      const UINT clears=seen.clears;CHECK(table.pfnClear(&device,&clear,0,nullptr)==E_INVALIDARG && seen.clears==clears);
      D3DDDIARG_LOCK lock{};lock.hResource=depth;lock.Flags.ReadOnly=1;
      const bool lockable=format==D3DDDIFMT_D16_LOCKABLE || format==D3DDDIFMT_D32F_LOCKABLE;
      if(lockable) {
         seen.failMap=true;lock.Flags.DoNotWait=1;
         CHECK(table.pfnLock(&device,&lock)==D3DERR_WASSTILLDRAWING && !depth->locked);
         lock.Flags.DoNotWait=0;lock.Flags.AreaValid=1;lock.Area={3,2,7,4};
         CHECK(table.pfnLock(&device,&lock)==S_OK && depth->locked && lock.Pitch==32*depth->pixelBytes());
         CHECK(lock.pSurfData==seen.data.at(R(depth->staging())).data()+(2*32+3)*depth->pixelBytes());
         D3DDDIARG_UNLOCK unlock{};unlock.hResource=depth;CHECK(table.pfnUnlock(&device,&unlock)==S_OK);
         lock.Flags.ReadOnly=0;lock.Flags.WriteOnly=1;
         CHECK(table.pfnLock(&device,&lock)==S_OK);
         std::memset(lock.pSurfData,0x5a,depth->pixelBytes());CHECK(table.pfnUnlock(&device,&unlock)==S_OK);
         CHECK(seen.data.at(R(depth->resource()))[(2*32+3)*depth->pixelBytes()]==0x5a);
      } else CHECK(table.pfnLock(&device,&lock)==D3DERR_INVALIDCALL);
      CHECK(table.pfnDestroyResource(&device,depth)==S_OK && !device.depthTarget && !graphics.dsv && graphics.rtv[0]);
      CHECK(table.pfnSetDepthStencil(&device,&ds)==D3DERR_INVALIDCALL);
   }
   create.Format=D3DDDIFMT_D16;create.hResource=nullptr;create.Flags.RenderTarget=1;
   CHECK(table.pfnCreateResource2(&device,&create)==D3DERR_NOTAVAILABLE && !create.hResource);
   create.Flags.RenderTarget=0;create.Pool=D3DDDIPOOL_SYSTEMMEM;
   CHECK(table.pfnCreateResource2(&device,&create)==D3DERR_NOTAVAILABLE && !create.hResource);
   HANDLE colors[4]{color};
   create.Format=D3DDDIFMT_A8R8G8B8;create.Pool=D3DDDIPOOL_VIDEOMEMORY;create.Flags.Value=0;create.Flags.RenderTarget=1;
   const D3DDDIARG_VIEWPORTINFO smallViewport{2,3,16,17};CHECK(table.pfnSetViewport(&device,&smallViewport)==S_OK);
   const RECT expectedBounds{2,3,18,20};
   for(UINT i=1;i<4;++i) {
      create.hResource=nullptr;CHECK(table.pfnCreateResource2(&device,&create)==S_OK);colors[i]=create.hResource;
      rt.RenderTargetIndex=i;rt.hRenderTarget=colors[i];CHECK(table.pfnSetRenderTarget(&device,&rt)==S_OK);
      CHECK(device.targets[i]==colors[i] && graphics.rtv[i]==reinterpret_cast<View *>(static_cast<Surface *>(colors[i])->view));
      const RECT bounds=clear_bounds(&device);CHECK(EqualRect(&bounds,&expectedBounds));
      graphics.dirty=DIRTY_TEXTURES;CHECK(table.pfnSetRenderTarget(&device,&rt)==S_OK && graphics.dirty==DIRTY_TEXTURES);
   }
   rt.RenderTargetIndex=4;CHECK(table.pfnSetRenderTarget(&device,&rt)==E_INVALIDARG);
   rt.RenderTargetIndex=2;rt.hRenderTarget=color;CHECK(table.pfnSetRenderTarget(&device,&rt)==D3DERR_INVALIDCALL && device.targets[2]==colors[2]);
   rt.hRenderTarget=reinterpret_cast<HANDLE>(uintptr_t(1));CHECK(table.pfnSetRenderTarget(&device,&rt)==E_INVALIDARG && device.targets[2]==colors[2]);
   rt.RenderTargetIndex=0;rt.hRenderTarget=color;CHECK(table.pfnSetRenderTarget(&device,&rt)==S_OK);
   const RECT restoredBounds=clear_bounds(&device),fullBounds{0,0,32,32};CHECK(EqualRect(&restoredBounds,&fullBounds));
   D3DDDIARG_CLEAR all{};all.Flags=8|D3DCLEAR_TARGET;all.FillColor=0xff123456;
   auto *last=static_cast<Surface *>(colors[3]);last->locked=true;const UINT priorClears=seen.colorClears;
   CHECK(table.pfnClear(&device,&all,0,nullptr)==E_INVALIDARG && seen.colorClears==priorClears);last->locked=false;
   seen.colorViews.clear();CHECK(table.pfnClear(&device,&all,0,nullptr)==S_OK && seen.colorViews.size()==4);
   for(UINT i=0;i<4;++i) CHECK(seen.colorViews[i]==graphics.rtv[i]);
   create.hResource=nullptr;create.Format=D3DDDIFMT_D16;create.Flags.Value=0;create.Flags.ZBuffer=1;
   CHECK(table.pfnCreateResource2(&device,&create)==S_OK);HANDLE depth=create.hResource;
   D3DDDIARG_SETDEPTHSTENCIL ds{depth};CHECK(table.pfnSetDepthStencil(&device,&ds)==S_OK);
   CHECK(table.pfnDestroyResource(&device,colors[2])==S_OK && !device.targets[2] && !graphics.rtv[2] && graphics.dsv);
   CHECK(graphics.rtv[0] && graphics.rtv[1] && graphics.rtv[3]);
   CHECK(table.pfnDestroyResource(&device,depth)==S_OK && !graphics.dsv && graphics.rtv[0] && graphics.rtv[1] && graphics.rtv[3]);
   for(UINT i:{0u,1u,3u}) CHECK(table.pfnDestroyResource(&device,colors[i])==S_OK && !device.targets[i] && !graphics.rtv[i]);
   adapter.vk.caps.sampleLocations=adapter.vk.caps.sampleRateShading=true;
   adapter.vk.vk.GetPhysicalDeviceImageFormatProperties2=[](VkPhysicalDevice,const VkPhysicalDeviceImageFormatInfo2 *q,
         VkImageFormatProperties2 *p) VKAPI_CALL -> VkResult {
      CHECK(q->type==VK_IMAGE_TYPE_2D && q->tiling==VK_IMAGE_TILING_OPTIMAL);
      CHECK(q->usage&(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
      p->imageFormatProperties.sampleCounts=VK_SAMPLE_COUNT_1_BIT|VK_SAMPLE_COUNT_2_BIT|VK_SAMPLE_COUNT_4_BIT|VK_SAMPLE_COUNT_8_BIT;
      return VK_SUCCESS;
   };
   create.Format=D3DDDIFMT_A8R8G8B8;create.Flags.Value=0;create.Flags.RenderTarget=1;
   create.MultisampleType=D3DDDIMULTISAMPLE_NONMASKABLE;
   for(UINT quality=0;quality<3;++quality) {
      create.hResource=nullptr;create.MultisampleQuality=quality;seen.expectedSamples=2u<<quality;
      CHECK(table.pfnCreateResource2(&device,&create)==S_OK);
      auto *res=static_cast<Surface *>(create.hResource);
      CHECK(res->samples==seen.expectedSamples && R(res->resource())->samples==res->samples && !res->lockable);
      D3DDDIARG_LOCK lock{};lock.hResource=res;lock.Flags.ReadOnly=1;
      CHECK(table.pfnLock(&device,&lock)==D3DERR_INVALIDCALL);
      CHECK(table.pfnDestroyResource(&device,res)==S_OK);
   }
   create.hResource=nullptr;create.MultisampleQuality=3;
   CHECK(table.pfnCreateResource2(&device,&create)==D3DERR_NOTAVAILABLE && !create.hResource);
   create.MultisampleType=D3DDDIMULTISAMPLE_4_SAMPLES;create.MultisampleQuality=1;
   CHECK(table.pfnCreateResource2(&device,&create)==D3DERR_NOTAVAILABLE && !create.hResource);
   create.MultisampleQuality=0;seen.expectedSamples=4;
   CHECK(table.pfnCreateResource2(&device,&create)==S_OK);auto *multi=static_cast<Surface *>(create.hResource);
   create.hResource=nullptr;CHECK(table.pfnCreateResource2(&device,&create)==S_OK);auto *copyTarget=static_cast<Surface *>(create.hResource);
   create.hResource=nullptr;create.MultisampleType=D3DDDIMULTISAMPLE_NONE;seen.expectedSamples=1;
   CHECK(table.pfnCreateResource2(&device,&create)==S_OK);auto *single=static_cast<Surface *>(create.hResource);
   device.graphics.pfnResourceResolveSubresource=[](D3D10DDI_HDEVICE,D3D10DDI_HRESOURCE dst,UINT dstSub,
         D3D10DDI_HRESOURCE src,UINT srcSub,DXGI_FORMAT format) APIENTRY {
      CHECK(!dstSub && !srcSub && R(src)->samples==4 && R(dst)->samples==1 && format==DXGI_FORMAT_B8G8R8A8_UNORM);
      ++seen.resolves;
      if(seen.failResolve){seen.failResolve=false;seen.owner->error=E_OUTOFMEMORY;}
   };
   D3DDDIARG_BLT blt{};blt.hSrcResource=multi;blt.hDstResource=single;blt.SrcRect=blt.DstRect={0,0,32,32};blt.Flags.Linear=1;
   seen.failResolve=true;single->shadowCurrent=true;
   CHECK(table.pfnBlt(&device,&blt)==E_OUTOFMEMORY && single->shadowCurrent && seen.resolves==1);
   CHECK(table.pfnBlt(&device,&blt)==S_OK && !single->shadowCurrent && seen.resolves==2);
   blt.SrcRect.right=blt.DstRect.right=16;
   CHECK(table.pfnBlt(&device,&blt)==D3DERR_NOTAVAILABLE && seen.resolves==2);
   blt.SrcRect=blt.DstRect={0,0,32,32};blt.hSrcResource=single;blt.hDstResource=multi;blt.Flags.Value=0;
   CHECK(table.pfnBlt(&device,&blt)==D3DERR_NOTAVAILABLE && seen.resolves==2);
   blt.hSrcResource=multi;blt.hDstResource=copyTarget;const UINT priorCopies=seen.copies;
   CHECK(table.pfnBlt(&device,&blt)==S_OK && seen.copies==priorCopies+1);
   for(auto *res:{multi,copyTarget,single}) CHECK(table.pfnDestroyResource(&device,res)==S_OK);
   create.hResource=nullptr;create.MultisampleType=D3DDDIMULTISAMPLE_4_SAMPLES;seen.expectedSamples=4;
   adapter.vk.caps.sampleLocations=false;
   CHECK(table.pfnCreateResource2(&device,&create)==D3DERR_NOTAVAILABLE && !create.hResource);
   adapter.vk.caps.sampleLocations=true;create.Format=D3DDDIFMT_D16;create.Flags.Value=0;create.Flags.ZBuffer=1;
   CHECK(table.pfnCreateResource2(&device,&create)==S_OK);auto *msDepth=static_cast<Surface *>(create.hResource);
   CHECK(msDepth->samples==4 && !msDepth->lockable && R(msDepth->resource())->samples==4);
   CHECK(table.pfnDestroyResource(&device,msDepth)==S_OK);
   create.hResource=nullptr;create.Format=D3DDDIFMT_D16_LOCKABLE;
   CHECK(table.pfnCreateResource2(&device,&create)==D3DERR_NOTAVAILABLE && !create.hResource);
   CHECK(seen.data.empty() && seen.creates==seen.destroys && seen.views==seen.viewDestroys && seen.maps==seen.unmaps);
   destroy_draw_state(&device);
   std::puts("PASS: native legacy9 depth formats, binding lifetime, lock pitches, clear masks and allocation failure/retry (CPU substitutes)");
   std::puts("PASS: legacy9 MRT independent bindings, viewport reset scope, atomic clear validation and slot-specific resource lifetime (CPU substitutes)");
   std::puts("PASS: legacy9 MSAA quality mapping, non-lockable attachments, resolve/copy dispatch and failure retry (CPU substitutes)");
}

void shader_cache_fail_next_new();

static void legacy9_query_contracts()
{
   using namespace legacy9;
   Device graphics{}; Adapter adapter{}; graphics.adapter=&adapter;graphics.caps=&adapter.vk.caps;
   LegacyDevice device{};device.slot.state=&graphics;
   D3DDDI_DEVICEFUNCS table{};install_query_functions(&table);
   static struct { LegacyDevice *owner; D3D10DDI_QUERY expected; UINT creates,destroys,gets,begins,ends; bool fail,failRegistry,ready; UINT64 value; } seen;
   seen={};seen.owner=&device;seen.value=UINT64_C(0x123456789abcdef0);
   device.graphics.pfnCreateQuery=[](D3D10DDI_HDEVICE h,const D3D10DDIARG_CREATEQUERY *args,
         D3D10DDI_HQUERY output,D3D10DDI_HRTQUERY) APIENTRY {
      CHECK(args->Query==seen.expected && !args->MiscFlags);
      if(seen.fail){seen.fail=false;seen.owner->error=E_OUTOFMEMORY;return;}
      auto *q=new(output.pDrvPrivate) Query{};q->dev=D(h);q->type=args->Query;q->state=QueryState::Idle;++seen.creates;
      if(seen.failRegistry){seen.failRegistry=false;shader_cache_fail_next_new();}
   };
   device.graphics.pfnDestroyQuery=[](D3D10DDI_HDEVICE h,D3D10DDI_HQUERY handle) APIENTRY {
      auto *q=static_cast<Query *>(handle.pDrvPrivate);CHECK(q->dev==D(h));q->~Query();++seen.destroys;
   };
   device.graphics.pfnQueryBegin=[](D3D10DDI_HDEVICE,D3D10DDI_HQUERY handle) APIENTRY {
      static_cast<Query *>(handle.pDrvPrivate)->state=QueryState::Active;++seen.begins;
   };
   device.graphics.pfnQueryEnd=[](D3D10DDI_HDEVICE,D3D10DDI_HQUERY handle) APIENTRY {
      auto *q=static_cast<Query *>(handle.pDrvPrivate);q->state=QueryState::Ended;q->seq=++seen.ends;
   };
   device.graphics.pfnQueryGetData=[](D3D10DDI_HDEVICE,D3D10DDI_HQUERY handle,void *out,UINT size,UINT flags) APIENTRY {
      ++seen.gets;CHECK(flags==D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
      auto *q=static_cast<Query *>(handle.pDrvPrivate);CHECK(q->state==QueryState::Ended);
      if(!seen.ready){seen.owner->error=DXGI_DDI_ERR_WASSTILLDRAWING;return;}
      if(!out){CHECK(!size);return;}
      if(q->type==D3D10DDI_QUERY_EVENT){CHECK(size==sizeof(BOOL));*static_cast<BOOL *>(out)=TRUE;}
      else if(q->type==D3D10DDI_QUERY_TIMESTAMPDISJOINT){
         CHECK(size==sizeof(D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT));
         *static_cast<D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT *>(out)={UINT64_C(1000000000),FALSE};
      }else{CHECK(size==sizeof(UINT64));*static_cast<UINT64 *>(out)=seen.value;}
   };
   CHECK(query_count(adapter.vk.caps)==2);
   D3DDDIARG_CREATEQUERY create{D3DDDIQUERYTYPE_TIMESTAMP,nullptr};
   CHECK(table.pfnCreateQuery(&device,&create)==D3DERR_NOTAVAILABLE && !create.hQuery && !seen.creates);
   adapter.vk.caps.timestampValidBits=64;CHECK(query_count(adapter.vk.caps)==5);
   for(auto type:query_types) {
      seen.expected=type==D3DDDIQUERYTYPE_EVENT?D3D10DDI_QUERY_EVENT:type==D3DDDIQUERYTYPE_OCCLUSION?D3D10DDI_QUERY_OCCLUSION:
         type==D3DDDIQUERYTYPE_TIMESTAMP?D3D10DDI_QUERY_TIMESTAMP:D3D10DDI_QUERY_TIMESTAMPDISJOINT;
      create={type,nullptr};seen.fail=true;const UINT created=seen.creates;
      CHECK(table.pfnCreateQuery(&device,&create)==E_OUTOFMEMORY && !create.hQuery && device.queries.empty() && seen.creates==created);
      seen.failRegistry=true;const UINT destroyed=seen.destroys;
      CHECK(table.pfnCreateQuery(&device,&create)==E_OUTOFMEMORY && !create.hQuery && device.queries.empty() && seen.destroys==destroyed+1);
      CHECK(table.pfnCreateQuery(&device,&create)==S_OK && device.queries.count(static_cast<LegacyQuery *>(create.hQuery))==1);
      const HANDLE query=create.hQuery;
      struct Output { UINT before; BYTE bytes[8]; UINT after; } output{0x12345678,{0},0x87654321};
      D3DDDIARG_GETQUERYDATA get{query,output.bytes};
      CHECK(table.pfnGetQueryData(&device,&get)==S_OK); // Initial answer is unspecified, but the query is signaled.
      D3DDDIARG_ISSUEQUERY issue{};issue.hQuery=query;
      CHECK(table.pfnIssueQuery(&device,&issue)==E_INVALIDARG);
      issue.Flags.Begin=issue.Flags.End=1;CHECK(table.pfnIssueQuery(&device,&issue)==E_INVALIDARG);
      issue.Flags.End=0;
      const bool bracket=type==D3DDDIQUERYTYPE_OCCLUSION || type==D3DDDIQUERYTYPE_TIMESTAMPDISJOINT;
      CHECK(table.pfnIssueQuery(&device,&issue)==(bracket?S_OK:D3DERR_INVALIDCALL));
      if(bracket){CHECK(table.pfnGetQueryData(&device,&get)==D3DERR_INVALIDCALL);CHECK(table.pfnIssueQuery(&device,&issue)==S_OK);}
      issue.Flags.Begin=0;issue.Flags.End=1;
      CHECK(table.pfnIssueQuery(&device,&issue)==S_OK);
      const auto prior=static_cast<LegacyQuery *>(query)->common()->seq;
      CHECK(table.pfnIssueQuery(&device,&issue)==S_OK && static_cast<LegacyQuery *>(query)->common()->seq>prior);
      std::memset(output.bytes,0xa5,sizeof(output.bytes));seen.ready=false;
      CHECK(table.pfnGetQueryData(&device,&get)==S_FALSE);
      for(BYTE v:output.bytes) CHECK(v==0xa5);
      seen.ready=true;CHECK(table.pfnGetQueryData(&device,&get)==S_OK);
      UINT64 value=0;std::memcpy(&value,output.bytes,8);
      if(type==D3DDDIQUERYTYPE_TIMESTAMP) CHECK(value==seen.value);
      else if(type==D3DDDIQUERYTYPE_TIMESTAMPFREQ) CHECK(value==UINT64_C(1000000000));
      else {
         UINT word=0;std::memcpy(&word,output.bytes,4);
         CHECK(word==(type==D3DDDIQUERYTYPE_EVENT?1u:type==D3DDDIQUERYTYPE_OCCLUSION?UINT(seen.value):0u));
         for(UINT i=4;i<8;++i) CHECK(output.bytes[i]==0xa5);
      }
      CHECK(output.before==0x12345678 && output.after==0x87654321);
      get.pData=nullptr;CHECK(table.pfnGetQueryData(&device,&get)==S_OK);
      LegacyDevice foreign{};foreign.slot.state=&graphics;
      CHECK(table.pfnGetQueryData(&foreign,&get)==E_INVALIDARG && table.pfnDestroyQuery(&foreign,query)==E_INVALIDARG);
      graphics.lost=D3DDDIERR_DEVICEREMOVED;
      CHECK(table.pfnGetQueryData(&device,&get)==D3DDDIERR_DEVICEREMOVED && table.pfnIssueQuery(&device,&issue)==D3DDDIERR_DEVICEREMOVED);
      CHECK(table.pfnDestroyQuery(&device,query)==S_OK && device.queries.empty());
      graphics.lost=S_OK;CHECK(table.pfnDestroyQuery(&device,query)==E_INVALIDARG);
   }
   CHECK(seen.creates==seen.destroys && device.queries.empty());
   std::puts("PASS: legacy9 query creation/failure, issue state, pending polls, exact32/64-bit outputs and owned teardown (CPU substitutes)");
}

static void legacy9_upload_contracts(HANDLE device, const D3DDDI_DEVICEFUNCS &table)
{
   std::array<BYTE, 24> buffer{};
   D3DDDI_SURFACEINFO layout{};
   layout.Width = UINT(buffer.size());
   layout.Height = layout.Depth = 1;
   layout.pSysMem = buffer.data();
   D3DDDIARG_CREATERESOURCE2 vb{};
   vb.hResource = &vb;
   vb.Format = D3DDDIFMT_VERTEXDATA;
   vb.Pool = D3DDDIPOOL_SYSTEMMEM;
   vb.Flags.VertexBuffer = 1;
   vb.SurfCount = vb.MipLevels = 1;
   vb.pSurfList = &layout;
   CHECK(table.pfnCreateResource2(device, &vb) == S_OK);
   const BYTE source[]{1, 4, 6, 8};
   D3DDDIARG_UPDATESUBRESOURCEUP update{};
   update.hResource = vb.hResource;
   update.pSysMemUP = source;
   update.Flags.BoxValid = update.Flags.NoOverwrite = 1;
   update.DstBox = {4, 0, 8, 1, 0, 1};
   CHECK(table.pfnUpdateSubresourceUP(device, &update) == S_OK);
   CHECK(!std::memcmp(buffer.data() + 4, source, sizeof(source)));
   CHECK(buffer[3] == 0 && buffer[8] == 0);
   update.DstBox.Right = UINT(buffer.size()) + 1;
   CHECK(table.pfnUpdateSubresourceUP(device, &update) == E_INVALIDARG);
   CHECK(table.pfnDestroyResource(device, vb.hResource) == S_OK);

   // Three active pixels plus one guard pixel per row. The source aliases
   // the destination one row earlier, so a forward per-row copy alone fails.
   UINT pixels[4][4] = {{1,2,3,90},{4,5,6,91},{7,8,9,92},{10,11,12,93}};
   const UINT expected[4][4] = {{1,2,3,90},{1,2,3,91},{4,5,6,92},{7,8,9,93}};
   layout.Width = 3; layout.Height = 4; layout.SysMemPitch = sizeof(pixels[0]); layout.pSysMem = pixels;
   D3DDDIARG_CREATERESOURCE2 tex{};
   tex.hResource = &tex; tex.Pool = D3DDDIPOOL_SYSTEMMEM; tex.Format = D3DDDIFMT_A8R8G8B8;
   tex.Flags.Texture = tex.Flags.CpuOptimized = 1;
   tex.SurfCount = tex.MipLevels = 1; tex.pSurfList = &layout;
   CHECK(table.pfnCreateResource2(device, &tex) == S_OK);
   update = {};
   update.hResource = tex.hResource; update.Flags.BoxValid = 1; update.RowPitch = sizeof(pixels[0]);
   update.DstBox = {0,1,3,4,0,1}; update.pSysMemUP = pixels;
   CHECK(table.pfnUpdateSubresourceUP(device, &update) == S_OK);
   CHECK(!std::memcmp(pixels, expected, sizeof(pixels)));
   update.Flags.Value = 0; update.pSysMemUP = expected; // Entire subresource; ignore stale DstBox.
   CHECK(table.pfnUpdateSubresourceUP(device, &update) == S_OK);
   D3DDDIARG_LOCK lock{}; lock.hResource = tex.hResource; lock.Flags.ReadOnly = 1;
   CHECK(table.pfnLock(device, &lock) == S_OK);
   CHECK(table.pfnUpdateSubresourceUP(device, &update) == D3DERR_INVALIDCALL);
   D3DDDIARG_UNLOCK unlock{}; unlock.hResource = tex.hResource;
   CHECK(table.pfnUnlock(device, &unlock) == S_OK);
   update.SubResourceIndex = 1;
   CHECK(table.pfnUpdateSubresourceUP(device, &update) == E_INVALIDARG);
   CHECK(table.pfnDestroyResource(device, tex.hResource) == S_OK);
}

static void legacy9_mip_edges_contract()
{
   using namespace legacy9;
   Device graphics{};
   LegacyDevice device{};
   device.slot.state = &graphics;
   // DDI-level copy on a 5x3 image and its 2x1 and 1x1 sublevels. Separate
   // backing arrays make it observable which source level supplied each texel.
   Surface src{}, dst{};
   UINT inputs[3][15]{}, outputs[3][15]{};
   for (UINT i = 0; i < 3; ++i)
      for (UINT n = 0; n < 15; ++n) inputs[i][n] = 0x1100 + 16*i + n;
   auto initialize = [&](Surface &surface, UINT (&data)[3][15]) {
      surface.owner = &device;
      surface.width = 5; surface.height = 3; surface.levels = 3;
      surface.format = DXGI_FORMAT_B8G8R8A8_UNORM;
      surface.texture = std::make_unique<TextureLevel[]>(3);
      for (UINT i = 0; i < 3; ++i) {
         auto &level = surface.texture[i];
         level.width = i == 0 ? 5 : i == 1 ? 2 : 1;
         level.height = i == 0 ? 3 : 1;
         level.pitch = level.width * sizeof(UINT);
         level.bytes = reinterpret_cast<BYTE *>(data[i]);
      }
   };
   initialize(src, inputs);
   initialize(dst, outputs);
   device.surfaces = &src;
   src.next = &dst;
   src.system = true;
   static UINT writes;
   writes = 0;
   device.graphics.pfnResourceUpdateSubresourceUP = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE,
       UINT, const D3D10_DDI_BOX *, const void *, UINT, UINT) APIENTRY { ++writes; };
   D3DDDIARG_TEXBLT1 blt{};
   blt.hSrcResource = &src; blt.hDstResource = &dst;
   blt.SrcRect = {4,2,5,3}; blt.DstPoint = {4,2};
   CHECK(texture_blt(&device, &blt) == S_OK);
   CHECK(writes == 3 && outputs[0][14] == inputs[0][14] &&
         outputs[1][1] == inputs[1][1] && outputs[2][0] == inputs[2][0]);
   CHECK(!outputs[0][13] && !outputs[1][0] && !outputs[2][1]);
   blt.SrcRect = {1,0,3,1}; blt.DstPoint = {3,0};
   CHECK(texture_blt(&device, &blt) == S_OK);
   CHECK(writes == 6 && outputs[0][3] == inputs[0][1] && outputs[0][4] == inputs[0][2] &&
         outputs[1][1] == inputs[1][0] && !outputs[1][0]);
   blt.DstPoint.x = 4; // Invalid already at the largest common level.
   CHECK(texture_blt(&device, &blt) == D3DERR_INVALIDCALL && writes == 6);

   dst.width = 2; dst.height = 1; dst.levels = 2;
   dst.texture[0].width = 2; dst.texture[0].height = 1; dst.texture[0].pitch = 8;
   dst.texture[1].width = dst.texture[1].height = 1; dst.texture[1].pitch = 4;
   std::memset(outputs, 0, sizeof(outputs));
   blt.SrcRect = {4,2,5,3}; blt.DstPoint = {1,0};
   CHECK(texture_blt(&device, &blt) == S_OK && writes == 8);
   CHECK(outputs[0][1] == inputs[1][1] && outputs[1][0] == inputs[2][0]);
   CHECK(!outputs[0][0] && !outputs[0][2] && !outputs[1][1]);
}

static void legacy9_retry_contract()
{
   using namespace legacy9;
   Device graphics{};
   LegacyDevice device{};
   device.slot.state = &graphics;
   Surface texture{};
   texture.owner = &device;
   texture.format = DXGI_FORMAT_B8G8R8A8_UNORM;
   device.surfaces = &texture; // Public update DDI resolves registered resource handles.
   texture.lockable = true;
   texture.levels = 1;
   texture.texture = std::make_unique<TextureLevel[]>(1);
   UINT cpu[2][3]{};
   auto &level = texture.texture[0];
   level.width = 3; level.height = 2; level.pitch = sizeof(cpu[0]);
   level.bytes = reinterpret_cast<BYTE *>(cpu);
   static struct { UINT failures, accepted, gpu[2][3]; } backend;
   backend = {};
   backend.failures = 2;
   device.graphics.pfnResourceUpdateSubresourceUP = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE,
       UINT sub, const D3D10_DDI_BOX *box, const void *input, UINT pitch, UINT) APIENTRY {
      auto *dev = reinterpret_cast<LegacyDevice *>(h.pDrvPrivate); // LegacyDevice starts with DeviceSlot.
      static_assert(offsetof(LegacyDevice, slot) == 0);
      CHECK(sub == 0 && box && box->back == 1);
      if (backend.failures) {
         --backend.failures;
         dev->error = E_OUTOFMEMORY;
         return;
      }
      for (LONG y = box->top; y < box->bottom; ++y)
         std::memcpy(&backend.gpu[y][box->left], static_cast<const BYTE *>(input) + size_t(y - box->top) * pitch,
                     (box->right - box->left) * sizeof(UINT));
      ++backend.accepted;
   };
   D3DDDIARG_LOCK lock{};
   lock.Flags.AreaValid = lock.Flags.WriteOnly = 1; lock.Area = {1,0,2,1};
   CHECK(lock_texture(&texture, &lock) == S_OK);
   *static_cast<UINT *>(lock.pSurfData) = 23;
   D3DDDIARG_UNLOCK unlock{};
   CHECK(unlock_texture(&texture, &unlock) == E_OUTOFMEMORY);
   CHECK(!level.locked && !IsRectEmpty(&level.pendingUpload) && !backend.gpu[0][1]);
   device.begin();
   CHECK(prepare_texture(&texture) == E_OUTOFMEMORY);
   lock.Area = {2,1,3,2};
   CHECK(lock_texture(&texture, &lock) == S_OK);
   *static_cast<UINT *>(lock.pSurfData) = 37;
   CHECK(prepare_texture(&texture) == D3DERR_INVALIDCALL);
   CHECK(unlock_texture(&texture, &unlock) == S_OK);
   CHECK(backend.accepted == 1 && IsRectEmpty(&level.pendingUpload));
   CHECK(!std::memcmp(backend.gpu, cpu, sizeof(cpu)));
   CHECK(prepare_texture(&texture) == S_OK && backend.accepted == 1);

   UINT replacement = 51;
   D3DDDIARG_UPDATESUBRESOURCEUP up{};
   up.hResource = &texture; up.SubResourceIndex = 0; up.Flags.BoxValid = 1;
   up.DstBox = {1,0,2,1,0,1}; up.pSysMemUP = &replacement;
   backend.failures = 1;
   CHECK(update_subresource(&device, &up) == E_OUTOFMEMORY);
   CHECK(cpu[0][1] == 23 && backend.gpu[0][1] == 23);
   CHECK(update_subresource(&device, &up) == S_OK && cpu[0][1] == 51 && backend.gpu[0][1] == 51);
}

static void legacy9_initialization_contract()
{
   Adapter adapter{};
   D3DDDI_DEVICECALLBACKS callbacks{};
   D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS unusedCore{};
   s = {};
   init(&adapter, &callbacks, &unusedCore);
   adapter.vk.caps.maxImageDimension2D = 4096;

   struct {
      UINT64 before;
      D3DDDI_DEVICEFUNCS table;
      UINT64 after;
   } output{};
   output.before = output.after = UINT64_C(0xd011cab1ed011cab);
   std::memset(&output.table, 0xa5, sizeof(output.table));
   D3DDDIARG_CREATEDEVICE create{};
   create.hDevice = H<HANDLE>(0x500);
   create.Interface = D3D9_RUNTIME_INTERFACE;
   create.Version = 0x10000; // Runtime build field observed on the Switch.
   create.pDeviceFuncs = &output.table;
   create.pCallbacks = &callbacks;
   CHECK(legacy9_create_device(&adapter, &create) == S_OK);
   CHECK(create.hDevice && create.hDevice != H<HANDLE>(0x500));
   const auto &table = output.table;
   D3DCAPS9 caps{};
   D3DDDIARG_GETCAPS query{D3DDDICAPS_GETD3D9CAPS, nullptr, &caps, sizeof(caps)};
   CHECK(legacy9::get_caps(&adapter, &query) == S_OK);
   CHECK((caps.Caps & (DDCAPS_BLT | DDCAPS_NOHARDWARE | DDCAPS_BLTSTRETCH | DDCAPS_BLTFOURCC)) == DDCAPS_BLT);
   CHECK(table.pfnBlt);
   CHECK(!table.pfnCreateResource && table.pfnCreateResource2);
   CHECK(!table.pfnPresent && table.pfnPresent1);
   CHECK(!table.pfnFlush && table.pfnFlush1);
   CHECK(!table.pfnBufBlt && table.pfnBufBlt1);
   CHECK(!table.pfnTexBlt && table.pfnTexBlt1);
   CHECK(!table.pfnVolBlt && table.pfnVolBlt1);
   CHECK(table.pfnSetScissorRect && table.pfnSetRenderState && table.pfnSetTextureStageState);
   CHECK(table.pfnSetPixelShader && table.pfnSetVertexShaderFunc && table.pfnSetDepthStencil && table.pfnDestroyDevice);
   constexpr size_t used = offsetof(D3DDDI_DEVICEFUNCS, pfnTrimResidencySet) + sizeof(table.pfnTrimResidencySet);
   const auto *bytes = reinterpret_cast<const BYTE *>(&table);
   for (size_t i = used; i < sizeof(table); ++i) CHECK(bytes[i] == 0xa5);
   CHECK(output.before == UINT64_C(0xd011cab1ed011cab) && output.after == output.before);

   const HANDLE device = create.hDevice;
   CHECK(table.pfnPresent1(device, nullptr) == E_INVALIDARG);
   CHECK(table.pfnPresent1 && table.pfnFlush1 && table.pfnUpdateSubresourceUP && table.pfnCheckCounterInfo &&
         table.pfnCheckCounter && table.pfnSetMarker && table.pfnSetMarkerMode);
   D3DDDIARG_COUNTER_INFO info{};
   info.NumSimultaneousCounters = 7;
   table.pfnCheckCounterInfo(device, &info);
   CHECK(info.NumSimultaneousCounters == 0 && UINT(info.LastDeviceDependentCounter) == 0);
   D3DDDI_COUNTER_TYPE counterType{};
   UINT active = 0;
   CHECK(table.pfnCheckCounter(device, D3DDDIQUERYTYPE_EVENT, &counterType, &active, nullptr, nullptr,
                               nullptr, nullptr, nullptr, nullptr) == D3DERR_NOTAVAILABLE);
   CHECK(table.pfnFlush1(device, 0) == S_OK && table.pfnFlush1(device, D3DDDI_TRIM_MEMORY) == S_OK);
   CHECK(table.pfnSetMarkerMode(device, D3DDDIMT_NONE, 0) == S_OK && table.pfnSetMarker(device) == S_OK);
   CHECK(table.pfnSetMarkerMode(device, D3DDDIMT_PROFILE, 0) == D3DERR_NOTAVAILABLE);
   legacy9_upload_contracts(device, table);
   legacy9_retry_contract();
   legacy9_mip_edges_contract();
   legacy9_depth_resources();
   legacy9_bgra_blt_contract();
   legacy9_query_contracts();
   D3DDDIARG_SETDEPTHSTENCIL depth{};
   CHECK(table.pfnSetDepthStencil(device, &depth) == S_OK);
   CHECK(table.pfnSetPixelShader(device, nullptr) == S_OK);
   CHECK(table.pfnSetVertexShaderFunc(device, nullptr) == S_OK);
   RECT scissor{0, 0, 96, 64};
   CHECK(table.pfnSetScissorRect(device, &scissor) == S_OK);
   scissor.left = -1;
   CHECK(table.pfnSetScissorRect(device, &scissor) == D3DERR_INVALIDCALL);

   D3DDDIARG_RENDERSTATE state{D3DDDIRS_LINEPATTERN, 0};
   CHECK(table.pfnSetRenderState(device, &state) == S_OK);
   state.State = D3DDDIRS_VERTEXBLEND;
   CHECK(table.pfnSetRenderState(device, &state) == S_OK);
   for (UINT id : {196u, 197u}) {
      state = {static_cast<D3DDDIRENDERSTATETYPE>(id), UINT32_MAX};
      CHECK(table.pfnSetRenderState(device, &state) == S_OK);
      state.Value = 1;
      CHECK(table.pfnSetRenderState(device, &state) == D3DERR_NOTAVAILABLE);
   }
   Device *graphics = static_cast<legacy9::LegacyDevice *>(device)->slot.state;
   for (UINT id : {UINT(D3DRS_CULLMODE), UINT(D3DRS_SCISSORTESTENABLE),
                  UINT(D3DRS_ZWRITEENABLE), UINT(D3DRS_ZFUNC)}) {
      graphics->dirty = 0;
      if(id==D3DRS_ZWRITEENABLE) {
         state={D3DDDIRS_ZWRITEENABLE,0};CHECK(table.pfnSetRenderState(device,&state)==S_OK);graphics->dirty=0;
      }
      state = {static_cast<D3DDDIRENDERSTATETYPE>(id), 1};
      CHECK(table.pfnSetRenderState(device, &state) == S_OK);
      const UINT expected = id == D3DRS_CULLMODE || id == D3DRS_SCISSORTESTENABLE ?
                            DIRTY_RASTERIZER | DIRTY_SCISSORS : DIRTY_DEPTH_STENCIL;
      CHECK(graphics->dirty == expected);
      graphics->dirty = DIRTY_ALL;
      CHECK(table.pfnSetRenderState(device, &state) == S_OK && graphics->dirty == DIRTY_ALL);
   }
   for (UINT id : {UINT(D3DRS_CULLMODE), UINT(D3DRS_ZFUNC)}) {
      graphics->dirty = 0;
      state = {static_cast<D3DDDIRENDERSTATETYPE>(id), UINT_MAX};
      CHECK(table.pfnSetRenderState(device, &state) == E_INVALIDARG && !graphics->dirty);
   }
   D3DDDIARG_TEXTURESTAGESTATE stage{0, D3DDDITSS_MAXANISOTROPY, 1};
   CHECK(table.pfnSetTextureStageState(device, &stage) == S_OK);
   stage = {1, D3DDDITSS_COLOROP, D3DTOP_DISABLE};
   CHECK(table.pfnSetTextureStageState(device, &stage) == S_OK);
   stage.Stage = UINT_MAX;
   CHECK(table.pfnSetTextureStageState(device, &stage) == E_INVALIDARG);
   CHECK(table.pfnDestroyDevice(device) == S_OK);
   CHECK(s.ktCreates == 1 && s.contexts == s.deadContexts && s.devices == s.deadDevices &&
         s.queues == s.deadQueues && s.objects == s.deadObjects && !s.errors);
   std::puts("PASS: D3D9 WDDM 1.3 upload, trim, counter and marker callbacks; padded overlap and deferred mip upload retry (CPU substitutes)");
   std::puts("PASS: D3D9 WDDM2 device table, fixed-function initialization and teardown (CPU substitutes)");
}

void device_contracts()
{
   legacy9_initialization_contract();
   for (bool withVideo : {false, true}) {
      Adapter adapter; D3DDDI_DEVICECALLBACKS kt = {};
      D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS oldCore = {};
      s = {}; init(&adapter, &kt, &oldCore);
      adapter.vk.caps.nonSeamlessCubeMap = withVideo; // Exercise both feature-chain configurations.
      D3D11DDI_CORELAYER_DEVICECALLBACKS core = {};
      core.pfnSetErrorCb = oldCore.pfnSetErrorCb;
      struct { UINT64 before; D3D11_1DDI_DEVICEFUNCS table; UINT64 after; } table = {};
      table.before = table.after = 0x12345678;
      constexpr size_t dxgi_size = sizeof(DXGI1_2_DDI_BASE_FUNCTIONS);
      alignas(DXGI1_2_DDI_BASE_FUNCTIONS) BYTE dxgi[dxgi_size + 16]; std::memset(dxgi, 0xcc, sizeof(dxgi));
      alignas(DeviceSlot) BYTE storage[sizeof(DeviceSlot)]; std::memset(storage, 0xab, sizeof(storage));
      PFND3D10DDI_RETRIEVESUBOBJECT retrieve = nullptr;
      D3D10DDIARG_CREATEDEVICE args = {};
      args.hDrvDevice = {storage}; args.hRTDevice = {H<HANDLE>(0x500)}; args.hRTCoreLayer = {H<HANDLE>(0x300)};
      args.Interface = D3D11_1_DDI_INTERFACE_VERSION;
      args.pKTCallbacks = &kt; args.p11UMCallbacks = &core; args.p11_1DeviceFuncs = &table.table;
      args.DXGIBaseDDI.pDXGIDDIBaseFunctions3 = reinterpret_cast<DXGI1_2_DDI_BASE_FUNCTIONS *>(dxgi + 8);
      args.ppfnRetrieveSubObject = &retrieve;
      D3D10DDIARG_CALCPRIVATEDEVICESIZE size = {args.Interface, 0, 0};
      if (withVideo) {
         adapter.vk.caps.maintenance5 = true;
         adapter.vk.caps.formatA8 = true;
         adapter.videoEnabled = true;
         adapter.videoFirmware.resize(128000);
      }
      CHECK(CalcPrivateDeviceSize({&adapter}, &size) == sizeof(DeviceSlot));
      CHECK(CreateDevice({&adapter}, &args) == S_OK && s.ktCreates == 1 && !s.coreCreates && retrieve);
      CHECK(s.maintenance5Requested == withVideo && D(args.hDrvDevice)->hasA8 == withVideo);
      CHECK(s.nonSeamlessQueried == withVideo && s.nonSeamlessRequested == withVideo && s.nonSeamlessEnabled == withVideo);
      for (unsigned i=0;i<8;++i) CHECK(dxgi[i] == 0xcc && dxgi[dxgi_size+8+i] == 0xcc);
      CHECK(!args.DXGIBaseDDI.pDXGIDDIBaseFunctions3->pfnPresentMultiplaneOverlay);
      struct { UINT64 before; D3D11_1DDI_VIDEODEVICEFUNCS table; UINT64 after; } video = {};
      video.before = video.after = 0x12345678;
      D3D11_1DDI_VIDEO_INPUT input = {FALSE,&video.table};
      BYTE output[3] = {0xa5,0xa5,0xa5};
      if (!withVideo) {
         CHECK(retrieve(args.hDrvDevice, D3D11_1DDI_VIDEO_FUNCTIONS, sizeof(input), &input, 1,
                        output+1) == E_NOINTERFACE);
         CHECK(!video.table.pfnCreateVideoDecoder && output[1] == 0xa5);
         table.table.pfnDestroyDevice(args.hDrvDevice);
         continue;
      }
      CHECK(retrieve(args.hDrvDevice, D3D11_1DDI_VIDEO_FUNCTIONS, sizeof(input), &input,
                     sizeof(video.table), output+1) == E_INVALIDARG);
      CHECK(!video.table.pfnCreateVideoDecoder && output[1] == 0xa5);
      CHECK(retrieve(args.hDrvDevice, D3D11_1DDI_VIDEO_FUNCTIONS, sizeof(input), &input, 1, output+1) == S_OK);
      CHECK(output[0] == 0xa5 && output[1] == 0 && output[2] == 0xa5);
      CHECK(video.table.pfnCreateVideoDecoder && !video.table.pfnVideoProcessorBlt);
      UINT profiles = 0; video.table.pfnGetVideoDecoderProfileCount(args.hDrvDevice, &profiles); CHECK(profiles == 1);
      input.Relocate = TRUE;
      CHECK(retrieve(args.hDrvDevice, D3D11_1DDI_VIDEO_FUNCTIONS, sizeof(input), &input, 1, output+1) == S_OK);
      CHECK(video.before == video.after && video.before == 0x12345678);
      CHECK(table.before == table.after && table.before == 0x12345678);
      table.table.pfnDestroyDevice(args.hDrvDevice);
      CHECK(s.contexts == s.deadContexts && s.queues == s.deadQueues && s.devices == s.deadDevices &&
            s.objects == s.deadObjects && !s.errors);
   }
   for (UINT failure = 0; failure <= 8; ++failure) {
      Adapter adapter; D3DDDI_DEVICECALLBACKS kt = {};
      D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS core = {};
      s = {}; s.failure = failure; s.modern = true; init(&adapter, &kt, &core);
      struct { UINT64 before; D3DWDDM2_0DDI_DEVICEFUNCS table; UINT64 after; } table = {};
      struct { UINT64 before; DXGI1_4_DDI_BASE_FUNCTIONS table; UINT64 after; } dxgi = {};
      table.before = table.after = dxgi.before = dxgi.after = UINT64_C(0x123456789abcdef0);
      alignas(DeviceSlot) BYTE storage[sizeof(DeviceSlot)]; std::memset(storage, 0xab, sizeof(storage));
      PFND3D10DDI_RETRIEVESUBOBJECT subobject = nullptr;
      D3D10DDIARG_CREATEDEVICE args = {};
      args.hDrvDevice = {storage}; args.hRTDevice = {H<HANDLE>(0x500)}; args.hRTCoreLayer = {H<HANDLE>(0x300)};
      args.Interface = D3DWDDM2_0_DDI_INTERFACE_VERSION; args.Version = D3DWDDM2_0_DDI_BUILD_VERSION << 16;
      args.pKTCallbacks = &kt; args.pWDDM2_0UMCallbacks = &core; args.pWDDM2_0DeviceFuncs = &table.table;
      args.DXGIBaseDDI.pDXGIDDIBaseFunctions5 = &dxgi.table; args.ppfnRetrieveSubObject = &subobject;
      D3D10DDIARG_CALCPRIVATEDEVICESIZE size = {args.Interface, args.Version, 0};
      CHECK(CalcPrivateDeviceSize({&adapter}, &size) == sizeof(DeviceSlot));
      if (!failure) {
         size.Flags = 2 << D3D11DDI_CREATEDEVICE_FLAG_3DPIPELINESUPPORT_SHIFT;
         CHECK(!CalcPrivateDeviceSize({&adapter}, &size)); args.Flags = size.Flags;
         CHECK(CreateDevice({&adapter}, &args) == DXGI_ERROR_UNSUPPORTED && storage[0] == 0xab && !s.coreCreates);
         args.Flags = 0; args.Version -= 0x10000;
         CHECK(CreateDevice({&adapter}, &args) == DXGI_ERROR_UNSUPPORTED && !s.coreCreates);
         args.Version += 0x10000;
         auto cb = core.pfnCreateContextVirtualCb; core.pfnCreateContextVirtualCb = nullptr;
         CHECK(CreateDevice({&adapter}, &args) == DXGI_ERROR_UNSUPPORTED && !s.ktCreates);
         core.pfnCreateContextVirtualCb = cb;
      }
      HRESULT hr = CreateDevice({&adapter}, &args);
      CHECK((SUCCEEDED(hr) == !failure) && s.coreCreates == 1 && !s.ktCreates);
      if (!failure) {
         auto *dev = D(args.hDrvDevice);
         CHECK(dev->hContext == H<HANDLE>(0x400) && dev->createContextVirtual == core.pfnCreateContextVirtualCb);
         CHECK(table.table.pfnDestroyDevice && table.table.pfnFlush && table.table.pfnCreateQuery);
         CHECK(dxgi.table.pfnPresentMultiplaneOverlay1 && dxgi.table.pfnTrimResidencySet && subobject);
         BYTE output[16]; std::memset(output, 0xcc, sizeof(output));
         CHECK(subobject(args.hDrvDevice, D3DWDDM2_0DDI_VIDEO_FUNCTIONS, 0, nullptr, sizeof(output), output) == E_NOINTERFACE);
         CHECK(output[0] == 0xcc && output[15] == 0xcc);
         table.table.pfnDestroyDevice(args.hDrvDevice);
      } else CHECK(!table.table.pfnDraw && !dxgi.table.pfnPresent && !subobject);
      CHECK(table.before == table.after && table.before == dxgi.before && dxgi.before == dxgi.after);
      CHECK(s.contexts == s.deadContexts && s.queues == s.deadQueues && s.devices == s.deadDevices &&
            s.objects == s.deadObjects && !s.errors);
   }
   std::puts("PASS: full WDDM2 device creation pairs typed core context/3D+copy flags with DXGI1.4 MPO1; no legacy callback, higher-FL or old-build admission; eight failures unwind and leave tables untouched (CPU control)");
}
