/* SPDX-License-Identifier: MIT */
#include "tgd3d_legacy9.h"
#include <cstddef>
#include <cmath>
#include <cstring>
#include <memory>

using namespace tgd3d;
using namespace tgd3d::legacy9;

namespace {

void APIENTRY set_error(D3D10DDI_HRTCORELAYER core, HRESULT hr)
{
   auto *dev = static_cast<LegacyDevice *>(core.handle);
   if (SUCCEEDED(dev->error)) dev->error = hr;
}

bool valid_rect(const Surface *surface, const RECT &r, UINT sub = 0)
{
   return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
          static_cast<UINT>(r.right) <= surface->subWidth(sub) && static_cast<UINT>(r.bottom) <= surface->subHeight(sub);
}

HRESULT allocate(Surface *res, D3D10DDI_HRESOURCE storage, HANDLE runtime, bool staging,
                 const D3D10_DDIARG_SUBRESOURCE_UP *initial, bool shared = false, bool displayable = false,
                 DXGI_DDI_PRIMARY_DESC *primary = nullptr)
{
   LegacyDevice *dev = res->owner;
   D3D10DDI_MIPINFO mip = {res->width, res->height, 1, res->width, res->height, 1};
   D3D10DDIARG_CREATERESOURCE desc{};
   desc.pMipInfoList = &mip;
   desc.pInitialDataUP = initial;
   desc.pPrimaryDesc = primary;
   desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   desc.Usage = staging ? D3D10_DDI_USAGE_STAGING : D3D10_DDI_USAGE_DEFAULT;
   desc.BindFlags = !staging && res->target ? D3D10_DDI_BIND_RENDER_TARGET : 0;
   if (!staging && res->depthTarget) desc.BindFlags |= D3D10_DDI_BIND_DEPTH_STENCIL;
   const bool presentable = res->format == DXGI_FORMAT_B8G8R8A8_UNORM || res->format == DXGI_FORMAT_B8G8R8X8_UNORM;
   if (!primary && !staging && res->samples == 1 && (shared || displayable || (res->target && runtime && presentable))) {
      // A standalone D3D9 render target may become the source of a windowed
      // Present. Keep its real allocation associated with the runtime handle.
      // The runtime controls whether that resource can be opened by another process.
      desc.MiscFlags = displayable ? D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE : D3D10_DDI_RESOURCE_MISC_SHARED;
      if (res->target) desc.BindFlags |= D3D10_DDI_BIND_PRESENT;
   }
   if (primary) desc.BindFlags |= D3D10_DDI_BIND_PRESENT;
   desc.MapFlags = staging ? D3D10_DDI_CPU_ACCESS_READ | D3D10_DDI_CPU_ACCESS_WRITE : 0;
   desc.Format = res->format;
   desc.SampleDesc.Count = staging ? 1 : res->samples;
   desc.MipLevels = desc.ArraySize = 1;
   dev->graphics.pfnCreateResource(dev->handle(), &desc, storage, {runtime});
   return dev->error;
}

HRESULT finish_surface(std::unique_ptr<Surface> &res, HANDLE &output)
{
   LegacyDevice *dev = res->owner;
   if (res->target && !res->texture) {
      D3D10DDIARG_CREATERENDERTARGETVIEW view{};
      view.hDrvResource = res->resource();
      view.Format = res->format;
      view.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      view.Tex2D.ArraySize = 1;
      dev->graphics.pfnCreateRenderTargetView(dev->handle(), &view, res->rtv(), {});
      if (FAILED(dev->error)) {
         HRESULT hr = dev->error;
         dev->graphics.pfnDestroyResource(dev->handle(), res->resource());
         return hr;
      }
      if (res->alphaOne()) reinterpret_cast<View *>(res->view)->formatFlags |= FMT_ALPHA_ONE;
   }
   if (res->depthTarget) {
      D3D10DDIARG_CREATEDEPTHSTENCILVIEW view{};
      view.hDrvResource = res->resource(); view.Format = res->format;
      view.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; view.Tex2D.ArraySize = 1;
      dev->graphics.pfnCreateDepthStencilView(dev->handle(), &view, res->dsv(), {});
      if (FAILED(dev->error)) {
         HRESULT hr = dev->error;
         dev->graphics.pfnDestroyResource(dev->handle(), res->resource());
         return hr;
      }
      // D24X8 uses native D24S8 storage, but its unused plane is not stencil.
      if (!res->stencil) reinterpret_cast<View *>(res->view)->formatFlags &= ~FMT_STENCIL;
   }
   res->next = dev->surfaces;
   dev->surfaces = res.get();
   output = res.release();
   return S_OK;
}

// Keep the CPU store for Lock/Unlock, software transformation and UP/indexed
// snapshots. Native draws lazily create reusable common GPU vertex/index buffers.
HRESULT create_buffer(LegacyDevice *dev, D3DDDIARG_CREATERESOURCE *args, bool displayable)
{
   const auto &desc = args->pSurfList[0];
   UINT indexSize = 0;
   if (args->Flags.IndexBuffer) {
      if (args->Flags.VertexBuffer || (args->Format != D3DDDIFMT_INDEX16 && args->Format != D3DDDIFMT_INDEX32))
         return E_INVALIDARG;
      indexSize = args->Format == D3DDDIFMT_INDEX16 ? 2 : 4;
   } else if (!args->Flags.VertexBuffer || args->Format != D3DDDIFMT_VERTEXDATA) {
      return E_INVALIDARG;
   }
   if (!desc.Width || desc.Height > 1 || desc.Depth > 1 || args->SurfCount != 1 || args->MipLevels > 1)
      return E_INVALIDARG;
   D3DDDI_RESOURCEFLAGS supported{};
   supported.IndexBuffer = supported.VertexBuffer = supported.Dynamic = supported.HintStatic = supported.WriteOnly = 1;
   supported.CpuOptimized = supported.MightDrawFromLocked = supported.NotLockable = 1;
   if (displayable || (args->Flags.Value & ~supported.Value) ||
       args->MultisampleType != D3DDDIMULTISAMPLE_NONE || args->MultisampleQuality)
      return D3DERR_NOTAVAILABLE;
   const bool system = args->Pool == D3DDDIPOOL_SYSTEMMEM || args->Pool == D3DDDIPOOL_STAGINGMEM;
   if (!system && args->Pool != D3DDDIPOOL_VIDEOMEMORY && args->Pool != D3DDDIPOOL_LOCALVIDMEM &&
       args->Pool != D3DDDIPOOL_NONLOCALVIDMEM) return D3DERR_NOTAVAILABLE;
   if (desc.pSysMem && desc.Width > UINTPTR_MAX - reinterpret_cast<uintptr_t>(desc.pSysMem))
      return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   std::unique_ptr<Surface> res(new (std::nothrow) Surface{});
   if (!res) return E_OUTOFMEMORY;
   res->owner = dev;
   res->format = DXGI_FORMAT_UNKNOWN;
   res->indexSize = indexSize;
   res->width = desc.Width;
   res->height = 1;
   res->system = system;
   res->lockable = !args->Flags.NotLockable;
   res->mightDrawLocked = args->Flags.MightDrawFromLocked;
   if (args->Pool == D3DDDIPOOL_SYSTEMMEM && desc.pSysMem) {
      res->external = static_cast<BYTE *>(const_cast<void *>(desc.pSysMem));
   } else {
      res->ownedBytes.reset(new (std::nothrow) BYTE[desc.Width]());
      if (!res->ownedBytes) return E_OUTOFMEMORY;
      if (desc.pSysMem) std::memcpy(res->ownedBytes.get(), desc.pSysMem, desc.Width);
   }
   return finish_surface(res, args->hResource);
}

HRESULT create_surface(HANDLE h, D3DDDIARG_CREATERESOURCE *args, bool displayable)
{
   if (!h || !args || !args->pSurfList || !args->SurfCount) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   if (args->Flags.Texture || args->Flags.CubeMap || args->Flags.Volume)
      return create_texture(dev, args, displayable);
   if (args->Flags.VertexBuffer || args->Flags.IndexBuffer || args->Format == D3DDDIFMT_VERTEXDATA ||
       args->Format == D3DDDIFMT_INDEX16 || args->Format == D3DDDIFMT_INDEX32)
      return create_buffer(dev, args, displayable);
   const auto &first = args->pSurfList[0];
   trace(TGD3D_TRACE_LEGACY9, E_PENDING, (UINT64_C(7) << 32) | args->Rotation,
         (uint64_t(first.Width) << 32) | first.Height);
   const UINT limit = dev->slot.state->caps->maxImageDimension2D;
   if (!first.Width || !first.Height || first.Width > limit || first.Height > limit ||
       first.Width > UINT_MAX / 4 || first.Width > INT_MAX || first.Height > INT_MAX)
      return E_INVALIDARG;
   if (args->SurfCount != 1 || args->MipLevels > 1 || first.Depth > 1)
      return D3DERR_NOTAVAILABLE;
   D3DDDI_RESOURCEFLAGS supported{};
   supported.RenderTarget = supported.HintStatic = supported.WriteOnly = supported.NotLockable = 1;
   supported.DiscardRenderTarget = supported.CpuOptimized = 1;
   supported.SharedResource = 1;
   supported.ZBuffer = 1;
   supported.Primary = 1;
   if (args->Flags.Value & ~supported.Value) return D3DERR_NOTAVAILABLE;
   const auto *description = color_format(args->Format);
   DXGI_FORMAT format = description ? description->format : DXGI_FORMAT_UNKNOWN;
   switch (args->Format) {
   case D3DDDIFMT_D16: case D3DDDIFMT_D16_LOCKABLE: format = DXGI_FORMAT_D16_UNORM; break;
   case D3DDDIFMT_D24S8: case D3DDDIFMT_D24X8: format = DXGI_FORMAT_D24_UNORM_S8_UINT; break;
   case D3DDDIFMT_D32F_LOCKABLE: format = DXGI_FORMAT_D32_FLOAT; break;
   default: if (!description) return D3DERR_NOTAVAILABLE; break;
   }
   if (description && ((args->Flags.RenderTarget && (!description->target ||
       (format == DXGI_FORMAT_A8_UNORM && !dev->slot.state->hasA8))) ||
       (format == DXGI_FORMAT_B4G4R4A4_UNORM && !dev->slot.state->caps->formatA4R4G4B4)))
      return D3DERR_NOTAVAILABLE;
   if (displayable && format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_B8G8R8X8_UNORM)
      return D3DERR_NOTAVAILABLE;
   const bool system = args->Pool == D3DDDIPOOL_SYSTEMMEM || args->Pool == D3DDDIPOOL_STAGINGMEM;
   if (format_info(format)->flags & FMT_BC) return D3DERR_NOTAVAILABLE; // DXT is provided by texture resources.
   const bool depth = (format_info(format)->flags & FMT_DEPTH) != 0;
   if (bool(args->Flags.ZBuffer) != depth || (depth && (system || args->Flags.RenderTarget ||
       args->Flags.SharedResource || displayable))) return D3DERR_NOTAVAILABLE;
   if ((!system && args->Pool != D3DDDIPOOL_VIDEOMEMORY && args->Pool != D3DDDIPOOL_LOCALVIDMEM &&
        args->Pool != D3DDDIPOOL_NONLOCALVIDMEM) || (system && (args->Flags.RenderTarget || args->Flags.SharedResource || displayable)))
      return D3DERR_NOTAVAILABLE;
   if ((args->Flags.SharedResource || displayable) && !args->hResource) return E_INVALIDARG;
   UINT samples = 1;
   if (args->MultisampleType != D3DDDIMULTISAMPLE_NONE) {
      if (system || (!depth && !args->Flags.RenderTarget) || args->Flags.SharedResource || displayable || first.pSysMem ||
          args->Format == D3DDDIFMT_D16_LOCKABLE || args->Format == D3DDDIFMT_D32F_LOCKABLE)
         return D3DERR_NOTAVAILABLE;
      const UINT available = target_sample_counts(dev->slot.state->adapter, format,
         depth ? D3D10_DDI_BIND_DEPTH_STENCIL : D3D10_DDI_BIND_RENDER_TARGET);
      samples = multisample_count(available, UINT(args->MultisampleType), args->MultisampleQuality);
      if (!samples) return D3DERR_NOTAVAILABLE;
   } else if (args->MultisampleQuality) return D3DERR_NOTAVAILABLE;
   DXGI_DDI_PRIMARY_DESC primary{};
   if (args->Flags.Primary) {
      if (system || samples != 1 || depth || first.pSysMem || args->VidPnSourceId != 0 ||
          (format != DXGI_FORMAT_B8G8R8A8_UNORM && format != DXGI_FORMAT_B8G8R8X8_UNORM))
         return D3DERR_NOTAVAILABLE;
      if (!args->hResource || args->Rotation < D3DDDI_ROTATION_IDENTITY || args->Rotation > D3DDDI_ROTATION_270)
         return E_INVALIDARG;
      primary.VidPnSourceId = args->VidPnSourceId;
      primary.ModeDesc.Width = first.Width;
      primary.ModeDesc.Height = first.Height;
      primary.ModeDesc.Format = format;
      primary.ModeDesc.RefreshRate = {args->RefreshRate.Numerator, args->RefreshRate.Denominator};
      primary.ModeDesc.ScanlineOrdering = DXGI_DDI_MODE_SCANLINE_ORDER_PROGRESSIVE;
      primary.ModeDesc.Rotation = static_cast<DXGI_DDI_MODE_ROTATION>(args->Rotation);
      // The common primary allocator owns storage orientation, panel/dock
      // admission and runtime allocation lifetime. Creation never scans out;
      // SetDisplayMode is the only operation that selects this allocation.
   }
   const UINT pixelBytes = format_info(format)->bytes;
   if (first.Width > UINT_MAX / pixelBytes) return E_INVALIDARG;
   if (first.pSysMem && (first.SysMemPitch < first.Width * pixelBytes ||
       uint64_t(first.SysMemPitch) * (first.Height - 1) + first.Width * pixelBytes >
          UINTPTR_MAX - reinterpret_cast<uintptr_t>(first.pSysMem))) return E_INVALIDARG;
   std::unique_ptr<Surface> res(new (std::nothrow) Surface{});
   if (!res) return E_OUTOFMEMORY;
   res->owner = dev;
   res->width = first.Width;
   res->height = first.Height;
   res->samples = samples;
   res->format = format;
   res->colorFormat = description;
   res->system = system;
   res->target = args->Flags.RenderTarget != 0;
   res->depthTarget = depth;
   res->stencil = args->Format == D3DDDIFMT_D24S8;
   res->externallyWritable = args->Flags.SharedResource || displayable;
   res->lockable = samples == 1 && !args->Flags.NotLockable;
   if (depth) res->lockable = !args->Flags.NotLockable &&
      (args->Format == D3DDDIFMT_D16_LOCKABLE || args->Format == D3DDDIFMT_D32F_LOCKABLE);
   if (first.pSysMem && depth && !res->lockable) return D3DERR_NOTAVAILABLE;
   if (args->Pool == D3DDDIPOOL_SYSTEMMEM && first.pSysMem) {
      res->external = static_cast<BYTE *>(const_cast<void *>(first.pSysMem));
      res->externalPitch = first.SysMemPitch;
   }
   D3D10_DDIARG_SUBRESOURCE_UP initial = {const_cast<void *>(first.pSysMem), first.SysMemPitch, first.SysMemSlicePitch};
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   HRESULT hr = allocate(res.get(), res->resource(), args->hResource, system, first.pSysMem ? &initial : nullptr,
                         args->Flags.SharedResource, displayable, args->Flags.Primary ? &primary : nullptr);
   if (FAILED(hr)) return hr;
   return finish_surface(res, args->hResource);
}

HRESULT APIENTRY create_resource2(HANDLE h, D3DDDIARG_CREATERESOURCE2 *args)
{
   if (!args) return E_INVALIDARG;
   // Record the actual runtime request even when validation rejects it before
   // the common resource allocator. A failed fullscreen Reset otherwise loses
   // the distinction between an unsupported chain/primary and runtime gating.
   const uint64_t identity = (UINT64_C(6) << 32) | args->Flags.Value;
   const uint64_t shape = (uint64_t(args->SurfCount) << 32) | UINT(args->Format);
   trace(TGD3D_TRACE_LEGACY9, E_PENDING, identity, shape);
   trace(TGD3D_TRACE_LEGACY9, E_PENDING, (UINT64_C(8) << 32) | args->Flags2.Value,
         (uint64_t(args->MipLevels) << 32) | UINT(args->Pool));
   trace(TGD3D_TRACE_LEGACY9, E_PENDING, (UINT64_C(10) << 32) | UINT(args->MultisampleType),
         args->MultisampleQuality);
   const auto done = [&](HRESULT hr) {
      trace(TGD3D_TRACE_LEGACY9, hr, identity, shape);
      return hr;
   };
   D3DDDI_RESOURCEFLAGS2 supported{};
   supported.IsDisplayable = 1;
   if (args->Flags.CaptureBuffer) return done(E_INVALIDARG);
   if (args->Flags2.Value & ~supported.Value) return done(D3DERR_NOTAVAILABLE);
   D3DDDIARG_CREATERESOURCE common{};
   common.Format=args->Format; common.Pool=args->Pool; common.MultisampleType=args->MultisampleType;
   common.MultisampleQuality=args->MultisampleQuality; common.pSurfList=args->pSurfList;
   common.SurfCount=args->SurfCount; common.MipLevels=args->MipLevels; common.Fvf=args->Fvf;
   common.VidPnSourceId=args->VidPnSourceId; common.RefreshRate=args->RefreshRate;
   common.hResource=args->hResource; common.Flags=args->Flags; common.Rotation=args->Rotation;
   HRESULT hr=create_surface(h,&common,args->Flags2.IsDisplayable);
   if (SUCCEEDED(hr)) args->hResource=common.hResource;
   return done(hr);
}

HRESULT APIENTRY open_resource(HANDLE h, D3DDDIARG_OPENRESOURCE *args)
{
   if (!h || !args || !args->hResource || !args->hKMResource || !args->pOpenAllocationInfo2) return E_INVALIDARG;
   if (args->NumAllocations != 1 || args->Flags.Value) return D3DERR_NOTAVAILABLE;
   auto *dev = static_cast<LegacyDevice *>(h);
   std::unique_ptr<Surface> res(new (std::nothrow) Surface{});
   if (!res) return E_OUTOFMEMORY;
   res->owner = dev;
   res->externallyWritable = true;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   D3D10DDIARG_OPENRESOURCE open{};
   open.NumAllocations = 1;
   open.pOpenAllocationInfo2 = args->pOpenAllocationInfo2;
   open.hKMResource.handle = args->hKMResource;
   open.pPrivateDriverData = args->pPrivateDriverData;
   open.PrivateDriverDataSize = args->PrivateDriverDataSize;
   dev->graphics.pfnOpenResource(dev->handle(), &open, res->resource(), {args->hResource});
   if (FAILED(dev->error)) return dev->error;
   auto *image = R(res->resource());
   const bool texture = args->PrivateDriverDataSize && !image->primary &&
      (image->bind & D3D10_DDI_BIND_SHADER_RESOURCE) != 0;
   const auto *description = shared_color_format(image->format);
   if (image->mips != 1 || image->arraySize != 1 || !description ||
       (texture && !(image->bind & D3D10_DDI_BIND_RENDER_TARGET)) ||
       (!texture && image->format != DXGI_FORMAT_B8G8R8A8_UNORM && image->format != DXGI_FORMAT_B8G8R8X8_UNORM)) {
      dev->graphics.pfnDestroyResource(dev->handle(), res->resource());
      return D3DERR_NOTAVAILABLE;
   }
   res->width = image->width;
   res->height = image->height;
   res->format = image->format;
   res->colorFormat = description;
   res->target = (image->bind & D3D10_DDI_BIND_RENDER_TARGET) != 0;
   if (texture) {
      const HRESULT hr = open_texture_view(res.get());
      if (FAILED(hr)) {
         dev->graphics.pfnDestroyResource(dev->handle(), res->resource());
         return hr;
      }
   }
   return finish_surface(res, args->hResource);
}

Surface *find_surface(LegacyDevice *dev, HANDLE handle)
{
   for (auto *res = dev->surfaces; res; res = res->next)
      if (res == handle) return res;
   return nullptr;
}

Resource *resident_storage(Surface *res)
{
   // CPU-only textures and buffers not yet uploaded have no constructed
   // common Resource. A residency query must not allocate or upload them.
   if ((res->texture && res->system) || (res->isBuffer() && !res->bufferUpload.ready))
      return nullptr;
   return R(res->resource());
}

HRESULT APIENTRY query_residency(HANDLE h, const D3DDDIARG_QUERYRESOURCERESIDENCY *args)
{
   if (!h || !args || (args->NumResources && !args->pHandleList)) return E_INVALIDARG;
   auto *legacy = static_cast<LegacyDevice *>(h);
   auto *dev = legacy->slot.state;
   if (FAILED(dev->lost)) return dev->lost;
   // Validate the entire list before callbacks, including entries following
   // an evicted allocation. Handles from another device are not accepted.
   for (UINT i = 0; i < args->NumResources; ++i)
      if (!find_surface(legacy, args->pHandleList[i])) return E_INVALIDARG;
   HRESULT result = S_OK;
   for (UINT i = 0; i < args->NumResources; ++i) {
      auto *res = resident_storage(find_surface(legacy, args->pHandleList[i]));
      D3DDDI_RESIDENCYSTATUS status = res ? D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY :
                                         D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY;
      auto *owner = res ? resource_runtime(res) : nullptr;
      // Private NVK allocations retain residency throughout their lifetime.
      // Runtime-owned/shared storage can be evicted; ask its real allocation.
      if (owner) {
         const D3DKMT_HANDLE allocation = runtime_allocation(owner);
         if (!allocation) return D3DDDIERR_DEVICEREMOVED;
         if (!dev->kt.pfnQueryResidencyCb) return D3DERR_NOTAVAILABLE;
         D3DDDICB_QUERYRESIDENCY query{};
         query.NumAllocations = 1; query.HandleList = &allocation; query.pResidencyStatus = &status;
         const HRESULT hr = dev->kt.pfnQueryResidencyCb(dev->hRTDevice.handle, &query);
         if (FAILED(hr)) return hr;
      }
      switch (status) {
      case D3DDDI_RESIDENCYSTATUS_NOTRESIDENT: result = S_NOT_RESIDENT; break;
      case D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY:
         if (result == S_OK) result = S_RESIDENT_IN_SHARED_MEMORY;
         break;
      case D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY: break;
      default: return E_FAIL;
      }
   }
   return result;
}

HRESULT APIENTRY set_priority(HANDLE h, const D3DDDIARG_SETPRIORITY *args)
{
   if (!h || !args) return E_INVALIDARG;
   auto *legacy = static_cast<LegacyDevice *>(h);
   auto *dev = legacy->slot.state;
   if (FAILED(dev->lost)) return dev->lost;
   auto *surface = find_surface(legacy, args->hResource);
   if (!surface) return E_INVALIDARG;
   auto *res = resident_storage(surface);
   auto *owner = res ? resource_runtime(res) : nullptr;
   // No eviction order exists for CPU stores or lifetime-resident NVK memory.
   // The runtime maintains the application's hint; do not manufacture storage.
   if (!owner) return S_OK;
   const D3DKMT_HANDLE allocation = runtime_allocation(owner);
   if (!allocation) return D3DDDIERR_DEVICEREMOVED;
   if (!dev->kt.pfnSetPriorityCb) return D3DERR_NOTAVAILABLE;
   resource_slice_detach(res);
   if (FAILED(dev->lost)) return dev->lost;
   D3DDDICB_SETPRIORITY priority{};
   priority.NumAllocations = 1; priority.HandleList = &allocation; priority.pPriorities = &args->Priority;
   return dev->kt.pfnSetPriorityCb(dev->hRTDevice.handle, &priority);
}

static HRESULT bind_color_targets(LegacyDevice *dev, const std::array<Surface *, max_render_targets> &targets,
                                  const std::array<UINT, max_render_targets> &subresources)
{
   D3D10DDI_HRENDERTARGETVIEW views[max_render_targets]{};
   for (UINT i = 0; i < max_render_targets; ++i)
      if (targets[i]) views[i] = targets[i]->rtv(subresources[i]);
   dev->graphics.pfnSetRenderTargets(dev->handle(), views, max_render_targets, 0,
      dev->depthTarget ? dev->depthTarget->dsv() : D3D10DDI_HDEPTHSTENCILVIEW{});
   return dev->error;
}

HRESULT APIENTRY set_target(HANDLE h, const D3DDDIARG_SETRENDERTARGET *args)
{
   if (!h || !args || args->RenderTargetIndex >= max_render_targets) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   auto *res = dev->surfaces;
   while (res && res != args->hRenderTarget) res = res->next;
   const UINT sub = args->SubResourceIndex;
   if ((res && (sub >= res->subresources() || !res->target || res->subLocked(sub))) ||
       (args->hRenderTarget && !res) || (!res && sub)) return E_INVALIDARG;
   const UINT index = args->RenderTargetIndex;
   if (index && dev->targets[index] == res && dev->targetSubresources[index] == sub) return S_OK;
   for (UINT i = 0; res && i < max_render_targets; ++i)
      if (i != index && dev->targets[i] == res && dev->targetSubresources[i] == sub) return D3DERR_INVALIDCALL;
   if (res) {
      const HRESULT hr = texture_target_view(res, sub);
      if (FAILED(hr)) return hr;
   }
   auto targets = dev->targets;
   targets[index] = res;
   auto subs = dev->targetSubresources; subs[index] = sub;
   if (SUCCEEDED(bind_color_targets(dev, targets, subs))) {
      dev->targets = targets; dev->targetSubresources = subs;
      draw_target_changed(dev, index);
   }
   return dev->error;
}

HRESULT color_clear(Surface *surface, UINT sub, D3DCOLOR argb, UINT count, const RECT *rects)
{
   if (!surface || !surface->target || surface->subLocked(sub) || (count && !rects)) return E_INVALIDARG;
   LegacyDevice *dev = surface->owner;
   FLOAT color[] = {FLOAT((argb >> 16) & 255) / 255, FLOAT((argb >> 8) & 255) / 255,
                    FLOAT(argb & 255) / 255, FLOAT(argb >> 24) / 255};
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   const HRESULT viewHr = texture_target_view(surface, sub);
   if (FAILED(viewHr)) return viewHr;
   const auto view = surface->rtv(sub);
   if (!count) {
      dev->graphics.pfnClearRenderTargetView(dev->handle(), view, color);
   } else {
      for (UINT i = 0; i < count; ++i) {
         D3D10_DDI_RECT rect = {rects[i].left, rects[i].top, rects[i].right, rects[i].bottom};
         ClearView11(dev->handle(), D3D10DDI_HT_RENDERTARGETVIEW, view.pDrvPrivate, color, &rect, 1);
         if (FAILED(dev->error)) break;
      }
   }
   surface->shadowCurrent = false;
   return dev->error;
}

HRESULT APIENTRY clear(HANDLE h, const D3DDDIARG_CLEAR *args, UINT count, const RECT *rects)
{
   if (!h || !args || (count && !rects)) return E_INVALIDARG;
   constexpr DWORD computeRects = 0x00000008;
   constexpr UINT planes = D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL;
   if (!(args->Flags & planes) || (args->Flags & ~(planes | computeRects))) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   Surface *depth = dev->depthTarget;
   if ((args->Flags & D3DCLEAR_TARGET) && (!dev->targets[0] || dev->targets[0]->subLocked(dev->targetSubresources[0]))) return E_INVALIDARG;
   if (args->Flags & D3DCLEAR_TARGET)
      for (UINT i = 0; i < max_render_targets; ++i)
         if (dev->targets[i] && dev->targets[i]->subLocked(dev->targetSubresources[i])) return E_INVALIDARG;
   if ((args->Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) && (!depth || depth->locked)) return D3DERR_INVALIDCALL;
   if ((args->Flags & D3DCLEAR_STENCIL) && !depth->stencil) return D3DERR_INVALIDCALL;
   if ((args->Flags & D3DCLEAR_ZBUFFER) && (!std::isfinite(args->FillDepth) || args->FillDepth < 0 || args->FillDepth > 1))
      return E_INVALIDARG;
   for (UINT i = 0; i < count; ++i)
      if (rects[i].left > rects[i].right || rects[i].top > rects[i].bottom) return E_INVALIDARG;
   const auto apply = [&](UINT n, const RECT *areas) -> HRESULT {
      if (args->Flags & D3DCLEAR_TARGET) {
         for (UINT i = 0; i < max_render_targets; ++i) {
            auto *target = dev->targets[i];
            if (!target) continue;
            const HRESULT hr = color_clear(target, dev->targetSubresources[i], args->FillColor, n, areas);
            if (FAILED(hr)) return hr;
         }
      }
      if (args->Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) {
         const UINT flags = ((args->Flags & D3DCLEAR_ZBUFFER) ? D3D10_DDI_CLEAR_DEPTH : 0) |
                            ((args->Flags & D3DCLEAR_STENCIL) ? D3D10_DDI_CLEAR_STENCIL : 0);
         if (!n) dev->graphics.pfnClearDepthStencilView(dev->handle(), depth->dsv(), flags, args->FillDepth, UINT8(args->FillStencil));
         else clear_depth_stencil_rects(dev->slot.state, reinterpret_cast<View *>(depth->view), flags, args->FillDepth, UINT8(args->FillStencil), areas, n);
         depth->shadowCurrent = false;
      }
      return dev->error;
   };
   // Without COMPUTERECTS the runtime already supplied the final rectangles;
   // a zero rectangle count is an empty clear, not the whole resource.
   if (!(args->Flags & computeRects)) return count ? apply(count, rects) : S_OK;
   const RECT bounds = clear_bounds(dev);
   if (IsRectEmpty(&bounds)) return S_OK;
   if (!count) {
      const RECT depthBounds = depth ? depth->bounds() : RECT{};
      bool allColor = true;
      if (args->Flags & D3DCLEAR_TARGET)
         for (UINT i = 0; i < max_render_targets; ++i) {
            const auto *target = dev->targets[i];
            const RECT area = target ? target->bounds(dev->targetSubresources[i]) : RECT{};
            if (target && !EqualRect(&bounds, &area)) allColor = false;
         }
      const bool allDepth = !(args->Flags & (D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) || EqualRect(&bounds, &depthBounds);
      return allColor && allDepth ? apply(0, nullptr) : apply(1, &bounds);
   }
   for (UINT i = 0; i < count; ++i) {
      RECT clipped;
      if (IntersectRect(&clipped, &bounds, &rects[i])) {
         HRESULT hr = apply(1, &clipped);
         if (FAILED(hr)) return hr;
      }
   }
   return S_OK;
}

HRESULT APIENTRY color_fill(HANDLE h, const D3DDDIARG_COLORFILL *args)
{
   if (!h || !args || !args->hResource) return E_INVALIDARG;
   if (args->Flags.Value) return D3DERR_NOTAVAILABLE;
   auto *dev = static_cast<LegacyDevice *>(h);
   auto *res = dev->surfaces;
   while (res && res != args->hResource) res = res->next;
   if (!res || args->SubResourceIndex >= res->subresources() ||
       !valid_rect(res, args->DstRect, args->SubResourceIndex)) return E_INVALIDARG;
   return color_clear(res, args->SubResourceIndex, args->Color, 1, &args->DstRect);
}

HRESULT external_rows(Surface *res, const RECT &r, bool to_external)
{
   LegacyDevice *dev = res->owner;
   D3D10DDI_MAPPED_SUBRESOURCE map{};
   dev->graphics.pfnResourceMap(dev->handle(), res->resource(), 0,
      to_external ? D3D10_DDI_MAP_READ : D3D10_DDI_MAP_WRITE, 0, &map);
   if (FAILED(dev->error)) return dev->error;
   const size_t width = size_t(r.right - r.left) * res->pixelBytes();
   for (LONG y = r.top; y < r.bottom; ++y) {
      BYTE *external = res->external + size_t(y) * res->externalPitch + size_t(r.left) * res->pixelBytes();
      BYTE *buffer = static_cast<BYTE *>(map.pData) + size_t(y) * map.RowPitch + size_t(r.left) * res->pixelBytes();
      if (to_external) std::memcpy(external, buffer, width);
      else std::memcpy(buffer, external, width);
   }
   dev->graphics.pfnResourceUnmap(dev->handle(), res->resource(), 0);
   return dev->error;
}

HRESULT color_shadow(Surface *res)
{
   if (res->hasShadow) return S_OK;
   auto *dev = res->owner;
   HRESULT hr;
   if (!res->texture) hr = allocate(res, res->staging(), nullptr, true, nullptr);
   else {
      std::array<D3D10DDI_MIPINFO, texture_max_levels> mips{};
      for (UINT i = 0; i < res->levels; ++i) {
         const auto &level = res->texture[i];
         mips[i] = {level.width, level.height, 1, level.width, level.height, 1};
      }
      D3D10DDIARG_CREATERESOURCE desc{};
      desc.ResourceDimension = res->cube ? D3D10DDIRESOURCE_TEXTURECUBE : D3D10DDIRESOURCE_TEXTURE2D;
      desc.Format = res->format; desc.Usage = D3D10_DDI_USAGE_STAGING;
      desc.MapFlags = D3D10_DDI_CPU_ACCESS_READ | D3D10_DDI_CPU_ACCESS_WRITE;
      desc.MipLevels = res->levels; desc.ArraySize = res->cube ? texture_cube_faces : 1;
      desc.SampleDesc.Count = 1; desc.pMipInfoList = mips.data();
      dev->graphics.pfnCreateResource(dev->handle(), &desc, res->staging(), {});
      hr = dev->error;
   }
   if (SUCCEEDED(hr)) res->hasShadow = true;
   return hr;
}

HRESULT read_color(Surface *res, UINT sub, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *map)
{
   if (res->samples > 1) return D3DERR_NOTAVAILABLE;
   auto *dev = res->owner;
   if (!res->system) {
      const HRESULT hr = color_shadow(res);
      if (FAILED(hr)) return hr;
      dev->graphics.pfnResourceCopyRegion(dev->handle(), res->staging(), sub, 0, 0, 0,
                                          res->resource(), sub, nullptr);
      if (FAILED(dev->error)) return dev->error;
   }
   dev->graphics.pfnResourceMap(dev->handle(), res->staging(), sub, D3D10_DDI_MAP_READ, flags, map);
   return dev->error;
}

HRESULT APIENTRY blt(HANDLE h, const D3DDDIARG_BLT *args)
{
   Surface *src = nullptr, *dst = nullptr;
   const auto traced = [&](HRESULT hr) {
      const UINT formats = ((src ? UINT(src->format) : 0) << 16) | (dst ? UINT(dst->format) : 0);
      trace(TGD3D_TRACE_LEGACY9, hr, (UINT64_C(11) << 32) | (args ? args->Flags.Value : 0), formats);
      return hr;
   };
   if (!h || !args) return traced(E_INVALIDARG);
   auto *dev = static_cast<LegacyDevice *>(h);
   for (auto *res = dev->surfaces; res; res = res->next) {
      if (res == args->hSrcResource) src = res;
      if (res == args->hDstResource) dst = res;
   }
   if (!src || !dst) return traced(E_INVALIDARG);
   D3DDDI_BLTFLAGS allowed{}; allowed.Point = 1;
   if (src->samples > 1 && dst->samples == 1) allowed.Linear = 1;
   if (args->Flags.Value & ~allowed.Value) return traced(D3DERR_NOTAVAILABLE);
   const HRESULT hr = copy_color(dst, args->DstSubResourceIndex, args->DstRect,
                                 src, args->SrcSubResourceIndex, args->SrcRect);
   return FAILED(hr) || src->format != dst->format ? traced(hr) : hr;
}

HRESULT APIENTRY lock_surface(HANDLE h, D3DDDIARG_LOCK *args)
{
   if (!h || !args || !args->hResource) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   auto *res = dev->surfaces;
   while (res && res != args->hResource) res = res->next;
   if (!res) return E_INVALIDARG;
   if (res->texture) return lock_texture(res, args);
   if (args->SubResourceIndex) return E_INVALIDARG;
   if (res->owner != dev || res->locked) return E_INVALIDARG;
   if (!res->lockable) return D3DERR_INVALIDCALL;
   if (res->isBuffer()) {
      D3DDDI_LOCKFLAGS allowed{};
      allowed.RangeValid = allowed.ReadOnly = allowed.WriteOnly = allowed.Discard = allowed.NoOverwrite = 1;
      allowed.MightDrawFromLocked = allowed.NotifyOnly = allowed.DoNotWait = 1;
      if ((args->Flags.Value & ~allowed.Value) || (args->Flags.NotifyOnly && !res->external) ||
          (args->Flags.MightDrawFromLocked && !res->mightDrawLocked) ||
          (args->Flags.ReadOnly && (args->Flags.WriteOnly || args->Flags.Discard || args->Flags.NoOverwrite)) ||
          (args->Flags.Discard && args->Flags.NoOverwrite)) return E_INVALIDARG;
      const UINT start = args->Flags.RangeValid ? args->Range.Offset : 0;
      if (start >= res->width || (args->Flags.RangeValid && args->Range.Size > res->width - start))
         return E_INVALIDARG;
      dev->begin();
      if (FAILED(dev->error)) return dev->error;
      args->pSurfData = res->bufferData() + start;
      args->Pitch = args->SlicePitch = res->width;
      res->locked = true;
      res->write = !args->Flags.ReadOnly;
      res->lockedOffset = start;
      res->lockedBytes = args->Flags.RangeValid && args->Range.Size ? args->Range.Size : res->width - start;
      res->allowLockedDraw = args->Flags.MightDrawFromLocked;
      return S_OK;
   }
   D3DDDI_LOCKFLAGS allowed{}; allowed.ReadOnly=allowed.WriteOnly=allowed.Discard=allowed.AreaValid=allowed.DoNotWait=1;
   // Runtime-owned SYSTEMMEM uses notify-only Lock/Unlock. copy_color copies
   // between this CPU memory and mapped staging before returning; GPU commands
   // retain the staging storage, never the borrowed pointer itself.
   allowed.NotifyOnly = res->system && res->external;
   if ((args->Flags.Value & ~allowed.Value) || (args->Flags.ReadOnly && (args->Flags.WriteOnly || args->Flags.Discard)))
      return D3DERR_NOTAVAILABLE;
   const RECT r = args->Flags.AreaValid ? args->Area : res->bounds();
   if (!valid_rect(res,r)) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   D3D10DDI_MAPPED_SUBRESOURCE map{};
   if (res->external) {
      map.pData=res->external; map.RowPitch=res->externalPitch;
   } else {
      if (!res->system && !res->hasShadow) {
         HRESULT hr=allocate(res,res->staging(),nullptr,true,nullptr);
         if (FAILED(hr)) return hr;
         res->hasShadow=true;
      }
      const bool read=!args->Flags.WriteOnly && !args->Flags.Discard;
      if (read && !res->system && (!res->shadowCurrent || res->externallyWritable)) {
         dev->graphics.pfnResourceCopy(dev->handle(),res->staging(),res->resource());
         if (FAILED(dev->error)) return dev->error;
         res->shadowCurrent=true;
      }
      const auto mode=args->Flags.ReadOnly ? D3D10_DDI_MAP_READ : read ? D3D10_DDI_MAP_READWRITE : D3D10_DDI_MAP_WRITE;
      dev->graphics.pfnResourceMap(dev->handle(),res->staging(),0,mode,
                                  args->Flags.DoNotWait ? D3D10_DDI_MAP_FLAG_DONOTWAIT : 0,&map);
      if (FAILED(dev->error)) return dev->error==DXGI_ERROR_WAS_STILL_DRAWING ? D3DERR_WASSTILLDRAWING : dev->error;
   }
   args->pSurfData=static_cast<BYTE *>(map.pData)+size_t(r.top)*map.RowPitch+size_t(r.left)*res->pixelBytes();
   args->Pitch=map.RowPitch; args->SlicePitch=map.DepthPitch;
   res->locked=true; res->write=!args->Flags.ReadOnly; res->lockedArea=r;
   return S_OK;
}

HRESULT APIENTRY unlock_surface(HANDLE h, const D3DDDIARG_UNLOCK *args)
{
   if (!h || !args || !args->hResource) return E_INVALIDARG;
   auto *dev=static_cast<LegacyDevice *>(h);
   auto *res=dev->surfaces;
   while (res && res!=args->hResource) res=res->next;
   if (!res) return E_INVALIDARG;
   if (res->texture) return unlock_texture(res, args);
   if (args->SubResourceIndex) return E_INVALIDARG;
   if (res->owner!=dev || !res->locked) return E_INVALIDARG;
   if (res->isBuffer()) {
      D3DDDI_UNLOCKFLAGS allowed{};
      allowed.NotifyOnly = res->external != nullptr;
      if (args->Flags.Value & ~allowed.Value) return E_INVALIDARG;
      if (res->write) res->bufferUpload.written(res->lockedOffset, res->lockedBytes);
      res->locked = res->allowLockedDraw = false;
      return dev->slot.state->lost;
   }
   D3DDDI_UNLOCKFLAGS allowed{};
   allowed.NotifyOnly = res->system && res->external;
   if (args->Flags.Value & ~allowed.Value) return E_INVALIDARG;
   dev->begin();
   if (!res->external) dev->graphics.pfnResourceUnmap(dev->handle(),res->staging(),0);
   if (SUCCEEDED(dev->error) && !res->system && res->write) {
      const RECT &r=res->lockedArea;
      D3D10_DDI_BOX box={r.left,r.top,0,r.right,r.bottom,1};
      dev->graphics.pfnResourceCopyRegion(dev->handle(),res->resource(),0,r.left,r.top,0,res->staging(),0,&box);
      res->shadowCurrent=false;
   }
   res->locked=false;
   return dev->error;
}

HRESULT APIENTRY buffer_blt(HANDLE h, const D3DDDIARG_BUFFERBLT1 *args)
{
   if (!h || !args || !args->hDstResource || !args->hSrcResource || args->CopyFlags > D3DDDI_COPY_DISCARD)
      return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   auto *src = static_cast<Surface *>(args->hSrcResource);
   auto *dst = static_cast<Surface *>(args->hDstResource);
   if (src->owner != dev || dst->owner != dev || !src->isBuffer() || !dst->isBuffer() ||
       src->locked || dst->locked) return D3DERR_INVALIDCALL;
   const UINT begin = args->SrcRange.Offset, size = args->SrcRange.Size;
   if (begin > src->width || size > src->width - begin ||
       args->Offset > dst->width || size > dst->width - args->Offset) return E_INVALIDARG;
   if (FAILED(dev->slot.state->lost)) return dev->slot.state->lost;
   if (size) {
      std::memmove(dst->bufferData() + args->Offset, src->bufferData() + begin, size);
      dst->bufferUpload.written(args->Offset, size);
   }
   return S_OK;
}

HRESULT APIENTRY flush_device(HANDLE h)
{
   if (!h) return E_INVALIDARG;
   return flush(static_cast<LegacyDevice *>(h)->slot.state,true);
}

HRESULT APIENTRY flush1(HANDLE h, UINT flags)
{
   if (!h || (flags & ~UINT(D3DDDI_TRIM_MEMORY))) return E_INVALIDARG;
   HRESULT hr = flush_device(h);
   if (FAILED(hr) || !(flags & D3DDDI_TRIM_MEMORY)) return hr;
   return trim_memory(static_cast<LegacyDevice *>(h)->slot.state);
}

void APIENTRY check_counter_info(HANDLE, D3DDDIARG_COUNTER_INFO *info)
{
   if (info) *info = {};
}

HRESULT APIENTRY check_counter(HANDLE h, D3DDDIQUERYTYPE, D3DDDI_COUNTER_TYPE *, UINT *,
                               LPSTR, UINT *, LPSTR, UINT *, LPSTR, UINT *)
{
   if (!h) return E_INVALIDARG;
   HRESULT hr = static_cast<LegacyDevice *>(h)->slot.state->lost;
   return FAILED(hr) ? hr : D3DERR_NOTAVAILABLE;
}

HRESULT APIENTRY set_marker_mode(HANDLE h, D3DDDI_MARKERTYPE type, UINT flags)
{
   if (!h || (flags & ~D3DDDI_SETMARKERMODE_CUSTOMDRIVEREVENTS)) return E_INVALIDARG;
   HRESULT hr = static_cast<LegacyDevice *>(h)->slot.state->lost;
   if (FAILED(hr)) return hr;
   // The Switch KMD does not provide GPU history buffers. Its matching UMD
   // marker capability is NONE; profile timestamps cannot be generated.
   return type == D3DDDIMT_NONE && flags == 0 ? S_OK : D3DERR_NOTAVAILABLE;
}

HRESULT APIENTRY set_marker(HANDLE h)
{
   if (!h) return E_INVALIDARG;
   return static_cast<LegacyDevice *>(h)->slot.state->lost;
}

static HRESULT present_rejected(HRESULT hr, UINT flags, UINT sources, UINT interval)
{
   trace(TGD3D_TRACE_LEGACY9, hr, (UINT64_C(5) << 32) | flags, (uint64_t(sources) << 32) | interval);
   return hr;
}

static HRESULT present_single(HANDLE h, const D3DDDIARG_PRESENT *arg, UINT sources)
{
   const auto reject = [&](HRESULT hr) {
      return present_rejected(hr, arg ? arg->Flags.Value : 0, sources, arg ? UINT(arg->FlipInterval) : 0);
   };
   if (!h || !arg || arg->SrcSubResourceIndex || arg->DstSubResourceIndex) return reject(E_INVALIDARG);
   auto *dev = static_cast<LegacyDevice *>(h);
   Device *device = dev->slot.state;
   if (FAILED(device->lost)) return reject(device->lost);
   D3DDDI_PRESENTFLAGS allowed{};
   allowed.Blt = allowed.Flip = allowed.ColorFill = 1;
   if ((arg->Flags.Value & ~allowed.Value) || (arg->Flags.Blt + arg->Flags.Flip + arg->Flags.ColorFill != 1) ||
       (arg->Flags.Flip && UINT(arg->FlipInterval) > D3DDDI_FLIPINTERVAL_FOUR)) return reject(D3DERR_NOTAVAILABLE);
   auto *src = static_cast<Surface *>(arg->hSrcResource);
   auto *dst = static_cast<Surface *>(arg->hDstResource);
   if (bool(src) == bool(arg->Flags.ColorFill) || (src && src == dst)) return reject(E_INVALIDARG);
   if (!dev->present || !device->hContext) return reject(D3DERR_NOTAVAILABLE);
   D3DDDICB_PRESENT cb{};
   auto resolve = [&](Surface *surface, D3DKMT_HANDLE &allocation) -> HRESULT {
      if (!surface) return S_OK;
      if (surface->owner != dev || surface->locked || surface->lockedLevels || surface->isBuffer()) return D3DERR_INVALIDCALL;
      if (surface->system) return D3DERR_NOTAVAILABLE;
      RuntimeResource *owner = R(surface->resource())->storage.runtime;
      // WDDM fullscreen back buffers may be displayable RT textures. Their
      // original runtime allocation, not the independently opened NVK writer,
      // is the handle expected by PresentCb.
      if (surface->texture && (!surface->target || surface->levels != 1 || surface->cube ||
          surface->volume || !runtime_is_displayable(owner))) return D3DERR_INVALIDCALL;
      if (arg->Flags.Flip && !runtime_is_primary(owner) && !runtime_is_displayable(owner)) return D3DERR_NOTAVAILABLE;
      allocation = runtime_allocation(owner);
      return allocation ? S_OK : D3DERR_NOTAVAILABLE;
   };
   HRESULT hr = resolve(src, cb.hSrcAllocation);
   if (SUCCEEDED(hr)) hr = resolve(dst, cb.hDstAllocation);
   if (SUCCEEDED(hr)) hr = device->framePacer.prepare();
   // Flush orders the callback on hContext behind all preceding NVK writes,
   // including clears still pending for this render target.
   if (SUCCEEDED(hr)) hr = flush_present(device);
   if (SUCCEEDED(hr)) {
      cb.hContext = device->hContext;
      hr = dev->present(device->hRTDevice.handle, &cb);
      if (SUCCEEDED(hr) && dst) dst->shadowCurrent = false;
      if (hr == D3DDDIERR_DEVICEREMOVED || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
         device->lost = hr;
      if (SUCCEEDED(hr)) {
         const HRESULT paced = device->framePacer.finish();
         if (FAILED(paced)) hr = paced;
      }
   }
   trace_frame(device, hr);
   if (FAILED(hr)) return reject(hr);
   // Validated success flags leave bit 31 free to distinguish Present1.
   const UINT origin = sources == UINT_MAX ? 0 : 0x80000000u;
   trace(TGD3D_TRACE_LEGACY9, hr, (UINT64_C(5) << 32) | origin | arg->Flags.Value,
         (uint64_t(cb.hSrcAllocation) << 32) | cb.hDstAllocation);
   return hr;
}

HRESULT APIENTRY present(HANDLE h, const D3DDDIARG_PRESENT *arg)
{
   return present_single(h, arg, UINT_MAX);
}

HRESULT APIENTRY present1(HANDLE h, D3DDDIARG_PRESENT1 *arg)
{
   const auto reject = [&](HRESULT hr) {
      return present_rejected(hr, arg ? arg->Flags.Value : 0, arg ? arg->SrcResources : 0,
                              arg ? UINT(arg->FlipInterval) : 0);
   };
   if (!h || !arg || arg->Reserved || (arg->DirtyRects && !arg->pDirtyRects)) return reject(E_INVALIDARG);
   if (arg->SrcResources > 1) return reject(D3DERR_NOTAVAILABLE);
   if ((arg->SrcResources && !arg->phSrcResources) || (!arg->SrcResources && !arg->Flags.ColorFill)) return reject(E_INVALIDARG);
   D3DDDIARG_PRESENT one{};
   if (arg->SrcResources) {
      one.hSrcResource = arg->phSrcResources[0].hResource;
      one.SrcSubResourceIndex = arg->phSrcResources[0].SubResourceIndex;
   }
   const auto *src = static_cast<const Surface *>(one.hSrcResource);
   for (UINT i = 0; i < arg->DirtyRects; ++i) {
      const RECT &r = arg->pDirtyRects[i];
      if (!src || src->owner != h || r.left < 0 || r.top < 0 || r.right < r.left || r.bottom < r.top ||
          UINT(r.right) > src->width || UINT(r.bottom) > src->height) return reject(E_INVALIDARG);
   }
   one.hDstResource = arg->hDstResource;
   one.DstSubResourceIndex = arg->DstSubResourceIndex;
   one.Flags = arg->Flags;
   one.FlipInterval = arg->FlipInterval;
   // The D3D9 runtime retains its dirty rectangles and flip interval. Its
   // WDDM 2.0 present callback takes the resolved allocation handles.
   return present_single(h, &one, arg->SrcResources);
}

HRESULT APIENTRY set_display_mode(HANDLE h, const D3DDDIARG_SETDISPLAYMODE *args)
{
   const uint64_t identity = (UINT64_C(9) << 32) | (args ? args->SubResourceIndex : UINT_MAX);
   const uint64_t resource = args ? reinterpret_cast<uintptr_t>(args->hResource) : 0;
   trace(TGD3D_TRACE_LEGACY9, E_PENDING, identity, resource);
   const auto done = [&](HRESULT hr) {
      trace(TGD3D_TRACE_LEGACY9, hr, identity, resource);
      return hr;
   };
   if (!h || !args || !args->hResource || args->SubResourceIndex) return done(E_INVALIDARG);
   auto *dev = static_cast<LegacyDevice *>(h);
   Device *device = dev->slot.state;
   auto *surface = find_surface(dev, args->hResource);
   if (!surface || surface->owner != dev) return done(E_INVALIDARG);
   if (surface->system || surface->texture || surface->isBuffer() || surface->locked)
      return done(D3DERR_INVALIDCALL);
   RuntimeResource *owner = R(surface->resource())->storage.runtime;
   if (!runtime_is_primary(owner)) return done(D3DERR_NOTAVAILABLE);
   if (FAILED(device->lost)) return done(device->lost);
   if (!runtime_allocation(owner)) return done(D3DDDIERR_DEVICEREMOVED);
   // Like DXGI SetDisplayMode, the synchronous callback is not queued behind
   // a runtime-context GPU wait. Complete real writes before selecting scanout.
   HRESULT hr = flush(device, false);
   if (SUCCEEDED(hr)) hr = wait_sequence(device, device->submitted, TGD3D_WAIT_MODE_CHANGE);
   if (SUCCEEDED(hr)) hr = runtime_set_display_mode(owner, device, 0);
   trace(TGD3D_TRACE_SET_DISPLAY_MODE, hr, runtime_allocation(owner), 0);
   return done(hr);
}

LegacyQuery *find_query(LegacyDevice *dev, HANDLE handle)
{
   const auto found = dev->queries.find(static_cast<LegacyQuery *>(handle));
   return found != dev->queries.end() ? *found : nullptr;
}

HRESULT APIENTRY create_query(HANDLE h, D3DDDIARG_CREATEQUERY *args)
{
   if (!h || !args) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   bool supported = false;
   for (UINT i = 0; i < query_count(*dev->slot.state->caps); ++i)
      supported |= query_types[i] == args->QueryType;
   if (!supported) return D3DERR_NOTAVAILABLE;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   std::unique_ptr<LegacyQuery> query(new (std::nothrow) LegacyQuery{});
   if (!query) return E_OUTOFMEMORY;
   query->type = args->QueryType;
   D3D10DDIARG_CREATEQUERY desc{};
   switch (query->type) {
   case D3DDDIQUERYTYPE_EVENT: desc.Query = D3D10DDI_QUERY_EVENT; break;
   case D3DDDIQUERYTYPE_OCCLUSION: desc.Query = D3D10DDI_QUERY_OCCLUSION; break;
   case D3DDDIQUERYTYPE_TIMESTAMP: desc.Query = D3D10DDI_QUERY_TIMESTAMP; break;
   default: desc.Query = D3D10DDI_QUERY_TIMESTAMPDISJOINT; break;
   }
   dev->graphics.pfnCreateQuery(dev->handle(), &desc, query->handle(), {});
   if (FAILED(dev->error)) return dev->error; // Common failed creation already destroys its private object.
   try { dev->queries.insert(query.get()); }
   catch (const std::bad_alloc &) {
      dev->graphics.pfnDestroyQuery(dev->handle(), query->handle());
      return E_OUTOFMEMORY;
   }
   args->hQuery = query.release();
   return S_OK;
}

HRESULT APIENTRY destroy_query(HANDLE h, HANDLE handle)
{
   if (!h || !handle) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   auto *query = find_query(dev, handle);
   if (!query) return E_INVALIDARG;
   dev->graphics.pfnDestroyQuery(dev->handle(), query->handle());
   dev->queries.erase(query);
   delete query;
   return S_OK; // Destruction remains legal after device loss.
}

HRESULT APIENTRY issue_query(HANDLE h, const D3DDDIARG_ISSUEQUERY *args)
{
   if (!h || !args) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   auto *query = find_query(dev, args->hQuery);
   D3DDDI_ISSUEQUERYFLAGS allowed{}; allowed.Begin = allowed.End = 1;
   if (!query || (args->Flags.Value & ~allowed.Value) || args->Flags.Begin == args->Flags.End) return E_INVALIDARG;
   if (args->Flags.Begin && query->type != D3DDDIQUERYTYPE_OCCLUSION && query->type != D3DDDIQUERYTYPE_TIMESTAMPDISJOINT)
      return D3DERR_INVALIDCALL;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   if (args->Flags.Begin) dev->graphics.pfnQueryBegin(dev->handle(), query->handle());
   else dev->graphics.pfnQueryEnd(dev->handle(), query->handle());
   return dev->error;
}

HRESULT APIENTRY get_query_data(HANDLE h, const D3DDDIARG_GETQUERYDATA *args)
{
   if (!h || !args) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(h);
   auto *query = find_query(dev, args->hQuery);
   if (!query) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   auto *common = query->common();
   if (common->state == QueryState::Active) return D3DERR_INVALIDCALL;
   union { UINT64 wide; BOOL event; D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT clock; } data{};
   const bool clock = query->type == D3DDDIQUERYTYPE_TIMESTAMPDISJOINT || query->type == D3DDDIQUERYTYPE_TIMESTAMPFREQ;
   const UINT bytes = clock ? sizeof(data.clock) : query->type == D3DDDIQUERYTYPE_EVENT ? sizeof(BOOL) : sizeof(UINT64);
   if (common->state != QueryState::Idle) {
      // D3D9's runtime forwards an explicit GETDATA_FLUSH through Flush1.
      // Polling alone must not submit work or wait on the GPU.
      dev->graphics.pfnQueryGetData(dev->handle(), query->handle(), args->pData ? &data : nullptr,
                                    args->pData ? bytes : 0, D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
      if (dev->error == DXGI_DDI_ERR_WASSTILLDRAWING) return S_FALSE;
      if (FAILED(dev->error)) return dev->error;
   } else if (query->type == D3DDDIQUERYTYPE_EVENT) data.event = TRUE;
   if (!args->pData) return S_OK;
   switch (query->type) {
   case D3DDDIQUERYTYPE_EVENT: std::memcpy(args->pData, &data.event, sizeof(BOOL)); break;
   case D3DDDIQUERYTYPE_OCCLUSION: {
      // D3D9 returns the low DWORD of the sample count, including MSAA samples.
      const DWORD count = DWORD(data.wide); std::memcpy(args->pData, &count, sizeof(count)); break;
   }
   case D3DDDIQUERYTYPE_TIMESTAMP: std::memcpy(args->pData, &data.wide, sizeof(UINT64)); break;
   case D3DDDIQUERYTYPE_TIMESTAMPDISJOINT: std::memcpy(args->pData, &data.clock.Disjoint, sizeof(BOOL)); break;
   case D3DDDIQUERYTYPE_TIMESTAMPFREQ: {
      const UINT64 frequency = data.clock.Disjoint ? 0 : data.clock.Frequency;
      std::memcpy(args->pData, &frequency, sizeof(frequency)); break;
   }
   default: return D3DERR_NOTAVAILABLE;
   }
   return S_OK;
}

HRESULT APIENTRY destroy_device(HANDLE h)
{
   if (!h) return E_INVALIDARG;
   auto *dev=static_cast<LegacyDevice *>(h);
   release_device(&dev->slot, [](void *owner) {
      auto *dev = static_cast<LegacyDevice *>(owner);
      while (!dev->queries.empty()) destroy_query(dev, *dev->queries.begin());
      destroy_shader_state(dev);
      destroy_draw_state(dev);
      while (dev->surfaces) destroy_resource(dev, dev->surfaces);
   }, dev);
   delete dev;
   return S_OK;
}
}

HRESULT tgd3d::legacy9::sync_texture_level(Surface *surface, UINT sub, UINT mapFlags)
{
   auto &level = surface->texture[sub];
   if (level.cpuCurrent) return S_OK;
   D3D10DDI_MAPPED_SUBRESOURCE map{};
   HRESULT hr = read_color(surface, sub, mapFlags, &map);
   if (FAILED(hr)) return hr;
   for (UINT y = 0; y < surface->rowCount(level.height); ++y)
      std::memcpy(level.bytes + size_t(y) * level.pitch,
         static_cast<const BYTE *>(map.pData) + size_t(y) * map.RowPitch, surface->rowBytes(level.width));
   auto *dev = surface->owner;
   dev->graphics.pfnResourceUnmap(dev->handle(), surface->staging(), sub);
   if (SUCCEEDED(dev->error)) level.cpuCurrent = true;
   return dev->error;
}

HRESULT tgd3d::legacy9::copy_color(Surface *dst, UINT dstSub, const RECT &b,
                                  Surface *src, UINT srcSub, const RECT &a)
{
   auto *dev = dst->owner;
   if (src->owner != dev || srcSub >= src->subresources() || dstSub >= dst->subresources() ||
       src->subLocked(srcSub) || dst->subLocked(dstSub) ||
       !valid_rect(src, a, srcSub) || !valid_rect(dst, b, dstSub)) return E_INVALIDARG;
   if (src->isBuffer() || dst->isBuffer() || src->depthTarget || dst->depthTarget ||
       src->volume || dst->volume ||
       a.right - a.left != b.right - b.left || a.bottom - a.top != b.bottom - b.top)
      return D3DERR_NOTAVAILABLE;
   const bool convert = !src->sameFormat(*dst);
   if (convert) {
      const bool bgraPair =
         (src->format == DXGI_FORMAT_B8G8R8X8_UNORM && dst->format == DXGI_FORMAT_B8G8R8A8_UNORM) ||
         (src->format == DXGI_FORMAT_B8G8R8A8_UNORM && dst->format == DXGI_FORMAT_B8G8R8X8_UNORM);
      if (!bgraPair || src->system || dst->system || !src->target || !dst->target ||
          src->samples != 1 || dst->samples != 1)
         return D3DERR_NOTAVAILABLE;
   }
   if (!texture_region_valid(a.left, a.top, a.right, a.bottom, src->subWidth(srcSub), src->subHeight(srcSub), src->blockSize()) ||
       !texture_region_valid(b.left, b.top, b.right, b.bottom, dst->subWidth(dstSub), dst->subHeight(dstSub), dst->blockSize()))
      return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   if (src->samples > 1 || dst->samples > 1) {
      const RECT sourceBounds = src->bounds(srcSub), destBounds = dst->bounds(dstSub);
      if (src->system || dst->system || !src->target || !dst->target ||
          !EqualRect(&a, &sourceBounds) || !EqualRect(&b, &destBounds)) return D3DERR_NOTAVAILABLE;
      if (src->samples == dst->samples) {
         // The common multisample copy contract accepts whole subresources.
         dev->graphics.pfnResourceCopyRegion(dev->handle(), dst->resource(), dstSub, 0, 0, 0,
                                             src->resource(), srcSub, nullptr);
      } else if (src->samples > 1 && dst->samples == 1) {
         dev->graphics.pfnResourceResolveSubresource(dev->handle(), dst->resource(), dstSub,
                                                     src->resource(), srcSub, src->format);
      } else return D3DERR_NOTAVAILABLE;
      if (SUCCEEDED(dev->error)) dst->shadowCurrent = false;
      return dev->error;
   }
   if (src->system && dst->system) {
      // The runtime performs SYSTEMMEM -> SYSTEMMEM copies after this callback.
      // Only GPU-backed staging surfaces can have outstanding work to wait for.
      for (auto *res : {src, dst}) if (!res->texture) {
         D3D10DDI_MAPPED_SUBRESOURCE map{};
         dev->graphics.pfnResourceMap(dev->handle(), res->resource(), 0, D3D10_DDI_MAP_READ, 0, &map);
         if (FAILED(dev->error)) return dev->error;
         dev->graphics.pfnResourceUnmap(dev->handle(), res->resource(), 0);
      }
      return dev->error;
   }
   HRESULT hr = prepare_texture_subresource(src, srcSub);
   if (SUCCEEDED(hr)) hr = prepare_texture_subresource(dst, dstSub);
   if (FAILED(hr)) return hr;
   if (src->system && src->texture) {
      const auto &level = src->texture[srcSub];
      D3DDDIARG_UPDATESUBRESOURCEUP up{};
      up.hResource = dst; up.SubResourceIndex = dstSub;
      up.DstBox = {UINT(b.left), UINT(b.top), UINT(b.right), UINT(b.bottom), 0, 1};
      up.Flags.BoxValid = 1; up.RowPitch = level.pitch;
      up.pSysMemUP = level.bytes + size_t(a.top / src->blockSize()) * level.pitch + src->byteColumn(a.left);
      return update_subresource_locked(dev, &up);
   }
   if (src->external && FAILED(external_rows(src, a, false))) return dev->error;
   if (dst->system && dst->texture) {
      D3D10DDI_MAPPED_SUBRESOURCE map{};
      hr = read_color(src, srcSub, 0, &map);
      if (FAILED(hr)) return hr;
      auto &level = dst->texture[dstSub];
      for (UINT y = 0; y < src->rowCount(a.bottom - a.top); ++y)
         std::memcpy(level.bytes + (size_t(b.top / dst->blockSize()) + y) * level.pitch + dst->byteColumn(b.left),
            static_cast<const BYTE *>(map.pData) + (size_t(a.top / src->blockSize()) + y) * map.RowPitch + src->byteColumn(a.left),
            src->rowBytes(a.right - a.left));
      dev->graphics.pfnResourceUnmap(dev->handle(), src->staging(), srcSub);
      return dev->error;
   }
   if (convert) {
      hr = blit_bgra_targets(dev->slot.state, R(dst->resource()), dstSub, b, R(src->resource()), srcSub, a);
      if (hr == DXGI_ERROR_UNSUPPORTED) return D3DERR_NOTAVAILABLE;
      if (hr == DXGI_ERROR_INVALID_CALL) return D3DERR_INVALIDCALL;
      if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) return D3DDDIERR_DEVICEREMOVED;
      if (FAILED(hr)) return hr;
   } else {
      // Common ResourceCopyRegion already handles overlapping image regions.
      const D3D10_DDI_BOX box{a.left, a.top, 0, a.right, a.bottom, 1};
      dev->graphics.pfnResourceCopyRegion(dev->handle(), dst->resource(), dstSub, b.left, b.top, 0, src->resource(), srcSub, &box);
   }
   if (FAILED(dev->error)) return dev->error;
   dst->shadowCurrent = false;
   if (dst->texture && !dst->target) dst->texture[dstSub].cpuCurrent = false;
   if (dst->external) return external_rows(dst, b, true);
   return dev->error;
}

HRESULT APIENTRY tgd3d::legacy9::destroy_resource(HANDLE h, HANDLE resource)
{
   if (!h || !resource) return E_INVALIDARG;
   auto *dev=static_cast<LegacyDevice *>(h);
   auto *res=dev->surfaces;
   while (res && res != resource) res=res->next;
   if (!res) return E_INVALIDARG;
   dev->begin();
   UINT removed = max_render_targets;
   for (UINT i = 0; i < max_render_targets; ++i)
      if (dev->targets[i] == res) { dev->targets[i] = nullptr; dev->targetSubresources[i] = 0; removed = std::min(removed, i); }
   if (removed < max_render_targets) {
      bind_color_targets(dev, dev->targets, dev->targetSubresources);
      draw_target_changed(dev, removed);
   }
   if (dev->depthTarget==res) {
      dev->graphics.pfnSetRenderTargets(dev->handle(),nullptr,0,0,{});
      dev->depthTarget=nullptr;
      draw_depth_changed(dev);
   }
   if (res->target) {
      if (res->texture) {
         for (UINT i = 0; i < res->subresources(); ++i)
            if (res->texture[i].colorView) dev->graphics.pfnDestroyRenderTargetView(dev->handle(), res->rtv(i));
      } else dev->graphics.pfnDestroyRenderTargetView(dev->handle(), res->rtv());
   }
   if (res->depthTarget) dev->graphics.pfnDestroyDepthStencilView(dev->handle(),res->dsv());
   if (res->hasShadow) dev->graphics.pfnDestroyResource(dev->handle(),res->staging());
   for (auto &stream : dev->vertexStreams)
      if (stream == res) stream = nullptr;
   if (dev->indexStream == res) dev->indexStream = nullptr;
   for (UINT i=0; i<dev->sampled.size(); ++i)
      if (dev->sampled[i] == res) dev->bind_texture(i, nullptr);
   if (res->texture && !res->system) {
      if (res->srgbReady) dev->graphics.pfnDestroyShaderResourceView(dev->handle(), {res->srgbView});
      dev->graphics.pfnDestroyShaderResourceView(dev->handle(), {res->view});
   }
   if ((!res->isBuffer() || res->bufferUpload.ready) && !(res->system && res->texture))
      dev->graphics.pfnDestroyResource(dev->handle(),res->resource());
   Surface **prev=&dev->surfaces;
   while (*prev!=res) prev=&(*prev)->next;
   *prev=res->next;
   delete res;
   return dev->error;
}

HRESULT tgd3d::legacy9::prepare_buffer(Surface *buffer)
{
   if (!buffer || !buffer->isBuffer() || buffer->external || buffer->locked ||
       (buffer->indexSize && buffer->indexSize != 2 && buffer->indexSize != 4))
      return D3DERR_INVALIDCALL;
   auto *dev = buffer->owner;
   if (FAILED(dev->error)) return dev->error;
   auto &upload = buffer->bufferUpload;
   if (!upload.ready) {
      D3D10DDI_MIPINFO mip{buffer->width, 1, 1, buffer->width, 1, 1};
      const D3D10_DDIARG_SUBRESOURCE_UP initial{buffer->bufferData(), buffer->width, buffer->width};
      D3D10DDIARG_CREATERESOURCE desc{};
      desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
      desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = buffer->indexSize ? D3D10_DDI_BIND_INDEX_BUFFER : D3D10_DDI_BIND_VERTEX_BUFFER;
      desc.pMipInfoList = &mip;
      desc.pInitialDataUP = &initial;
      desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
      dev->graphics.pfnCreateResource(dev->handle(), &desc, buffer->resource(), {});
      if (FAILED(dev->error)) return dev->error;
      upload.ready = true;
      upload.clean();
   } else if (upload.dirty()) {
      if (upload.end > buffer->width) return E_INVALIDARG;
      const D3D10_DDI_BOX box{LONG(upload.first), 0, 0, LONG(upload.end), 1, 1};
      // The common updater renames an in-flight slice and preserves untouched
      // bytes; no direct overwrite of a recorded draw's vertex snapshot.
      const UINT bytes = upload.end - upload.first;
      dev->graphics.pfnResourceUpdateSubresourceUP(dev->handle(), buffer->resource(), 0, &box,
         buffer->bufferData() + upload.first, bytes, bytes);
      if (FAILED(dev->error)) return dev->error;
      upload.clean();
   }
   return S_OK;
}

void tgd3d::legacy9::install_resource_functions(D3DDDI_DEVICEFUNCS *table)
{
   TGD3D_DEVICE_ENTRY(table, pfnSetDisplayMode, set_display_mode);
   TGD3D_DEVICE_ENTRY(table, pfnPresent1, present1);
   // Keep WDDM 1.3+ replacement entries; legacy counterparts remain null.
   TGD3D_DEVICE_ENTRY(table, pfnCreateResource2, create_resource2);
   TGD3D_DEVICE_ENTRY(table, pfnBufBlt1, buffer_blt);
   TGD3D_DEVICE_ENTRY(table, pfnTexBlt1, texture_blt);
   TGD3D_DEVICE_ENTRY(table, pfnVolBlt1, volume_blt);
   TGD3D_DEVICE_ENTRY(table, pfnOpenResource, open_resource);
   TGD3D_DEVICE_ENTRY(table, pfnQueryResourceResidency, query_residency);
   TGD3D_DEVICE_ENTRY(table, pfnSetPriority, set_priority);
   TGD3D_DEVICE_ENTRY(table, pfnUpdateSubresourceUP, update_subresource);
   TGD3D_DEVICE_ENTRY(table, pfnDestroyResource, destroy_resource);
   TGD3D_DEVICE_ENTRY(table, pfnLock, lock_surface);
   TGD3D_DEVICE_ENTRY(table, pfnUnlock, unlock_surface);
   TGD3D_DEVICE_ENTRY(table, pfnSetRenderTarget, set_target);
   TGD3D_DEVICE_ENTRY(table, pfnBlt, blt);
   TGD3D_DEVICE_ENTRY(table, pfnClear, clear);
   TGD3D_DEVICE_ENTRY(table, pfnColorFill, color_fill);
}

void tgd3d::legacy9::install_query_functions(D3DDDI_DEVICEFUNCS *table)
{
   TGD3D_DEVICE_ENTRY(table, pfnCreateQuery, create_query);
   TGD3D_DEVICE_ENTRY(table, pfnDestroyQuery, destroy_query);
   TGD3D_DEVICE_ENTRY(table, pfnIssueQuery, issue_query);
   TGD3D_DEVICE_ENTRY(table, pfnGetQueryData, get_query_data);
}

Device *tgd3d::ddi_scope_device(HANDLE h)
{
   return h ? static_cast<legacy9::LegacyDevice *>(h)->slot.state : nullptr;
}

HRESULT tgd3d::legacy9_create_device(Adapter *adapter, D3DDDIARG_CREATEDEVICE *args)
{
   if (!adapter || !args || !args->hDevice || !args->pCallbacks || !args->pDeviceFuncs) return E_INVALIDARG;
   if (args->Interface != D3D9_RUNTIME_INTERFACE || args->Version < D3D_UMD_INTERFACE_VERSION_WDDM2_0)
      return D3DERR_NOTAVAILABLE;
   std::unique_ptr<LegacyDevice> legacy(new (std::nothrow) LegacyDevice{});
   if (!legacy) return E_OUTOFMEMORY;
   try { legacy->slot.state=new Device(); } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
   Device *dev=legacy->slot.state;
   dev->adapter=adapter; dev->caps=&adapter->vk.caps; dev->nvk=adapter->vk.nvk;
   dev->hRTDevice={args->hDevice}; dev->hRTCoreLayer={legacy.get()}; dev->um.pfnSetErrorCb=set_error;
   dev->interfaceVersion=args->Interface;
   legacy->present=args->pCallbacks->pfnPresentCb;
   runtime_copy_callbacks(&dev->kt,args->pCallbacks);
   HRESULT hr=initialize_graphics_device(dev,dev->nvk,true);
   if (FAILED(hr)) { release_device(&legacy->slot); return hr; }
   resource_fill_table(&legacy->graphics, CommonDdi::InsideLegacy9);
   state_fill_table(&legacy->graphics, CommonDdi::InsideLegacy9);
   draw_fill_table(&legacy->graphics, CommonDdi::InsideLegacy9);
   shader_fill_table(&legacy->graphics, CommonDdi::InsideLegacy9);
   query_fill_table(&legacy->graphics, CommonDdi::InsideLegacy9);
   auto *table=args->pDeviceFuncs;
   std::memset(table, 0, offsetof(D3DDDI_DEVICEFUNCS, pfnTrimResidencySet) + sizeof(table->pfnTrimResidencySet));
   install_resource_functions(table);
   install_query_functions(table);
   // Present1 is installed with resources; Flush1 replaces its legacy entry.
   // Keep the optional WDDM 1.3 callback group complete when exposing Present1.
   // The companion DXGI Present1 is installed by dxgi_fill_presentation13.
   TGD3D_DEVICE_ENTRY(table, pfnFlush1, flush1);
   TGD3D_DEVICE_ENTRY(table, pfnCheckCounterInfo, check_counter_info);
   TGD3D_DEVICE_ENTRY(table, pfnCheckCounter, check_counter);
   TGD3D_DEVICE_ENTRY(table, pfnSetMarkerMode, set_marker_mode);
   TGD3D_DEVICE_ENTRY(table, pfnSetMarker, set_marker);
   table->pfnDestroyDevice=destroy_device;
   install_draw_functions(table);
   args->hDevice=legacy.release();
   return S_OK;
}
