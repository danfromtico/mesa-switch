/* SPDX-License-Identifier: MIT
 * D3D9 adapter and capability queries for the Windows runtime. */
#include "tgd3d_legacy9.h"
#include "vulkan/util/vk_internal_exts.h"
#include <cfloat>
#include <cstring>
#include <ddraw.h>

using namespace tgd3d;

VkSampleCountFlags tgd3d::legacy9::target_sample_counts(Adapter *adapter, DXGI_FORMAT format, UINT bind)
{
   if (!adapter || !adapter->vk.vk.GetPhysicalDeviceImageFormatProperties2) return 0;
   const auto &caps = adapter->vk.caps;
   const auto *info = format_info(format);
   if (!info || (info->flags & (FMT_BC | FMT_NO_VIEW | FMT_NV12)) ||
       (format == DXGI_FORMAT_B4G4R4A4_UNORM && !caps.formatA4R4G4B4) ||
       (format == DXGI_FORMAT_A8_UNORM && !caps.formatA8)) return 0;
   VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
   // Packed depth/stencil formats have no color view (info->vk is UNDEFINED).
   // Query the same depth storage format used by the common resource path.
   query.format = (bind & D3D10_DDI_BIND_DEPTH_STENCIL) ? info->depth : info->vk;
   if (query.format == VK_FORMAT_UNDEFINED) return 0;
   query.type = VK_IMAGE_TYPE_2D; query.tiling = VK_IMAGE_TILING_OPTIMAL;
   query.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
   if (bind & D3D10_DDI_BIND_RENDER_TARGET) query.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   if (bind & D3D10_DDI_BIND_DEPTH_STENCIL) query.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
   if (adapter->vk.vk.GetPhysicalDeviceImageFormatProperties2(adapter->vk.pdev, &query, &properties) != VK_SUCCESS)
      return 0;
   const UINT allowed = caps.sampleLocations && caps.sampleRateShading ? 1u | multisample_counts : 1u;
   return properties.imageFormatProperties.sampleCounts & allowed;
}

namespace {

enum Operation : uint32_t { Open = 1, Capabilities, DeviceCreation, Close };

void report(Operation operation, UINT selector, HRESULT result, uint64_t value)
{
   trace(TGD3D_TRACE_LEGACY9, result, (uint64_t(operation) << 32) | selector, value);
}

template<typename T>
HRESULT write(const D3DDDIARG_GETCAPS &query, const T &value)
{
   if (!query.pData || query.DataSize != sizeof(T))
      return E_INVALIDARG;
   std::memcpy(query.pData, &value, sizeof(T));
   return S_OK;
}

UINT color_formats(Adapter *adapter, FORMATOP *formats)
{
   // Both D3D9 formats use BGRA8 storage. Query the image presented to the
   // ICD, including the WDDM row-pitch contract used for window backbuffers.
   const VkFormat family[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
   VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
   list.viewFormatCount = 2; list.pViewFormats = family;
   wsi_image_create_info layout{};
   layout.sType = VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA;
   layout.win32_row_pitch = 128;
   layout.pNext = &list;
   VkPhysicalDeviceExternalImageFormatInfo external{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO};
   external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
   external.pNext = &list;
   VkPhysicalDeviceImageFormatInfo2 image{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
   image.pNext = adapter->vk.nvk ? static_cast<const void *>(&layout) : static_cast<const void *>(&external);
   image.format = family[0]; image.type = VK_IMAGE_TYPE_2D; image.tiling = VK_IMAGE_TILING_LINEAR;
   image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   image.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   VkImageFormatProperties2 props{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
   if (adapter->vk.vk.GetPhysicalDeviceImageFormatProperties2(adapter->vk.pdev, &image, &props) != VK_SUCCESS ||
       !(props.imageFormatProperties.sampleCounts & VK_SAMPLE_COUNT_1_BIT))
      return 0;
   const DWORD surface = FORMATOP_OFFSCREENPLAIN | FORMATOP_OFFSCREEN_RENDERTARGET;
   if (formats) {
      formats[0] = {D3DDDIFMT_X8R8G8B8, surface | FORMATOP_DISPLAYMODE | FORMATOP_3DACCELERATION, 0, 0, 0};
      formats[1] = {D3DDDIFMT_A8R8G8B8, surface, 0, 0, 0};
   }
   return 2;
}

UINT texture_color_formats(Adapter *adapter, FORMATOP *formats, UINT count)
{
   const UINT presentCount = count;
   for (UINT i = 0; i < std::size(legacy9::color_formats); ++i) {
      const auto &entry = legacy9::color_formats[i];
      if (entry.format == DXGI_FORMAT_B4G4R4A4_UNORM && !adapter->vk.caps.formatA4R4G4B4) continue;
      const auto *info = format_info(entry.format);
      if ((info->flags & FMT_BC) && !adapter->vk.caps.textureCompressionBC) continue;
      VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
      query.format = entry.format == DXGI_FORMAT_A8_UNORM && !adapter->vk.caps.formatA8 ? VK_FORMAT_R8_UNORM : info->vk;
      query.type = VK_IMAGE_TYPE_2D; query.tiling = VK_IMAGE_TILING_OPTIMAL;
      const VkImageUsageFlags usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      query.usage = usage;
      const auto supported = [&](VkSampleCountFlags *samples = nullptr) {
         VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
         const bool valid = adapter->vk.vk.GetPhysicalDeviceImageFormatProperties2(adapter->vk.pdev, &query, &properties) == VK_SUCCESS &&
            (properties.imageFormatProperties.sampleCounts & VK_SAMPLE_COUNT_1_BIT);
         if (samples) *samples = valid ? properties.imageFormatProperties.sampleCounts : 0;
         return valid;
      };
      if (!supported()) continue;
      DWORD operations = FORMATOP_TEXTURE | FORMATOP_VERTEXTEXTURE;
      if (!(info->flags & FMT_BC)) operations |= FORMATOP_OFFSCREENPLAIN;
      query.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
      if (supported()) operations |= FORMATOP_CUBETEXTURE;
      query.flags = 0; query.type = VK_IMAGE_TYPE_3D;
      if (supported()) operations |= FORMATOP_VOLUMETEXTURE;
      query.type = VK_IMAGE_TYPE_2D;
      UINT msTypes = 0;
      if (entry.target && (entry.format != DXGI_FORMAT_A8_UNORM || adapter->vk.caps.formatA8)) {
         query.usage = usage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
         VkSampleCountFlags samples = 0;
         if (supported(&samples)) {
            operations |= FORMATOP_OFFSCREEN_RENDERTARGET | FORMATOP_SAME_FORMAT_RENDERTARGET;
            if (adapter->vk.caps.sampleLocations && adapter->vk.caps.sampleRateShading)
               msTypes = legacy9::multisample_type_mask(samples);
         }
      }
      const DXGI_FORMAT srgb = legacy9::color_srgb_format(entry.format);
      if (srgb != DXGI_FORMAT_UNKNOWN) {
         query.usage = usage; query.format = format_info(srgb)->vk;
         if (supported()) operations |= FORMATOP_SRGBREAD;
      }
      if (i < presentCount) {
         if (formats) { formats[i].Operations |= operations; formats[i].BltMsTypes = msTypes; }
      } else {
         if (formats) formats[count] = {entry.legacy, operations, 0, msTypes, 0};
         ++count;
      }
   }
   return count;
}

UINT display_formats(Adapter *adapter, FORMATOP *formats)
{
   UINT count = color_formats(adapter, formats);
   count = texture_color_formats(adapter, formats, count);
   const struct { D3DDDIFORMAT legacy; VkFormat native; } depth[] = {
      {D3DDDIFMT_D16, VK_FORMAT_D16_UNORM}, {D3DDDIFMT_D16_LOCKABLE, VK_FORMAT_D16_UNORM},
      {D3DDDIFMT_D24S8, VK_FORMAT_D24_UNORM_S8_UINT}, {D3DDDIFMT_D24X8, VK_FORMAT_D24_UNORM_S8_UINT},
      {D3DDDIFMT_D32F_LOCKABLE, VK_FORMAT_D32_SFLOAT},
   };
   for (const auto &format : depth) {
      VkPhysicalDeviceImageFormatInfo2 image{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
      image.format = format.native; image.type = VK_IMAGE_TYPE_2D; image.tiling = VK_IMAGE_TILING_OPTIMAL;
      image.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
      if (adapter->vk.vk.GetPhysicalDeviceImageFormatProperties2(adapter->vk.pdev, &image, &properties) != VK_SUCCESS ||
          !(properties.imageFormatProperties.sampleCounts & VK_SAMPLE_COUNT_1_BIT)) continue;
      const bool lockable = format.legacy == D3DDDIFMT_D16_LOCKABLE || format.legacy == D3DDDIFMT_D32F_LOCKABLE;
      const UINT msTypes = !lockable && adapter->vk.caps.sampleLocations && adapter->vk.caps.sampleRateShading ?
         legacy9::multisample_type_mask(properties.imageFormatProperties.sampleCounts) : 0;
      if (formats) formats[count] = {format.legacy, FORMATOP_ZSTENCIL | FORMATOP_ZSTENCIL_WITH_ARBITRARY_COLOR_DEPTH, 0, msTypes, 0};
      ++count;
   }
   return count;
}

} // namespace

HRESULT APIENTRY tgd3d::legacy9::get_caps(HANDLE handle, const D3DDDIARG_GETCAPS *query)
{
   if (!handle || !query) return E_INVALIDARG;
   auto adapter = static_cast<Adapter *>(handle);
   HRESULT result = E_NOTIMPL;
   switch (query->Type) {
   case D3DDDICAPS_GETFORMATCOUNT:
      result = write(*query, display_formats(adapter, nullptr));
      break;
   case D3DDDICAPS_GETFORMATDATA: {
      FORMATOP formats[std::size(legacy9::color_formats) + 5]{};
      const UINT count = display_formats(adapter, formats);
      const size_t size = count * sizeof(FORMATOP);
      if (!count)
         result = query->DataSize ? E_INVALIDARG : S_OK;
      else if (query->pData && query->DataSize >= size) {
         std::memcpy(query->pData, formats, size);
         result = S_OK;
      } else result = E_INVALIDARG;
      break;
   }
   case D3DDDICAPS_GETMULTISAMPLEQUALITYLEVELS: {
      if (!query->pData || query->DataSize != sizeof(DDIMULTISAMPLEQUALITYLEVELSDATA)) {
         result = E_INVALIDARG; break;
      }
      auto &levels = *static_cast<DDIMULTISAMPLEQUALITYLEVELSDATA *>(query->pData);
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      UINT bind = D3D10_DDI_BIND_RENDER_TARGET;
      if (const auto *color = legacy9::color_format(levels.Format)) {
         if (color->target) format = color->format;
      } else {
         bind = D3D10_DDI_BIND_DEPTH_STENCIL;
         switch (levels.Format) {
         case D3DDDIFMT_D16: case D3DDDIFMT_D16_LOCKABLE: format = DXGI_FORMAT_D16_UNORM; break;
         case D3DDDIFMT_D24S8: case D3DDDIFMT_D24X8: format = DXGI_FORMAT_D24_UNORM_S8_UINT; break;
         case D3DDDIFMT_D32F_LOCKABLE: format = DXGI_FORMAT_D32_FLOAT; break;
         default: break;
         }
      }
      // Scanout/shared MSAA remains unavailable; windowed rendering resolves
      // an ordinary multisample attachment into the existing present surface.
      UINT available = levels.Flip ? 0 : legacy9::target_sample_counts(adapter, format, bind);
      if (levels.Format == D3DDDIFMT_D16_LOCKABLE || levels.Format == D3DDDIFMT_D32F_LOCKABLE) available &= 1u;
      levels.QualityLevels = legacy9::multisample_quality_levels(available, UINT(levels.MsType));
      result = S_OK; break;
   }
   case D3DDDICAPS_GETD3DQUERYCOUNT:
      result = write(*query, legacy9::query_count(adapter->vk.caps));
      break;
   case D3DDDICAPS_GETD3DQUERYDATA: {
      const size_t bytes = legacy9::query_count(adapter->vk.caps) * sizeof(legacy9::query_types[0]);
      if (query->pData && query->DataSize >= bytes) {
         std::memcpy(query->pData, legacy9::query_types, bytes);
         result = S_OK;
      } else result = E_INVALIDARG;
      break;
   }
   case D3DDDICAPS_DDRAW:
      result = write(*query, DDRAW_CAPS{});
      break;
   case D3DDDICAPS_DDRAW_MODE_SPECIFIC:
      result = write(*query, DDRAW_MODE_SPECIFIC_CAPS{});
      break;
   case D3DDDICAPS_GET_MARKER_CAPS:
      result = write(*query, D3DDDIMT_NONE);
      break;
   case D3DDDICAPS_GET_SIMPLE_INSTANCING_SUPPORT:
      result = write(*query, D3DDDICAPS_SIMPLE_INSTANCING_SUPPORT{});
      break;
   case D3DDDICAPS_GETGAMMARAMPCAPS:
      result = write(*query, DDIGAMMACAPS{});
      break;
   case D3DDDICAPS_GET_ARCHITECTURE_INFO:
      result = write(*query, D3DDDICAPS_ARCHITECTURE_INFO{});
      break;
   case D3DDDICAPS_GETD3D9CAPS: {
      const auto &physical = adapter->vk.caps;
      D3DCAPS9 caps{};
      caps.DeviceType = D3DDEVTYPE_HAL;
      // The runtime uses the DX7 Draw Caps word to allocate the blit destination.
      // pfnBlt supports same-format GPU copies. FillInCaps masks BLT for applications.
      caps.Caps = DDCAPS_BLT;
      caps.NumberOfAdaptersInGroup = 1;
      caps.NumSimultaneousRTs = legacy9::max_render_targets;
      caps.DevCaps = D3DDEVCAPS_DRAWPRIMTLVERTEX | D3DDEVCAPS_TLVERTEXSYSTEMMEMORY |
         D3DDEVCAPS_TLVERTEXVIDEOMEMORY | D3DDEVCAPS_HWRASTERIZATION |
         D3DDEVCAPS_DRAWPRIMITIVES2 | D3DDEVCAPS_DRAWPRIMITIVES2EX | D3DDEVCAPS_TEXTUREVIDEOMEMORY;
      caps.Caps2 = D3DCAPS2_DYNAMICTEXTURES;
      caps.PresentationIntervals = D3DPRESENT_INTERVAL_ONE | D3DPRESENT_INTERVAL_IMMEDIATE;
      caps.TextureCaps = D3DPTEXTURECAPS_ALPHA | D3DPTEXTURECAPS_MIPMAP | D3DPTEXTURECAPS_PERSPECTIVE |
         D3DPTEXTURECAPS_PROJECTED | D3DPTEXTURECAPS_TEXREPEATNOTSCALEDBYSIZE |
         D3DPTEXTURECAPS_VOLUMEMAP | D3DPTEXTURECAPS_MIPVOLUMEMAP;
      if (physical.nonSeamlessCubeMap) caps.TextureCaps |= D3DPTEXTURECAPS_CUBEMAP | D3DPTEXTURECAPS_MIPCUBEMAP;
      caps.FVFCaps = 8; // Eight fixed-function texture coordinate sets.
      if (adapter->vk.caps.pointClippingUserOnly) caps.FVFCaps |= D3DFVFCAPS_PSIZE;
      caps.MaxPointSize = adapter->vk.caps.maxPointSize;
      caps.MaxTextureWidth = caps.MaxTextureHeight = adapter->vk.caps.maxImageDimension2D;
      caps.MaxTextureAspectRatio = caps.MaxTextureWidth;
      caps.MaxVolumeExtent = physical.maxImageDimension3D;
      caps.MaxTextureRepeat = 32768;
      caps.MaxAnisotropy = UINT(physical.maxSamplerAnisotropy);
      caps.MaxTextureBlendStages = caps.MaxSimultaneousTextures = 8;
      caps.TextureAddressCaps = D3DPTADDRESSCAPS_WRAP | D3DPTADDRESSCAPS_MIRROR | D3DPTADDRESSCAPS_CLAMP |
         D3DPTADDRESSCAPS_BORDER | D3DPTADDRESSCAPS_MIRRORONCE | D3DPTADDRESSCAPS_INDEPENDENTUV;
      caps.VolumeTextureAddressCaps = caps.TextureAddressCaps;
      // The fixed combiner implements each D3DTOP from DISABLE through LERP.
      caps.TextureOpCaps = (D3DTEXOPCAPS_LERP << 1) - 1;
      caps.TextureFilterCaps = D3DPTFILTERCAPS_MINFPOINT | D3DPTFILTERCAPS_MAGFPOINT |
                               D3DPTFILTERCAPS_MIPFPOINT | D3DPTFILTERCAPS_MINFLINEAR |
                               D3DPTFILTERCAPS_MAGFLINEAR | D3DPTFILTERCAPS_MIPFLINEAR;
      if (physical.maxSamplerAnisotropy > 1)
         caps.TextureFilterCaps |= D3DPTFILTERCAPS_MINFANISOTROPIC | D3DPTFILTERCAPS_MAGFANISOTROPIC;
      caps.CubeTextureFilterCaps = physical.nonSeamlessCubeMap ? caps.TextureFilterCaps : 0;
      caps.VolumeTextureFilterCaps = caps.TextureFilterCaps;
      caps.VertexTextureFilterCaps = caps.TextureFilterCaps;
      caps.DevCaps2 = D3DDEVCAPS2_STREAMOFFSET | D3DDEVCAPS2_VERTEXELEMENTSCANSHARESTREAMOFFSET;
      caps.PrimitiveMiscCaps = D3DPMISCCAPS_CULLNONE | D3DPMISCCAPS_CULLCW | D3DPMISCCAPS_CULLCCW |
                               D3DPMISCCAPS_BLENDOP | D3DPMISCCAPS_SEPARATEALPHABLEND |
                               D3DPMISCCAPS_COLORWRITEENABLE | D3DPMISCCAPS_INDEPENDENTWRITEMASKS |
                               D3DPMISCCAPS_CLIPPLANESCALEDPOINTS | D3DPMISCCAPS_CLIPTLVERTS |
                               D3DPMISCCAPS_MASKZ | D3DPMISCCAPS_MRTPOSTPIXELSHADERBLENDING |
                               D3DPMISCCAPS_TSSARGTEMP | D3DPMISCCAPS_PERSTAGECONSTANT |
                               legacy9::caps_fog_in_fvf;
      caps.SrcBlendCaps = caps.DestBlendCaps = D3DPBLENDCAPS_ZERO | D3DPBLENDCAPS_ONE |
         D3DPBLENDCAPS_SRCCOLOR | D3DPBLENDCAPS_INVSRCCOLOR | D3DPBLENDCAPS_SRCALPHA |
         D3DPBLENDCAPS_INVSRCALPHA | D3DPBLENDCAPS_DESTALPHA | D3DPBLENDCAPS_INVDESTALPHA |
         D3DPBLENDCAPS_DESTCOLOR | D3DPBLENDCAPS_INVDESTCOLOR | D3DPBLENDCAPS_SRCALPHASAT |
         D3DPBLENDCAPS_BLENDFACTOR;
      caps.SrcBlendCaps |= D3DPBLENDCAPS_BOTHSRCALPHA | D3DPBLENDCAPS_BOTHINVSRCALPHA;
      caps.RasterCaps = D3DPRASTERCAPS_SCISSORTEST | D3DPRASTERCAPS_SLOPESCALEDEPTHBIAS |
         D3DPRASTERCAPS_MIPMAPLODBIAS | D3DPRASTERCAPS_COLORPERSPECTIVE;
      if (physical.maxSamplerAnisotropy > 1) caps.RasterCaps |= D3DPRASTERCAPS_ANISOTROPY;
      if (adapter->vk.caps.exactUnormDepthBias) caps.RasterCaps |= D3DPRASTERCAPS_DEPTHBIAS;
      if (adapter->vk.caps.sampleLocations && adapter->vk.caps.sampleRateShading)
         caps.RasterCaps |= D3DPRASTERCAPS_MULTISAMPLE_TOGGLE;
      caps.ZCmpCaps = D3DPCMPCAPS_NEVER | D3DPCMPCAPS_LESS | D3DPCMPCAPS_EQUAL | D3DPCMPCAPS_LESSEQUAL |
         D3DPCMPCAPS_GREATER | D3DPCMPCAPS_NOTEQUAL | D3DPCMPCAPS_GREATEREQUAL | D3DPCMPCAPS_ALWAYS;
      caps.AlphaCmpCaps = caps.ZCmpCaps;
      caps.RasterCaps |= D3DPRASTERCAPS_FOGTABLE | D3DPRASTERCAPS_FOGVERTEX | D3DPRASTERCAPS_ZFOG;
      caps.StencilCaps = D3DSTENCILCAPS_KEEP | D3DSTENCILCAPS_ZERO | D3DSTENCILCAPS_REPLACE |
         D3DSTENCILCAPS_INCRSAT | D3DSTENCILCAPS_DECRSAT | D3DSTENCILCAPS_INVERT | D3DSTENCILCAPS_INCR |
         D3DSTENCILCAPS_DECR | D3DSTENCILCAPS_TWOSIDED;
      caps.ShadeCaps = D3DPSHADECAPS_COLORGOURAUDRGB | D3DPSHADECAPS_ALPHAGOURAUDBLEND |
         D3DPSHADECAPS_SPECULARGOURAUDRGB | D3DPSHADECAPS_FOGGOURAUD;
      caps.MaxVertexIndex = legacy9::max_vertex_index;
      caps.MaxPrimitiveCount = legacy9::max_primitives;
      caps.MaxStreams = legacy9::max_vertex_streams;
      caps.MaxStreamStride = legacy9::max_stream_stride;
      caps.DeclTypes = D3DDTCAPS_UBYTE4 | D3DDTCAPS_UBYTE4N | D3DDTCAPS_SHORT2N | D3DDTCAPS_SHORT4N |
         D3DDTCAPS_USHORT2N | D3DDTCAPS_USHORT4N | D3DDTCAPS_UDEC3 | D3DDTCAPS_DEC3N |
         D3DDTCAPS_FLOAT16_2 | D3DDTCAPS_FLOAT16_4;
      if (physical.bresenhamLines && physical.geometryShader && physical.depthClamp) {
         caps.LineCaps = D3DLINECAPS_TEXTURE | D3DLINECAPS_ZTEST | D3DLINECAPS_BLEND | D3DLINECAPS_ALPHACMP | D3DLINECAPS_FOG;
         if (physical.smoothLines) caps.LineCaps |= D3DLINECAPS_ANTIALIAS;
      }
      // These physical requirements cover the mandatory SM3 companion caps.
      // The system runtime then converts fixed T&L/lighting to native SM2
      // shaders, using the same compiler, constants, streams and draw path.
      if (physical.pointClippingUserOnly && physical.exactUnormDepthBias && physical.nonSeamlessCubeMap &&
          physical.maxSamplerAnisotropy >= 16 && physical.maxImageDimension2D >= 4096 &&
          physical.viewportBoundsRange[0] <= -8192 && physical.viewportBoundsRange[1] >= 8192) {
         caps.VertexShaderVersion = D3DVS_VERSION(3,0);
         caps.PixelShaderVersion = D3DPS_VERSION(3,0);
         caps.MaxVertexShaderConst = 256;
         caps.PixelShader1xMaxValue = FLT_MAX;
         caps.VS20Caps = {D3DVS20CAPS_PREDICATION, 24, 32, 4};
         caps.PS20Caps = {D3DPS20CAPS_ARBITRARYSWIZZLE | D3DPS20CAPS_GRADIENTINSTRUCTIONS |
            D3DPS20CAPS_PREDICATION | D3DPS20CAPS_NODEPENDENTREADLIMIT | D3DPS20CAPS_NOTEXINSTRUCTIONLIMIT, 24, 32, 4, 512};
         caps.MaxVShaderInstructionsExecuted = caps.MaxPShaderInstructionsExecuted = 65536;
         caps.MaxVertexShader30InstructionSlots = caps.MaxPixelShader30InstructionSlots = 32768;
         caps.MaxUserClipPlanes = legacy9::ClipParameters::count;
         caps.GuardBandLeft = caps.GuardBandTop = -8192;
         caps.GuardBandRight = caps.GuardBandBottom = 8192;
         caps.MaxVertexW = 10000000000.f;
         // The native path now provides rasterization, T&L and shading in
         // hardware. PUREDEVICE describes that capability; the WDDM runtime
         // still owns fixed-function conversion and PURE creation semantics.
         caps.DevCaps |= D3DDEVCAPS_HWTRANSFORMANDLIGHT | D3DDEVCAPS_PUREDEVICE;
         caps.VertexProcessingCaps = D3DVTXPCAPS_TEXGEN | D3DVTXPCAPS_MATERIALSOURCE7 |
            D3DVTXPCAPS_DIRECTIONALLIGHTS | D3DVTXPCAPS_POSITIONALLIGHTS | D3DVTXPCAPS_LOCALVIEWER |
            D3DVTXPCAPS_TEXGEN_SPHEREMAP;
         caps.MaxActiveLights = 8;
         caps.MaxVertexBlendMatrices = 4;
      }
      result = write(*query, caps);
      break;
   }
   default:
      break;
   }
   report(Capabilities, query->Type, result, query->DataSize);
   return result;
}

namespace {

HRESULT APIENTRY create_device(HANDLE adapter, D3DDDIARG_CREATEDEVICE *args)
{
   if (!adapter || !args) return E_INVALIDARG;
   const HRESULT hr = legacy9_create_device(static_cast<Adapter *>(adapter), args);
   report(DeviceCreation, args->Interface, hr, args->Version);
   return hr;
}

HRESULT APIENTRY close_adapter(HANDLE handle)
{
   if (!handle) return E_INVALIDARG;
   auto adapter = static_cast<Adapter *>(handle);
   report(Close, 0, S_OK, adapter->luid);
   return close_native_adapter(adapter);
}
}

extern "C" HRESULT APIENTRY OpenAdapter(D3DDDIARG_OPENADAPTER *args)
{
   if (!args || !args->hAdapter || !args->pAdapterCallbacks || !args->pAdapterFuncs)
      return E_INVALIDARG;
   report(Open, args->Interface, E_PENDING, args->Version);
   Adapter *adapter = nullptr;
   HRESULT hr = open_native_adapter(args->hAdapter, args->pAdapterCallbacks, &adapter);
   if (FAILED(hr)) {
      report(Open, args->Interface, hr, args->Version);
      return hr;
   }
   args->pAdapterFuncs->pfnGetCaps = legacy9::get_caps;
   args->pAdapterFuncs->pfnCreateDevice = create_device;
   args->pAdapterFuncs->pfnCloseAdapter = close_adapter;
   args->hAdapter = adapter;
   args->DriverVersion = args->Version < D3D_UMD_INTERFACE_VERSION_WDDM2_0 ?
                         args->Version : D3D_UMD_INTERFACE_VERSION_WDDM2_0;
   report(Open, args->Interface, S_OK, adapter->luid);
   return S_OK;
}
