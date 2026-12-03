/* SPDX-License-Identifier: MIT
 * Real runtime owner implementation with two independent callback devices.
 */
#include "tgd3d.h"
#include "tgd3d_legacy9.h"
#include "vulkan/util/vk_internal_exts.h"
#include "vulkan/util/vk_wsi_win32_memory.h"
#include "nouveau/vulkan/nvkmd/windows/allocation_abi.h"
#include "nouveau/vulkan/nvkmd/windows/display_abi.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static BYTE metadata[72], bytes[8192];
static tg_gpu_linear_allocation_request allocation;
static uint64_t pagingValues[2];
static const wsi_win32_memory *owners[2];
static unsigned allocations, deallocations, maps, frees, locks, unlocks, waits, presents;
static HRESULT presentStatus;
static HRESULT primaryError;
static D3DDDIFORMAT primaryFormat;
static UINT primaryWidth, primaryHeight, primaryPitch, primaryRotation, primaryModeRotation;
static uint64_t primaryBytes;
static unsigned displayQueryFault;
static HRESULT APIENTRY display_query(HANDLE h,const D3DDDICB_QUERYADAPTERINFO *query)
{
   CHECK(h&&query->PrivateDriverDataSize==sizeof(tg_gpu_adapter_display_info));
   auto *adapter=static_cast<Adapter *>(h);
   auto *out=static_cast<tg_gpu_adapter_display_info *>(query->pPrivateDriverData);
   CHECK(out->engines.resource.base.version==1&&out->engines.resource.base.size==48);
   if(displayQueryFault==1)return E_NOINTERFACE;
   auto &base=out->engines.resource.base;
   base.vendor=0x10de;base.chipset=0x12e;base.flags=3;
   base.luid_low=(UINT)adapter->luid;base.luid_high=(INT)(adapter->luid>>32);
   if(displayQueryFault==2)return S_OK; /* old KMD leaves trailer zero */
   out->display={TG_DISPLAY_QUERY_ABI,16,TG_DISPLAY_QUERY_DP_SST,3};
   if(displayQueryFault==3)out->display.flags=0; /* Lite / absent resources */
   if(displayQueryFault==4)out->display.size=12;
   if(displayQueryFault==5)++base.luid_low;
   if(displayQueryFault==6)out->display.modes=0;
   if(displayQueryFault==7)base.flags=1;
   return S_OK;
}
static void display_capability(Adapter &adapter)
{
   static D3DDDI_ADAPTERCALLBACKS callbacks={};callbacks.pfnQueryAdapterInfoCb=display_query;
   adapter.callbacks=&callbacks;adapter.hRTAdapter=&adapter;displayQueryFault=0;
}
static unsigned primaryImages, primaryModes;
static unsigned primaryFailureStep, primaryAllocations, primaryResidents, expectedPrimaryDeallocations;
static VkResult primaryFailure;
static HRESULT primaryRuntimeFailure;
static bool ignoreImport;
static HANDLE rt_device(unsigned i) { return (HANDLE)(uintptr_t)(0x100 + i); }
static HANDLE rt_resource(unsigned i) { return (HANDLE)(uintptr_t)(0x200 + i); }
static unsigned index(HANDLE h) { CHECK(h == rt_device(0) || h == rt_device(1)); return (uintptr_t)h - 0x100; }

static void init(Device *dev, Adapter *adapter, unsigned i)
{
   dev->adapter = adapter; dev->nvk = true; dev->hRTDevice.handle = rt_device(i);
   adapter->luid = 0x112233;
   adapter->vk.caps.memory.memoryTypeCount = 1;
   adapter->vk.caps.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
   dev->vkdev = (VkDevice)(uintptr_t)(i + 1);
   auto &cb = dev->kt;
   cb.pfnCreateContextVirtualCb = [](HANDLE h, D3DDDICB_CREATECONTEXTVIRTUAL *a) APIENTRY -> HRESULT {
      a->hContext = (HANDLE)(uintptr_t)(0x300 + index(h)); return S_OK;
   };
   cb.pfnDestroyContextCb = [](HANDLE h, const D3DDDICB_DESTROYCONTEXT *a) APIENTRY -> HRESULT {
      CHECK(a->hContext == (HANDLE)(uintptr_t)(0x300 + index(h))); return S_OK;
   };
   cb.pfnCreatePagingQueueCb = [](HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *a) APIENTRY -> HRESULT {
      unsigned n = index(h); a->hPagingQueue = 0x40 + n; a->hSyncObject = 0x50 + n;
      a->FenceValueCPUVirtualAddress = &pagingValues[n]; return S_OK;
   };
   cb.pfnDestroyPagingQueueCb = [](HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *a) APIENTRY -> HRESULT {
      CHECK(a->hPagingQueue == 0x40 + index(h)); return S_OK;
   };
   cb.pfnAllocateCb = [](HANDLE h, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(index(h) == 0 && a->hResource == rt_resource(0) && a->NumAllocations == 1);
      CHECK(a->PrivateDriverDataSize == sizeof(metadata));
      CHECK(a->pAllocationInfo2->PrivateDriverDataSize == sizeof(allocation));
      memcpy(metadata, a->pPrivateDriverData, sizeof(metadata));
      memcpy(&allocation, a->pAllocationInfo2->pPrivateDriverData, sizeof(allocation));
      CHECK(allocation.Width == 65 && allocation.Height == 17 && allocation.Pitch == 384);
      CHECK(allocation.Buffer.bytes == sizeof(bytes));
      a->pAllocationInfo2->hAllocation = 0x60; ++allocations; return S_OK;
   };
   cb.pfnDeallocateCb = [](HANDLE h, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(a->hResource == rt_resource(index(h)) && !a->NumAllocations && !a->HandleList);
      ++deallocations; return S_OK;
   };
   cb.pfnMakeResidentCb = [](HANDLE h, D3DDDI_MAKERESIDENT *a) APIENTRY -> HRESULT {
      CHECK(a->hPagingQueue == 0x40 + index(h) && a->NumAllocations == 1);
      CHECK(*a->AllocationList == 0x60 + index(h));
      a->PagingFenceValue = 7; return E_PENDING;
   };
   cb.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE h,
         const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *a) APIENTRY -> HRESULT {
      unsigned n = index(h); CHECK(a->ObjectCount == 1 && *a->ObjectHandleArray == 0x50 + n);
      pagingValues[n] = *a->FenceValueArray; ++waits; return S_OK;
   };
   cb.pfnMapGpuVirtualAddressCb = [](HANDLE h, D3DDDI_MAPGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
      CHECK(a->hPagingQueue == 0x40 + index(h) && a->hAllocation == 0x60 + index(h));
      CHECK(a->BaseAddress == 0x100000 && a->SizeInPages == 2 && !a->OffsetInPages);
      a->VirtualAddress = a->BaseAddress; a->PagingFenceValue = 8; ++maps; return E_PENDING;
   };
   cb.pfnFreeGpuVirtualAddressCb = [](HANDLE h, const D3DDDICB_FREEGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
      index(h); CHECK(a->BaseAddress == 0x100000 && a->Size == sizeof(bytes)); ++frees; return S_OK;
   };
   cb.pfnLock2Cb = [](HANDLE h, D3DDDICB_LOCK2 *a) APIENTRY -> HRESULT {
      CHECK(a->hAllocation == 0x60 + index(h)); a->pData = bytes; ++locks; return S_OK;
   };
   cb.pfnUnlock2Cb = [](HANDLE h, const D3DDDICB_UNLOCK2 *a) APIENTRY -> HRESULT {
      CHECK(a->hAllocation == 0x60 + index(h)); ++unlocks; return S_OK;
   };
   dev->vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *r) VKAPI_CALL {
      *r = {sizeof(bytes), 4096, 1};
   };
   dev->vk.AllocateMemory = [](VkDevice vkdev, const VkMemoryAllocateInfo *a,
                              const VkAllocationCallbacks *, VkDeviceMemory *memory) VKAPI_CALL {
      unsigned n = (uintptr_t)vkdev - 1;
      CHECK(a->memoryTypeIndex == 0 && a->allocationSize == sizeof(bytes));
      const auto *import = static_cast<const wsi_memory_allocate_info *>(a->pNext);
      CHECK(import->sType == VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA && import->win32_imported);
      *memory = (VkDeviceMemory)(uintptr_t)(n + 1);
      if (ignoreImport) return VK_SUCCESS;
      const auto *owner = import->win32_memory;
      CHECK(owner->adapter_luid == 0x112233 && owner->allocation == 0x60 + n);
      owner->retain(owner->context); owners[n] = owner;
      CHECK(owner->map_gpu(owner->context, 0x100000, 0, sizeof(bytes), 0, false,
                            0x100000, sizeof(bytes)) == VK_SUCCESS);
      void *cpu = nullptr; CHECK(owner->map_cpu(owner->context, &cpu) == VK_SUCCESS && cpu == bytes);
      *import->win32_imported = true;
      return VK_SUCCESS;
   };
   dev->vk.FreeMemory = [](VkDevice vkdev, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL {
      unsigned n = (uintptr_t)vkdev - 1;
      if (owners[n]) {
         const auto *owner = owners[n];
         CHECK(owner->free_gpu(owner->context, 0x100000, sizeof(bytes)) == VK_SUCCESS);
         owner->unmap_cpu(owner->context); owner->release(owner->context); owners[n] = nullptr;
      }
   };
   dev->vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize offset) VKAPI_CALL {
      CHECK(!offset); return VK_SUCCESS;
   };
   CHECK(SUCCEEDED(runtime_device_create(dev)));
}

static void primary_creation_contract()
{
   const struct {
      unsigned step;
      VkResult vulkan;
      HRESULT runtime, expected;
   } cases[] = {
      {0, VK_SUCCESS, S_OK, S_OK},
      {1, VK_ERROR_OUT_OF_HOST_MEMORY, S_OK, E_OUTOFMEMORY},
      {1, VK_ERROR_OUT_OF_DEVICE_MEMORY, S_OK, E_OUTOFMEMORY},
      {2, VK_ERROR_OUT_OF_HOST_MEMORY, S_OK, E_OUTOFMEMORY},
      {2, VK_ERROR_OUT_OF_DEVICE_MEMORY, S_OK, E_OUTOFMEMORY},
      {3, VK_ERROR_OUT_OF_HOST_MEMORY, S_OK, E_OUTOFMEMORY},
      {3, VK_ERROR_OUT_OF_DEVICE_MEMORY, S_OK, E_OUTOFMEMORY},
      {4, VK_SUCCESS, D3DDDIERR_OUTOFVIDEOMEMORY, E_OUTOFMEMORY},
      {4, VK_SUCCESS, D3DDDIERR_DEVICEREMOVED, D3DDDIERR_DEVICEREMOVED},
      {5, VK_SUCCESS, D3DDDIERR_OUTOFVIDEOMEMORY, E_OUTOFMEMORY},
      {5, VK_SUCCESS, D3DDDIERR_DEVICEREMOVED, D3DDDIERR_DEVICEREMOVED},
      {6, VK_SUCCESS, E_INVALIDARG, D3DDDIERR_DEVICEREMOVED},
      {6, VK_SUCCESS, E_OUTOFMEMORY, D3DDDIERR_DEVICEREMOVED},
      {6, VK_SUCCESS, D3DDDIERR_OUTOFVIDEOMEMORY, D3DDDIERR_DEVICEREMOVED},
   };
   for (UINT output : {0u, 1u, 2u})
   for (UINT rotation = D3DDDI_ROTATION_IDENTITY; rotation <= D3DDDI_ROTATION_270; rotation++)
   for (bool nonprerotated : {false, true})
   for (bool alpha : {false, true}) for (bool opened : {false, true})
   for (bool legacy9 : {false, true})
   for (bool optional : {false, true}) for (const auto &failure : cases) {
      if (legacy9 && (opened || optional || nonprerotated))
         continue; /* D3D9 creates its own mandatory, runtime-oriented primary. */
      if (output && rotation != D3DDDI_ROTATION_IDENTITY)
         continue; /* External SST initially exposes identity only. */
      if (opened && optional)
         continue; /* OpenResource has no primary descriptor output. */
      if (opened && failure.step == 4)
         continue; /* Opening receives its allocation from the runtime. */
      Adapter adapter; Device dev;
      pagingValues[0] = 0;
      init(&dev, &adapter, 0);
      legacy9::LegacyDevice legacy;
      legacy.slot.state = &dev;
      if (legacy9) {
         dev.caps = &adapter.vk.caps;
         adapter.vk.caps.maxImageDimension2D = 16384;
         dev.interfaceVersion = D3D9_RUNTIME_INTERFACE;
         dev.runtimeQueueAccepted = true;
         dev.hRTCoreLayer.handle = &legacy;
      }
      if(output)display_capability(adapter);
      primaryError = S_OK;
      primaryFormat = alpha ? D3DDDIFMT_A8R8G8B8 : D3DDDIFMT_X8R8G8B8;
      primaryRotation = nonprerotated ? D3DDDI_ROTATION_IDENTITY : rotation;
      primaryModeRotation = rotation;
      const bool quarter = primaryRotation == D3DDDI_ROTATION_90 || primaryRotation == D3DDDI_ROTATION_270;
      primaryWidth = output ? (output == 1 ? 1280 : 1920) : quarter ? 1280 : 720;
      primaryHeight = output ? (output == 1 ? 720 : 1080) : quarter ? 720 : 1280;
      primaryPitch = primaryWidth * 4;
      primaryBytes = uint64_t(primaryPitch) * primaryHeight;
      primaryImages = primaryModes = 0;
      primaryAllocations = primaryResidents = 0;
      primaryFailureStep = failure.step; primaryFailure = failure.vulkan;
      primaryRuntimeFailure = failure.runtime;
      expectedPrimaryDeallocations = deallocations + (failure.step != 4);
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER core, HRESULT hr) APIENTRY {
         CHECK(!primaryImages && !owners[0] && deallocations == expectedPrimaryDeallocations);
         primaryError = hr;
         if (core.handle) static_cast<legacy9::LegacyDevice *>(core.handle)->error = hr;
      };
      dev.kt.pfnAllocateCb = [](HANDLE h, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hResource == rt_resource(0) && a->NumAllocations == 1);
         CHECK(!a->PrivateDriverDataSize && a->pAllocationInfo2->Flags.Primary);
         CHECK(a->pAllocationInfo2->PrivateDriverDataSize == sizeof(tg_gpu_primary_allocation_request));
         const auto &r = *static_cast<const tg_gpu_primary_allocation_request *>(a->pAllocationInfo2->pPrivateDriverData);
         CHECK(r.Buffer.flags == (TG_GPU_ALLOCATION_CPU_VISIBLE | TG_GPU_ALLOCATION_DISPLAY_PRIMARY));
         CHECK(r.Format == primaryFormat && r.Width == primaryWidth && r.Height == primaryHeight);
         CHECK(r.Pitch == primaryPitch && r.Buffer.bytes == primaryBytes && r.Rotation == primaryRotation);
         CHECK(r.ModeRotation == primaryModeRotation);
         ++primaryAllocations;
         if (primaryFailureStep == 4)
            return primaryRuntimeFailure;
         a->pAllocationInfo2->hAllocation = 0x60; return S_OK;
      };
      dev.kt.pfnMakeResidentCb = [](HANDLE h, D3DDDI_MAKERESIDENT *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hPagingQueue == 0x40 && *a->AllocationList == 0x60);
         ++primaryResidents;
         if (primaryFailureStep == 5)
            return primaryRuntimeFailure;
         a->PagingFenceValue = 7; return E_PENDING;
      };
      dev.kt.pfnSetDisplayModeCb = [](HANDLE h, D3DDDICB_SETDISPLAYMODE *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hPrimaryAllocation == 0x60); ++primaryModes; return S_OK;
      };
      dev.kt.pfnMapGpuVirtualAddressCb = [](HANDLE h, D3DDDI_MAPGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hAllocation == 0x60 && a->SizeInPages == primaryBytes / 4096);
         CHECK(a->BaseAddress == 0x100000 && !a->OffsetInPages);
         a->VirtualAddress = a->BaseAddress; return S_OK;
      };
      dev.kt.pfnFreeGpuVirtualAddressCb = [](HANDLE h, const D3DDDICB_FREEGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->BaseAddress == 0x100000 && a->Size == primaryBytes);
         return primaryFailureStep == 6 ? primaryRuntimeFailure : S_OK;
      };
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *a, const VkAllocationCallbacks *, VkImage *image) VKAPI_CALL {
         CHECK(a->format == VK_FORMAT_B8G8R8A8_UNORM && a->tiling == VK_IMAGE_TILING_LINEAR);
         CHECK(a->extent.width == primaryWidth && a->extent.height == primaryHeight && a->initialLayout == VK_IMAGE_LAYOUT_PREINITIALIZED);
         const auto *wsi = static_cast<const wsi_image_create_info *>(a->pNext);
         CHECK(wsi->sType == VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA && wsi->scanout && wsi->win32_row_pitch == primaryPitch);
         if (primaryFailureStep == 1)
            return primaryFailure;
         *image = (VkImage)0x22; ++primaryImages; return VK_SUCCESS;
      };
      dev.vk.GetImageSubresourceLayout = [](VkDevice, VkImage, const VkImageSubresource *, VkSubresourceLayout *out) VKAPI_CALL {
         *out = {0, primaryBytes, primaryPitch, primaryBytes, primaryBytes};
      };
      dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *out) VKAPI_CALL { *out = {primaryBytes, 4096, 1}; };
      dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *a, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
         CHECK(a->allocationSize == primaryBytes && a->memoryTypeIndex == 0);
         if (primaryFailureStep == 2)
            return primaryFailure;
         const auto *wsi = static_cast<const wsi_memory_allocate_info *>(a->pNext);
         const auto *owner = wsi->win32_memory;
         CHECK(owner->allocation == 0x60 && owner->size == primaryBytes);
         if (owner->version == WSI_WIN32_MEMORY_RUNTIME_VERSION) {
            CHECK(owner->runtime_device == rt_device(0) && !owner->kernel_resource);
            *wsi->win32_written_allocation = owner->allocation;
         }
         CHECK(owner->map_gpu(owner->context, 0x100000, 0, primaryBytes, 0, false, 0x100000, primaryBytes) == VK_SUCCESS);
         owner->retain(owner->context); owners[0] = owner;
         *wsi->win32_imported = true; *out = (VkDeviceMemory)1; return VK_SUCCESS;
      };
      dev.vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize offset) VKAPI_CALL {
         CHECK(!offset); return primaryFailureStep == 3 ? primaryFailure : VK_SUCCESS;
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL {
         const auto *owner = owners[0];
         CHECK(owner);
         const VkResult result = owner->free_gpu(owner->context, 0x100000, primaryBytes);
         CHECK((result == VK_SUCCESS) == (primaryFailureStep != 6));
         owner->release(owner->context); owners[0] = nullptr;
      };
      dev.vk.DestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(image == (VkImage)0x22); --primaryImages; };
      D3D10DDI_MIPINFO mip = {primaryWidth, primaryHeight, 1, primaryWidth, primaryHeight, 1};
      DXGI_DDI_PRIMARY_DESC primary = {};
      primary.Flags = (optional ? DXGI_DDI_PRIMARY_OPTIONAL : 0) |
         (nonprerotated ? DXGI_DDI_PRIMARY_NONPREROTATED : 0);
      /* DriverFlags is an output, including when the caller reuses a
       * descriptor that previously requested copy-style presentation. */
      primary.DriverFlags = DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT;
      primary.ModeDesc.Width = output ? primaryWidth : 720; primary.ModeDesc.Height = output ? primaryHeight : 1280;
      primary.ModeDesc.Format = alpha ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8X8_UNORM;
      primary.ModeDesc.Rotation = static_cast<DXGI_DDI_MODE_ROTATION>(rotation);
      primary.ModeDesc.RefreshRate = {60, 1};
      D3D10DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.pPrimaryDesc = &primary;
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.Format = primary.ModeDesc.Format; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
      alignas(Resource) unsigned char storage[sizeof(Resource)];
      D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
      tg_gpu_primary_allocation_request standard = {
         {TG_GPU_ALLOCATION_ABI, TG_GPU_ALLOCATION_CPU_VISIBLE | TG_GPU_ALLOCATION_DISPLAY_PRIMARY, primaryBytes},
         primaryFormat, {60, 1}, primaryRotation, primaryWidth, primaryHeight, primaryPitch, rotation};
      D3DDDI_OPENALLOCATIONINFO allocation = {};
      allocation.hAllocation = 0x60; allocation.pPrivateDriverData = &standard;
      allocation.PrivateDriverDataSize = sizeof(standard);
      D3D10DDIARG_OPENRESOURCE open = {}; open.NumAllocations = 1; open.pOpenAllocationInfo = &allocation;
      D3DDDI_DEVICEFUNCS legacyTable{}; legacy9::install_resource_functions(&legacyTable);
      legacy.graphics = table;
      D3DDDI_SURFACEINFO legacyInfo{};
      legacyInfo.Width = primaryWidth; legacyInfo.Height = primaryHeight; legacyInfo.Depth = 1;
      D3DDDIARG_CREATERESOURCE2 legacyDesc{};
      legacyDesc.Format = primaryFormat; legacyDesc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      legacyDesc.SurfCount = 1; legacyDesc.pSurfList = &legacyInfo;
      legacyDesc.Flags.Primary = legacyDesc.Flags.NotLockable = 1;
      legacyDesc.RefreshRate = {60, 1}; legacyDesc.Rotation = static_cast<D3DDDI_ROTATION>(rotation);
      if (legacy9 && !failure.step) {
         for (UINT invalid = 0; invalid < 7; ++invalid) {
            auto bad = legacyDesc; bad.hResource = rt_resource(0);
            switch (invalid) {
            case 0: bad.Rotation = static_cast<D3DDDI_ROTATION>(0); break;
            case 1: bad.VidPnSourceId = 1; break;
            case 2: bad.Pool = D3DDDIPOOL_SYSTEMMEM; break;
            case 3: bad.Format = D3DDDIFMT_R5G6B5; break;
            case 4: bad.MultisampleType = D3DDDIMULTISAMPLE_2_SAMPLES; break;
            case 5: bad.Flags.MatchGdiPrimary = 1; break;
            case 6: bad.SurfCount = 2; break;
            }
            // Unsupported primary layouts must fail before allocating or
            // changing scanout, without publishing a driver resource handle.
            CHECK(FAILED(legacyTable.pfnCreateResource2(&legacy, &bad)));
            CHECK(bad.hResource == rt_resource(0) && !legacy.surfaces && !primaryAllocations && !primaryModes);
         }
      }
      auto create_or_open = [&] {
         if (legacy9) {
            legacyDesc.hResource = rt_resource(0);
            const HRESULT hr = legacyTable.pfnCreateResource2(&legacy, &legacyDesc);
            CHECK(hr == primaryError);
            if (FAILED(hr)) CHECK(legacyDesc.hResource == rt_resource(0) && !legacy.surfaces);
         } else if (opened) table.pfnOpenResource({&dev}, &open, {storage}, {rt_resource(0)});
         else table.pfnCreateResource({&dev}, &desc, {storage}, {rt_resource(0)});
      };
      create_or_open();
      if (failure.step && failure.step != 6) {
         CHECK(primaryError == failure.expected && !primaryImages && !owners[0]);
         CHECK(FAILED(dev.lost) == (failure.expected == D3DDDIERR_DEVICEREMOVED));
         if (FAILED(dev.lost)) {
            const unsigned a = primaryAllocations, r = primaryResidents;
            create_or_open();
            CHECK(primaryError == D3DDDIERR_DEVICEREMOVED && primaryAllocations == a && primaryResidents == r);
         }
         runtime_device_destroy(&dev);
         continue;
      }
      CHECK(primaryError == S_OK && primaryImages == 1);
      if (!opened && !legacy9)
         CHECK(primary.DriverFlags == 0);
      auto *res = legacy9 ? R(static_cast<legacy9::Surface *>(legacyDesc.hResource)->resource()) :
         reinterpret_cast<Resource *>(storage);
      CHECK(res->format == desc.Format && res->primary && res->pitch == primaryPitch);
      CHECK(res->width == primaryWidth && res->height == primaryHeight);
      CHECK(!primaryModes); // Creating the primary cannot select scanout.
      CHECK(SUCCEEDED(runtime_set_display_mode(res->storage.runtime, &dev, 0)) && primaryModes == 1);
      if (legacy9) {
         CHECK(legacyTable.pfnDestroyResource(&legacy, legacyDesc.hResource) == (failure.step == 6 ? failure.expected : S_OK));
         CHECK(!legacy.surfaces);
      } else table.pfnDestroyResource({&dev}, {storage});
      CHECK(!primaryImages && !owners[0] && primaryError == (failure.step == 6 ? failure.expected : S_OK));
      CHECK(FAILED(dev.lost) == (failure.step == 6));
      CHECK(!dev.removalOnlyErrors);
      if(output&&!failure.step&&!opened&&!optional&&alpha&&nonprerotated) {
         const unsigned allocated=primaryAllocations;
         for(displayQueryFault=1;displayQueryFault<=7;++displayQueryFault) {
            RuntimeResource *bad=nullptr;UINT w=0,h=0,pitch=0;
            CHECK(runtime_primary_create(&dev,&desc,{rt_resource(0)},&bad,&w,&h,&pitch)==DXGI_ERROR_UNSUPPORTED);
            CHECK(!bad&&primaryAllocations==allocated&&!owners[0]&&!primaryImages);
         }
         displayQueryFault=0;
      }
      if (!failure.step && !optional && alpha && nonprerotated && rotation == D3DDDI_ROTATION_90) {
         dev.interfaceVersion = D3D10_0_7_DDI_INTERFACE_VERSION;
         dev.runtimeQueueAccepted = true;
         create_or_open();
         CHECK(SUCCEEDED(dev.lost) && res->storage.writtenAllocation == 0x60);
         CHECK(runtime_is_primary(res->storage.runtime) && runtime_is_displayable(res->storage.runtime));
         table.pfnDestroyResource({&dev}, {storage});
         CHECK(!primaryImages && !owners[0]);
      }
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: ARGB/XRGB four-direction primary Create/OpenResource and NONPREROTATED modes, exact pitch/extent, imported GPU VA and teardown (CPU control)");
   std::puts("PASS: legacy9 primary creation uses the common panel/dock allocation and cleanup; unsupported layouts fail before allocation or scanout (CPU control)");
   std::puts("PASS: external 720p/1080p identity primary Create/Open, full byte ranges, old-KMD/Lite/malformed capability opt-out before allocation (CPU control)");
   std::puts("PASS: accepted optional/mandatory primaries publish direct-scanout DriverFlags without stale NO_SCANOUT (CPU control)");
   std::puts("PASS: four display-mode angles use explicit DC orientation; NONPREROTATED retains identity storage (CPU control)");
   std::puts("PASS: primary Create/OpenResource propagate image/import/bind OOM and runtime removal after releasing partial ownership (CPU control)");
   std::puts("PASS: DestroyResource reports only device removal for GPU-VA release failures, after cleanup; Create/OpenResource OOM stays recoverable (CPU control)");

   /* DXGI must receive its DDI opt-out, before any scanout allocation exists.
    * Returning a normal DXGI API error or S_OK here prevents rotated Blt. */
   for (UINT rotation = DXGI_DDI_MODE_ROTATION_ROTATE90;
        rotation <= DXGI_DDI_MODE_ROTATION_ROTATE270; ++rotation)
   for (UINT optional : {0u, (UINT)DXGI_DDI_PRIMARY_OPTIONAL}) {
      Adapter adapter; Device dev; init(&dev, &adapter, 0);
      primaryError = S_OK;
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { primaryError = hr; };
      dev.kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *) VKAPI_CALL {
         CHECK(false); return VK_ERROR_DEVICE_LOST;
      };
      const bool quarter = rotation != DXGI_DDI_MODE_ROTATION_ROTATE180;
      /* Deliberately wrong extent for the requested storage rotation. */
      D3D10DDI_MIPINFO mip = {quarter ? 720u : 1280u, quarter ? 1280u : 720u, 1, 0, 0, 1};
      DXGI_DDI_PRIMARY_DESC primary = {};
      primary.Flags = optional;
      primary.ModeDesc.Rotation = (DXGI_DDI_MODE_ROTATION)rotation;
      primary.ModeDesc.Width = 720; primary.ModeDesc.Height = 1280;
      primary.ModeDesc.RefreshRate = {60, 1};
      D3D10DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.pPrimaryDesc = &primary;
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
      alignas(Resource) unsigned char storage[sizeof(Resource)];
      D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
      table.pfnCreateResource({&dev}, &desc, {storage}, {rt_resource(0)});
      CHECK(primaryError == DXGI_DDI_ERR_UNSUPPORTED && SUCCEEDED(dev.lost));
      CHECK(primary.DriverFlags == DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT && !dev.resources);
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: invalid rotated primary extents are rejected before allocation (CPU control)");
}

static uint64_t modeCompleted;
static VkResult modeWaitResult;
static unsigned modeWaits, modeCallbacks, modeErrors;

static UINT sourceFormat, wantedFormat, privateModeCalls, privateFormatCalls;
static HRESULT privateInitial, privateChange, privateRetry;

static void primary_private_format_contract()
{
   const struct {
      HRESULT initial, change, retry, expected;
      UINT current; /* 4 = unknown, 5 = already the requested layout */
      bool callback;
      UINT modes, formats;
   } cases[] = {
      {S_OK, S_OK, S_OK, S_OK, 0, true, 1, 0},
      {E_INVALIDARG, S_OK, S_OK, E_INVALIDARG, 0, true, 1, 0},
      {D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, S_OK, S_OK, D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, 4, true, 1, 0},
      {D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, S_OK, S_OK, D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, 5, true, 1, 0},
      {D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, S_OK, S_OK, D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, 0, false, 1, 0},
      {D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, E_FAIL, S_OK, E_FAIL, 0, true, 1, 1},
      {D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, S_OK, S_OK, S_OK, 0, true, 2, 1},
      {D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, S_OK, D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT,
         D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, 0, true, 2, 1},
      {D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT, S_OK, D3DDDIERR_DEVICEREMOVED,
         D3DDDIERR_DEVICEREMOVED, 0, true, 2, 1},
   };
   for (UINT rotation = 1; rotation <= 4; ++rotation)
   for (bool opened : {false, true}) for (const auto &c : cases) {
      Adapter adapter; Device dev;
      init(&dev, &adapter, 0);
      wantedFormat = rotation - 1;
      sourceFormat = c.current == 5 ? wantedFormat :
         (c.current == 4 ? 4 : (wantedFormat + 1) % 4);
      privateInitial = c.initial; privateChange = c.change; privateRetry = c.retry;
      privateModeCalls = privateFormatCalls = 0;
      dev.kt.pfnSetDisplayModeCb = [](HANDLE h, D3DDDICB_SETDISPLAYMODE *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hPrimaryAllocation == 0x60);
         CHECK(!a->PrivateDriverFormatAttribute);
         ++privateModeCalls;
         a->PrivateDriverFormatAttribute = sourceFormat;
         return privateModeCalls == 1 ? privateInitial : privateRetry;
      };
      if (c.callback) dev.kt.pfnSetDisplayPrivateDriverFormatCb = [](HANDLE h,
         const D3DDDICB_SETDISPLAYPRIVATEDRIVERFORMAT *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && !a->VidPnSourceId);
         CHECK(a->PrivateDriverFormatAttribute == wantedFormat);
         CHECK(privateModeCalls == 1 && !privateFormatCalls);
         ++privateFormatCalls;
         if (SUCCEEDED(privateChange)) sourceFormat = wantedFormat;
         return privateChange;
      };
      dev.kt.pfnAllocateCb = [](HANDLE h, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->NumAllocations == 1 && a->pAllocationInfo2->Flags.Primary);
         const auto &r = *static_cast<const tg_gpu_primary_allocation_request *>(a->pAllocationInfo2->pPrivateDriverData);
         CHECK(r.Rotation == wantedFormat + 1);
         a->pAllocationInfo2->hAllocation = 0x60; return S_OK;
      };
      const bool quarter = rotation == 2 || rotation == 4;
      tg_gpu_primary_allocation_request primary = {
         {TG_GPU_ALLOCATION_ABI, TG_GPU_ALLOCATION_CPU_VISIBLE | TG_GPU_ALLOCATION_DISPLAY_PRIMARY, 3686400},
         D3DDDIFMT_A8R8G8B8, {60, 1}, rotation,
         quarter ? 1280u : 720u, quarter ? 720u : 1280u, quarter ? 5120u : 2880u,
         rotation == 1 ? 4u : rotation}; /* NONPREROTATED storage is independent of mode rotation. */
      RuntimeResource *res = nullptr;
      if (opened) {
         D3DDDI_OPENALLOCATIONINFO allocation = {};
         allocation.hAllocation = 0x60; allocation.pPrivateDriverData = &primary;
         allocation.PrivateDriverDataSize = sizeof(primary);
         D3D10DDIARG_OPENRESOURCE open = {};
         open.NumAllocations = 1; open.pOpenAllocationInfo = &allocation;
         RuntimeSharedDescription description;
         CHECK(runtime_shared_open(&dev, &open, {rt_resource(0)}, &res, &description) == S_OK);
      } else {
         D3D10DDI_MIPINFO mip = {primary.Width, primary.Height, 1, 0, 0, 1};
         DXGI_DDI_PRIMARY_DESC desc = {};
         desc.Flags = rotation == 1 ? DXGI_DDI_PRIMARY_NONPREROTATED : 0;
         desc.ModeDesc.Rotation = (DXGI_DDI_MODE_ROTATION)primary.ModeRotation;
         desc.ModeDesc.Width = primary.Width; desc.ModeDesc.Height = primary.Height;
         desc.ModeDesc.RefreshRate = {60, 1};
         D3D10DDIARG_CREATERESOURCE create = {};
         create.pMipInfoList = &mip; create.pPrimaryDesc = &desc;
         create.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
         create.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
         create.MipLevels = create.ArraySize = create.SampleDesc.Count = 1;
         UINT w, h, pitch;
         CHECK(runtime_primary_create(&dev, &create, {rt_resource(0)}, &res, &w, &h, &pitch) == S_OK);
         CHECK(w == primary.Width && h == primary.Height && pitch == primary.Pitch);
      }
      CHECK(runtime_set_display_mode(res, &dev, 1) == E_INVALIDARG && !privateModeCalls);
      CHECK(runtime_set_display_mode(res, &dev, 0) == c.expected);
      CHECK(privateModeCalls == c.modes && privateFormatCalls == c.formats);
      CHECK(runtime_allocation(res) == 0x60 && dev.submitted == 0);
      if (c.formats && SUCCEEDED(c.change)) CHECK(sourceFormat == wantedFormat);
      CHECK(runtime_destroy(res) == S_OK);
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: primary source-format negotiation covers four storage layouts, bounded retry and failure propagation (CPU control)");
}

static void primary_mode_completion_contract()
{
   const struct {
      uint64_t completed;
      VkResult wait;
      unsigned waits;
   } cases[] = {
      {0, VK_SUCCESS, 1},
      {1, VK_SUCCESS, 0},
      {0, VK_TIMEOUT, 30},
      {0, VK_ERROR_DEVICE_LOST, 1},
   };
   for (bool nativeLegacy : {false, true}) for (const auto &c : cases) {
      Adapter adapter; Device dev;
      init(&dev, &adapter, 0);
      modeCompleted = c.completed; modeWaitResult = c.wait;
      modeWaits = modeCallbacks = modeErrors = 0;
      dev.submitted = dev.gated = 1;
      dev.fence = (VkSemaphore)3;
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore fence, uint64_t *out) VKAPI_CALL {
         CHECK(fence == (VkSemaphore)3); *out = modeCompleted; return VK_SUCCESS;
      };
      dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *wait, uint64_t timeout) VKAPI_CALL {
         CHECK(wait->semaphoreCount == 1 && *wait->pSemaphores == (VkSemaphore)3);
         CHECK(*wait->pValues == 1 && timeout == UINT64_C(1000000000));
         ++modeWaits;
         if (modeWaitResult == VK_SUCCESS)
            modeCompleted = 1; /* Simulated GPU completion, never a CPU signal. */
         return modeWaitResult;
      };
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
         CHECK(hr == D3DDDIERR_DEVICEREMOVED); ++modeErrors;
      };
      dev.kt.pfnSetDisplayModeCb = [](HANDLE h, D3DDDICB_SETDISPLAYMODE *mode) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && mode->hPrimaryAllocation == 0x60);
         CHECK(modeCompleted == 1); ++modeCallbacks; return S_OK;
      };
      tg_gpu_primary_allocation_request primary = {
         {TG_GPU_ALLOCATION_ABI, TG_GPU_ALLOCATION_CPU_VISIBLE | TG_GPU_ALLOCATION_DISPLAY_PRIMARY, 3686400},
         D3DDDIFMT_A8R8G8B8, {60, 1}, D3DDDI_ROTATION_IDENTITY, 720, 1280, 2880, D3DDDI_ROTATION_270};
      D3DDDI_OPENALLOCATIONINFO allocation = {};
      allocation.hAllocation = 0x60; allocation.pPrivateDriverData = &primary;
      allocation.PrivateDriverDataSize = sizeof(primary);
      D3D10DDIARG_OPENRESOURCE open = {};
      open.NumAllocations = 1; open.pOpenAllocationInfo = &allocation;
      RuntimeSharedDescription description;
      legacy9::LegacyDevice legacy; legacy.slot.state = &dev;
      legacy9::Surface surface{}; surface.owner = &legacy;
      surface.format = DXGI_FORMAT_B8G8R8A8_UNORM; legacy.surfaces = &surface;
      auto &res = *new (surface.image) Resource(); res.dev = &dev;
      CHECK(runtime_shared_open(&dev, &open, {rt_resource(0)}, &res.storage.runtime, &description) == S_OK);
      DXGI1_1_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_table(&dxgi, true);
      D3DDDI_DEVICEFUNCS legacyTable{}; legacy9::install_resource_functions(&legacyTable);
      CHECK(legacyTable.pfnSetDisplayMode);
      DXGI_DDI_ARG_SETDISPLAYMODE mode = {};
      mode.hDevice = (DXGI_DDI_HDEVICE)&dev; mode.hResource = (DXGI_DDI_HRESOURCE)&res;
      auto change_mode = [&] {
         if (!nativeLegacy) return dxgi.pfnSetDisplayMode(&mode);
         D3DDDIARG_SETDISPLAYMODE args{&surface, mode.SubResourceIndex};
         if (mode.hDevice != (DXGI_DDI_HDEVICE)&dev) {
            legacy9::LegacyDevice foreign; foreign.slot.state = &dev;
            return legacyTable.pfnSetDisplayMode(&foreign, &args);
         }
         return legacyTable.pfnSetDisplayMode(&legacy, &args);
      };
      mode.SubResourceIndex = 1;
      CHECK(change_mode() == E_INVALIDARG && !modeWaits && !modeCallbacks);
      mode.SubResourceIndex = 0;
      Device foreign;
      mode.hDevice = (DXGI_DDI_HDEVICE)&foreign;
      CHECK(change_mode() == E_INVALIDARG && !modeWaits && !modeCallbacks);
      mode.hDevice = (DXGI_DDI_HDEVICE)&dev;
      if (nativeLegacy) {
         D3DDDIARG_SETDISPLAYMODE bad{reinterpret_cast<HANDLE>(uintptr_t(0xdead)), 0};
         CHECK(legacyTable.pfnSetDisplayMode(&legacy, &bad) == E_INVALIDARG);
         surface.locked = true;
         CHECK(change_mode() == D3DERR_INVALIDCALL && !modeWaits && !modeCallbacks);
         surface.locked = false;
      }
      const HRESULT hr = change_mode();
      CHECK(modeWaits == c.waits && dev.submitted == 1);
      if (c.wait == VK_SUCCESS) {
         CHECK(hr == S_OK && modeCallbacks == 1 && !modeErrors && modeCompleted == 1);
      } else {
         CHECK(hr == DXGI_ERROR_DEVICE_REMOVED && dev.lost == hr);
         CHECK(!modeCallbacks && modeErrors == 1 && !modeCompleted);
      }
      /* This fixture imports runtime metadata only: no real GPU backing or
       * in-flight work exists to release after a simulated wait failure. */
      CHECK(runtime_destroy(res.storage.runtime) == S_OK); res.storage.runtime = nullptr;
      res.~Resource();
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: DXGI and legacy9 SetDisplayMode wait for submitted GPU work; completed work does not wait; timeout/removal cannot publish the primary (CPU control)");
}

// These fixtures exercise the real Present1/MPO implementations with runtime
// callbacks and Vulkan substitutes. They never create a GPU or display device.
static std::vector<unsigned> presentOrder;
static UINT presentFailure;
static DWORD presentThread;
static bool presentPlaneEnabled;
static HRESULT modernPresentStatus;

static void presentation13_contracts()
{
   for (UINT output : {0u, 1u, 2u})
   for (UINT revision : {13u, 14u})
   for (UINT angle = D3DDDI_ROTATION_IDENTITY; angle <= D3DDDI_ROTATION_270; ++angle)
   for (UINT failure = 0; failure < 6; ++failure) {
      if (output && angle != D3DDDI_ROTATION_IDENTITY) continue;
      Adapter adapter; Device dev;
      init(&dev, &adapter, 0);
      if(output)display_capability(adapter);
      dev.interfaceVersion = revision == 14 ? D3DWDDM2_0_DDI_INTERFACE_VERSION :
                                            D3DWDDM1_3_DDI_INTERFACE_VERSION;
      const bool quarter = angle == D3DDDI_ROTATION_90 || angle == D3DDDI_ROTATION_270;
      const UINT width = output ? (output == 1 ? 1280 : 1920) : quarter ? 1280 : 720;
      const UINT height = output ? (output == 1 ? 720 : 1080) : quarter ? 720 : 1280;
      tg_gpu_primary_allocation_request primary = {
         {TG_GPU_ALLOCATION_ABI, TG_GPU_ALLOCATION_CPU_VISIBLE | TG_GPU_ALLOCATION_DISPLAY_PRIMARY, uint64_t(width)*height*4},
         D3DDDIFMT_A8R8G8B8, {60, 1}, angle, width, height, width*4, angle};
      D3DDDI_OPENALLOCATIONINFO allocation = {};
      allocation.hAllocation = 0x60; allocation.pPrivateDriverData = &primary;
      allocation.PrivateDriverDataSize = sizeof(primary);
      D3D10DDIARG_OPENRESOURCE open = {};
      open.hKMResource.handle = 0x90;
      open.NumAllocations = 1; open.pOpenAllocationInfo = &allocation;
      RuntimeSharedDescription description;
      Resource res; res.dev = &dev; res.kind = ResKind::Image;
      CHECK(runtime_shared_open(&dev, &open, {rt_resource(0)}, &res.storage.runtime, &description) == S_OK);
      res.width = description.width; res.height = description.height; res.pitch = description.pitch;
      res.format = description.format; res.storage.image = (VkImage)5;
      CHECK(direct_flip_compatible(&dev, &res, &res));
      CHECK(runtime_primary_external(res.storage.runtime) == bool(output));
      // Same extent with an opposite scan direction must not be accepted by
      // CheckDirectFlipSupport merely because its pitch and format match.
      Resource other = res;
      primary.Rotation = angle <= D3DDDI_ROTATION_90 ? angle + 2 : angle - 2;
      const HRESULT opposite = runtime_shared_open(&dev, &open, {rt_resource(0)}, &other.storage.runtime, &description);
      if (output) CHECK(opposite == DXGI_ERROR_UNSUPPORTED && !other.storage.runtime);
      else {
         CHECK(opposite == S_OK && !direct_flip_compatible(&dev, &res, &other));
         CHECK(runtime_destroy(other.storage.runtime) == S_OK);
      }
      other = res; other.pitch += 64; CHECK(!direct_flip_compatible(&dev, &res, &other));
      other = res; other.dev = nullptr; CHECK(!direct_flip_compatible(&dev, &res, &other));
      other = res; other.storage.runtime = nullptr; CHECK(!direct_flip_compatible(&dev, &res, &other));
      other = res; other.format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
      CHECK(!direct_flip_compatible(&dev, &res, &other));

      DXGI1_3_DDI_BASE_FUNCTIONS dxgi = {};
      dxgi_fill_presentation13(&dxgi);
      DXGI1_4_DDI_BASE_FUNCTIONS dxgi14 = {};
      dxgi_fill_presentation14(&dxgi14);
      CHECK(!dxgi.pfnReserved1 && !dxgi.pfnReserved2);
      DXGI_DDI_ARG_GETMULTIPLANEOVERLAYCAPS caps = {};
      caps.hDevice = (DXGI_DDI_HDEVICE)&dev;
      CHECK(dxgi.pfnGetMultiplaneOverlayCaps(&caps) == S_OK &&
            caps.MultiplaneOverlayCaps.MaxPlanes == 1 && caps.MultiplaneOverlayCaps.NumCapabilityGroups == 1);
      DXGI_DDI_ARG_GETMULTIPLANEOVERLAYGROUPCAPS group = {};
      group.hDevice = caps.hDevice;
      CHECK(dxgi.pfnGetMultiplaneOverlayGroupCaps(&group) == S_OK);
      CHECK(group.MultiplaneOverlayGroupCaps.NumPlanes == 1 &&
            group.MultiplaneOverlayGroupCaps.OverlayCaps ==
            (DXGI_DDI_MULTIPLANE_OVERLAY_FEATURE_CAPS_RGB |
             DXGI_DDI_MULTIPLANE_OVERLAY_FEATURE_CAPS_ROTATION_WITHOUT_INDEPENDENT_FLIP));
      CHECK(group.MultiplaneOverlayGroupCaps.MaxStretchFactor == 1.0f &&
            group.MultiplaneOverlayGroupCaps.MaxShrinkFactor == 1.0f);
      group.GroupIndex = 1;
      CHECK(dxgi.pfnGetMultiplaneOverlayGroupCaps(&group) == E_INVALIDARG);
      DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT duration = {};
      duration.hDevice = caps.hDevice; duration.DesiredPresentDuration = 100000;
      duration.ClosestSmallerDuration = duration.ClosestLargerDuration = UINT_MAX;
      CHECK(dxgi.pfnCheckPresentDurationSupport(&duration) == S_OK &&
            !duration.ClosestSmallerDuration && !duration.ClosestLargerDuration);

      DXGI_DDI_BASE_CALLBACKS callbacks = {};
      callbacks.pfnPresentMultiplaneOverlayCb = [](HANDLE device,
            const DXGIDDICB_PRESENT_MULTIPLANE_OVERLAY *present) APIENTRY -> HRESULT {
         CHECK(GetCurrentThreadId() == presentThread);
         CHECK(device == rt_device(0) && present->hContext == (HANDLE)0x300 &&
               present->pDXGIContext == (void *)0xdeadbeef && !present->BroadcastContextCount);
         CHECK(present->AllocationInfoCount == 1 && !present->AllocationInfo[0].SubResourceIndex);
         CHECK(present->AllocationInfo[0].PresentAllocation == (presentPlaneEnabled ? 0x60u : 0u));
         presentOrder.push_back(4);
         return modernPresentStatus;
      };
      callbacks.pfnPresentMultiplaneOverlay1Cb = [](HANDLE device,
            const DXGIDDICB_PRESENT_MULTIPLANE_OVERLAY1 *present) APIENTRY -> HRESULT {
         CHECK(GetCurrentThreadId() == presentThread);
         CHECK(device == rt_device(0) && present->pDXGIContext == (void *)0xdeadbeef);
         CHECK(present->PresentPlaneCount == 1 && present->ppPresentPlanes);
         const auto *info = present->ppPresentPlanes[0];
         CHECK(info && info->ContextCount == 1 && info->pContextList && info->pAllocationList);
         CHECK(info->pContextList[0] == (HANDLE)0x300 &&
               info->pAllocationList[0] == (presentPlaneEnabled ? 0x60u : 0u));
         CHECK(!info->DriverPrivateDataSize && !info->pDriverPrivateData &&
               !info->SyncIntervalOverrideValid && !info->SyncIntervalOverride);
         presentOrder.push_back(4);
         return modernPresentStatus;
      };
      dev.dxgi = &callbacks;
      presentThread = GetCurrentThreadId(); presentFailure = failure;
      presentPlaneEnabled = true; modernPresentStatus = failure == 4 ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
      presentOrder.clear();
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { CHECK(hr == D3DDDIERR_DEVICEREMOVED); };
      dev.fence = (VkSemaphore)8; dev.runtimeFence = 0x70;
      dev.ingress = (VkSemaphore)9; dev.runtimeIngress = 0x71;
      dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL -> VkResult {
         CHECK(false && "MPO must queue GPU synchronization, not wait for this frame on the CPU");
         return VK_ERROR_DEVICE_LOST;
      };
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore fence, uint64_t *value) VKAPI_CALL {
         CHECK(fence == (VkSemaphore)8); *value = 0;
         return presentFailure == 5 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
      };
      dev.kt.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE device,
            const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *signal) APIENTRY -> HRESULT {
         CHECK(device == rt_device(0) && signal->hContext == (HANDLE)0x300);
         CHECK(signal->ObjectCount == 1 && *signal->ObjectHandleArray == 0x71 &&
               *signal->MonitoredFenceValueArray == 1);
         presentOrder.push_back(1);
         return presentFailure == 1 ? E_FAIL : S_OK;
      };
      dev.vk.QueueSubmit2 = [](VkQueue, uint32_t count, const VkSubmitInfo2 *submit, VkFence) VKAPI_CALL -> VkResult {
         CHECK(count == 1 && submit->waitSemaphoreInfoCount == 1 && submit->signalSemaphoreInfoCount == 1);
         CHECK(submit->pWaitSemaphoreInfos[0].semaphore == (VkSemaphore)9 &&
               submit->pWaitSemaphoreInfos[0].value == 1 &&
               submit->pWaitSemaphoreInfos[0].stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
         CHECK(submit->pSignalSemaphoreInfos[0].semaphore == (VkSemaphore)8 &&
               submit->pSignalSemaphoreInfos[0].value == 1);
         presentOrder.push_back(2);
         return presentFailure == 2 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
      };
      dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE device,
            const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *wait) APIENTRY -> HRESULT {
         CHECK(device == rt_device(0) && wait->hContext == (HANDLE)0x300);
         CHECK(wait->ObjectCount == 1 && *wait->ObjectHandleArray == 0x70 &&
               *wait->MonitoredFenceValueArray == 1);
         presentOrder.push_back(3);
         return presentFailure == 3 ? E_FAIL : S_OK;
      };
      dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo *) VKAPI_CALL {};
      dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL { return VK_SUCCESS; };
      DXGI_DDI_PRESENT_MULTIPLANE_OVERLAY plane = {};
      plane.Enabled = TRUE; plane.hResource = (DXGI_DDI_HRESOURCE)&res;
      plane.PlaneAttributes.SrcRect = {0, 0, (LONG)res.width, (LONG)res.height};
      plane.PlaneAttributes.DstRect = plane.PlaneAttributes.ClipRect =
         {0, 0, output ? (LONG)width : 720, output ? (LONG)height : 1280};
      plane.PlaneAttributes.Rotation = (DXGI_DDI_MODE_ROTATION)angle;
      DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY present = {};
      present.hDevice = (DXGI_DDI_HDEVICE)&dev; present.pDXGIContext = (void *)0xdeadbeef;
      present.Flags.Flip = 1; present.FlipInterval = DXGI_DDI_FLIP_INTERVAL_ONE;
      present.PresentPlaneCount = 1; present.pPresentPlanes = &plane;
      D3DDDI_COLOR_SPACE_TYPE colorSpace = D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
      auto doPresent = [&]() -> HRESULT {
         if (revision == 13) return dxgi.pfnPresentMultiplaneOverlay(&present);
         DXGI_DDI_PRESENT_MULTIPLANE_OVERLAY1 plane1 = {};
         plane1.LayerIndex = plane.LayerIndex; plane1.Enabled = plane.Enabled;
         plane1.hResource = plane.hResource; plane1.SubResourceIndex = plane.SubResourceIndex;
         const auto &in = plane.PlaneAttributes;
         auto &a = plane1.PlaneAttributes;
         a.Flags = in.Flags; a.SrcRect = in.SrcRect; a.DstRect = in.DstRect; a.ClipRect = in.ClipRect;
         a.Rotation = in.Rotation; a.Blend = in.Blend; a.DirtyRectCount = in.DirtyRectCount;
         a.pDirtyRects = in.pDirtyRects; a.VideoFrameFormat = in.VideoFrameFormat;
         a.StereoFormat = in.StereoFormat; a.StereoFlipMode = in.StereoFlipMode;
         a.ColorSpace = colorSpace;
         // The native DXGI 1.4 converter writes through StretchQuality.
         // Reuse of its output buffer can leave either value in this slot.
         a.ColorKey = (failure & 1) ? 0u : 0xa5a5a5a5u;
         const auto unchanged = plane1;
         DXGI_DDI_ARG_PRESENTMULTIPLANEOVERLAY1 arg = {};
         arg.hDevice = present.hDevice; arg.pDXGIContext = present.pDXGIContext;
         arg.VidPnSourceId = present.VidPnSourceId; arg.Flags = present.Flags;
         arg.FlipInterval = present.FlipInterval; arg.PresentPlaneCount = present.PresentPlaneCount;
         arg.pPresentPlanes = &plane1;
         const HRESULT result = dxgi14.pfnPresentMultiplaneOverlay1(&arg);
         CHECK(!std::memcmp(&plane1, &unchanged, sizeof(plane1)));
         return result;
      };
      const auto good = plane;
      for (unsigned bad = 0; bad < 7; ++bad) {
         plane = good;
         switch (bad) {
         case 0: plane.LayerIndex = 1; break;
         case 1: plane.SubResourceIndex = 1; break;
         case 2: plane.PlaneAttributes.DstRect.right--; break;
         case 3: plane.PlaneAttributes.SrcRect.right--; break;
         case 4: plane.PlaneAttributes.Blend = DXGI_DDI_MULTIPLANE_OVERLAY_BLEND_ALPHABLEND; break;
         case 5: plane.PlaneAttributes.Rotation = DXGI_DDI_MODE_ROTATION_UNSPECIFIED; break;
         case 6: plane.hResource = 0; break;
         }
         CHECK(doPresent() == DXGI_ERROR_UNSUPPORTED && presentOrder.empty());
      }
      plane = good;
      if (output) {
         plane.PlaneAttributes.Rotation = DXGI_DDI_MODE_ROTATION_ROTATE90;
         CHECK(doPresent() == DXGI_ERROR_UNSUPPORTED && presentOrder.empty());
         plane = good;
      }
      present.FlipInterval = DXGI_DDI_FLIP_INTERVAL_IMMEDIATE;
      CHECK(doPresent() == DXGI_ERROR_UNSUPPORTED && presentOrder.empty());
      present.FlipInterval = DXGI_DDI_FLIP_INTERVAL_ONE;
      present.Flags.AllowTearing = 1;
      CHECK(doPresent() == DXGI_ERROR_UNSUPPORTED && presentOrder.empty());
      present.Flags.AllowTearing = 0;
      if (revision == 14) {
         colorSpace = D3DDDI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
         CHECK(doPresent() == DXGI_ERROR_UNSUPPORTED && presentOrder.empty());
         colorSpace = D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
         dev.interfaceVersion = D3DWDDM1_3_DDI_INTERFACE_VERSION;
         CHECK(doPresent() == DXGI_ERROR_UNSUPPORTED && presentOrder.empty());
         dev.interfaceVersion = D3DWDDM2_0_DDI_INTERFACE_VERSION;
         DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT color = {};
         color.hDevice = present.hDevice; color.Format = DXGI_FORMAT_B8G8R8X8_UNORM;
         color.ColorSpace = colorSpace;
         CHECK(dxgi14.pfnCheckMultiplaneOverlayColorSpaceSupport(&color) == S_OK && color.Supported);
         color.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
         CHECK(dxgi14.pfnCheckMultiplaneOverlayColorSpaceSupport(&color) == S_OK && color.Supported);
         color.Format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
         CHECK(dxgi14.pfnCheckMultiplaneOverlayColorSpaceSupport(&color) == S_OK && !color.Supported);
         color.Supported = TRUE; color.VidPnSourceId = 1;
         CHECK(dxgi14.pfnCheckMultiplaneOverlayColorSpaceSupport(&color) == E_INVALIDARG && !color.Supported);
      }
      // Dirty hints must not reject an otherwise valid full-plane scanout.
      // Invalid address intentionally proves the driver never reads the hint.
      plane.PlaneAttributes.DirtyRectCount = 1;
      plane.PlaneAttributes.pDirtyRects = (RECT *)(uintptr_t)1;
      dev.cmd = (VkCommandBuffer)0x19; dev.cmdHasWork = true;
      const HRESULT result = doPresent();
      const std::vector<unsigned> expected = failure == 1 ? std::vector<unsigned>{1} :
         failure == 2 ? std::vector<unsigned>{1, 2} :
         failure == 3 || failure == 5 ? std::vector<unsigned>{1, 2, 3} :
         std::vector<unsigned>{1, 2, 3, 4};
      CHECK(presentOrder == expected && result == (failure ? DXGI_ERROR_DEVICE_REMOVED : S_OK));
      CHECK(dev.completed() == 0 && dev.submittedCommands.size() == (failure == 1 || failure == 2 ? 0u : 1u));
      if (!failure) {
         presentOrder.clear(); presentPlaneEnabled = false;
         plane.Enabled = FALSE; plane.hResource = 0;
         CHECK(doPresent() == S_OK && presentOrder == std::vector<unsigned>{4});
         CHECK(dev.submitted == 1 && dev.gated == 1 && dev.completed() == 0);
      }
      // Only simulated commands exist in this fixture; no backing is in flight.
      dev.cmd = VK_NULL_HANDLE; dev.cmdHasWork = false; dev.submittedCommands.clear();
      CHECK(runtime_destroy(res.storage.runtime) == S_OK);
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: DXGI1.3 MPO and 1.4 MPO1, four rotations, SDR/plane checks, disabled-plane context, opaque token and dirty hints; signal -> Vulkan submit -> GPU wait -> same-thread callback; six failure paths, no fake completion or early retirement (CPU control)");
   std::puts("PASS: external 720p/1080p identity MPO and direct flip retain their allocation extent and reject panel rotation (CPU control)");

   Adapter adapter; Device dev;
   init(&dev, &adapter, 0);
   D3D10DDI_MIPINFO mip = {65,17,1,65,17,1};
   D3D10DDIARG_CREATERESOURCE desc = {};
   desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.pMipInfoList = &mip;
   desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
   Resource surface; surface.dev = &dev; surface.width = 65; surface.height = 17;
   CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &surface.storage.runtime, &surface.pitch) == S_OK);
   /* A second owner with a distinct runtime/allocation handle makes selecting
    * the wrong end of a composition batch observable at the callback. */
   Resource released; released.dev = &dev; released.width = 65; released.height = 17;
   const auto savedAllocate = dev.kt.pfnAllocateCb;
   const auto savedResident = dev.kt.pfnMakeResidentCb;
   const auto savedDeallocate = dev.kt.pfnDeallocateCb;
   dev.kt.pfnAllocateCb = [](HANDLE h, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(h == rt_device(0) && a->hResource == (HANDLE)0x202 && a->NumAllocations == 1);
      a->pAllocationInfo2->hAllocation = 0x62; ++allocations; return S_OK;
   };
   dev.kt.pfnMakeResidentCb = [](HANDLE h, D3DDDI_MAKERESIDENT *a) APIENTRY -> HRESULT {
      CHECK(h == rt_device(0) && a->hPagingQueue == 0x40 && a->NumAllocations == 1 &&
            *a->AllocationList == 0x62);
      a->PagingFenceValue = 0; return S_OK;
   };
   dev.kt.pfnDeallocateCb = [](HANDLE h, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(h == rt_device(0) && a->hResource == (HANDLE)0x202 && !a->NumAllocations && !a->HandleList);
      ++deallocations; return S_OK;
   };
   CHECK(runtime_shared_create(&dev, &desc, {(HANDLE)0x202}, &released.storage.runtime, &released.pitch) == S_OK);
   dev.kt.pfnAllocateCb = savedAllocate;
   dev.kt.pfnMakeResidentCb = savedResident;
   dev.kt.pfnDeallocateCb = savedDeallocate;
   static UINT expectedPresentAllocation = 0x60;
   expectedPresentAllocation = 0x60;
   presentStatus = DXGI_STATUS_OCCLUDED;
   DXGI_DDI_BASE_CALLBACKS callbacks = {};
   callbacks.pfnPresentCb = [](HANDLE device, DXGIDDICB_PRESENT *present) APIENTRY -> HRESULT {
      CHECK(GetCurrentThreadId() == presentThread && device == rt_device(0));
      CHECK(present->hContext == (HANDLE)0x300 && present->hSrcAllocation == expectedPresentAllocation && !present->hDstAllocation);
      CHECK(present->pDXGIContext == (void *)0xbeef && !present->SyncIntervalOverrideValid &&
            present->SyncIntervalOverride == DXGI_DDI_FLIP_INTERVAL_IMMEDIATE);
      presentOrder.push_back(4); return presentStatus;
   };
   dev.dxgi = &callbacks; presentThread = GetCurrentThreadId(); presentOrder.clear();
   DXGI1_3_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_presentation13(&dxgi);
   DXGI_DDI_ARG_PRESENTSURFACE source = {(DXGI_DDI_HRESOURCE)&surface, 0};
   RECT dirty[] = {{0, 0, 10, 9}, {10, 9, 65, 17}};
   DXGI_DDI_ARG_PRESENT1 present = {};
   present.hDevice = (DXGI_DDI_HDEVICE)&dev; present.phSurfacesToPresent = &source;
   present.SurfacesToPresent = 1; present.Flags.Blt = 1; present.pDXGIContext = (void *)0xbeef;
   present.DirtyRects = 2; present.pDirtyRects = dirty; present.BackBufferMultiplicity = 0x12345678;
   CHECK(dxgi.pfnPresent1(&present) == DXGI_STATUS_OCCLUDED && presentOrder == std::vector<unsigned>{4});
   CHECK(present.BackBufferMultiplicity == 0x12345678); // WDDM 1.3 may not touch this later field.
   presentOrder.clear(); dirty[1].right = 66;
   CHECK(dxgi.pfnPresent1(&present) == DXGI_STATUS_OCCLUDED && presentOrder == std::vector<unsigned>{4});
   DXGI1_4_DDI_BASE_FUNCTIONS modern = {}; dxgi_fill_presentation14(&modern);
   presentOrder.clear();
   CHECK(modern.pfnPresent1(&present) == DXGI_STATUS_OCCLUDED && presentOrder == std::vector<unsigned>{4});
   presentOrder.clear();
   const UINT savedInterface = dev.interfaceVersion;
   const bool savedNvk = dev.nvk;
   present.Reserved = 1;
   dev.nvk = true;
   dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
   CHECK(modern.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
   dev.nvk = false;
   dev.interfaceVersion = D3DWDDM2_0_DDI_INTERFACE_VERSION;
   CHECK(modern.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
   dev.nvk = true;
   present.Reserved = 2;
   CHECK(modern.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
   present.Reserved = 1;
   CHECK(modern.pfnPresent1(&present) == DXGI_STATUS_OCCLUDED && presentOrder == std::vector<unsigned>{4});
   dev.nvk = savedNvk;
   dev.interfaceVersion = savedInterface;
   present.Reserved = 0;
   presentOrder.clear(); dirty[1].right = 65;
   DXGI_DDI_ARG_PRESENTSURFACE batch[] = {{(DXGI_DDI_HRESOURCE)&released, 0}, source};
   present.phSurfacesToPresent = batch; present.SurfacesToPresent = 2;
   const unsigned releasedBefore = deallocations;
   CHECK(dxgi.pfnPresent1(&present) == DXGI_STATUS_OCCLUDED && presentOrder == std::vector<unsigned>{4});
   presentOrder.clear();
   std::swap(batch[0], batch[1]); expectedPresentAllocation = 0x62;
   CHECK(modern.pfnPresent1(&present) == DXGI_STATUS_OCCLUDED && presentOrder == std::vector<unsigned>{4});
   presentOrder.clear(); presentStatus = DXGI_ERROR_WAS_STILL_DRAWING;
   CHECK(modern.pfnPresent1(&present) == DXGI_ERROR_WAS_STILL_DRAWING && presentOrder == std::vector<unsigned>{4});
   CHECK(deallocations == releasedBefore && runtime_allocation(surface.storage.runtime) == 0x60 &&
         runtime_allocation(released.storage.runtime) == 0x62);
   presentOrder.clear(); presentStatus = DXGI_STATUS_OCCLUDED;
   present.hDstResource = (DXGI_DDI_HRESOURCE)&surface;
   CHECK(dxgi.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
   present.hDstResource = 0;
   for (UINT i : {0u, 1u}) {
      const auto saved = batch[i];
      batch[i].hSurface = 0;
      CHECK(dxgi.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
      batch[i] = saved; batch[i].SubResourceIndex = 1;
      CHECK(dxgi.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
      batch[i] = saved;
      auto *resource = reinterpret_cast<Resource *>(batch[i].hSurface);
      resource->dev = nullptr;
      CHECK(dxgi.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
      resource->dev = &dev;
      RuntimeResource *owner = resource->storage.runtime;
      resource->storage.runtime = nullptr;
      CHECK(dxgi.pfnPresent1(&present) == DXGI_ERROR_UNSUPPORTED && presentOrder.empty());
      resource->storage.runtime = owner;
   }
   present.phSurfacesToPresent = nullptr;
   CHECK(dxgi.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
   present.phSurfacesToPresent = &source; present.SurfacesToPresent = 0;
   CHECK(dxgi.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
   present.SurfacesToPresent = 1; surface.dev = nullptr;
   CHECK(dxgi.pfnPresent1(&present) == E_INVALIDARG && presentOrder.empty());
   surface.dev = &dev;
   CHECK(runtime_destroy(released.storage.runtime) == S_OK);
   CHECK(runtime_destroy(surface.storage.runtime) == S_OK);
   runtime_device_destroy(&dev);
   std::puts("PASS: DXGI 1.3/1.4 Present1 forwards dirty hints once with the original context and status, preserves source ownership checks (CPU control)");
   std::puts("PASS: composition batches select only the last allocation with one same-thread callback; all owners validated before submission, status preserved and backing retained (CPU control)");
}

static std::vector<BYTE> tiledMetadata;
static tg_gpu_allocation_request tiledAllocation;
static bool tiledMapped[2], tiledFailBind, tiledMismatch;
static UINT tiledErrors, tiledImages;
static HRESULT tiledError;
static PFN_vkAllocateMemory tiledImportBase;

static void shared_tiled_contracts()
{
   for (bool legacy9 : {false, true})
   for (bool displayable : {false, true})
   for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
                             DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT}) {
      if (legacy9 && displayable) continue;
      Adapter adapter; Device producer, consumer;
      ignoreImport = false; tiledFailBind = tiledMismatch = false; tiledErrors = tiledImages = 0;
      tiledMapped[0] = tiledMapped[1] = false;
      init(&producer, &adapter, 0); init(&consumer, &adapter, 1);
      tiledImportBase = producer.vk.AllocateMemory;
      adapter.vk.caps.maxImageDimension2D = 8192; adapter.vk.caps.maxImageArrayLayers = 2048;
      adapter.vk.caps.driverVersion = 0x1234;
      memset(adapter.vk.caps.deviceUUID, 0x31, VK_UUID_SIZE);
      memset(adapter.vk.caps.driverUUID, 0x72, VK_UUID_SIZE);
      adapter.vk.vk.GetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat, VkFormatProperties *out) VKAPI_CALL {
         *out = {}; out->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
      };
      for (Device *dev : {&producer, &consumer}) {
         dev->caps = &adapter.vk.caps;
         dev->interfaceVersion = legacy9 ? D3D9_RUNTIME_INTERFACE : D3DWDDM2_0_DDI_INTERFACE_VERSION;
         dev->vk.AllocateMemory = [](VkDevice device, const VkMemoryAllocateInfo *a,
                                    const VkAllocationCallbacks *cb, VkDeviceMemory *out) VKAPI_CALL {
            VkResult result = tiledImportBase(device, a, cb, out);
            const auto *info = static_cast<const wsi_memory_allocate_info *>(a->pNext);
            if (result == VK_SUCCESS && info->win32_memory->version == WSI_WIN32_MEMORY_DISPLAYABLE_VERSION) {
               CHECK(info->win32_memory->kernel_resource == ((uintptr_t)device == 1 ? 0x9875u : 0x9876u));
               *info->win32_written_allocation = info->win32_memory->allocation + 0x100;
            }
            return result;
         };
         dev->um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++tiledErrors; tiledError = hr; };
         dev->vk.CreateImage = [](VkDevice d, const VkImageCreateInfo *in,
                                  const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
            CHECK(in->tiling == VK_IMAGE_TILING_OPTIMAL && in->initialLayout == VK_IMAGE_LAYOUT_UNDEFINED);
            CHECK(in->extent.width == 17 && in->extent.height == 9 && in->extent.depth == 1 &&
                  in->arrayLayers == 2 && in->mipLevels == 1 && (in->flags & VK_IMAGE_CREATE_ALIAS_BIT));
            *out = (VkImage)(uintptr_t)(0x800 + (uintptr_t)d); ++tiledImages; return VK_SUCCESS;
         };
         dev->vk.GetImageMemoryRequirements = [](VkDevice d, VkImage, VkMemoryRequirements *out) VKAPI_CALL {
            *out = {sizeof(bytes) + (tiledMismatch && (uintptr_t)d == 2 ? 4096u : 0u), 4096, 1};
         };
         dev->kt.pfnMapGpuVirtualAddressCb = [](HANDLE d, D3DDDI_MAPGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
            unsigned n = index(d);
            CHECK(a->hPagingQueue == 0x40 + n && a->hAllocation == 0x60 + n && a->SizeInPages == 2);
            CHECK((a->DriverProtection == 0 && a->BaseAddress == 0x100000) ||
                  (a->DriverProtection == 0xfe && a->BaseAddress == 0x120000 + n * 0x10000));
            a->VirtualAddress = a->BaseAddress; a->PagingFenceValue = 8; ++maps; return E_PENDING;
         };
         dev->kt.pfnFreeGpuVirtualAddressCb = [](HANDLE d, const D3DDDICB_FREEGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
            unsigned n = index(d);
            CHECK(a->Size == sizeof(bytes) && (a->BaseAddress == 0x100000 ||
                  a->BaseAddress == 0x120000 + n * 0x10000)); ++frees; return S_OK;
         };
         dev->vk.BindImageMemory = [](VkDevice d, VkImage, VkDeviceMemory, VkDeviceSize offset) VKAPI_CALL {
            unsigned n = (uintptr_t)d - 1; CHECK(!offset && owners[n]);
            if (tiledFailBind && n == 1) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            const auto *owner = owners[n];
            uint64_t address = 0x120000 + n * 0x10000;
            CHECK(owner->map_gpu(owner->context, address, 0, sizeof(bytes), 0xfe, false,
                                  address, sizeof(bytes)) == VK_SUCCESS);
            tiledMapped[n] = true; return VK_SUCCESS;
         };
         dev->vk.DestroyImage = [](VkDevice d, VkImage, const VkAllocationCallbacks *) VKAPI_CALL {
            unsigned n = (uintptr_t)d - 1; CHECK(tiledImages); --tiledImages;
            if (tiledMapped[n]) {
               CHECK(owners[n] && owners[n]->free_gpu(owners[n]->context,
                  0x120000 + n * 0x10000, sizeof(bytes)) == VK_SUCCESS);
               tiledMapped[n] = false;
            }
         };
      }
      producer.kt.pfnAllocateCb = [](HANDLE d, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
         CHECK(index(d) == 0 && a->hResource == rt_resource(0) && a->NumAllocations == 1);
         CHECK(a->PrivateDriverDataSize == 152 && a->pAllocationInfo2->PrivateDriverDataSize == sizeof(tiledAllocation));
         const auto data = (const BYTE *)a->pPrivateDriverData;
         tiledMetadata.assign(data, data + a->PrivateDriverDataSize);
         memcpy(&tiledAllocation, a->pAllocationInfo2->pPrivateDriverData, sizeof(tiledAllocation));
         CHECK(tiledAllocation.version == TG_GPU_ALLOCATION_ABI &&
               tiledAllocation.flags == TG_GPU_ALLOCATION_CPU_VISIBLE && tiledAllocation.bytes == sizeof(bytes));
         a->pAllocationInfo2->hAllocation = 0x60; a->hKMResource = 0x9875;
         ++allocations; return S_OK;
      };
      // Runtime owners capture their own device's callbacks only after this point.
      D3DWDDM2_0DDI_DEVICEFUNCS table; device_fill_table20(&table);
      alignas(Resource) BYTE producerStorage[sizeof(Resource)], consumerStorage[sizeof(Resource)];
      Resource *p = (Resource *)producerStorage, *c = (Resource *)consumerStorage;
      D3D10DDI_MIPINFO mip = {17,9,1,17,9,1};
      D3D11DDIARG_CREATERESOURCE desc = {};
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.pMipInfoList = &mip;
      desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
      if (displayable) desc.MiscFlags |= D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
      desc.Format = format; desc.MipLevels = desc.SampleDesc.Count = 1; desc.ArraySize = 2;
      table.pfnCreateResource({&producer}, &desc, {p}, {rt_resource(0)});
      CHECK(!tiledErrors && p->tiledShared && p->arraySize == 2 && !p->pitch &&
            p->storage.externalShared && !p->storage.layoutReady && !p->storage.preinitialized);
      CHECK(p->storage.writtenAllocation == (displayable ? 0x160u : 0u));
      const auto originalMetadata = tiledMetadata;
      const UINT beforeAllocations = allocations;
      D3DDDI_OPENALLOCATIONINFO allocationInfo = {};
      allocationInfo.hAllocation = 0x61; allocationInfo.pPrivateDriverData = &tiledAllocation;
      allocationInfo.PrivateDriverDataSize = sizeof(tiledAllocation);
      D3D10DDIARG_OPENRESOURCE open = {};
      open.NumAllocations = 1; open.pOpenAllocationInfo = &allocationInfo;
      open.hKMResource.handle = 0x9876;
      open.pPrivateDriverData = tiledMetadata.data(); open.PrivateDriverDataSize = tiledMetadata.size();
      // Every value-bearing metadata byte is contractual, including UUIDs,
      // allocation size/shape and reserved bytes. Corruption must not allocate.
      for (UINT offset : {0u, 8u, 16u, 24u, 32u, 36u, 40u, 48u, 64u, 68u, 72u, 76u, 80u,
                         88u, 96u, 100u, 104u, 120u, 136u, 144u}) {
         tiledMetadata[offset] ^= 0x80;
         RuntimeResource *bad = nullptr; RuntimeSharedDescription description;
         CHECK(FAILED(runtime_shared_open(&consumer, &open, {rt_resource(1)}, &bad, &description)) && !bad);
         tiledMetadata[offset] ^= 0x80;
      }
      for (unsigned failure = 0; failure < 2; ++failure) {
         consumer.lost = S_OK; // independent CPU error-injection case
         tiledErrors = 0; tiledMismatch = failure == 0; tiledFailBind = failure == 1;
         table.pfnOpenResource({&consumer}, &open, {c}, {rt_resource(1)});
         CHECK(tiledErrors == 1 && !owners[1] && tiledImages == 1 && !tiledMapped[1]);
         CHECK(tiledError == (failure == 0 ? D3DDDIERR_DEVICEREMOVED : E_OUTOFMEMORY));
         CHECK(FAILED(consumer.lost) == (failure == 0));
      }
      tiledMismatch = tiledFailBind = false; tiledErrors = 0;
      for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (BYTE)(i * 29 + i / 17);
      std::vector<BYTE> expected(bytes, bytes + sizeof(bytes));
      table.pfnOpenResource({&consumer}, &open, {c}, {rt_resource(1)});
      CHECK(!tiledErrors && allocations == beforeAllocations && tiledImages == 2);
      CHECK(c->arraySize == 2 && c->maps.size() == 2 && c->format == format && !c->pitch &&
            c->storage.externalShared && c->storage.layoutReady && !c->storage.preinitialized);
      CHECK(runtime_allocation(c->storage.runtime) == 0x61 && !memcmp(bytes, expected.data(), sizeof(bytes)));
      CHECK(c->storage.writtenAllocation == (displayable ? 0x161u : 0u));
      CHECK(bool(c->misc & D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE) == displayable);
      // Import and release must preserve both layers and padding. This is an
      // opaque byte model, not a claim that CPU storage emulates NIL tiling.
      table.pfnDestroyResource({&producer}, {p});
      CHECK(!owners[0] && owners[1] && tiledImages == 1 && !memcmp(bytes, expected.data(), sizeof(bytes)));
      void *mapped = nullptr;
      CHECK(owners[1]->map_cpu(owners[1]->context, &mapped) == VK_SUCCESS && mapped == bytes);
      table.pfnDestroyResource({&consumer}, {c});
      CHECK(!owners[1] && !tiledImages && tiledMetadata == originalMetadata);
      runtime_device_destroy(&consumer); runtime_device_destroy(&producer);
   }
   std::puts("PASS: optimal shared 2D arrays use versioned same-device/driver metadata, distinct runtime handles and PTE mappings; corrupt layout rejected, failed import cleaned, producer release preserves consumer bytes (CPU control; no NIL/GPU pixels validated)");
}

static void removed_paging_fence_contract()
{
   for (bool during_wait : {false, true}) {
      Adapter adapter; Device dev;
      pagingValues[0] = during_wait ? 0 : UINT64_MAX;
      init(&dev, &adapter, 0);
      dev.kt.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE h,
            const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *a) APIENTRY -> HRESULT {
         CHECK(index(h) == 0 && a->ObjectCount == 1 && a->ObjectHandleArray[0] == 0x50);
         pagingValues[0] = UINT64_MAX; ++waits; return S_OK;
      };
      D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = 65; mip.TexelHeight = 17; mip.TexelDepth = 1;
      D3D10DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = 1;
      desc.MipLevels = desc.ArraySize = 1;
      desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED | D3D10_DDI_RESOURCE_MISC_DISCARD_ON_PRESENT;
      const unsigned old_allocations = allocations, old_deallocations = deallocations;
      const unsigned old_waits = waits, old_maps = maps;
      RuntimeResource *resource = nullptr; UINT pitch = 0;
      CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &resource, &pitch) == D3DDDIERR_DEVICEREMOVED);
      CHECK(!resource && allocations == old_allocations + 1 && deallocations == old_deallocations + 1);
      CHECK(maps == old_maps && waits == old_waits + unsigned(during_wait));
      runtime_device_destroy(&dev);
   }
   pagingValues[0] = 0;
   std::puts("PASS: all-ones paging fence before/during wait rejects admission and releases failed allocation");
}

static PFND3DDDI_ALLOCATECB displayableAllocateBase;
static PFN_vkAllocateMemory displayableImportBase;
static unsigned displayableReply;

static void displayable_owner_contract(UINT interface_version)
{
   /* A v1 owner ends at the new tail. Put its last byte against an inaccessible
    * page so a full-size copy from an old UMD is a real control failure. */
   auto *guard = static_cast<BYTE *>(VirtualAlloc(nullptr, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
   CHECK(guard); DWORD previous;
   CHECK(VirtualProtect(guard + 4096, 4096, PAGE_NOACCESS, &previous));
   constexpr size_t prefix = offsetof(wsi_win32_memory, kernel_resource);
   wsi_win32_memory old = {}; old.version = WSI_WIN32_MEMORY_VERSION; old.allocation = 99;
   memcpy(guard + 4096 - prefix, &old, prefix);
   wsi_win32_memory copied;
   CHECK(wsi_win32_memory_copy(&copied, reinterpret_cast<wsi_win32_memory *>(guard + 4096 - prefix)) &&
         copied.allocation == 99 && !copied.kernel_resource && !copied.reserved);
   constexpr size_t v2_size = offsetof(wsi_win32_memory, runtime_device);
   old.version = WSI_WIN32_MEMORY_DISPLAYABLE_VERSION; old.kernel_resource = 91;
   memcpy(guard + 4096 - v2_size, &old, v2_size);
   CHECK(wsi_win32_memory_copy(&copied, reinterpret_cast<wsi_win32_memory *>(guard + 4096 - v2_size)) &&
         copied.allocation == 99 && copied.kernel_resource == 91 && !copied.runtime_device);
   CHECK(VirtualFree(guard, 0, MEM_RELEASE));

   Adapter adapter; Device producer, consumer;
   pagingValues[0] = pagingValues[1] = 0;
   init(&producer, &adapter, 0); init(&consumer, &adapter, 1);
   producer.interfaceVersion = consumer.interfaceVersion = interface_version;
   displayableAllocateBase = producer.kt.pfnAllocateCb;
   producer.kt.pfnAllocateCb = [](HANDLE h, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
      HRESULT hr = displayableAllocateBase(h, a); a->hKMResource = 0x90; return hr;
   };
   displayableImportBase = producer.vk.AllocateMemory;
   auto importer = [](VkDevice device, const VkMemoryAllocateInfo *a,
                      const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) VKAPI_CALL -> VkResult {
      const auto *info = static_cast<const wsi_memory_allocate_info *>(a->pNext);
      CHECK(info->win32_memory->version == WSI_WIN32_MEMORY_DISPLAYABLE_VERSION);
      CHECK(info->win32_memory->kernel_resource == ((uintptr_t)device == 1 ? 0x90u : 0x91u));
      VkResult result = displayableImportBase(device, a, callbacks, memory);
      if (result == VK_SUCCESS && displayableReply)
         *info->win32_written_allocation = info->win32_memory->allocation + (displayableReply == 1 ? 0x100 : 0);
      return result;
   };
   producer.vk.AllocateMemory = consumer.vk.AllocateMemory = importer;
   D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = 65; mip.TexelHeight = 17; mip.TexelDepth = 1;
   D3D10DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   desc.Usage = D3D10_DDI_USAGE_DEFAULT;
   desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_PRESENT;
   desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED | D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE;
   desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = 1;
   desc.MipLevels = desc.ArraySize = 1;
   RuntimeResource *p = nullptr, *c = nullptr; UINT pitch;
   producer.interfaceVersion = D3D10_0_7_DDI_INTERFACE_VERSION;
   CHECK(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &p, &pitch) == DXGI_ERROR_UNSUPPORTED && !p);
   producer.interfaceVersion = interface_version;
   CHECK(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &p, &pitch) == S_OK);
   CHECK(runtime_is_displayable(p));
   if (interface_version == D3D9_RUNTIME_INTERFACE) {
      legacy9::LegacyDevice legacy; legacy.slot.state = &producer;
      legacy9::Surface surface{}; surface.owner = &legacy;
      surface.format = desc.Format; surface.target = true; surface.levels = 1;
      surface.texture.reset(new legacy9::TextureLevel[1]());
      auto &res = *new (surface.image) Resource(); res.dev = &producer;
      res.storage.runtime = p;
      static unsigned presentCalls;
      presentCalls = 0;
      legacy.present = [](HANDLE device, D3DDDICB_PRESENT *args) APIENTRY -> HRESULT {
         CHECK(device == rt_device(0) && args->hContext == (HANDLE)(uintptr_t)0x300);
         CHECK(args->hSrcAllocation == 0x60 && !args->hDstAllocation);
         ++presentCalls; return S_OK;
      };
      const auto savedContext = producer.hContext;
      producer.hContext = (HANDLE)(uintptr_t)0x300;
      D3DDDI_DEVICEFUNCS table{}; legacy9::install_resource_functions(&table);
      CHECK(table.pfnPresent1);
      D3DDDIARG_PRESENTSURFACE source{&surface, 0};
      D3DDDIARG_PRESENT1 present{}; present.phSrcResources = &source;
      present.SrcResources = 1; present.Flags.Flip = 1;
      CHECK(table.pfnPresent1(&legacy, &present) == S_OK && presentCalls == 1);
      surface.lockedLevels = 1;
      CHECK(table.pfnPresent1(&legacy, &present) == D3DERR_INVALIDCALL && presentCalls == 1);
      surface.lockedLevels = 0; surface.levels = 2;
      CHECK(table.pfnPresent1(&legacy, &present) == D3DERR_INVALIDCALL && presentCalls == 1);
      surface.levels = 1; res.storage.runtime = nullptr;
      CHECK(table.pfnPresent1(&legacy, &present) == D3DERR_INVALIDCALL && presentCalls == 1);
      producer.hContext = savedContext;
      res.~Resource(); // Borrowed owner p is released by the existing contract below.
   }
   VkDeviceMemory memory = VK_NULL_HANDLE; uint32_t written = 0;
   for (displayableReply = 0; displayableReply <= 2; ++displayableReply) {
      HRESULT hr = runtime_bind_image(&producer, p, (VkImage)1, &memory, &written);
      if (displayableReply == 1) {
         CHECK(hr == S_OK && written == 0x160 && memory);
         producer.vk.FreeMemory(producer.vkdev, memory, nullptr);
      } else {
         CHECK(hr == DXGI_ERROR_UNSUPPORTED && !written && !memory && !owners[0]);
      }
   }
   displayableReply = 1;
   uint64_t bytes_evicted = 99;
   CHECK(runtime_evict(p, &bytes_evicted) == S_OK && !bytes_evicted);
   CHECK(runtime_offer(&producer, &p, 1, D3DDDI_OFFER_PRIORITY_LOW) == DXGI_ERROR_UNSUPPORTED);
   D3DDDI_OPENALLOCATIONINFO allocation_info = {};
   allocation_info.hAllocation = 0x61; allocation_info.pPrivateDriverData = &allocation;
   allocation_info.PrivateDriverDataSize = sizeof(allocation);
   D3D10DDIARG_OPENRESOURCE open = {}; open.hKMResource.handle = 0x91;
   open.NumAllocations = 1; open.pOpenAllocationInfo = &allocation_info;
   open.pPrivateDriverData = metadata; open.PrivateDriverDataSize = sizeof(metadata);
   RuntimeSharedDescription description;
   CHECK(runtime_shared_open(&consumer, &open, {rt_resource(1)}, &c, &description) == S_OK);
   CHECK(runtime_is_displayable(c));
   CHECK(runtime_bind_image(&consumer, c, (VkImage)2, &memory, &written) == S_OK && written == 0x161);
   consumer.vk.FreeMemory(consumer.vkdev, memory, nullptr);
   CHECK(runtime_destroy(c) == S_OK && runtime_destroy(p) == S_OK);
   producer.runtimeQueueAccepted = true;
   producer.kt.pfnAllocateCb = [](HANDLE h, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
      HRESULT hr = displayableAllocateBase(h, a); a->hKMResource = 0; return hr;
   };
   producer.vk.AllocateMemory = consumer.vk.AllocateMemory = [](VkDevice device, const VkMemoryAllocateInfo *a,
                                  const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) VKAPI_CALL -> VkResult {
      const auto *info = static_cast<const wsi_memory_allocate_info *>(a->pNext);
      CHECK(info->win32_memory->version == WSI_WIN32_MEMORY_RUNTIME_VERSION &&
            !info->win32_memory->kernel_resource &&
            info->win32_memory->runtime_device == rt_device((uintptr_t)device == 1 ? 0 : 1));
      VkResult result = displayableImportBase(device, a, callbacks, memory);
      if (result == VK_SUCCESS && displayableReply)
         *info->win32_written_allocation = info->win32_memory->allocation + (displayableReply == 1 ? 0 : 1);
      return result;
   };
   CHECK(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &p, &pitch) == S_OK);
   for (displayableReply = 0; displayableReply <= 2; ++displayableReply) {
      HRESULT hr = runtime_bind_image(&producer, p, (VkImage)1, &memory, &written);
      if (displayableReply == 1) {
         CHECK(hr == S_OK && written == 0x60 && memory);
         producer.vk.FreeMemory(producer.vkdev, memory, nullptr);
      } else CHECK(hr == DXGI_ERROR_UNSUPPORTED && !written && !memory && !owners[0]);
   }
   CHECK(runtime_destroy(p) == S_OK);
   producer.runtimeQueueAccepted = false;
   displayableReply = 1;
   producer.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
   CHECK(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &p, &pitch) == DXGI_ERROR_UNSUPPORTED && !p);
   producer.runtimeQueueAccepted = true;
   CHECK(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &p, &pitch) == S_OK);
   CHECK(runtime_bind_image(&producer, p, (VkImage)1, &memory, &written) == S_OK && written == 0x60);
   producer.vk.FreeMemory(producer.vkdev, memory, nullptr);
   // The compositor receives its own opened allocation for this same surface.
   consumer.interfaceVersion = D3D10_0_7_DDI_INTERFACE_VERSION;
   CHECK(runtime_shared_open(&consumer, &open, {rt_resource(1)}, &c, &description) == DXGI_ERROR_UNSUPPORTED && !c);
   consumer.runtimeQueueAccepted = true;
   CHECK(runtime_shared_open(&consumer, &open, {rt_resource(1)}, &c, &description) == S_OK);
   CHECK(runtime_is_displayable(c) && description.width == mip.TexelWidth && description.height == mip.TexelHeight);
   CHECK(runtime_bind_image(&consumer, c, (VkImage)2, &memory, &written) == S_OK && written == allocation_info.hAllocation);
   consumer.vk.FreeMemory(consumer.vkdev, memory, nullptr);
   CHECK(runtime_destroy(c) == S_OK && runtime_destroy(p) == S_OK);
   consumer.runtimeQueueAccepted = producer.runtimeQueueAccepted = false;
   runtime_device_destroy(&consumer); runtime_device_destroy(&producer);
   std::puts("PASS: guarded v1/v2 ABI, v2 alias/v3 runtime owner handshake without kernel-resource export, foreign/ignored acknowledgement rejection, shared reopen and residency protection");
}

static void legacy9_residency_contract()
{
   using namespace tgd3d::legacy9;
   Adapter adapter; Device dev; init(&dev, &adapter, 0);
   LegacyDevice legacy; legacy.slot.state = &dev;
   D3DDDI_DEVICEFUNCS table{}; install_resource_functions(&table);
   CHECK(table.pfnQueryResourceResidency && table.pfnSetPriority);
   Surface surface{}, cpu{}, privateImage{};
   surface.owner = cpu.owner = privateImage.owner = &legacy;
   surface.format = privateImage.format = DXGI_FORMAT_B8G8R8A8_UNORM;
   cpu.format = DXGI_FORMAT_UNKNOWN;
   surface.next = &cpu; cpu.next = &privateImage; legacy.surfaces = &surface;
   auto *res = new (surface.image) Resource(); res->dev = &dev; res->kind = ResKind::Image;
   auto *pinned = new (privateImage.image) Resource(); pinned->dev = &dev; pinned->kind = ResKind::Image;
   D3D10DDI_MIPINFO mip{65,17,1,65,17,1};
   D3D10DDIARG_CREATERESOURCE desc{};
   desc.pMipInfoList = &mip; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
   desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
   desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
   UINT pitch = 0;
   CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &res->storage.runtime, &pitch) == S_OK);
   static UINT queries, priorities, status;
   static HRESULT callbackResult;
   queries = priorities = 0; status = D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY; callbackResult = S_OK;
   dev.kt.pfnQueryResidencyCb = [](HANDLE h, const D3DDDICB_QUERYRESIDENCY *a) APIENTRY -> HRESULT {
      CHECK(h == rt_device(0) && !a->hResource && a->NumAllocations == 1 && a->HandleList[0] == 0x60);
      ++queries; *a->pResidencyStatus = static_cast<D3DDDI_RESIDENCYSTATUS>(status); return callbackResult;
   };
   dev.kt.pfnSetPriorityCb = [](HANDLE h, D3DDDICB_SETPRIORITY *a) APIENTRY -> HRESULT {
      CHECK(h == rt_device(0) && !a->hResource && a->NumAllocations == 1 && a->HandleList[0] == 0x60 && *a->pPriorities == 0x87654321);
      ++priorities; return callbackResult;
   };
   HANDLE handles[]{&surface, &cpu, &privateImage};
   D3DDDIARG_QUERYRESOURCERESIDENCY query{handles, 1};
   CHECK(table.pfnQueryResourceResidency(nullptr, &query) == E_INVALIDARG);
   CHECK(table.pfnQueryResourceResidency(&legacy, nullptr) == E_INVALIDARG);
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == S_OK && queries == 1);
   status = D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == S_RESIDENT_IN_SHARED_MEMORY);
   status = D3DDDI_RESIDENCYSTATUS_NOTRESIDENT;
   query.NumResources = 3;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == S_NOT_RESIDENT);
   query.pHandleList = handles + 1; query.NumResources = 2;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == S_RESIDENT_IN_SHARED_MEMORY && queries == 3);
   query.pHandleList = handles + 2; query.NumResources = 1;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == S_OK && queries == 3);
   query = {handles, 3}; handles[2] = reinterpret_cast<HANDLE>(uintptr_t(0xdead));
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == E_INVALIDARG && queries == 3);
   handles[2] = &privateImage;
   query = {nullptr, 0}; CHECK(table.pfnQueryResourceResidency(&legacy, &query) == S_OK);
   query.NumResources = 1; CHECK(table.pfnQueryResourceResidency(&legacy, &query) == E_INVALIDARG);
   query = {handles, 1}; status = 99;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == E_FAIL);
   callbackResult = E_OUTOFMEMORY;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == E_OUTOFMEMORY);
   D3DDDIARG_SETPRIORITY priority{&surface, 0x87654321};
   CHECK(table.pfnSetPriority(&legacy, &priority) == E_OUTOFMEMORY && priorities == 1);
   callbackResult = S_OK;
   CHECK(table.pfnSetPriority(&legacy, &priority) == S_OK && priorities == 2);
   priority.hResource = &cpu; CHECK(table.pfnSetPriority(&legacy, &priority) == S_OK && priorities == 2);
   priority.hResource = &privateImage; CHECK(table.pfnSetPriority(&legacy, &priority) == S_OK && priorities == 2);
   priority.hResource = reinterpret_cast<HANDLE>(uintptr_t(0xdead));
   CHECK(table.pfnSetPriority(&legacy, &priority) == E_INVALIDARG && priorities == 2);
   priority.hResource = &surface;
   dev.kt.pfnQueryResidencyCb = nullptr; dev.kt.pfnSetPriorityCb = nullptr;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == D3DERR_NOTAVAILABLE);
   CHECK(table.pfnSetPriority(&legacy, &priority) == D3DERR_NOTAVAILABLE);
   dev.lost = D3DDDIERR_DEVICEREMOVED;
   CHECK(table.pfnQueryResourceResidency(&legacy, &query) == dev.lost);
   CHECK(table.pfnSetPriority(&legacy, &priority) == dev.lost);
   dev.lost = S_OK;
   CHECK(runtime_destroy(res->storage.runtime) == S_OK); res->storage.runtime = nullptr;
   res->~Resource(); pinned->~Resource(); runtime_device_destroy(&dev);
   std::puts("PASS: native legacy9 residency/priority uses real runtime allocation; CPU/pinned storage, invalid handles, status aggregation and callback/loss failures");
}

static void pending_destroy_contract()
{
   static unsigned mode, images, vaFrees, releases, idleCalls;
   static uint64_t fenceValue;
   for (mode = 0; mode < 5; ++mode) {
      Adapter adapter; Device dev; init(&dev, &adapter, 0);
      ignoreImport = false; pagingValues[0] = 0;
      images = vaFrees = releases = idleCalls = 0;
      dev.kt.pfnFreeGpuVirtualAddressCb = [](HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *) APIENTRY -> HRESULT {
         ++vaFrees; return S_OK;
      };
      dev.kt.pfnDeallocate2Cb = [](HANDLE device, const D3DDDICB_DEALLOCATE2 *args) APIENTRY -> HRESULT {
         CHECK(device == rt_device(0) && args->hResource == rt_resource(0));
         CHECK(!args->Flags.Value && !args->NumAllocations && !args->HandleList);
         ++releases; return mode == 3 ? E_FAIL : S_OK;
      };
      if (mode == 4) dev.kt.pfnDeallocate2Cb = nullptr;
      dev.kt.pfnDeallocateCb = [](HANDLE device, const D3DDDICB_DEALLOCATE *args) APIENTRY -> HRESULT {
         CHECK(device == rt_device(0) && args->hResource == rt_resource(0));
         ++releases; return S_OK;
      };
      D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = 65; mip.TexelHeight = 17; mip.TexelDepth = 1;
      D3D10DDIARG_CREATERESOURCE desc = {}; desc.pMipInfoList = &mip;
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
      desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
      alignas(Resource) unsigned char privateBytes[sizeof(Resource)];
      auto *res = new (privateBytes) Resource;
      res->dev = &dev; res->kind = ResKind::Image; dev.resources = res;
      UINT pitch;
      auto &store = res->storage; store.image = (VkImage)1;
      CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &store.runtime, &pitch) == S_OK);
      CHECK(runtime_bind_image(&dev, store.runtime, store.image, &store.memory) == S_OK);
      CHECK(owners[0] && dev.runtimeOwners);
      store.lastUse = dev.submitted = 7; dev.fence = (VkSemaphore)1;
      fenceValue = 6; dev.runtimeFenceValue = &fenceValue;
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *value) VKAPI_CALL {
         *value = 6; return VK_SUCCESS;
      };
      dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL {
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      };
      dev.vk.DeviceWaitIdle = [](VkDevice) VKAPI_CALL {
         ++idleCalls;
         if (mode == 0) { fenceValue = 7; return VK_SUCCESS; }
         if (mode == 2) { fenceValue = UINT64_MAX; return VK_SUCCESS; }
         return mode == 3 ? VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_HOST_MEMORY;
      };
      dev.vk.DestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(image == (VkImage)1); ++images;
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL {
         const auto *p = owners[0]; CHECK(p);
         VkResult hr = p->free_gpu(p->context, 0x100000, sizeof(bytes));
         CHECK((hr != VK_SUCCESS) == (mode == 3));
         p->release(p->context); owners[0] = nullptr;
      };
      D3D10DDI_DEVICEFUNCS table = {};
      resource_fill_table(&table);
      table.pfnDestroyResource({&dev}, {privateBytes});
      std::memset(privateBytes, 0x5a, sizeof(privateBytes)); /* runtime can reuse this slot now */
      CHECK(FAILED(dev.lost) && idleCalls == 1 && releases == 1 && !dev.resources && !dev.runtimeOwners);
      CHECK(images == (mode == 0) && vaFrees == (mode == 0));
      CHECK(bool(dev.parkedImages) == (mode != 0));
      if (mode != 0) {
         CHECK(owners[0] && owners[0]->allocation == (mode == 3 ? 0x60u : 0u));
         void *ptr = nullptr;
         CHECK(owners[0]->map_cpu(owners[0]->context, &ptr) == VK_ERROR_DEVICE_LOST);
         dev.vk.DeviceWaitIdle = [](VkDevice) VKAPI_CALL {fenceValue = 7; return VK_SUCCESS;};
         CHECK(cleanup_idle(&dev));
         release_parked_images(&dev);
         CHECK(images == 1 && !owners[0] && !dev.parkedImages && releases == 1 && !vaFrees);
      }
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: failed resource wait checks idle, keeps GPU objects on ambiguity, hands off backing only on the original DDI and never replays a late callback");
}

static unsigned cleanupMode, cleanupFreeCalls, cleanupUnlockCalls, cleanupDeallocCalls;
static bool cleanupDeallocationFails;
static void failed_cleanup_ownership_contract()
{
   for (unsigned scenario = 0; scenario < 6; ++scenario) {
      cleanupMode = scenario / 2; cleanupDeallocationFails = scenario % 2;
      Adapter adapter; Device dev; ignoreImport = false; pagingValues[0] = 0;
      init(&dev, &adapter, 0);
      cleanupFreeCalls = cleanupUnlockCalls = cleanupDeallocCalls = 0;
      dev.kt.pfnFreeGpuVirtualAddressCb = [](HANDLE h, const D3DDDICB_FREEGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->BaseAddress == 0x100000 && a->Size == sizeof(bytes));
         ++cleanupFreeCalls; return cleanupMode == 0 ? E_FAIL : S_OK;
      };
      dev.kt.pfnUnlock2Cb = [](HANDLE h, const D3DDDICB_UNLOCK2 *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hAllocation == 0x60);
         ++cleanupUnlockCalls;
         return cleanupMode == 1 && cleanupUnlockCalls == 1 ? E_FAIL : S_OK;
      };
      dev.kt.pfnDeallocateCb = [](HANDLE h, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hResource == rt_resource(0));
         CHECK(!a->NumAllocations && !a->HandleList);
         ++cleanupDeallocCalls; return cleanupDeallocationFails ? E_FAIL : S_OK;
      };
      D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = 65; mip.TexelHeight = 17; mip.TexelDepth = 1;
      D3D10DDIARG_CREATERESOURCE desc = {}; desc.pMipInfoList = &mip;
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
      desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
      RuntimeResource *resource = nullptr; UINT pitch = 0; VkDeviceMemory memory;
      CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &resource, &pitch) == S_OK);
      CHECK(runtime_bind_image(&dev, resource, (VkImage)1, &memory) == S_OK);
      const auto *owner = owners[0]; CHECK(owner && owner->allocation == 0x60);
      /* Keep the import's separate reference while inspecting cleanup. There
       * is no in-flight GPU or DDI return here; runtime handles stay valid. */
      VkResult freed = owner->free_gpu(owner->context, 0x100000, sizeof(bytes));
      CHECK((freed == VK_SUCCESS) == (cleanupMode != 0));
      if (cleanupMode == 0) {
         CHECK(owner->free_gpu(owner->context, 0x100000, sizeof(bytes)) != VK_SUCCESS);
         CHECK(cleanupFreeCalls == 1); /* no replay of unconfirmed VA release */
      }
      const HRESULT destroyed = runtime_destroy(resource); /* consumes owner ref */
      CHECK(FAILED(destroyed) == (cleanupMode != 2 || cleanupDeallocationFails));
      CHECK(owner->allocation == (cleanupDeallocationFails ? 0x60u : 0u));
      CHECK(cleanupDeallocCalls == 1 && cleanupFreeCalls == 1 && cleanupUnlockCalls == 1);
      void *cpu = nullptr;
      CHECK(owner->map_cpu(owner->context, &cpu) == VK_ERROR_DEVICE_LOST);
      /* ICD imports retain their own reference, not a Resource pointer. Late
       * cleanup must never replay VA or runtime callbacks after destruction. */
      const VkResult lateFree = owner->free_gpu(owner->context, 0x100000, sizeof(bytes));
      CHECK((lateFree != VK_SUCCESS) == (cleanupMode == 0 && cleanupDeallocationFails));
      owner->release(owner->context); owners[0] = nullptr;
      CHECK(cleanupDeallocCalls == 1 && cleanupFreeCalls == 1 && cleanupUnlockCalls == 1);
      runtime_device_destroy(&dev);
   }
   /* A creation failure is recoverable only if its acquired allocation was
    * cleaned up. No callback may be replayed after the creation DDI returns. */
   for (bool failCleanup : {false, true}) {
      Adapter adapter; Device dev; init(&dev, &adapter, 0);
      cleanupMode = failCleanup; cleanupDeallocCalls = 0;
      dev.kt.pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *) APIENTRY -> HRESULT {
         return D3DDDIERR_OUTOFVIDEOMEMORY;
      };
      dev.kt.pfnDeallocateCb = [](HANDLE h, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT {
         CHECK(h == rt_device(0) && a->hResource == rt_resource(0));
         ++cleanupDeallocCalls; return cleanupMode ? E_FAIL : S_OK;
      };
      D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = 65; mip.TexelHeight = 17; mip.TexelDepth = 1;
      D3D10DDIARG_CREATERESOURCE desc = {}; desc.pMipInfoList = &mip;
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
      desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
      RuntimeResource *resource = nullptr; UINT pitch = 0;
      CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &resource, &pitch) ==
            (failCleanup ? D3DDDIERR_DEVICEREMOVED : D3DDDIERR_OUTOFVIDEOMEMORY));
      CHECK(!resource && cleanupDeallocCalls == 1);
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: failed VA free not replayed; failed deallocation keeps allocation identity for retained imports; late cleanup never replays runtime callbacks; successful resource deallocation closes remaining mappings; creation cleanup failure overrides recoverable OOM (CPU control)");
}

static void ordinary_backbuffer_contracts()
{
   CHECK(!owners[0]); pagingValues[0] = 0;
   Adapter adapter; Device dev; init(&dev, &adapter, 0);
   D3D10DDI_MIPINFO mip = {65,17,1,65,17,1};
   D3D10DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   desc.Usage = D3D10_DDI_USAGE_DEFAULT;
   desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   for (UINT version : {D3D11_1_DDI_INTERFACE_VERSION, D3DWDDM2_0_DDI_INTERFACE_VERSION}) {
      dev.interfaceVersion = version;
      for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM}) {
         desc.Format = format;
         for (UINT discard : {0u, UINT(D3D10_DDI_RESOURCE_MISC_DISCARD_ON_PRESENT)}) {
            desc.MiscFlags = discard;
            const unsigned allocated = allocations, released = deallocations;
            RuntimeResource *resource = nullptr; UINT pitch = 0;
            CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &resource, &pitch) == S_OK);
            CHECK(allocations == allocated + 1 && pitch == 384);
            CHECK(allocation.Format == (format == DXGI_FORMAT_R8G8B8A8_UNORM ?
                                         D3DDDIFMT_A8B8G8R8 : D3DDDIFMT_A8R8G8B8));
            CHECK(allocation.Buffer.flags & TG_GPU_ALLOCATION_LINEAR_SURFACE);
            CHECK(runtime_allocation(resource) == 0x60 && !runtime_is_primary(resource));
            VkDeviceMemory memory = VK_NULL_HANDLE;
            CHECK(runtime_bind_image(&dev, resource, (VkImage)1, &memory) == S_OK && memory);
            CHECK(owners[0] && deallocations == released);
            dev.vk.FreeMemory(dev.vkdev, memory, nullptr);
            CHECK(runtime_destroy(resource) == S_OK && deallocations == released + 1);
         }
      }
   }
   desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.MiscFlags = 0;
   for (unsigned failure = 0; failure < 7; ++failure) {
      auto invalid = desc;
      switch (failure) {
      case 0: invalid.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; break;
      case 1: invalid.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
      case 2: invalid.SampleDesc.Count = 4; break;
      case 3: invalid.ArraySize = 2; break;
      case 4: invalid.BindFlags = D3D10_DDI_BIND_RENDER_TARGET; break;
      case 5: invalid.MapFlags = D3D10_DDI_MAP_READ; break;
      case 6: invalid.Usage = D3D10_DDI_USAGE_DYNAMIC; break;
      }
      const unsigned allocated = allocations;
      RuntimeResource *resource = nullptr; UINT pitch = 0;
      CHECK(runtime_shared_create(&dev, &invalid, {rt_resource(0)}, &resource, &pitch) ==
            DXGI_ERROR_UNSUPPORTED && !resource && allocations == allocated);
   }
   dev.kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *) APIENTRY -> HRESULT { return E_OUTOFMEMORY; };
   RuntimeResource *resource = nullptr; UINT pitch = 0;
   CHECK(runtime_shared_create(&dev, &desc, {rt_resource(0)}, &resource, &pitch) == E_OUTOFMEMORY && !resource);
   runtime_device_destroy(&dev);
   std::puts("PASS: ordinary RGBA/BGRA backbuffers use typed pitched runtime allocations, acknowledged imports and owner teardown; old layout restrictions and allocation failure preserved (CPU control)");
}

static void shared_offer_contracts()
{
   Adapter adapter; Device producer, consumer;
   init(&producer, &adapter, 0); init(&consumer, &adapter, 1);
   D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = 65; mip.TexelHeight = 17; mip.TexelDepth = 1;
   D3D10DDIARG_CREATERESOURCE desc = {}; desc.pMipInfoList = &mip;
   desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
   desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_PRESENT;
   desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
   desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
   Resource source, opened;
   source.dev = &producer; opened.dev = &consumer;
   source.kind = opened.kind = ResKind::Image;
   source.usage = opened.usage = desc.Usage;
   source.misc = opened.misc = desc.MiscFlags; source.bind = opened.bind = desc.BindFlags;
   CHECK(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &source.storage.runtime, &source.pitch) == S_OK);
   D3DDDI_OPENALLOCATIONINFO info = {}; info.hAllocation = 0x61;
   info.pPrivateDriverData = &allocation; info.PrivateDriverDataSize = sizeof(allocation);
   D3D10DDIARG_OPENRESOURCE open = {}; open.NumAllocations = 1; open.pOpenAllocationInfo = &info;
   open.hKMResource.handle = 0x99; open.pPrivateDriverData = metadata; open.PrivateDriverDataSize = sizeof(metadata);
   RuntimeSharedDescription description;
   CHECK(runtime_shared_open(&consumer, &open, {rt_resource(1)}, &opened.storage.runtime, &description) == S_OK);
   static unsigned offers, reclaims;
   static HRESULT offerResult;
   offers = reclaims = 0; offerResult = E_OUTOFMEMORY;
   for (Device *dev : {&producer, &consumer}) {
      dev->kt.pfnOfferAllocationsCb = [](HANDLE h, const D3DDDICB_OFFERALLOCATIONS *a) APIENTRY -> HRESULT {
         CHECK(a->NumAllocations == 1 && a->HandleList[0] == 0x60 + index(h));
         CHECK(a->Priority == D3DDDI_OFFER_PRIORITY_NORMAL); ++offers; return offerResult;
      };
      dev->kt.pfnReclaimAllocations2Cb = [](HANDLE h, D3DDDICB_RECLAIMALLOCATIONS2 *a) APIENTRY -> HRESULT {
         CHECK(a->PagingQueue == 0x40 + index(h) && a->NumAllocations == 1);
         CHECK(a->HandleList[0] == 0x60 + index(h)); ++reclaims;
         a->pDiscarded[0] = FALSE; a->PagingFenceValue = 11; return E_PENDING;
      };
   }
   View view; view.res = &source; producer.stage[STAGE_PS].srv[0] = &view;
   DXGI1_3_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_residency13(&dxgi);
   DXGI_DDI_HRESOURCE resource = (DXGI_DDI_HRESOURCE)&source;
   DXGI_DDI_ARG_OFFERRESOURCES offer = {(DXGI_DDI_HDEVICE)&producer, &resource, 1, D3DDDI_OFFER_PRIORITY_NORMAL};
   CHECK(dxgi.pfnOfferResources(&offer) == E_OUTOFMEMORY && offers == 1);
   CHECK(!runtime_is_offered(source.storage.runtime) && producer.stage[STAGE_PS].srv[0] == &view);
   offerResult = S_OK;
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK && offers == 2);
   CHECK(runtime_is_offered(source.storage.runtime) && !runtime_is_offered(opened.storage.runtime));
   CHECK(!producer.stage[STAGE_PS].srv[0]);
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && offers == 2);
   offer.hDevice = (DXGI_DDI_HDEVICE)&consumer;
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && offers == 2);
   BOOL discarded = TRUE;
   DXGI_DDI_ARG_RECLAIMRESOURCES reclaim = {(DXGI_DDI_HDEVICE)&producer, &resource, &discarded, 1};
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && reclaims == 1 && !discarded);
   CHECK(pagingValues[0] == 11 && !runtime_is_offered(source.storage.runtime));
   resource = (DXGI_DDI_HRESOURCE)&opened;
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK && offers == 3);
   reclaim.hDevice = (DXGI_DDI_HDEVICE)&consumer;
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && reclaims == 2 && !discarded);
   CHECK(pagingValues[1] == 11 && !producer.submitted && !consumer.submitted);
   const unsigned released = deallocations;
   CHECK(runtime_destroy(source.storage.runtime) == S_OK);
   CHECK(runtime_allocation(opened.storage.runtime) == 0x61 && deallocations == released + 1);
   CHECK(runtime_destroy(opened.storage.runtime) == S_OK && deallocations == released + 2);
   source.storage.runtime = opened.storage.runtime = nullptr;
   runtime_device_destroy(&producer); runtime_device_destroy(&consumer);
   std::puts("PASS: shared create/open owners reach Offer/Reclaim with their own allocation handles, preserve callback failures, reject repeats/foreign owners, and wait only for paging (CPU control)");
}

void runtime_contracts()
{
   Adapter adapter; Device producer, consumer; init(&producer, &adapter, 0); init(&consumer, &adapter, 1);
   D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = 65; mip.TexelHeight = 17; mip.TexelDepth = 1;
   D3D10DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
   desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = 1; desc.MipLevels = desc.ArraySize = 1;
   desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED | D3D10_DDI_RESOURCE_MISC_DISCARD_ON_PRESENT;
   RuntimeResource *p = nullptr, *c = nullptr; UINT pitch = 0;
   CHECK(SUCCEEDED(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &p, &pitch)) && pitch == 384);
   D3DDDI_OPENALLOCATIONINFO info = {}; info.hAllocation = 0x61;
   info.pPrivateDriverData = &allocation; info.PrivateDriverDataSize = sizeof(allocation);
   D3D10DDIARG_OPENRESOURCE open = {}; open.NumAllocations = 1; open.pOpenAllocationInfo = &info;
   open.hKMResource.handle = 0x99; open.pPrivateDriverData = metadata; open.PrivateDriverDataSize = sizeof(metadata);
   RuntimeSharedDescription description;
   CHECK(SUCCEEDED(runtime_shared_open(&consumer, &open, {rt_resource(1)}, &c, &description)));
   CHECK(allocations == 1 && description.pitch == 384 && description.width == 65 && description.height == 17);
   VkDeviceMemory pm, cm;
   CHECK(SUCCEEDED(runtime_bind_image(&producer, p, (VkImage)1, &pm)));
   CHECK(SUCCEEDED(runtime_bind_image(&consumer, c, (VkImage)2, &cm)));
   CHECK(maps == 2 && locks == 2 && waits == 4);
   bytes[123] = 0x5a;
   producer.vk.FreeMemory(producer.vkdev, pm, nullptr); CHECK(SUCCEEDED(runtime_destroy(p)));
   CHECK(deallocations == 1 && bytes[123] == 0x5a && runtime_allocation(c) == 0x61);
   CHECK(owners[1] && !owners[0]);
   consumer.vk.FreeMemory(consumer.vkdev, cm, nullptr); CHECK(SUCCEEDED(runtime_destroy(c)));
   CHECK(deallocations == 2 && frees == 2 && unlocks == 2);
   std::puts("PASS: 65x17 shared pitch/metadata, E_PENDING paging, consumer handles and independent owner teardown");

   /* Frozen .158 GetStandardAllocationDriverData returns this 48-byte
    * allocation ABI with zero resource-level bytes. It predates TGSR and
    * must not allocate replacement storage when opened by a consumer. */
   const unsigned allocated_before_standard = allocations;
   for (unsigned primary = 0; primary < 2; primary++) {
      for (unsigned alpha = 0; alpha < 2; alpha++) {
         tg_gpu_primary_allocation_request standard = {
            {TG_GPU_ALLOCATION_ABI, TG_GPU_ALLOCATION_CPU_VISIBLE |
               (primary ? TG_GPU_ALLOCATION_DISPLAY_PRIMARY : 0), UINT64_C(720) * 1280 * 4},
            alpha ? D3DDDIFMT_A8R8G8B8 : D3DDDIFMT_X8R8G8B8,
            {primary ? 60u : 0u, primary ? 1u : 0u}, D3DDDI_ROTATION_IDENTITY,
            720, 1280, 2880, 0};
         D3DDDI_OPENALLOCATIONINFO si = {};
         si.hAllocation = 0x61; si.pPrivateDriverData = &standard; si.PrivateDriverDataSize = sizeof(standard);
         D3D10DDIARG_OPENRESOURCE so = {};
         so.NumAllocations = 1; so.pOpenAllocationInfo = &si;
         RuntimeResource *opened = nullptr;
         CHECK(SUCCEEDED(runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description)));
         CHECK(allocations == allocated_before_standard && runtime_allocation(opened) == 0x61);
         CHECK(runtime_is_primary(opened) == bool(primary));
         CHECK(description.width == 720 && description.height == 1280 && description.pitch == 2880);
         CHECK(description.format == (alpha ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8X8_UNORM));
         CHECK(bool(description.bind_flags & D3D10_DDI_BIND_PRESENT) == bool(primary));
         CHECK(SUCCEEDED(runtime_destroy(opened)));
         standard.ModeRotation = primary ? D3DDDI_ROTATION_270 + 1 : D3DDDI_ROTATION_IDENTITY;
         CHECK(runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description) == DXGI_ERROR_UNSUPPORTED && !opened);
         standard.ModeRotation = 0; standard.Buffer.bytes += 4096;
         CHECK(runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description) == DXGI_ERROR_UNSUPPORTED && !opened);
         standard.Buffer.bytes -= 4096;
         standard.Rotation = D3DDDI_ROTATION_90;
         /* A new angle cannot reinterpret the producer's old storage. */
         CHECK(runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description) == DXGI_ERROR_UNSUPPORTED && !opened);
         standard.Width = 1280; standard.Height = 720; standard.Pitch = 5120;
         /* Rotated direct primaries carry matching storage; shadows remain
          * logical copy sources and cannot themselves request DC rotation. */
         const HRESULT rotated = runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description);
         if (primary) {
            CHECK(rotated == S_OK && opened && runtime_is_primary(opened));
            CHECK(description.width == 1280 && description.height == 720 && description.pitch == 5120);
            CHECK(allocations == allocated_before_standard && runtime_allocation(opened) == 0x61);
            CHECK(SUCCEEDED(runtime_destroy(opened)));
         } else {
            CHECK(rotated == DXGI_ERROR_UNSUPPORTED && !opened);
         }
         standard.Rotation = D3DDDI_ROTATION_IDENTITY;
         adapter.callbacks=nullptr;
         if(primary)CHECK(runtime_shared_open(&consumer,&so,{rt_resource(1)},&opened,&description)==DXGI_ERROR_UNSUPPORTED&&!opened);
         display_capability(adapter);
         const HRESULT landscape = runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description);
         CHECK(landscape == S_OK && opened && runtime_is_primary(opened) == bool(primary));
         CHECK(runtime_primary_external(opened) == bool(primary));
         CHECK(description.width == 1280 && description.height == 720 && description.pitch == 5120);
         CHECK(allocations == allocated_before_standard && runtime_allocation(opened) == 0x61);
         CHECK(SUCCEEDED(runtime_destroy(opened)));
         standard.Width=1920;standard.Height=1080;standard.Pitch=7680;standard.Buffer.bytes=UINT64_C(1920)*1080*4;
         CHECK(runtime_shared_open(&consumer,&so,{rt_resource(1)},&opened,&description)==S_OK);
         CHECK(description.width==1920&&description.height==1080&&description.pitch==7680);
         CHECK(runtime_primary_external(opened)==bool(primary)&&SUCCEEDED(runtime_destroy(opened)));
         standard.Pitch += 4;
         CHECK(runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description) == DXGI_ERROR_UNSUPPORTED && !opened);
         standard.Pitch -= 4;
         standard.Rotation = D3DDDI_ROTATION_270 + 1;
         CHECK(runtime_shared_open(&consumer, &so, {rt_resource(1)}, &opened, &description) == DXGI_ERROR_UNSUPPORTED && !opened);
      }
   }
   std::puts("PASS: standard primary/shadow opens without TGSR, XRGB/ARGB identity and consumer-owned handles (CPU control)");

   /* The ICD must positively acknowledge importing the runtime allocation. */
   CHECK(SUCCEEDED(runtime_shared_create(&producer, &desc, {rt_resource(0)}, &p, &pitch)));
   ignoreImport = true;
   CHECK(runtime_bind_image(&producer, p, (VkImage)1, &pm) == DXGI_ERROR_UNSUPPORTED && !pm);
   ignoreImport = false;
   DXGI_DDI_BASE_CALLBACKS callbacks = {};
   callbacks.pfnPresentCb = [](HANDLE h, DXGIDDICB_PRESENT *a) APIENTRY -> HRESULT {
      CHECK(h == rt_device(0) && a->hContext == (HANDLE)(uintptr_t)0x300);
      CHECK(a->hSrcAllocation == 0x60 && !a->hDstAllocation && a->pDXGIContext == (void *)0x12345);
      CHECK(!a->SyncIntervalOverrideValid && a->SyncIntervalOverride == DXGI_DDI_FLIP_INTERVAL_IMMEDIATE);
      ++presents; return presentStatus;
   };
   producer.dxgi = &callbacks;
   Resource surface; surface.dev = &producer; surface.storage.runtime = p;
   DXGI_DDI_ARG_PRESENT present = {}; present.hDevice = (DXGI_DDI_HDEVICE)&producer;
   present.hSurfaceToPresent = (DXGI_DDI_HRESOURCE)&surface; present.Flags.Blt = 1;
   present.pDXGIContext = (void *)0x12345; present.FlipInterval = DXGI_DDI_FLIP_INTERVAL_IMMEDIATE;
   DXGI1_1_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_table(&dxgi, true);
   presentStatus = DXGI_STATUS_OCCLUDED;
   for (unsigned interval = 0; interval <= DXGI_DDI_FLIP_INTERVAL_FOUR; ++interval) {
      present.FlipInterval = static_cast<DXGI_DDI_FLIP_INTERVAL_TYPE>(interval);
      CHECK(dxgi.pfnPresent(&present) == DXGI_STATUS_OCCLUDED && presents == interval + 1);
      CHECK(static_cast<unsigned>(present.FlipInterval) == interval);
   }
   present.FlipInterval = static_cast<DXGI_DDI_FLIP_INTERVAL_TYPE>(DXGI_DDI_FLIP_INTERVAL_FOUR + 1);
   CHECK(dxgi.pfnPresent(&present) == DXGI_ERROR_UNSUPPORTED && presents == 5);
   present.FlipInterval = DXGI_DDI_FLIP_INTERVAL_IMMEDIATE;
   present.Flags.AllowTearing = 1;
   CHECK(dxgi.pfnPresent(&present) == DXGI_ERROR_UNSUPPORTED && presents == 5);
   present.Flags.AllowTearing = 0;
   presentStatus = DXGI_ERROR_DEVICE_REMOVED;
   CHECK(dxgi.pfnPresent(&present) == DXGI_ERROR_DEVICE_REMOVED && FAILED(producer.lost));
   CHECK(SUCCEEDED(runtime_destroy(p)));
   runtime_device_destroy(&consumer); runtime_device_destroy(&producer);
   std::puts("PASS: rejected ignored owner import; Present preserves token/status and caller intervals 0..4 without a sync override; invalid interval/tearing still rejected (CPU control)");
   primary_creation_contract();
   primary_private_format_contract();
   primary_mode_completion_contract();
   presentation13_contracts();
   shared_tiled_contracts();
   removed_paging_fence_contract();
   displayable_owner_contract(D3DWDDM2_0_DDI_INTERFACE_VERSION);
   displayable_owner_contract(D3D11_1_DDI_INTERFACE_VERSION);
   displayable_owner_contract(D3D9_RUNTIME_INTERFACE);
   failed_cleanup_ownership_contract();
   pending_destroy_contract();
   ordinary_backbuffer_contracts();
   shared_offer_contracts();
   legacy9_residency_contract();
}
