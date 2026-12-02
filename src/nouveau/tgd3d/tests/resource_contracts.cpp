/* SPDX-License-Identifier: MIT
 * Resource creation failures through the real DDI, without GPU submission.
 */
#include "tgd3d.h"
#include <cstdio>
#include <cstdlib>
using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static unsigned failureStep, calls, liveImages, liveBuffers, liveMemory, notifications;
static VkDeviceSize bufferSize;
static VkResult failureResult;
static HRESULT reported;

static void init(Device *dev, Adapter *adapter)
{
   calls = liveImages = liveBuffers = liveMemory = notifications = 0;
   reported = S_OK;
   dev->adapter = adapter; dev->caps = &adapter->vk.caps;
   dev->vkdev = (VkDevice)(uintptr_t)1;
   adapter->vk.caps.memory.memoryTypeCount = 1;
   adapter->vk.caps.memory.memoryTypes[0].propertyFlags =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   dev->um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
      CHECK(!liveImages && !liveBuffers && !liveMemory);
      reported = hr; ++notifications;
   };
   dev->vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
      ++calls; if (failureStep == 1) return failureResult;
      *out = (VkImage)(uintptr_t)2; ++liveImages; return VK_SUCCESS;
   };
   dev->vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *info, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
      ++calls; if (failureStep == 1) return failureResult;
      bufferSize = info->size; *out = (VkBuffer)(uintptr_t)3; ++liveBuffers; return VK_SUCCESS;
   };
   dev->vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *out) VKAPI_CALL { *out = {16384, 4096, 1}; };
   dev->vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *out) VKAPI_CALL { *out = {bufferSize, 4096, 1}; };
   dev->vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
      ++calls; if (failureStep == 2) return failureResult;
      *out = (VkDeviceMemory)(uintptr_t)4; ++liveMemory; return VK_SUCCESS;
   };
   dev->vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) VKAPI_CALL {
      ++calls; return failureStep == 3 ? failureResult : VK_SUCCESS;
   };
   dev->vk.BindBufferMemory = [](VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) VKAPI_CALL {
      ++calls; return failureStep == 3 ? failureResult : VK_SUCCESS;
   };
   dev->vk.MapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **) VKAPI_CALL {
      ++calls; CHECK(failureStep == 4); return failureResult;
   };
   dev->vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(liveImages == 1); --liveImages; };
   dev->vk.DestroyBuffer = [](VkDevice, VkBuffer, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(liveBuffers == 1); --liveBuffers; };
   dev->vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(liveMemory == 1); --liveMemory; };
}

static void dynamic_unmap_failure_contract()
{
   for (bool dedicated : {false, true}) {
      Adapter adapter; Device dev; init(&dev, &adapter);
      D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
      uint8_t mappedByte = 0;
      Chunk *chunk = new Chunk;
      chunk->buffer = (VkBuffer)(uintptr_t)3;
      chunk->memory = (VkDeviceMemory)(uintptr_t)4;
      chunk->cpu = &mappedByte;
      chunk->size = chunk->used = 512;
      chunk->dedicated = dedicated;
      chunk->live = dedicated ? 1 : 2; /* pooled case has an unrelated live slice */
      liveBuffers = liveMemory = 1;
      dev.chunks.push_back(chunk);
      if (!dedicated) dev.currentChunk = chunk;
      dev.vk.UnmapMemory = [](VkDevice, VkDeviceMemory memory) VKAPI_CALL {
         CHECK(memory == (VkDeviceMemory)(uintptr_t)4 && liveMemory == 1);
      };
      Resource res;
      res.dev = &dev; res.kind = ResKind::Image;
      res.format = DXGI_FORMAT_R8G8B8A8_UNORM;
      res.width = res.height = 8; res.depth = res.mips = 1;
      res.maps.resize(1);
      res.maps[0].mapped = res.maps[0].write = true;
      res.maps[0].upload = {chunk, 0, 256};
      /* A successful Map preceded the device loss; Unmap must still release
       * its CPU-only upload. No command or completion is fabricated. */
      dev.lost = DXGI_ERROR_DEVICE_REMOVED;
      table.pfnDynamicResourceUnmap({&dev}, {&res}, 0);
      CHECK(!res.maps[0].mapped && !res.maps[0].upload && dev.deferredSlices.empty());
      CHECK(dev.cmd == VK_NULL_HANDLE && !dev.cmdHasWork && !notifications);
      table.pfnDynamicResourceUnmap({&dev}, {&res}, 0); /* no double release */
      if (dedicated) {
         CHECK(dev.chunks.empty() && !liveBuffers && !liveMemory);
      } else {
         CHECK(chunk->live == 1 && chunk->used == 512 && liveBuffers == 1 && liveMemory == 1);
         slice_release(&dev, {chunk, 256, 256}, 0);
         CHECK(!chunk->live && !chunk->used);
      }
      upload_destroy(&dev);
      CHECK(dev.chunks.empty() && !liveBuffers && !liveMemory);
   }
   std::puts("PASS: failed dynamic-texture Unmap releases its upload once, preserves other live slices and submits no GPU work (CPU control)");
}

static void msaa_format_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter);
   adapter.vk.caps.sampleLocations = adapter.vk.caps.sampleRateShading = true;
   static VkSampleCountFlags supported;
   supported = 15;
   adapter.vk.vk.GetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat format, VkFormatProperties *out) VKAPI_CALL {
      *out = {};
      const bool depth = format == VK_FORMAT_D16_UNORM || format == VK_FORMAT_D32_SFLOAT ||
         format == VK_FORMAT_D24_UNORM_S8_UINT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
      out->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
         (depth ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
   };
   adapter.vk.vk.GetPhysicalDeviceImageFormatProperties2 = [](VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *, VkImageFormatProperties2 *out) VKAPI_CALL {
      out->imageFormatProperties.sampleCounts = supported; return VK_SUCCESS;
   };
   D3D10DDI_DEVICEFUNCS table = {}; device_fill_table(&table);
   const UINT target = D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET;
   const UINT load = D3D10_DDI_FORMAT_SUPPORT_MULTISAMPLE_LOAD;
   struct { DXGI_FORMAT format; UINT flags, quality; } cases[] = {
      {DXGI_FORMAT_R8G8B8A8_UNORM, target | load, 1}, {DXGI_FORMAT_B8G8R8A8_UNORM, target | load, 1},
      {DXGI_FORMAT_D16_UNORM, target, 1}, {DXGI_FORMAT_D32_FLOAT, target, 1},
      {DXGI_FORMAT_D24_UNORM_S8_UINT, target, 1}, {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, target, 1},
      {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, load, 0}, {DXGI_FORMAT_X24_TYPELESS_G8_UINT, load, 0},
      {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, load, 0}, {DXGI_FORMAT_X32_TYPELESS_G8X24_UINT, load, 0},
      {DXGI_FORMAT_R32_TYPELESS, 0, 1}, {DXGI_FORMAT_R24G8_TYPELESS, 0, 1}, {DXGI_FORMAT_R8G8B8A8_TYPELESS, 0, 1},
   };
   for (const auto &c : cases) {
      UINT flags = ~0u; table.pfnCheckFormatSupport({&dev}, c.format, &flags);
      CHECK((flags & (target | load)) == c.flags);
      for (UINT samples : {2u, 4u, 8u}) {
         UINT quality = ~0u; table.pfnCheckMultisampleQualityLevels({&dev}, c.format, samples, &quality);
         CHECK(quality == c.quality);
      }
      if (c.flags == target) CHECK(!(flags & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET));
   }
   supported = VK_SAMPLE_COUNT_1_BIT;
   for (const auto &c : cases) {
      UINT flags = ~0u; table.pfnCheckFormatSupport({&dev}, c.format, &flags);
      CHECK(!(flags & (target | load)));
   }
   CHECK(!calls && !notifications && !dev.resources);
   std::puts("PASS: MSAA format/quality caps distinguish depth targets, aspect SRVs, color views and typeless storage; unsupported hardware samples stay disabled (CPU control)");
}

static void msaa_resource_contract()
{
   static VkSampleCountFlagBits createdSamples;
   static VkImageCreateFlags createdFlags;
   D3D10DDI_DEVICEFUNCS table = {}; device_fill_table(&table); resource_fill_table(&table);
   for (UINT samples : {2u, 4u, 8u}) for (UINT quality : {0u, 0xffffffffu, 0xfffffffeu})
   for (bool depth : {false, true}) for (UINT fail : {0u, 1u, 2u, 3u}) {
      Adapter adapter; Device dev; init(&dev, &adapter);
      failureStep = fail; failureResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
      adapter.vk.caps.sampleLocations = adapter.vk.caps.sampleRateShading = true;
      adapter.vk.vk.GetPhysicalDeviceImageFormatProperties2 = [](VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *in, VkImageFormatProperties2 *out) VKAPI_CALL {
         CHECK(in->type == VK_IMAGE_TYPE_2D && in->tiling == VK_IMAGE_TILING_OPTIMAL);
         CHECK(in->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT));
         out->imageFormatProperties.sampleCounts = 15; return VK_SUCCESS;
      };
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *info, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
         createdSamples = info->samples; createdFlags = info->flags;
         ++calls; if (failureStep == 1) return failureResult;
         *out = (VkImage)(uintptr_t)2; ++liveImages; return VK_SUCCESS;
      };
      D3D10DDI_MIPINFO mip{64,64,1,64,64,1};
      D3D10DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.MipLevels = desc.ArraySize = 1;
      desc.SampleDesc = {samples, quality}; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      desc.Format = depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = depth ? D3D10_DDI_BIND_DEPTH_STENCIL : D3D10_DDI_BIND_RENDER_TARGET;
      UINT levels = 0; table.pfnCheckMultisampleQualityLevels({&dev}, desc.Format, samples, &levels); CHECK(levels == 1);
      table.pfnCheckMultisampleQualityLevels({&dev}, desc.Format, 3, &levels); CHECK(!levels);
      alignas(Resource) unsigned char memory[sizeof(Resource)];
      table.pfnCreateResource({&dev}, &desc, {memory}, {});
      CHECK(createdSamples == samples && !!(createdFlags & VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT) == depth);
      if (!fail) {
         auto *res = reinterpret_cast<Resource *>(memory);
         CHECK(!notifications && res->samples == samples && res->centeredSamples == (quality == 0xfffffffeu));
         table.pfnDestroyResource({&dev}, {memory});
      } else CHECK(notifications == 1 && reported == E_OUTOFMEMORY);
      CHECK(!liveImages && !liveMemory && !dev.resources);
   }
   for (unsigned invalid = 0; invalid < 7; ++invalid) {
      Adapter adapter; Device dev; init(&dev, &adapter); failureStep = 0;
      adapter.vk.caps.sampleLocations = adapter.vk.caps.sampleRateShading = true;
      adapter.vk.vk.GetPhysicalDeviceImageFormatProperties2 = [](VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *, VkImageFormatProperties2 *out) VKAPI_CALL {
         out->imageFormatProperties.sampleCounts = 15; return VK_SUCCESS;
      };
      D3D10DDI_MIPINFO mip{16,16,1,16,16,1};
      D3D10DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.MipLevels = desc.ArraySize = 1; desc.SampleDesc.Count = 4;
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET;
      D3D10_DDIARG_SUBRESOURCE_UP initial = {};
      if (invalid == 0) desc.SampleDesc.Count = 3;
      if (invalid == 1) desc.SampleDesc.Quality = 1;
      if (invalid == 2) desc.Usage = D3D10_DDI_USAGE_STAGING;
      if (invalid == 3) desc.MapFlags = D3D10_DDI_CPU_ACCESS_READ;
      if (invalid == 4) desc.BindFlags |= D3D11_DDI_BIND_UNORDERED_ACCESS;
      if (invalid == 5) desc.pInitialDataUP = &initial;
      if (invalid == 6) desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
      alignas(Resource) unsigned char memory[sizeof(Resource)];
      table.pfnCreateResource({&dev}, &desc, {memory}, {});
      // Ordinary CreateResource preserves the internal unsupported reason
      // in its trace, then reports removal through the allowed DDI status.
      CHECK(notifications == 1 && reported == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !calls && !dev.resources);
   }
   std::puts("PASS: ordinary2/4/8 MSAA resource and quality negotiation, standard/center/depth flags, allocation failure cleanup and invalid input rejection before allocation (CPU substitutes)");
}

static void rgba4444_feature_contract()
{
   static UINT queries;
   for (bool enabled : {false, true}) {
      Adapter adapter; Device dev; init(&dev, &adapter);
      adapter.vk.caps.formatA4R4G4B4 = enabled; queries = 0;
      adapter.vk.vk.GetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat format, VkFormatProperties *out) VKAPI_CALL {
         CHECK(format == VK_FORMAT_A4R4G4B4_UNORM_PACK16); ++queries;
         out->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
      };
      adapter.vk.vk.GetPhysicalDeviceImageFormatProperties2 = [](VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *in,
            VkImageFormatProperties2 *out) VKAPI_CALL {
         CHECK(in->format == VK_FORMAT_A4R4G4B4_UNORM_PACK16); ++queries;
         out->imageFormatProperties.sampleCounts = VK_SAMPLE_COUNT_1_BIT; return VK_SUCCESS;
      };
      CHECK(resource_vk_format(&dev, DXGI_FORMAT_B4G4R4A4_UNORM, D3D10_DDI_BIND_RENDER_TARGET) ==
         (enabled ? VK_FORMAT_A4R4G4B4_UNORM_PACK16 : VK_FORMAT_UNDEFINED));
      D3D10DDI_DEVICEFUNCS table{}; device_fill_table(&table); UINT support = ~0u;
      table.pfnCheckFormatSupport({&dev}, DXGI_FORMAT_B4G4R4A4_UNORM, &support);
      if (!enabled) CHECK(support == D3D10_DDI_FORMAT_SUPPORT_NOT_SUPPORTED && !queries);
      else {
         CHECK(queries && (support & D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE) &&
            (support & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET) && (support & D3D10_DDI_FORMAT_SUPPORT_BLENDABLE));
         VkFormat format; VkImageAspectFlags aspect; VkComponentMapping mapping;
         CHECK(view_vk_format(&dev, DXGI_FORMAT_B4G4R4A4_UNORM, D3D10_DDI_BIND_RENDER_TARGET,
            DXGI_FORMAT_B4G4R4A4_UNORM, &format, &aspect, &mapping) && format == VK_FORMAT_A4R4G4B4_UNORM_PACK16);
      }
   }
   std::puts("PASS: RGBA4444 storage and format queries require the enabled native4444 feature (CPU control)");
}

static void a8_render_target_contract()
{
   static VkFormat queriedFormat, createdFormat;
   static VkImageUsageFlags createdUsage;
   for (bool hasA8 : {false, true}) {
      Adapter adapter; Device dev; init(&dev, &adapter);
      failureStep = 0; failureResult = VK_SUCCESS;
      queriedFormat = createdFormat = VK_FORMAT_UNDEFINED;
      createdUsage = 0;
      dev.hasA8 = hasA8;
      adapter.vk.vk.GetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat format,
                                                           VkFormatProperties *props) VKAPI_CALL {
         queriedFormat = format;
         props->optimalTilingFeatures =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
      };
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *info, const VkAllocationCallbacks *,
                              VkImage *out) VKAPI_CALL {
         ++calls;
         createdFormat = info->format;
         createdUsage = info->usage;
         *out = (VkImage)(uintptr_t)2; ++liveImages; return VK_SUCCESS;
      };
      D3D10DDI_DEVICEFUNCS table = {};
      device_fill_table(&table);
      resource_fill_table(&table);
      UINT support = 0;
      table.pfnCheckFormatSupport({&dev}, DXGI_FORMAT_A8_UNORM, &support);
      CHECK(queriedFormat == (hasA8 ? VK_FORMAT_A8_UNORM : VK_FORMAT_R8_UNORM));
      CHECK((support & D3D10_DDI_FORMAT_SUPPORT_SHADER_SAMPLE) != 0);
      CHECK(!!(support & D3D10_DDI_FORMAT_SUPPORT_RENDERTARGET) == hasA8);
      CHECK(!!(support & D3D10_DDI_FORMAT_SUPPORT_BLENDABLE) == hasA8);

      D3D10DDI_MIPINFO mip = {};
      mip.TexelWidth = 32; mip.TexelHeight = 32; mip.TexelDepth = 1;
      D3D10DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      desc.Format = DXGI_FORMAT_A8_UNORM;
      desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_RENDER_TARGET;
      alignas(Resource) unsigned char storage[sizeof(Resource)];
      table.pfnCreateResource({&dev}, &desc, {storage}, {});
      if (hasA8) {
         CHECK(!notifications && SUCCEEDED(dev.lost) && calls == 3);
         CHECK(createdFormat == VK_FORMAT_A8_UNORM);
         CHECK((createdUsage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) ==
               (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
         table.pfnDestroyResource({&dev}, {storage});
         CHECK(!dev.resources && !liveImages && !liveMemory);
      } else {
         CHECK(notifications == 1 && reported == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
         CHECK(calls == 0 && !dev.resources && !liveImages && !liveMemory);
      }
      /* Shared D3D11.1 tiled A8_UNORM SRV|RTV (WinUI/D2D glyph masks) follows hasA8. */
      dev.lost = S_OK; dev.nvk = true;
      dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
      adapter.luid = 0x600f;
      adapter.vk.caps.maxImageDimension2D = 16384;
      adapter.vk.caps.maxImageArrayLayers = 2048;
      adapter.vk.caps.deviceUUID[0] = 1;
      adapter.vk.caps.driverUUID[0] = 2;
      Resource sharedA8 = {};
      sharedA8.dim = D3D10DDIRESOURCE_TEXTURE2D;
      sharedA8.usage = D3D10_DDI_USAGE_DEFAULT;
      sharedA8.bind = D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_RENDER_TARGET;
      sharedA8.misc = D3D10_DDI_RESOURCE_MISC_SHARED;
      sharedA8.format = DXGI_FORMAT_A8_UNORM;
      sharedA8.width = sharedA8.height = 32;
      sharedA8.depth = sharedA8.mips = sharedA8.arraySize = 1;
      CHECK(runtime_shared_tiled_validate(&dev, &sharedA8) ==
            (hasA8 ? S_OK : DXGI_ERROR_UNSUPPORTED));
      sharedA8.misc |= D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE;
      CHECK(runtime_shared_tiled_validate(&dev, &sharedA8) == DXGI_ERROR_UNSUPPORTED);
   }
   std::puts("PASS: DXGI_FORMAT_A8_UNORM SRV|RTV follows native VK_FORMAT_A8_UNORM capability (CPU control)");
}

void resource_creation_contracts()
{
   /* Private image, pooled buffer, dedicated buffer and staging texture. */
   for (unsigned kind = 0; kind < 4; ++kind) {
      const bool buffer = kind == 1 || kind == 2;
      for (unsigned step = 1; step <= (kind ? 4u : 3u); ++step) {
         for (VkResult error : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                               VK_ERROR_MEMORY_MAP_FAILED, VK_ERROR_FORMAT_NOT_SUPPORTED, VK_ERROR_UNKNOWN}) {
            if (error == VK_ERROR_MEMORY_MAP_FAILED && step != 4) continue;
            Adapter adapter; Device dev; init(&dev, &adapter);
            failureStep = step; failureResult = error;
            D3D10DDI_MIPINFO mip = {};
            mip.TexelWidth = kind == 2 ? 300000 : 64; mip.TexelHeight = buffer ? 1 : 64; mip.TexelDepth = 1;
            D3D10DDIARG_CREATERESOURCE desc = {};
            desc.pMipInfoList = &mip; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
            desc.ResourceDimension = buffer ? D3D10DDIRESOURCE_BUFFER : D3D10DDIRESOURCE_TEXTURE2D;
            desc.Format = buffer ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.Usage = kind == 3 ? D3D10_DDI_USAGE_STAGING : D3D10_DDI_USAGE_DEFAULT;
            desc.BindFlags = buffer ? D3D10_DDI_BIND_VERTEX_BUFFER : kind == 3 ? 0 : D3D10_DDI_BIND_RENDER_TARGET;
            alignas(Resource) unsigned char storage[sizeof(Resource)];
            D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
            table.pfnCreateResource({&dev}, &desc, {storage}, {});
            const bool recoverable = error == VK_ERROR_OUT_OF_HOST_MEMORY ||
               error == VK_ERROR_OUT_OF_DEVICE_MEMORY || error == VK_ERROR_MEMORY_MAP_FAILED;
            CHECK(reported == (recoverable ? E_OUTOFMEMORY : D3DDDIERR_DEVICEREMOVED) && notifications == 1);
            CHECK(SUCCEEDED(dev.lost) == recoverable);
            CHECK(!dev.resources);
            CHECK(!liveImages && !liveBuffers && !liveMemory && dev.chunks.empty() && !dev.currentChunk);
            /* A removed device rejects another create before allocation. */
            const unsigned previous = calls;
            dev.lost = D3DDDIERR_DEVICEREMOVED;
            table.pfnCreateResource({&dev}, &desc, {storage}, {});
            CHECK(reported == D3DDDIERR_DEVICEREMOVED && notifications == 2 && calls == previous);
         }
      }
   }
   /* Lazy view creation also preserves internal failures instead of
    * labeling every result as memory exhaustion. */
   for (VkResult error : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_UNKNOWN}) {
      Adapter adapter; Device dev; init(&dev, &adapter); failureResult = error;
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *) VKAPI_CALL { return failureResult; };
      dev.vk.CreateBufferView = [](VkDevice, const VkBufferViewCreateInfo *, const VkAllocationCallbacks *, VkBufferView *) VKAPI_CALL { return failureResult; };
      Resource res; res.dev = &dev; res.storage.image = (VkImage)(uintptr_t)2;
      View view; view.dev = &dev; view.res = &res; view.type = ViewType::SRV;
      view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view.info.viewType = VK_IMAGE_VIEW_TYPE_2D; view.info.format = VK_FORMAT_R8G8B8A8_UNORM;
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      CHECK(view_get(&view) == VK_NULL_HANDLE);
      CHECK(reported == (error == VK_ERROR_UNKNOWN ? E_FAIL : E_OUTOFMEMORY));
      Chunk chunk; chunk.buffer = (VkBuffer)(uintptr_t)3; res.slice.chunk = &chunk;
      view.bufferFormat = VK_FORMAT_R32_UINT; view.bufferRange = 64;
      CHECK(view_get_buffer(&view) == VK_NULL_HANDLE && notifications == 2);
      CHECK(reported == (error == VK_ERROR_UNKNOWN ? E_FAIL : E_OUTOFMEMORY));
   }
   dynamic_unmap_failure_contract();
   a8_render_target_contract();
   rgba4444_feature_contract();
   msaa_format_contract();
   msaa_resource_contract();
   std::puts("PASS: image/buffer/staging allocation and map failures report OOM after cleanup; removed devices allocate nothing; view errors retain their class (CPU control)");
}
