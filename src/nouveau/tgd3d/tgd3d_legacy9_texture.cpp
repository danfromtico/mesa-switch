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
   const BYTE *source = level.bytes + size_t(box.front) * level.slicePitch + size_t(box.top) * level.pitch + size_t(box.left) * 4;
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
   return surface->owner->error;
}

HRESULT texture_view(Surface *surface, bool srgb, D3D10DDI_HSHADERRESOURCEVIEW *view)
{
   if (srgb && !surface->srgbReady) {
      const DXGI_FORMAT format = surface->format == DXGI_FORMAT_B8G8R8A8_UNORM ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB :
                                 surface->format == DXGI_FORMAT_B8G8R8X8_UNORM ? DXGI_FORMAT_B8G8R8X8_UNORM_SRGB : DXGI_FORMAT_UNKNOWN;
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
   view = std::move(storage);
   return S_OK;
}

HRESULT create_texture(LegacyDevice *dev, D3DDDIARG_CREATERESOURCE *args, bool displayable)
{
   D3DDDI_RESOURCEFLAGS allowed{};
   allowed.CpuOptimized = allowed.Texture = allowed.CubeMap = allowed.Volume = allowed.Dynamic = allowed.HintStatic = allowed.WriteOnly = allowed.NotLockable = 1;
   allowed.RenderTarget = allowed.DiscardRenderTarget = 1;
   if (displayable || (args->Flags.Value & ~allowed.Value) ||
       args->MultisampleType != D3DDDIMULTISAMPLE_NONE || args->MultisampleQuality)
      return D3DERR_NOTAVAILABLE;
   const bool system = args->Pool == D3DDDIPOOL_SYSTEMMEM || args->Pool == D3DDDIPOOL_STAGINGMEM;
   const bool target = args->Flags.RenderTarget;
   if ((target && (system || args->Flags.Volume || args->Flags.Dynamic)) ||
       (args->Flags.DiscardRenderTarget && !target)) return D3DERR_NOTAVAILABLE;
   if (!system && args->Pool != D3DDDIPOOL_VIDEOMEMORY && args->Pool != D3DDDIPOOL_LOCALVIDMEM &&
       args->Pool != D3DDDIPOOL_NONLOCALVIDMEM)
      return D3DERR_NOTAVAILABLE;
   DXGI_FORMAT format;
   switch (args->Format) {
   case D3DDDIFMT_A8R8G8B8: format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
   case D3DDDIFMT_X8R8G8B8: format = DXGI_FORMAT_B8G8R8X8_UNORM; break;
   default: return D3DERR_NOTAVAILABLE;
   }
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
   surface->target = target;
   surface->lockable = !target && !args->Flags.NotLockable;
   surface->system = system;
   surface->cube = cube;
   surface->volume = volume;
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
      level.pitch = level.width * 4;
      if (src.Width != level.width || src.Height != level.height || (volume ? src.Depth != level.depth : src.Depth > 1))
         return E_INVALIDARG;
      const uint64_t sliceSize = uint64_t(level.pitch) * level.height;
      if (volume && sliceSize > UINT_MAX) return E_INVALIDARG;
      level.slicePitch = volume ? UINT(sliceSize) : 0;
      const uint64_t size = sliceSize * level.depth;
      if (size > SIZE_MAX) return E_OUTOFMEMORY;
      const UINT srcSlicePitch = volume ? src.SysMemSlicePitch : 0;
      if (src.pSysMem && !texture_memory_valid(level.pitch, level.height, level.depth,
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
               for (UINT y = 0; y < level.height; ++y)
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
      desc.Format = format == DXGI_FORMAT_B8G8R8A8_UNORM ? DXGI_FORMAT_B8G8R8A8_TYPELESS : DXGI_FORMAT_B8G8R8X8_TYPELESS;
      desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE;
      if (target) desc.BindFlags |= D3D10_DDI_BIND_RENDER_TARGET;
      desc.SampleDesc.Count = 1;
      desc.ArraySize = cube ? texture_cube_faces : 1;
      desc.MipLevels = surface->levels;
      desc.pMipInfoList = mips.data();
      desc.pInitialDataUP = initial.data();
      dev->graphics.pfnCreateResource(dev->handle(), &desc, surface->resource(), {});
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

   const UINT rowBytes = (box.Right - box.Left) * (buffer ? 1 : 4);
   const UINT rows = box.Bottom - box.Top, slices = box.Back - box.Front;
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
      dst += size_t(box.Front) * dstSlicePitch + size_t(box.Top) * dstPitch + size_t(box.Left) * 4;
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
       src == dst || src->format != dst->format || src->cube != dst->cube || src->volume || dst->volume ||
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
   for (UINT i = 0; i < count; ++i)
      if (src->texture[srcFace + first + i].locked || dst->texture[dstFace + i].locked) return D3DERR_INVALIDCALL;
   dev->begin();
   for (UINT i = 0; i < count; ++i) {
      const auto &from = src->texture[srcFace + first + i];
      const auto &to = dst->texture[dstFace + i];
      const RECT r = sourceRect(first + i);
      const UINT x = std::min(startX >> i, to.width - 1);
      const UINT y = std::min(startY >> i, to.height - 1);
      // Independently rounded source and destination origins can leave one
      // fewer texel at the destination edge than in the projected source.
      const UINT width = std::min(UINT(r.right - r.left), to.width - x);
      const UINT height = std::min(UINT(r.bottom - r.top), to.height - y);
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
      update.pSysMemUP = from.bytes + size_t(r.top) * from.pitch + size_t(r.left) * 4;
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
       dst->system || src == dst || src->format != dst->format) return D3DERR_INVALIDCALL;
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
   for (UINT i = 0; i < count; ++i)
      if (src->texture[first + i].locked || dst->texture[i].locked) return D3DERR_INVALIDCALL;
   dev->begin();
   for (UINT i = 0; i < count; ++i) {
      const auto &from = src->texture[first + i];
      const auto &to = dst->texture[i];
      const auto box = sourceBox(first + i);
      const UINT x = std::min(startX >> i, to.width - 1), y = std::min(startY >> i, to.height - 1);
      const UINT z = std::min(startZ >> i, to.depth - 1);
      const UINT width = std::min(box.Right - box.Left, to.width - x);
      const UINT height = std::min(box.Bottom - box.Top, to.height - y);
      const UINT slices = std::min(box.Back - box.Front, to.depth - z);
      D3DDDIARG_UPDATESUBRESOURCEUP update{};
      update.hResource = dst;
      update.SubResourceIndex = i;
      update.DstBox = {x, y, x + width, y + height, z, z + slices};
      update.Flags.BoxValid = 1;
      update.pSysMemUP = from.bytes + size_t(box.Front) * from.slicePitch + size_t(box.Top) * from.pitch + size_t(box.Left) * 4;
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
      if (box.Left >= box.Right || box.Top >= box.Bottom || box.Front >= box.Back ||
          box.Right > level.width || box.Bottom > level.height || box.Back > level.depth)
         return E_INVALIDARG;
      offset = size_t(box.Front) * level.slicePitch + size_t(box.Top) * level.pitch + size_t(box.Left) * 4;
      level.volumeArea = {LONG(box.Left), LONG(box.Top), LONG(box.Front), LONG(box.Right), LONG(box.Bottom), LONG(box.Back)};
   } else {
      const RECT area = args->Flags.AreaValid ? args->Area : RECT{0, 0, LONG(level.width), LONG(level.height)};
      if (area.left < 0 || area.top < 0 || area.right <= area.left || area.bottom <= area.top ||
          UINT(area.right) > level.width || UINT(area.bottom) > level.height)
         return E_INVALIDARG;
      offset = size_t(area.top) * level.pitch + size_t(area.left) * 4;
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
