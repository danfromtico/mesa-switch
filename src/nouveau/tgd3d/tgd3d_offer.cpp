/* SPDX-License-Identifier: MIT
 * DXGI resource offer/reclaim. Kernel allocations, GPU completion and paging
 * residency have distinct ownership; none of them is inferred from S_OK alone.
 */
#include "tgd3d.h"
#include <memory>

namespace tgd3d {

static HRESULT residency_result(Device *dev, HRESULT hr)
{
   if (hr == D3DDDIERR_DEVICEREMOVED || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
      dev->lost = hr;
   return hr;
}

static HRESULT residency_error(Device *dev, UINT phase, UINT count, HRESULT hr)
{
   if (FAILED(hr))
      trace(TGD3D_TRACE_RESIDENCY_ERROR, hr, (uint64_t(phase) << 32) | count,
            reinterpret_cast<uintptr_t>(dev));
   return hr;
}

static HRESULT owner_error(const Resource *res, UINT index, UINT reason, HRESULT hr, bool readable = true)
{
   trace(TGD3D_TRACE_RESIDENCY_OWNER, hr, (uint64_t(reason) << 32) | index,
         reinterpret_cast<uintptr_t>(res));
   // An invalid or foreign owner must never be dereferenced for diagnostics.
   if (readable) {
      const auto *owner = resource_runtime(res);
      bool mapped = false;
      for (const auto &map : res->maps) mapped |= map.mapped;
      const UINT state = (owner ? 1u : 0u) | (runtime_is_offered(owner) ? 2u : 0u) |
         (res->bufferMapped ? 4u : 0u) | (mapped ? 8u : 0u) |
         ((res->slice && res->slice.chunk->videoWrites) ? 16u : 0u) |
         (res->primary ? 32u : 0u) | (runtime_is_displayable(owner) ? 64u : 0u);
      trace(TGD3D_TRACE_RESIDENCY_FLAGS, hr, (uint64_t(res->misc) << 32) | res->usage,
            (uint64_t(res->bind) << 32) | state);
   }
   return hr;
}

static HRESULT owners(Device *dev, const DXGI_DDI_HRESOURCE *resources, UINT count,
                       bool offered, RuntimeResource **out)
{
   if (count && !resources) return E_INVALIDARG;
   for (UINT i = 0; i < count; ++i) {
      const auto *res = reinterpret_cast<const Resource *>(resources[i]);
      if (!res || res->dev != dev)
         return owner_error(res, i, 1, E_INVALIDARG, false);
      if (res->usage == D3D10_DDI_USAGE_IMMUTABLE)
         return owner_error(res, i, 2, E_INVALIDARG);
      if (res->bufferMapped || (res->slice && res->slice.chunk->videoWrites))
         return owner_error(res, i, 3, E_INVALIDARG);
      for (const auto &map : res->maps)
         if (map.mapped) return owner_error(res, i, 4, E_INVALIDARG);
      /* The runtime validates the API's keyed-mutex requirement. That API
       * flag is reserved in D3D10_DDI_RESOURCE_MISC_FLAG: SHARED alone does
       * not imply missing synchronization. Offer the actual runtime-owned
       * allocation below; retain the scanout restriction. */
      if (res->misc & D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE)
         return owner_error(res, i, 5, E_INVALIDARG);
      out[i] = resource_runtime(res);
      if (!out[i]) return owner_error(res, i, 6, DXGI_ERROR_UNSUPPORTED);
      if (runtime_is_offered(out[i]) != offered) return owner_error(res, i, 7, E_INVALIDARG);
   }
   return S_OK;
}

static HRESULT APIENTRY OfferResources(DXGI_DDI_ARG_OFFERRESOURCES *args)
{
   if (!args || !args->hDevice) return E_INVALIDARG;
   if (args->Priority < D3DDDI_OFFER_PRIORITY_LOW || args->Priority > D3DDDI_OFFER_PRIORITY_HIGH) {
      trace(TGD3D_TRACE_RESIDENCY_ERROR, E_INVALIDARG, (UINT64_C(1) << 32) | args->Resources, args->Priority);
      return E_INVALIDARG;
   }
   auto *dev = DD(args->hDevice);
   if (FAILED(dev->lost)) return residency_error(dev, 2, args->Resources, dev->lost);
   if (!args->Resources) return S_OK;
   if (!dev->nvk || !dev->kt.pfnOfferAllocationsCb)
      return residency_error(dev, 3, args->Resources, DXGI_ERROR_UNSUPPORTED);
   std::unique_ptr<RuntimeResource *[]> list(new (std::nothrow) RuntimeResource *[args->Resources]);
   if (!list) return residency_error(dev, 4, args->Resources, E_OUTOFMEMORY);
   HRESULT hr = owners(dev, args->pResources, args->Resources, false, list.get());
   if (FAILED(hr)) return residency_error(dev, 5, args->Resources, hr);
   hr = flush(dev, true); // real NVK submission -> runtime GPU wait; no CPU render-fence completion
   if (FAILED(hr) || FAILED(dev->lost))
      return residency_error(dev, 6, args->Resources, FAILED(hr) ? hr : dev->lost);
   for (UINT i = 0; i < args->Resources; ++i) {
      auto *res = reinterpret_cast<Resource *>(args->pResources[i]);
      resource_slice_detach(res);
      if (FAILED(dev->lost)) return residency_error(dev, 7, args->Resources, dev->lost);
      if (res->slice) slice_unmap(dev, res->slice);
   }
   hr = runtime_offer(dev, list.get(), args->Resources, args->Priority);
   if (SUCCEEDED(hr))
      for (UINT i = 0; i < args->Resources; ++i)
         resource_unbind(dev, reinterpret_cast<Resource *>(args->pResources[i]));
   /* On failure the resource remains usable. Its next CPU access remaps via
    * slice_map; no stale mapping survives a dropped Lock2 mapping. */
   return residency_error(dev, 8, args->Resources, residency_result(dev, hr));
}

static HRESULT APIENTRY ReclaimResources(DXGI_DDI_ARG_RECLAIMRESOURCES *args)
{
   if (!args || !args->hDevice) return E_INVALIDARG;
   auto *dev = DD(args->hDevice);
   if (FAILED(dev->lost)) return residency_error(dev, 0x102, args->Resources, dev->lost);
   if (!args->Resources) return S_OK;
   if (!dev->nvk) return residency_error(dev, 0x103, args->Resources, DXGI_ERROR_UNSUPPORTED);
   std::unique_ptr<RuntimeResource *[]> list(new (std::nothrow) RuntimeResource *[args->Resources]);
   if (!list) return residency_error(dev, 0x104, args->Resources, E_OUTOFMEMORY);
   HRESULT hr = owners(dev, args->pResources, args->Resources, true, list.get());
   if (FAILED(hr)) return residency_error(dev, 0x105, args->Resources, hr);
   hr = runtime_reclaim(dev, list.get(), args->Resources, args->pDiscarded);
   /* Successful reclaim proves the paging fence, not render-fence completion.
    * Buffers/staging surfaces reacquire their CPU mapping only on CPU access. */
   return residency_error(dev, 0x108, args->Resources, residency_result(dev, hr));
}

void dxgi_fill_residency13(DXGI1_3_DDI_BASE_FUNCTIONS *table)
{
   TGD3D_DEVICE_ENTRY(table, pfnOfferResources, OfferResources);
   TGD3D_DEVICE_ENTRY(table, pfnReclaimResources, ReclaimResources);
}

void dxgi_fill_residency12(DXGI1_2_DDI_BASE_FUNCTIONS *table)
{
   TGD3D_DEVICE_ENTRY(table, pfnOfferResources, OfferResources);
   TGD3D_DEVICE_ENTRY(table, pfnReclaimResources, ReclaimResources);
}

uint64_t resource_last_use(const Resource *res)
{
   return res->kind == ResKind::Image ? res->storage.lastUse :
      std::max(res->sliceLastUse, res->sliceLastWrite);
}

template<bool count>
static HRESULT prepare_residency(Device *dev, ResidencyScan *scan)
{
   for (Resource *res = dev->resources; res; res = res->next) {
      if constexpr (count) ++scan->scanned;
      if (resource_last_use(res) <= dev->submitted) continue;
      uint64_t enter;
      if constexpr (count) {
         ++scan->used;
         enter = qpc_now();
      }
      HRESULT hr = runtime_make_resident(dev, resource_runtime(res));
      if constexpr (count) scan->makeResidentTicks += qpc_now() - enter;
      if (FAILED(hr)) return hr;
   }
   return S_OK;
}

HRESULT prepare_resource_residency(Device *dev, ResidencyScan *scan)
{
   if (!scan)
      return prepare_residency<false>(dev, nullptr);
   *scan = {};
   return prepare_residency<true>(dev, scan);
}

HRESULT trim_memory(Device *dev)
{
   if (FAILED(dev->lost)) return dev->lost;
   /* Drop idle query caches before retirement, keeping each pool's last-use
    * sequence. In-flight pools stay deferred without waiting for the GPU. */
   query_trim(dev);
   retire(dev);
   if (FAILED(dev->lost)) return dev->lost;
   upload_trim(dev);
   /* Stop publishing cached handles before calling an external destructor.
    * A nested callback must never acquire a pool which is being destroyed. */
   std::vector<VkDescriptorPool> pools;
   pools.swap(dev->freePools);
   for (auto pool : pools) dev->vk.DestroyDescriptorPool(dev->vkdev, pool, nullptr);
   std::vector<VkCommandBuffer> commands;
   commands.swap(dev->freeCommands);
   if (!commands.empty()) {
      dev->vk.FreeCommandBuffers(dev->vkdev, dev->cmdPool,
         static_cast<uint32_t>(commands.size()), commands.data());
   }
   return dev->lost;
}

HRESULT trim_residency_for_allocation(Device *dev, RuntimeResource *exclude,
                                     uint64_t requested, uint64_t *released)
{
   *released = 0;
   HRESULT hr = trim_memory(dev);
   if (FAILED(hr)) return hr;
   const uint64_t done = dev->completed();
   if (FAILED(dev->lost)) return dev->lost;
   /* A zero estimate does not mean unlimited budget. Exhaust eligible idle
    * backing before the single CantTrimFurther attempt. No render wait or
    * submission occurs here, including on resource-create/DDI callback paths.
    */
   const bool exhaust = requested == 0;
   for (Resource *res = dev->resources; res; res = res->next) {
      RuntimeResource *owner = resource_runtime(res);
      if (!owner || owner == exclude || res->primary || runtime_is_displayable(owner) ||
          resource_last_use(res) > done) continue;
      bool mapped = res->bufferMapped || (res->slice && res->slice.chunk->videoWrites);
      for (const auto &map : res->maps) mapped |= map.mapped;
      if (mapped) continue;
      uint64_t bytes = 0, remaining = 0;
      hr = runtime_evict(owner, &bytes, &remaining);
      if (FAILED(hr)) return residency_result(dev, hr);
      *released += bytes;
      requested = std::max(requested - std::min(requested, bytes), remaining);
      if (!exhaust && !requested) break;
   }
   return S_OK;
}

HRESULT APIENTRY TrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *args)
{
   if (!args || !args->hDevice || args->TrimFlags.Reserved ||
       (args->TrimFlags.PeriodicTrim && args->TrimFlags.RestartPeriodicTrim)) return E_INVALIDARG;
   auto *dev = DD(args->hDevice);
   if (FAILED(dev->lost)) return dev->lost;
   /* The installed DDI entry also serializes runtime trim notifications;
    * the runtime can skip its own lock for SINGLETHREADED devices. */
   const uint64_t done = dev->completed();
   if (FAILED(dev->lost)) return dev->lost;
   const uint64_t cutoff = dev->periodicTrimSequence;
   if (args->TrimFlags.PeriodicTrim || args->TrimFlags.RestartPeriodicTrim)
      dev->periodicTrimSequence = done;
   HRESULT hr = trim_memory(dev);
   if (FAILED(hr)) return hr;
   uint64_t budget = args->TrimFlags.TrimToBudget ? args->NumBytesToTrim : 0;
   for (Resource *res = dev->resources; res; res = res->next) {
      const uint64_t use = resource_last_use(res);
      bool mapped = res->bufferMapped || (res->slice && res->slice.chunk->videoWrites);
      for (const auto &map : res->maps) mapped |= map.mapped;
      if (mapped || use > done || res->primary || runtime_is_displayable(resource_runtime(res))) continue;
      if (!(args->TrimFlags.PeriodicTrim && use <= cutoff) && !budget) continue;
      uint64_t bytes = 0, remaining = 0;
      hr = runtime_evict(resource_runtime(res), &bytes, &remaining);
      if (FAILED(hr)) return residency_result(dev, hr);
      budget = std::max(budget - std::min(budget, bytes), remaining);
   }
   /* Live/in-flight and scanout backing can exceed a requested trim amount.
    * Preserve it; never pretend that a render fence completed to meet budget. */
   return S_OK;
}

} // namespace tgd3d
