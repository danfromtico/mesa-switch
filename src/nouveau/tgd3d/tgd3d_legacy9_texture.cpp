/* SPDX-License-Identifier: MIT */
#include "tgd3d_legacy9.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <new>

namespace tgd3d::legacy9 {

// Ordinary textures retain CPU storage for independent face/mip locks. GPU
// copies invalidate that mirror until readback. Render-target textures have no
// lockable CPU mirror; sampling always uses their existing GPU image.
static bool box_empty(const D3D10_DDI_BOX &box)
{
   return box.left >= box.right || box.top >= box.bottom || box.front >= box.back;
}

static HRESULT upload(Surface *surface, UINT subresource, const D3D10_DDI_BOX &box)
{
   const auto &level = surface->texture[subresource];
   LegacyDevice *dev = surface->owner;
   const BYTE *source = level.bytes + size_t(box.front) * level.slicePitch + size_t(box.top / surface->blockSize()) * level.pitch + surface->byteColumn(box.left);
   dev->graphics.pfnResourceUpdateSubresourceUP(dev->handle(), surface->resource(), subresource,
                                               &box, source, level.pitch, level.slicePitch);
   return dev->error;
}

// Unlock exposes CPU writes before the GPU upload can succeed. Retain the
// dirty rectangle/volume box across allocation failure and retry before use.
static HRESULT upload_pending(Surface *surface, UINT subresource)
{
   auto &level = surface->texture[subresource];
   const auto &r = level.pendingUpload;
   const D3D10_DDI_BOX box = surface->volume ? level.pendingVolumeUpload : D3D10_DDI_BOX{r.left, r.top, 0, r.right, r.bottom, 1};
   if (box_empty(box)) return S_OK;
   HRESULT hr = upload(surface, subresource, box);
   if (SUCCEEDED(hr)) {
      level.pendingUpload = {};
      level.pendingVolumeUpload = {};
   }
   return hr;
}

HRESULT prepare_texture(Surface *surface)
{
   if (surface->lockedLevels) return D3DERR_INVALIDCALL;
   if (!surface->needsTextureUpload) return S_OK;
   for (UINT i = 0; i < surface->subresources(); ++i) {
      HRESULT hr = upload_pending(surface, i);
      if (FAILED(hr)) return hr;
   }
   surface->needsTextureUpload = false;
   return S_OK;
}

HRESULT prepare_texture_subresource(Surface *surface, UINT subresource)
{
   if (surface->subLocked(subresource)) return D3DERR_INVALIDCALL;
   return surface->texture && !surface->system && surface->needsTextureUpload ? upload_pending(surface, subresource) : S_OK;
}

static HRESULT create_view(Surface *surface, DXGI_FORMAT format, BYTE *storage)
{
   D3D10DDIARG_CREATESHADERRESOURCEVIEW srv{};
   srv.hDrvResource = surface->resource();
   srv.Format = format;
   srv.ResourceDimension = surface->volume ? D3D10DDIRESOURCE_TEXTURE3D : surface->cube ? D3D10DDIRESOURCE_TEXTURECUBE : D3D10DDIRESOURCE_TEXTURE2D;
   if (surface->cube) srv.TexCube.MipLevels = surface->levels;
   else if (surface->volume) srv.Tex3D.MipLevels = surface->levels;
   else {
      srv.Tex2D.MipLevels = surface->levels;
      srv.Tex2D.ArraySize = 1;
   }
   surface->owner->graphics.pfnCreateShaderResourceView(surface->owner->handle(), &srv, {storage}, {});
   if (SUCCEEDED(surface->owner->error) && surface->colorFormat) {
      auto &mapping = reinterpret_cast<View *>(storage)->info.components;
      const auto &legacy = surface->colorFormat->components;
      if (legacy.r != VK_COMPONENT_SWIZZLE_IDENTITY) mapping.r = legacy.r;
      if (legacy.g != VK_COMPONENT_SWIZZLE_IDENTITY) mapping.g = legacy.g;
      if (legacy.b != VK_COMPONENT_SWIZZLE_IDENTITY) mapping.b = legacy.b;
      if (legacy.a != VK_COMPONENT_SWIZZLE_IDENTITY) mapping.a = legacy.a;
   }
   return surface->owner->error;
}

HRESULT texture_view(Surface *surface, bool srgb, D3D10DDI_HSHADERRESOURCEVIEW *view)
{
   if (srgb && !surface->srgbReady) {
      const DXGI_FORMAT format = color_srgb_format(surface->format);
      if (format == DXGI_FORMAT_UNKNOWN) return D3DERR_NOTAVAILABLE;
      const HRESULT hr = create_view(surface, format, surface->srgbView);
      if (FAILED(hr)) return hr;
      surface->srgbReady = true;
   }
   *view = {srgb ? surface->srgbView : surface->view};
   return S_OK;
}

HRESULT texture_target_view(Surface *surface, UINT subresource)
{
   if (!surface->texture) return S_OK;
   auto &view = surface->texture[subresource].colorView;
   if (view) return S_OK;
   auto storage = std::unique_ptr<LegacyColorView>(new (std::nothrow) LegacyColorView{});
   if (!storage) return E_OUTOFMEMORY;
   D3D10DDIARG_CREATERENDERTARGETVIEW desc{};
   desc.hDrvResource = surface->resource(); desc.Format = surface->format;
   desc.ResourceDimension = surface->cube ? D3D10DDIRESOURCE_TEXTURECUBE : D3D10DDIRESOURCE_TEXTURE2D;
   // The two DDI descriptors share this layout, but keep the union explicit.
   if (surface->cube) {
      desc.TexCube.MipSlice = subresource % surface->levels;
      desc.TexCube.FirstArraySlice = subresource / surface->levels;
      desc.TexCube.ArraySize = 1;
   } else {
      desc.Tex2D.MipSlice = subresource;
      desc.Tex2D.ArraySize = 1;
   }
   auto *dev = surface->owner;
   dev->graphics.pfnCreateRenderTargetView(dev->handle(), &desc, {storage->bytes}, {});
   if (FAILED(dev->error)) return dev->error;
   if (surface->alphaOne()) reinterpret_cast<View *>(storage->bytes)->formatFlags |= FMT_ALPHA_ONE;
   view = std::move(storage);
   return S_OK;
}

HRESULT open_texture_view(Surface *surface)
{
   // Shared D3D9 render-target textures have one level and no lockable mirror.
   // Reuse the opened allocation; creating a fresh texture would lose aliasing.
   surface->levels = 1;
   surface->texture.reset(new (std::nothrow) TextureLevel[1]());
   if (!surface->texture) return E_OUTOFMEMORY;
   auto &level = surface->texture[0];
   level.width = surface->width; level.height = surface->height;
   level.pitch = surface->width * surface->pixelBytes();
   level.cpuCurrent = false;
   return create_view(surface, surface->format, surface->view);
}

HRESULT create_texture(LegacyDevice *dev, D3DDDIARG_CREATERESOURCE *args, bool displayable)
{
   D3DDDI_RESOURCEFLAGS allowed{};
   allowed.CpuOptimized = allowed.Texture = allowed.CubeMap = allowed.Volume = allowed.Dynamic = allowed.HintStatic = allowed.WriteOnly = allowed.NotLockable = 1;
   allowed.RenderTarget = allowed.DiscardRenderTarget = allowed.SharedResource = 1;
   if ((args->Flags.Value & ~allowed.Value) ||
       args->MultisampleType != D3DDDIMULTISAMPLE_NONE || args->MultisampleQuality)
      return D3DERR_NOTAVAILABLE;
   const bool system = args->Pool == D3DDDIPOOL_SYSTEMMEM || args->Pool == D3DDDIPOOL_STAGINGMEM;
   const bool target = args->Flags.RenderTarget;
   const bool shared = args->Flags.SharedResource;
   const bool runtimeOwned = shared || displayable;
   if ((target && (system || args->Flags.Volume || args->Flags.Dynamic)) ||
       (args->Flags.DiscardRenderTarget && !target)) return D3DERR_NOTAVAILABLE;
   if (!system && args->Pool != D3DDDIPOOL_VIDEOMEMORY && args->Pool != D3DDDIPOOL_LOCALVIDMEM &&
       args->Pool != D3DDDIPOOL_NONLOCALVIDMEM)
      return D3DERR_NOTAVAILABLE;
   const auto *description = color_format(args->Format);
   if (!description || (target && (!description->target ||
       (description->format == DXGI_FORMAT_A8_UNORM && !dev->slot.state->hasA8))) ||
       (description->format == DXGI_FORMAT_B4G4R4A4_UNORM && !dev->slot.state->caps->formatA4R4G4B4))
      return D3DERR_NOTAVAILABLE;
   const DXGI_FORMAT format = description->format;
   // Fullscreen D3D9 requests a single displayable render-target texture.
   // Keep it associated with the runtime and use the common linear owner,
   // including its independently opened writable allocation for NVK.
   if (displayable && format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_B8G8R8X8_UNORM)
      return D3DERR_NOTAVAILABLE;
   if (runtimeOwned && (system || !target || args->Flags.CubeMap || args->Flags.Volume ||
       args->MipLevels != 1 || args->SurfCount != 1 || shared_color_format(format) != description))
      return D3DERR_NOTAVAILABLE;
   if (runtimeOwned && !args->hResource) return E_INVALIDARG;
   const auto *nativeFormat = format_info(format);
   const UINT texelBytes = nativeFormat->bytes, block = (nativeFormat->flags & FMT_BC) ? 4 : 1;
   if (block > 1 && (!dev->slot.state->caps->textureCompressionBC ||
       args->pSurfList[0].Width % block || args->pSurfList[0].Height % block)) return D3DERR_NOTAVAILABLE;
   const UINT width = args->pSurfList[0].Width, height = args->pSurfList[0].Height;
   const bool cube = args->Flags.CubeMap, volume = args->Flags.Volume;
   if (cube && volume) return E_INVALIDARG;
   const UINT depth = volume ? args->pSurfList[0].Depth : 1;
   const UINT limit = volume ? dev->slot.state->caps->maxImageDimension3D : dev->slot.state->caps->maxImageDimension2D;
   if (!texture_shape_valid(width, height, args->MipLevels, args->SurfCount, cube, limit, depth))
      return E_INVALIDARG;
   const UINT count = texture_subresource_count(args->MipLevels, cube);

   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   std::unique_ptr<Surface> surface(new (std::nothrow) Surface{});
   if (!surface) return E_OUTOFMEMORY;
   surface->owner = dev;
   surface->width = width;
   surface->height = height;
   surface->levels = args->MipLevels;
   surface->format = format;
   surface->colorFormat = description;
   surface->target = target;
   surface->lockable = !target && !args->Flags.NotLockable;
   surface->system = system;
   surface->cube = cube;
   surface->volume = volume;
   surface->externallyWritable = runtimeOwned;
   surface->texture.reset(new (std::nothrow) TextureLevel[count]());
   if (!surface->texture) return E_OUTOFMEMORY;

   std::array<D3D10DDI_MIPINFO, texture_max_levels> mips{};
   std::array<D3D10_DDIARG_SUBRESOURCE_UP, texture_max_levels * texture_cube_faces> initial{};
   for (UINT i = 0; i < surface->subresources(); ++i) {
      const auto &src = args->pSurfList[i];
      auto &level = surface->texture[i];
      const UINT mip = i % surface->levels;
      level.width = std::max(1u, width >> mip);
      level.height = std::max(1u, height >> mip);
      level.depth = std::max(1u, depth >> mip);
      const UINT columns = texture_blocks(level.width, block), rows = texture_blocks(level.height, block);
      if (columns > UINT_MAX / texelBytes) return E_INVALIDARG;
      level.pitch = columns * texelBytes;
      if (src.Width != level.width || src.Height != level.height || (volume ? src.Depth != level.depth : src.Depth > 1))
         return E_INVALIDARG;
      const uint64_t sliceSize = uint64_t(level.pitch) * rows;
      if (volume && sliceSize > UINT_MAX) return E_INVALIDARG;
      level.slicePitch = volume ? UINT(sliceSize) : 0;
      const uint64_t size = sliceSize * level.depth;
      if (size > SIZE_MAX) return E_OUTOFMEMORY;
      const UINT srcSlicePitch = volume ? src.SysMemSlicePitch : 0;
      if (src.pSysMem && !texture_memory_valid(level.pitch, rows, level.depth,
            src.SysMemPitch, srcSlicePitch, reinterpret_cast<uintptr_t>(src.pSysMem), UINTPTR_MAX))
         return E_INVALIDARG;
      if (target) {
         initial[i] = {const_cast<void *>(src.pSysMem), src.SysMemPitch, srcSlicePitch};
      } else if (args->Pool == D3DDDIPOOL_SYSTEMMEM && src.pSysMem) {
         level.pitch = src.SysMemPitch;
         level.slicePitch = srcSlicePitch;
         level.bytes = static_cast<BYTE *>(const_cast<void *>(src.pSysMem));
      } else {
         level.owned.reset(new (std::nothrow) BYTE[size_t(size)]{});
         if (!level.owned) return E_OUTOFMEMORY;
         level.bytes = level.owned.get();
         if (src.pSysMem) {
            const auto *input = static_cast<const BYTE *>(src.pSysMem);
            for (UINT z = 0; z < level.depth; ++z)
               for (UINT y = 0; y < rows; ++y)
                  std::memcpy(level.bytes + size_t(z) * level.slicePitch + size_t(y) * level.pitch,
                     input + size_t(z) * srcSlicePitch + size_t(y) * src.SysMemPitch, level.pitch);
         }
      }
      if (i < surface->levels)
         mips[i] = {level.width, level.height, level.depth, level.width, level.height, level.depth};
      if (!target) initial[i] = {level.bytes, level.pitch, level.slicePitch};
   }
   if (!system) {
      D3D10DDIARG_CREATERESOURCE desc{};
      desc.ResourceDimension = volume ? D3D10DDIRESOURCE_TEXTURE3D : cube ? D3D10DDIRESOURCE_TEXTURECUBE : D3D10DDIRESOURCE_TEXTURE2D;
      // Both linear and sRGB views must be legal on sampled-only images too.
      // The common typeless family enables mutable format creation explicitly.
      desc.Format = runtimeOwned ? format : color_resource_format(format);
      desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
      if (target) desc.BindFlags |= D3D10_DDI_BIND_RENDER_TARGET;
      if (displayable) {
         desc.MiscFlags = D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE;
         desc.BindFlags |= D3D10_DDI_BIND_PRESENT;
      } else if (shared) desc.MiscFlags = D3D10_DDI_RESOURCE_MISC_SHARED;
      desc.SampleDesc.Count = 1;
      desc.ArraySize = cube ? texture_cube_faces : 1;
      desc.MipLevels = surface->levels;
      desc.pMipInfoList = mips.data();
      desc.pInitialDataUP = initial.data();
      dev->graphics.pfnCreateResource(dev->handle(), &desc, surface->resource(), {runtimeOwned ? args->hResource : nullptr});
      if (FAILED(dev->error)) return dev->error;
      if (FAILED(create_view(surface.get(), format, surface->view))) {
         dev->graphics.pfnDestroyResource(dev->handle(), surface->resource());
         return dev->error;
      }
   }
   surface->next = dev->surfaces;
   dev->surfaces = surface.get();
   args->hResource = surface.release();
   return S_OK;
}

// The public entry and texture/volume blits hold the scope for the whole operation.
HRESULT update_subresource_locked(LegacyDevice *dev, const D3DDDIARG_UPDATESUBRESOURCEUP *args)
{
   D3DDDIARG_COPYFLAGS allowed{};
   allowed.BoxValid = allowed.Discard = allowed.NoOverwrite = 1;
   if ((args->Flags.Value & ~allowed.Value) || (args->Flags.Discard && args->Flags.NoOverwrite))
      return E_INVALIDARG;
   auto *surface = dev->surfaces;
   while (surface && surface != args->hResource) surface = surface->next;
   if (!surface || surface->locked) return D3DERR_INVALIDCALL;
   const UINT sub = args->SubResourceIndex;
   if (sub >= surface->subresources()) return E_INVALIDARG;
   auto *level = surface->texture ? &surface->texture[sub] : nullptr;
   if (level && level->locked) return D3DERR_INVALIDCALL;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;

   const bool buffer = surface->isBuffer();
   const UINT width = level ? level->width : surface->width;
   const UINT height = level ? level->height : surface->height;
   const UINT depth = level ? level->depth : 1;
   const D3DDDIBOX full{0, 0, width, height, 0, depth};
   const auto &box = args->Flags.BoxValid ? args->DstBox : full;
   if (box.Left > box.Right || box.Right > width || box.Top > box.Bottom || box.Bottom > height ||
       box.Front > box.Back || box.Back > depth) return E_INVALIDARG;
   if (box.Left == box.Right || box.Top == box.Bottom || box.Front == box.Back) return S_OK;
   if (!args->pSysMemUP) return E_INVALIDARG;

   const UINT block = buffer ? 1 : surface->blockSize();
   if (!texture_region_valid(box.Left, box.Top, box.Right, box.Bottom, width, height, block)) return E_INVALIDARG;
   const UINT rowBytes = buffer ? box.Right - box.Left : surface->rowBytes(box.Right - box.Left);
   const UINT rows = texture_blocks(box.Bottom - box.Top, block), slices = box.Back - box.Front;
   UINT srcPitch = rows == 1 ? rowBytes : args->RowPitch;
   UINT srcSlicePitch = surface->volume ? args->DepthPitch : 0;
   const BYTE *src = static_cast<const BYTE *>(args->pSysMemUP);
   const uintptr_t srcAddress = reinterpret_cast<uintptr_t>(src);
   if (!texture_memory_valid(rowBytes, rows, slices, srcPitch, srcSlicePitch, srcAddress, UINTPTR_MAX)) return E_INVALIDARG;
   if (level && !surface->system && surface->needsTextureUpload) {
      const HRESULT hr = upload_pending(surface, sub);
      if (FAILED(hr)) return hr;
   }
   const uint64_t srcBytes = uint64_t(slices - 1) * srcSlicePitch + uint64_t(rows - 1) * srcPitch + rowBytes;
   if (buffer) {
      std::memmove(surface->bufferData() + box.Left, src, rowBytes);
      surface->bufferUpload.written(box.Left, rowBytes);
      return S_OK;
   }

   BYTE *dst = level ? level->bytes : surface->external;
   const UINT dstPitch = level ? level->pitch : surface->externalPitch;
   const UINT dstSlicePitch = level ? level->slicePitch : 0;
   std::unique_ptr<BYTE[]> snapshot;
   if (dst) {
      dst += size_t(box.Front) * dstSlicePitch + size_t(box.Top / block) * dstPitch + surface->byteColumn(box.Left);
      const uintptr_t dstAddress = reinterpret_cast<uintptr_t>(dst);
      const uint64_t dstBytes = uint64_t(slices - 1) * dstSlicePitch + uint64_t(rows - 1) * dstPitch + rowBytes;
      // External SYSTEMMEM surfaces may be initialized from overlapping rows
      // with a different pitch. Snapshot before issuing any GPU or CPU write.
      if (srcAddress <= dstAddress + (dstBytes - 1) && dstAddress <= srcAddress + (srcBytes - 1)) {
         const uint64_t sliceSize = uint64_t(rows) * rowBytes;
         if (sliceSize > SIZE_MAX / slices || (slices > 1 && sliceSize > UINT_MAX)) return E_OUTOFMEMORY;
         snapshot.reset(new (std::nothrow) BYTE[size_t(sliceSize) * slices]);
         if (!snapshot) return E_OUTOFMEMORY;
         for (UINT z = 0; z < slices; ++z)
            for (UINT y = 0; y < rows; ++y)
               std::memcpy(snapshot.get() + (size_t(z) * rows + y) * rowBytes,
                  src + size_t(z) * srcSlicePitch + size_t(y) * srcPitch, rowBytes);
         src = snapshot.get();
         srcPitch = rowBytes;
         srcSlicePitch = slices > 1 ? UINT(sliceSize) : 0;
      }
   }
   // Standalone staging surfaces have a D3D10 resource. System-memory
   // texture levels are CPU-only. Commit a CPU mirror after GPU acceptance.
   if (!level || !surface->system) {
      const D3D10_DDI_BOX dest{LONG(box.Left), LONG(box.Top), LONG(box.Front), LONG(box.Right), LONG(box.Bottom), LONG(box.Back)};
      dev->graphics.pfnResourceUpdateSubresourceUP(dev->handle(), surface->resource(), sub, &dest,
                                                  src, srcPitch, srcSlicePitch);
      if (FAILED(dev->error)) return dev->error;
      surface->shadowCurrent = false;
   }
   if (dst)
      for (UINT z = 0; z < slices; ++z)
         for (UINT y = 0; y < rows; ++y)
            std::memcpy(dst + size_t(z) * dstSlicePitch + size_t(y) * dstPitch,
               src + size_t(z) * srcSlicePitch + size_t(y) * srcPitch, rowBytes);
   if (level && !box.Left && !box.Top && !box.Front && box.Right == width && box.Bottom == height && box.Back == depth)
      level->cpuCurrent = true;
   return S_OK;
}

HRESULT APIENTRY update_subresource(HANDLE handle, const D3DDDIARG_UPDATESUBRESOURCEUP *args)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || !args || !args->hResource) return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   return update_subresource_locked(dev, args);
}

HRESULT APIENTRY texture_blt(HANDLE h, const D3DDDIARG_TEXBLT1 *args)
{
   auto *dev = static_cast<LegacyDevice *>(h);
   if (!dev || !args || !args->hSrcResource || !args->hDstResource || args->CopyFlags > D3DDDI_COPY_DISCARD)
      return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   Surface *src = nullptr, *dst = nullptr;
   for (auto *surface = dev->surfaces; surface; surface = surface->next) {
      if (surface == args->hSrcResource) src = surface;
      if (surface == args->hDstResource) dst = surface;
   }
   if (!src || !dst || !src->texture || !dst->texture || dst->system ||
       src == dst || !src->sameFormat(*dst) || src->cube != dst->cube || src->volume || dst->volume ||
       args->CubeMapFace >= (src->cube ? texture_cube_faces : 1)) return D3DERR_INVALIDCALL;
   const UINT srcFace = args->CubeMapFace * src->levels;
   const UINT dstFace = args->CubeMapFace * dst->levels;
   if (FAILED(dev->slot.state->lost)) return dev->slot.state->lost;
   UINT first = 0;
   while (first < src->levels && (src->texture[srcFace + first].width != dst->width ||
                                  src->texture[srcFace + first].height != dst->height))
      ++first;
   if (first == src->levels) return D3DERR_INVALIDCALL;
   RECT area = args->SrcRect;
   if (area.left < 0 || area.top < 0 || area.left >= area.right || area.top >= area.bottom ||
       UINT(area.right) > src->width || UINT(area.bottom) > src->height ||
       args->DstPoint.x < 0 || args->DstPoint.y < 0) return E_INVALIDARG;
   // Each nonempty source region contributes at least its last texel in
   // smaller NPOT mips, even when the last row or column rounded away.
   auto sourceRect = [&](UINT mip) {
      const auto &level = src->texture[srcFace + mip];
      const UINT right = std::min(level.width, 1u + ((UINT(area.right) - 1) >> mip));
      const UINT bottom = std::min(level.height, 1u + ((UINT(area.bottom) - 1) >> mip));
      return RECT{LONG(std::min(UINT(area.left) >> mip, right - 1)),
                  LONG(std::min(UINT(area.top) >> mip, bottom - 1)), LONG(right), LONG(bottom)};
   };
   const auto top = sourceRect(first);
   const UINT startX = UINT(args->DstPoint.x), startY = UINT(args->DstPoint.y);
   if (startX >= dst->width || startY >= dst->height ||
       UINT(top.right - top.left) > dst->width - startX || UINT(top.bottom - top.top) > dst->height - startY)
      return D3DERR_INVALIDCALL;

   const UINT count = std::min(src->levels - first, dst->levels);
   struct Region { UINT sx, sy, x, y, width, height; } regions[texture_max_levels];
   for (UINT i = 0; i < count; ++i) {
      const auto &from = src->texture[srcFace + first + i];
      const auto &to = dst->texture[dstFace + i];
      if (from.locked || to.locked) return D3DERR_INVALIDCALL;
      const RECT r = sourceRect(first + i);
      auto &region = regions[i];
      region.sx = r.left; region.sy = r.top;
      region.x = std::min(startX >> i, to.width - 1); region.y = std::min(startY >> i, to.height - 1);
      region.width = std::min(UINT(r.right - r.left), to.width - region.x);
      region.height = std::min(UINT(r.bottom - r.top), to.height - region.y);
      if (!texture_align_copy(from.width, from.height, to.width, to.height, src->blockSize(),
          region.sx, region.sy, region.x, region.y, region.width, region.height)) return D3DERR_NOTAVAILABLE;
   }
   dev->begin();
   for (UINT i = 0; i < count; ++i) {
      const auto &from = src->texture[srcFace + first + i];
      const auto &region = regions[i];
      const UINT x = region.x, y = region.y, width = region.width, height = region.height;
      const RECT r{LONG(region.sx), LONG(region.sy), LONG(region.sx + width), LONG(region.sy + height)};
      if (src->target || !from.cpuCurrent) {
         const RECT a{r.left, r.top, r.left + LONG(width), r.top + LONG(height)};
         const RECT b{LONG(x), LONG(y), LONG(x + width), LONG(y + height)};
         const HRESULT hr = copy_color(dst, dstFace + i, b, src, srcFace + first + i, a);
         if (FAILED(hr)) return hr;
         continue;
      }
      D3DDDIARG_UPDATESUBRESOURCEUP update{};
      update.hResource = dst;
      update.SubResourceIndex = dstFace + i;
      update.DstBox = {x, y, x + width, y + height, 0, 1};
      update.Flags.BoxValid = 1;
      update.pSysMemUP = from.bytes + size_t(r.top / src->blockSize()) * from.pitch + src->byteColumn(r.left);
      update.RowPitch = from.pitch;
      HRESULT hr = update_subresource_locked(dev, &update);
      if (FAILED(hr)) return hr;
   }
   return S_OK;
}

HRESULT APIENTRY volume_blt(HANDLE h, const D3DDDIARG_VOLUMEBLT1 *args)
{
   auto *dev = static_cast<LegacyDevice *>(h);
   if (!dev || !args || !args->hSrcResource || !args->hDstResource || args->CopyFlags > D3DDDI_COPY_DISCARD)
      return E_INVALIDARG;
   DeviceDdiScope scope(dev->slot.state);
   Surface *src = nullptr, *dst = nullptr;
   for (auto *surface = dev->surfaces; surface; surface = surface->next) {
      if (surface == args->hSrcResource) src = surface;
      if (surface == args->hDstResource) dst = surface;
      if (src && dst) break;
   }
   if (!src || !dst || !src->texture || !dst->texture || !src->volume || !dst->volume ||
       dst->system || src == dst || !src->sameFormat(*dst)) return D3DERR_INVALIDCALL;
   if (FAILED(dev->slot.state->lost)) return dev->slot.state->lost;
   UINT first = 0;
   const UINT depth = dst->texture[0].depth;
   while (first < src->levels && (src->texture[first].width != dst->width ||
          src->texture[first].height != dst->height || src->texture[first].depth != depth))
      ++first;
   if (first == src->levels) return D3DERR_INVALIDCALL;
   const auto &area = args->SrcBox;
   if (area.Left >= area.Right || area.Top >= area.Bottom || area.Front >= area.Back ||
       area.Right > src->width || area.Bottom > src->height || area.Back > src->texture[0].depth)
      return E_INVALIDARG;
   // Project all three axes independently, retaining the last texel in NPOT
   // levels just as TexBlt does. Destination coordinates name its own mip 0.
   auto sourceBox = [&](UINT mip) {
      const auto &level = src->texture[mip];
      const UINT right = std::min(level.width, 1u + ((area.Right - 1) >> mip));
      const UINT bottom = std::min(level.height, 1u + ((area.Bottom - 1) >> mip));
      const UINT back = std::min(level.depth, 1u + ((area.Back - 1) >> mip));
      return D3DDDIBOX{std::min(area.Left >> mip, right - 1), std::min(area.Top >> mip, bottom - 1),
                      right, bottom, std::min(area.Front >> mip, back - 1), back};
   };
   const auto top = sourceBox(first);
   const UINT startX = args->DstX, startY = args->DstY, startZ = args->DstZ;
   if (startX >= dst->width || startY >= dst->height || startZ >= depth ||
       top.Right - top.Left > dst->width - startX || top.Bottom - top.Top > dst->height - startY ||
       top.Back - top.Front > depth - startZ) return D3DERR_INVALIDCALL;
   const UINT count = std::min(src->levels - first, dst->levels);
   struct Region { UINT sx, sy, sz, x, y, z, width, height, slices; } regions[texture_max_levels];
   for (UINT i = 0; i < count; ++i) {
      const auto &from = src->texture[first + i]; const auto &to = dst->texture[i];
      if (from.locked || to.locked) return D3DERR_INVALIDCALL;
      const auto box = sourceBox(first + i); auto &r = regions[i];
      r.sx = box.Left; r.sy = box.Top; r.sz = box.Front;
      r.x = std::min(startX >> i, to.width - 1); r.y = std::min(startY >> i, to.height - 1);
      r.z = std::min(startZ >> i, to.depth - 1);
      r.width = std::min(box.Right - box.Left, to.width - r.x);
      r.height = std::min(box.Bottom - box.Top, to.height - r.y);
      r.slices = std::min(box.Back - box.Front, to.depth - r.z);
      if (!texture_align_copy(from.width, from.height, to.width, to.height, src->blockSize(),
          r.sx, r.sy, r.x, r.y, r.width, r.height)) return D3DERR_NOTAVAILABLE;
   }
   dev->begin();
   for (UINT i = 0; i < count; ++i) {
      const auto &from = src->texture[first + i]; const auto &r = regions[i];
      const UINT x = r.x, y = r.y, z = r.z, width = r.width, height = r.height, slices = r.slices;
      const D3DDDIBOX box{r.sx, r.sy, r.sx + width, r.sy + height, r.sz, r.sz + slices};
      D3DDDIARG_UPDATESUBRESOURCEUP update{};
      update.hResource = dst;
      update.SubResourceIndex = i;
      update.DstBox = {x, y, x + width, y + height, z, z + slices};
      update.Flags.BoxValid = 1;
      update.pSysMemUP = from.bytes + size_t(box.Front) * from.slicePitch + size_t(box.Top / src->blockSize()) * from.pitch + src->byteColumn(box.Left);
      update.RowPitch = from.pitch;
      update.DepthPitch = from.slicePitch;
      HRESULT hr = update_subresource_locked(dev, &update);
      if (FAILED(hr)) return hr;
   }
   return S_OK;
}

HRESULT lock_texture(Surface *surface, D3DDDIARG_LOCK *args)
{
   if (!surface->lockable || args->SubResourceIndex >= surface->subresources()) return D3DERR_INVALIDCALL;
   if (FAILED(surface->owner->slot.state->lost)) return surface->owner->slot.state->lost;
   auto &level = surface->texture[args->SubResourceIndex];
   if (level.locked) return D3DERR_INVALIDCALL;
   D3DDDI_LOCKFLAGS allowed{};
   allowed.ReadOnly = allowed.WriteOnly = allowed.Discard = allowed.DoNotWait = 1;
   allowed.AreaValid = !surface->volume;
   allowed.BoxValid = surface->volume;
   allowed.NotifyOnly = surface->system && !level.owned;
   if ((args->Flags.Value & ~allowed.Value) || (args->Flags.ReadOnly && (args->Flags.Discard || args->Flags.WriteOnly)))
      return E_INVALIDARG;
   size_t offset = 0;
   if (surface->volume) {
      const D3DDDIBOX full{0, 0, level.width, level.height, 0, level.depth};
      const auto &box = args->Flags.BoxValid ? args->Box : full;
      if (!texture_region_valid(box.Left, box.Top, box.Right, box.Bottom, level.width, level.height, surface->blockSize()) ||
          box.Front >= box.Back || box.Back > level.depth)
         return E_INVALIDARG;
      offset = size_t(box.Front) * level.slicePitch + size_t(box.Top / surface->blockSize()) * level.pitch + surface->byteColumn(box.Left);
      level.volumeArea = {LONG(box.Left), LONG(box.Top), LONG(box.Front), LONG(box.Right), LONG(box.Bottom), LONG(box.Back)};
   } else {
      const RECT area = args->Flags.AreaValid ? args->Area : RECT{0, 0, LONG(level.width), LONG(level.height)};
      if (area.left < 0 || area.top < 0 || !texture_region_valid(area.left, area.top, area.right, area.bottom,
          level.width, level.height, surface->blockSize()))
         return E_INVALIDARG;
      offset = size_t(area.top / surface->blockSize()) * level.pitch + surface->byteColumn(area.left);
      level.area = area;
   }
   // Retain a complete mirror even for partial WriteOnly locks: a failed
   // upload may later union disjoint dirty regions, including untouched texels.
   if (!level.cpuCurrent) {
      surface->owner->begin();
      const HRESULT hr = sync_texture_level(surface, args->SubResourceIndex,
         args->Flags.DoNotWait ? D3D10_DDI_MAP_FLAG_DONOTWAIT : 0);
      if (FAILED(hr)) return hr == DXGI_ERROR_WAS_STILL_DRAWING ? D3DERR_WASSTILLDRAWING : hr;
   }
   args->pSurfData = level.bytes + offset;
   args->Pitch = level.pitch;
   args->SlicePitch = level.slicePitch;
   level.write = !args->Flags.ReadOnly;
   level.locked = true;
   ++surface->lockedLevels;
   return S_OK;
}

HRESULT unlock_texture(Surface *surface, const D3DDDIARG_UNLOCK *args)
{
   if (args->SubResourceIndex >= surface->subresources()) return E_INVALIDARG;
   auto &level = surface->texture[args->SubResourceIndex];
   D3DDDI_UNLOCKFLAGS allowed{};
   allowed.NotifyOnly = surface->system && !level.owned;
   if (!level.locked || (args->Flags.Value & ~allowed.Value)) return E_INVALIDARG;
   surface->owner->begin();
   level.locked = false;
   --surface->lockedLevels;
   if (surface->system || !level.write || FAILED(surface->owner->error)) return surface->owner->error;
   if (surface->volume) {
      auto &pending = level.pendingVolumeUpload;
      const auto &box = level.volumeArea;
      if (box_empty(pending)) pending = box;
      else pending = {std::min(pending.left, box.left), std::min(pending.top, box.top), std::min(pending.front, box.front),
                      std::max(pending.right, box.right), std::max(pending.bottom, box.bottom), std::max(pending.back, box.back)};
   } else {
      RECT dirty{};
      UnionRect(&dirty, &level.pendingUpload, &level.area);
      level.pendingUpload = dirty;
   }
   const HRESULT hr = upload_pending(surface, args->SubResourceIndex);
   if (FAILED(hr)) surface->needsTextureUpload = true;
   return hr;
}
} // namespace tgd3d::legacy9
