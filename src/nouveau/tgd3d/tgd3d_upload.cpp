/* SPDX-License-Identifier: MIT
 *
 * Host-visible buffer storage. D3D buffers and CPU-side texel uploads are
 * slices of a few large Vulkan buffers. A discard map or a full update takes
 * a fresh slice instead of waiting for the GPU or copying on it: draws that
 * were already recorded keep reading the old slice, which returns to its
 * chunk once the queue fence passes its last use.
 */
#include "tgd3d.h"

namespace tgd3d {

enum : VkDeviceSize {
   CHUNK_SIZE = 1024 * 1024,
   DEDICATED_THRESHOLD = CHUNK_SIZE / 4,
   MAX_IDLE_CHUNKS = 16,
   MAX_DEDICATED_IDLE_BYTES = 32 * 1024 * 1024,
   MAX_RESOURCE_IDLE_CHUNKS = 1024,
   MAX_RESOURCE_IDLE_BYTES = 32 * 1024 * 1024,
   MAX_OWNER_IDLE_CHUNKS = 128,
};

// Called only for eligible sizes. Bucket zero holds a 256 KiB buffer.
static unsigned dedicated_bucket(VkDeviceSize size)
{
   VkDeviceSize base = DEDICATED_THRESHOLD;
   unsigned bucket = 0;
   while (size > 2 * base) {
      base *= 2;
      bucket += 4;
   }
   const VkDeviceSize step = base / 4;
   return bucket + unsigned((size - base + step - 1) / step);
}

static bool reusable_resource(Resource *res)
{
   return res->kind == ResKind::Buffer && res->usage == D3D10_DDI_USAGE_DYNAMIC &&
          !res->misc && !res->opened && !res->primary;
}

static bool resource_reuse_enabled(Device *dev)
{
   if (dev->resourceSliceReusePolicy < 0) {
      wchar_t value[4] = {};
      const DWORD length = GetEnvironmentVariableW(L"TGD3D_RESOURCE_SLICE_REUSE", value, ARRAYSIZE(value));
      dev->resourceSliceReusePolicy = !length || (length == 1 && value[0] == L'1');
   }
   return dev->resourceSliceReusePolicy != 0;
}

static void cache_remove(Device *dev, Chunk *chunk)
{
   if (!chunk->cached) return;
   Resource *owner = chunk->reuseOwner;
   Chunk **link = &owner->idleSlices;
   while (*link != chunk) link = &(*link)->reuseNext;
   *link = chunk->reuseNext;
   --owner->idleSliceCount;
   --dev->idleResourceSliceCount;
   dev->idleResourceSliceBytes -= chunk->reuseCharge;
   chunk->cached = false;
   chunk->reuseNext = nullptr;
}

static bool reserve_deferred_slice(Device *dev)
{
   const size_t needed = dev->liveSlices + 1;
   while (dev->deferredSlices.size() + dev->freeDeferredSlices.size() < needed) {
      try {
         dev->freeDeferredSlices.emplace_back();
      } catch (const std::bad_alloc &) {
         return false;
      }
   }
   return true;
}

static HRESULT chunk_create(Device *dev, VkDeviceSize size, bool dedicated, Chunk **out,
                             D3D10DDI_HRTRESOURCE resource = {})
{
   *out = nullptr;
   Chunk *chunk = new (std::nothrow) Chunk();
   if (!chunk)
      return E_OUTOFMEMORY;
   try {
      dev->chunks.reserve(dev->chunks.size() + 1);
   } catch (const std::bad_alloc &) {
      delete chunk;
      return E_OUTOFMEMORY;
   }
   VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
   info.size = size;
   info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
   if (dev->caps && dev->caps->transformFeedback)
      info.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT | VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT;
   info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
   HRESULT hr = resource_result(dev->vk.CreateBuffer(dev->vkdev, &info, nullptr, &chunk->buffer));
   if (FAILED(hr)) {
      delete chunk;
      return hr;
   }
   VkMemoryRequirements req;
   dev->vk.GetBufferMemoryRequirements(dev->vkdev, chunk->buffer, &req);
   VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   alloc.allocationSize = req.size;
   alloc.memoryTypeIndex = dev->adapter->vk.findMemoryType(
      req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   void *cpu = nullptr;
   if (resource.handle) {
      hr = runtime_private_create(dev, resource, req.size, &chunk->runtime);
      if (SUCCEEDED(hr)) hr = runtime_bind_buffer(dev, chunk->runtime, chunk->buffer, &chunk->memory);
   } else {
      hr = alloc.memoryTypeIndex == UINT32_MAX ? DXGI_ERROR_UNSUPPORTED :
         resource_result(dev->vk.AllocateMemory(dev->vkdev, &alloc, nullptr, &chunk->memory));
      if (SUCCEEDED(hr))
         hr = resource_result(dev->vk.BindBufferMemory(dev->vkdev, chunk->buffer, chunk->memory, 0));
   }
   if (SUCCEEDED(hr))
      hr = resource_result(dev->vk.MapMemory(dev->vkdev, chunk->memory, 0, VK_WHOLE_SIZE, 0, &cpu));
   if (FAILED(hr)) {
      dev->vk.DestroyBuffer(dev->vkdev, chunk->buffer, nullptr);
      if (chunk->memory)
         dev->vk.FreeMemory(dev->vkdev, chunk->memory, nullptr);
      if (chunk->runtime) runtime_destroy(chunk->runtime);
      delete chunk;
      return hr;
   }
   chunk->cpu = static_cast<uint8_t *>(cpu);
   chunk->size = size;
   chunk->dedicated = dedicated;
   /* Bound retained memory by the actual backing requirement at page granularity. */
   chunk->reuseCharge = req.size <= MAX_RESOURCE_IDLE_BYTES ?
      (req.size + 4095) & ~VkDeviceSize(4095) : MAX_RESOURCE_IDLE_BYTES + 1;
   dev->chunks.push_back(chunk);
   *out = chunk;
   if (trace_timing_enabled()) ++dev->frame.chunkCreate;
   return S_OK;
}

static void chunk_destroy(Device *dev, Chunk *chunk)
{
   cache_remove(dev, chunk);
   /* Only teardown destroys a chunk that still holds unqueued releases. */
   if (chunk->unqueuedDeferred && dev->unqueuedDeferredChunks)
      --dev->unqueuedDeferredChunks;
   for (size_t i = 0; i < dev->chunks.size(); i++) {
      if (dev->chunks[i] == chunk) {
         dev->chunks.erase(dev->chunks.begin() + i);
         break;
      }
   }
   if (dev->currentChunk == chunk)
      dev->currentChunk = nullptr;
   if (dev->currentStaticChunk == chunk)
      dev->currentStaticChunk = nullptr;
   dev->vk.DestroyBuffer(dev->vkdev, chunk->buffer, nullptr);
   dev->vk.FreeMemory(dev->vkdev, chunk->memory, nullptr);
   if (chunk->runtime) {
      HRESULT hr = runtime_destroy(chunk->runtime);
      if (FAILED(hr)) TG_ERROR(dev, hr);
   }
   delete chunk;
}

static HRESULT allocate_slice(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *out, Chunk *&current);

HRESULT resource_slice_alloc(Resource *res, Slice *out)
{
   Device *dev = res->dev;
   if (!runtime_private_allocations(dev)) {
      const bool stable = !res->slice && res->kind == ResKind::Buffer &&
         (res->usage == D3D10_DDI_USAGE_DEFAULT || res->usage == D3D10_DDI_USAGE_IMMUTABLE);
      return allocate_slice(dev, res->size, 256, out, stable ? dev->currentStaticChunk : dev->currentChunk);
   }
   *out = {};
   if (FAILED(dev->lost)) return dev->lost;
   if (!res->hRT.handle || !res->size || res->size > TG_GPU_MEMORY_BUDGET_BYTES)
      return E_INVALIDARG;
   if (!reserve_deferred_slice(dev)) return E_OUTOFMEMORY;
   const bool eligible = reusable_resource(res);
   const bool reuse = eligible && resource_reuse_enabled(dev);
   if (reuse && res->idleSlices) {
      Chunk *chunk = res->idleSlices;
      cache_remove(dev, chunk);
      Slice fresh = {chunk, 0, res->size};
      HRESULT hr = slice_map(dev, fresh);
      if (FAILED(hr)) {
         chunk_destroy(dev, chunk);
         return hr;
      }
      chunk->live = 1;
      ++dev->liveSlices;
      chunk->used = res->size;
      ++dev->resourceSliceReuses;
      if (trace_timing_enabled()) ++dev->frame.sliceReuse;
      *out = fresh;
      return S_OK;
   }
   /* An offered application buffer must not discard unrelated slices of an
    * upload pool. Driver-internal uploads retain the existing pooled path. */
   Chunk *chunk = nullptr;
   HRESULT hr = chunk_create(dev, (res->size + 4095) & ~VkDeviceSize(4095), true, &chunk, res->hRT);
   if (FAILED(hr)) return hr;
   if (eligible) ++dev->resourceSliceAllocations;
   if (trace_timing_enabled()) ++dev->frame.sliceAlloc;
   if (reuse && chunk->reuseCharge <= MAX_RESOURCE_IDLE_BYTES) chunk->reuseOwner = res;
   chunk->live = 1;
   ++dev->liveSlices;
   chunk->used = res->size;
   *out = {chunk, 0, res->size};
   return S_OK;
}

HRESULT slice_map(Device *dev, Slice slice)
{
   if (!slice) return E_INVALIDARG;
   if (FAILED(dev->lost)) return dev->lost;
   if (runtime_is_offered(slice.chunk->runtime)) return DXGI_ERROR_INVALID_CALL;
   if (slice.chunk->cpu) return S_OK;
   void *cpu = nullptr;
   HRESULT hr = resource_result(dev->vk.MapMemory(dev->vkdev, slice.chunk->memory,
                                                  0, VK_WHOLE_SIZE, 0, &cpu));
   if (SUCCEEDED(hr) && !cpu) {
      dev->vk.UnmapMemory(dev->vkdev, slice.chunk->memory);
      return E_FAIL;
   }
   if (SUCCEEDED(hr)) slice.chunk->cpu = static_cast<uint8_t *>(cpu);
   return hr;
}

void slice_unmap(Device *dev, Slice slice)
{
   if (slice && slice.chunk->cpu && !slice.chunk->videoWrites) {
      dev->vk.UnmapMemory(dev->vkdev, slice.chunk->memory);
      slice.chunk->cpu = nullptr;
   }
}

static HRESULT allocate_slice(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *out, Chunk *&current)
{
   *out = {};
   if (FAILED(dev->lost))
      return dev->lost;
   if (!size)
      size = 1;
   if (alignment < 16)
      alignment = 16;
   if (!reserve_deferred_slice(dev))
      return E_OUTOFMEMORY;
   if (size >= DEDICATED_THRESHOLD) {
      Chunk *chunk = nullptr;
      if (size > UINT64_MAX - 4095) return E_OUTOFMEMORY;
      VkDeviceSize capacity = (size + 4095) & ~VkDeviceSize(4095);
      if (size <= MAX_DEDICATED_IDLE_BYTES) {
         const unsigned bucket = dedicated_bucket(size);
         const VkDeviceSize base = DEDICATED_THRESHOLD << (bucket / 4);
         capacity = base + (bucket % 4) * (base / 4);
         Chunk *&head = dev->idleDedicated[bucket];
         if ((chunk = head)) {
            head = chunk->reuseNext;
            chunk->reuseNext = nullptr;
            dev->idleDedicatedBytes -= chunk->reuseCharge;
            HRESULT hr = slice_map(dev, {chunk, 0, size});
            if (FAILED(hr)) { chunk_destroy(dev, chunk); return hr; }
         }
      }
      if (chunk) {
         if (trace_timing_enabled()) ++dev->frame.sliceReuse;
      } else {
         HRESULT hr = chunk_create(dev, capacity, true, &chunk);
         if (FAILED(hr)) return hr;
         if (trace_timing_enabled()) ++dev->frame.sliceAlloc;
      }
      chunk->live = 1;
      ++dev->liveSlices;
      chunk->used = size;
      out->chunk = chunk;
      out->size = size;
      return S_OK;
   }
   bool recycled = false;
   for (int attempt = 0; attempt < 2; attempt++) {
      Chunk *chunk = current;
      if (chunk) {
         const VkDeviceSize offset = (chunk->used + alignment - 1) & ~(alignment - 1);
         if (offset + size <= chunk->size) {
            chunk->used = offset + size;
            chunk->live++;
            ++dev->liveSlices;
            out->chunk = chunk;
            if (trace_timing_enabled()) {
               if (recycled) ++dev->frame.sliceReuse;
               else ++dev->frame.sliceAlloc;
            }
            out->offset = offset;
            out->size = size;
            return S_OK;
         }
      }
      /* Prefer a chunk every slice of which has been returned. */
      current = nullptr;
      if (Chunk *idle = dev->idleChunks) {
         dev->idleChunks = idle->reuseNext;
         --dev->idleChunkCount;
         idle->reuseNext = nullptr;
         idle->used = 0;
         current = idle;
         recycled = true;
      } else {
         HRESULT hr = chunk_create(dev, CHUNK_SIZE, false, &current);
         if (FAILED(hr))
            return hr;
      }
   }
   return E_OUTOFMEMORY;
}

HRESULT slice_alloc(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *out)
{
   return allocate_slice(dev, size, alignment, out, dev->currentChunk);
}

void slice_release(Device *dev, Slice slice, uint64_t lastUse)
{
   if (!slice)
      return;
   if (lastUse > dev->submitted && SUCCEEDED(dev->lost) &&
       FAILED(runtime_make_resident(dev, slice.chunk->runtime)))
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
   if (lastUse && !sequence_done(dev, lastUse)) {
      if (!dev->freeDeferredSlices.empty()) {
         auto it = dev->freeDeferredSlices.begin();
         *it = {slice, lastUse};
         dev->deferredSlices.splice(dev->deferredSlices.end(), dev->freeDeferredSlices, it);
         return;
      }
      try {
         dev->deferredSlices.push_back({slice, lastUse});
         return;
      } catch (const std::bad_alloc &) {
      }
      /* Keep live ref ownership on the chunk without releasing, caching or
       * advancing any fence on CPU. Mark the device lost; teardown drains
       * dev->chunks only after idle proof. */
      Chunk *chunk = slice.chunk;
      chunk->reuseOwner = nullptr;
      if (!chunk->unqueuedDeferred++)
         ++dev->unqueuedDeferredChunks;
      if (lastUse > chunk->unqueuedSeq)
         chunk->unqueuedSeq = lastUse;
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return;
   }
   Chunk *chunk = slice.chunk;
   if (dev->liveSlices)
      --dev->liveSlices;
   if (--chunk->live)
      return;
   if (chunk->dedicated) {
      Resource *owner = chunk->reuseOwner;
      /* live reaches zero only after the original sequence_done/retire proof.
       * Keep the runtime's allocation and mapping tied to this exact owner. */
      if (owner && SUCCEEDED(dev->lost) && !runtime_is_offered(chunk->runtime) &&
          owner->idleSliceCount < MAX_OWNER_IDLE_CHUNKS &&
          dev->idleResourceSliceCount < MAX_RESOURCE_IDLE_CHUNKS &&
          chunk->reuseCharge <= MAX_RESOURCE_IDLE_BYTES - dev->idleResourceSliceBytes) {
         chunk->cached = true;
         chunk->reuseNext = owner->idleSlices;
         owner->idleSlices = chunk;
         ++owner->idleSliceCount;
         ++dev->idleResourceSliceCount;
         dev->idleResourceSliceBytes += chunk->reuseCharge;
         dev->peakResourceSliceBytes = std::max(dev->peakResourceSliceBytes, dev->idleResourceSliceBytes);
         dev->peakResourceSliceCount = std::max(dev->peakResourceSliceCount, dev->idleResourceSliceCount);
         return;
      }
      if (!chunk->runtime && SUCCEEDED(dev->lost) && chunk->size >= DEDICATED_THRESHOLD &&
          chunk->size <= MAX_DEDICATED_IDLE_BYTES &&
          chunk->reuseCharge <= MAX_DEDICATED_IDLE_BYTES - dev->idleDedicatedBytes) {
         Chunk *&head = dev->idleDedicated[dedicated_bucket(chunk->size)];
         chunk->reuseNext = head;
         head = chunk;
         dev->idleDedicatedBytes += chunk->reuseCharge;
         return;
      }
      chunk_destroy(dev, chunk);
      return;
   }
   if (chunk == dev->currentChunk || chunk == dev->currentStaticChunk) {
      chunk->used = 0;
      return;
   }
   // Only completely free chunks can move between the two bump pools.
   const unsigned active = unsigned(dev->currentChunk != nullptr) + unsigned(dev->currentStaticChunk != nullptr);
   if (dev->idleChunkCount + active < MAX_IDLE_CHUNKS) {
      chunk->reuseNext = dev->idleChunks;
      dev->idleChunks = chunk;
      ++dev->idleChunkCount;
   } else {
      chunk_destroy(dev, chunk);
   }
}

static void clear_idle_lists(Device *dev)
{
   dev->idleChunks = nullptr;
   dev->idleChunkCount = 0;
   for (Chunk *&head : dev->idleDedicated) head = nullptr;
   dev->idleDedicatedBytes = 0;
}

void upload_destroy(Device *dev)
{
   trace(TGD3D_TRACE_RESOURCE_SLICE_CACHE, dev->lost, 1, dev->resourceSliceAllocations);
   trace(TGD3D_TRACE_RESOURCE_SLICE_CACHE, dev->lost, 2, dev->resourceSliceReuses);
   trace(TGD3D_TRACE_RESOURCE_SLICE_CACHE, dev->lost, 3, dev->peakResourceSliceBytes);
   trace(TGD3D_TRACE_RESOURCE_SLICE_CACHE, dev->lost, 4, dev->peakResourceSliceCount);
   clear_idle_lists(dev);
   dev->deferredSlices.clear();
   dev->freeDeferredSlices.clear();
   dev->liveSlices = 0;
   while (!dev->chunks.empty())
      chunk_destroy(dev, dev->chunks.back());
}

void resource_slice_detach(Resource *res)
{
   /* Destruction and residency/priority changes cannot leave cached backing
    * or a late GPU retirement pointing at a dead or changed resource owner. */
   Device *dev = res->dev;
   for (size_t i = 0; i < dev->chunks.size();) {
      Chunk *chunk = dev->chunks[i];
      if (chunk->reuseOwner != res) { ++i; continue; }
      if (chunk->cached) {
         chunk_destroy(dev, chunk);
      } else {
         chunk->reuseOwner = nullptr;
         ++i;
      }
   }
}

void upload_trim(Device *dev)
{
   // Unlink non-runtime free lists before destroying any runtime allocations.
   // The latter may reenter allocation/Trim through a runtime callback.
   auto drain = [dev](Chunk *&head) {
      while (Chunk *chunk = head) {
         head = chunk->reuseNext;
         chunk_destroy(dev, chunk);
      }
   };
   drain(dev->idleChunks);
   dev->idleChunkCount = 0;
   for (Chunk *&head : dev->idleDedicated) drain(head);
   dev->idleDedicatedBytes = 0;
   if (dev->currentChunk && !dev->currentChunk->live) chunk_destroy(dev, dev->currentChunk);
   if (dev->currentStaticChunk && !dev->currentStaticChunk->live) chunk_destroy(dev, dev->currentStaticChunk);
   for (size_t i = 0; i < dev->chunks.size();) {
      Chunk *chunk = dev->chunks[i];
      if (chunk->cached) chunk_destroy(dev, chunk);
      else ++i;
   }
}

}
