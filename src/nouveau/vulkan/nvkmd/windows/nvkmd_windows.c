/* SPDX-License-Identifier: MIT */
#include "nvkmd_windows.h"
#include "nvk_instance.h"
#include "nvk_physical_device.h"
#include "util/os_misc.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "vk_log.h"
#include "vk_sync_binary.h"
#include "vk_wsi_win32_memory.h"
#include "allocation_abi.h"

struct nvkmd_windows_pdev {
   struct nvkmd_pdev base;
   struct tg_gpu_adapter_info adapter;
   /* The KMD's ordinary ceiling from its memory trailer at enumeration, or
    * the base reply's legacy 512 MiB when the KMD has no valid trailer. */
   uint64_t memory_ceiling;
   bool memory_trailer;
   int memory_query_failed;
   int budget_group; /* TG_KMT_MEMORY_* or TG_KMT_MEMORY_UNMEASURED */
   int budget_query_failed;
   struct vk_sync_binary_type binary_type;
   const struct vk_sync_type *sync_types[3];
};

struct nvkmd_windows_mem {
   struct nvkmd_mem base;
   struct win_memory_index_entry index_entry;
   struct tg_kmt_allocation allocation;
   struct wsi_win32_memory wsi;
   struct tg_kmt_runtime_alias alias;
   struct nvkmd_windows_mem *next_pending_alias;
   SRWLOCK map_lock;
   uint32_t maps;
   void *cpu;
};

struct nvkmd_windows_va {
   struct nvkmd_va base;
   struct tg_kmt_va va;
   struct wsi_win32_memory wsi;
};

VkResult
nvkmd_windows_status(struct vk_object_base *log, const char *operation,
                     LONG status, VkResult failure)
{
   if (status >= 0)
      return status == TG_KMT_TIMEOUT ? VK_TIMEOUT : VK_SUCCESS;
   /* NTSTATUS_FROM_WIN32 preserves the error from CreateFileMappingW.
    * An unexpected permission or flag failure must not be reported as OOM.
    */
   if (((uint32_t)status & UINT32_C(0xffff0000)) == UINT32_C(0xc0070000)) {
      const DWORD error = (uint32_t)status & UINT32_C(0xffff);
      failure = util_win32_error_is_out_of_memory(error) ?
         VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_UNKNOWN;
      return vk_errorf(log, failure, "%s returned Win32 error %lu (0x%08lx)",
                       operation, (unsigned long)error, (unsigned long)status);
   }
   if (util_ntstatus_is_out_of_memory(status))
      failure = VK_ERROR_OUT_OF_HOST_MEMORY;
   else if (status == TG_KMT_NO_VIDEO_MEMORY)
      failure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   else if (status == TG_KMT_DEVICE_REMOVED)
      failure = VK_ERROR_DEVICE_LOST;
   else if (failure == VK_ERROR_OUT_OF_HOST_MEMORY ||
            failure == VK_ERROR_OUT_OF_DEVICE_MEMORY ||
            failure == VK_ERROR_DEVICE_LOST)
      failure = VK_ERROR_UNKNOWN;
   return vk_errorf(log, failure, "%s returned 0x%08lx", operation,
                    (unsigned long)status);
}

const struct tg_gpu_adapter_info *
nvkmd_windows_adapter(const struct nvkmd_pdev *pdev)
{
   return &container_of(pdev, const struct nvkmd_windows_pdev, base)->adapter;
}

bool
nvkmd_windows_measured_memory(struct nvkmd_pdev *base, struct vk_object_base *log,
                              struct tg_kmt_video_memory *memory)
{
   struct nvkmd_windows_pdev *pdev = container_of(base, struct nvkmd_windows_pdev, base);
   if (pdev->budget_group == TG_KMT_MEMORY_UNMEASURED)
      return false;
   struct tg_kmt_video_memory groups[TG_KMT_MEMORY_GROUPS];
   const LONG status = tg_kmt_query_video_memory(&pdev->adapter, groups);
   if (status < 0) {
      /* Report the original status once; the estimate remains in use. */
      if (!p_atomic_xchg(&pdev->budget_query_failed, 1))
         vk_logw(VK_LOG_OBJS(log), "D3DKMTQueryVideoMemoryInfo returned 0x%08lx; "
                 "memory budget falls back to the estimate", (unsigned long)status);
      return false;
   }
   *memory = groups[pdev->budget_group];
   return true;
}

uint64_t
nvkmd_windows_memory_ceiling(const struct nvkmd_pdev *pdev)
{
   return container_of(pdev, const struct nvkmd_windows_pdev, base)->memory_ceiling;
}

bool
nvkmd_windows_memory_headroom(struct nvkmd_pdev *base, struct vk_object_base *log,
                              uint64_t *headroom)
{
   struct nvkmd_windows_pdev *pdev = container_of(base, struct nvkmd_windows_pdev, base);
   if (!pdev->memory_trailer)
      return false;
   struct tg_gpu_memory_info memory;
   const LONG status = tg_kmt_query_memory(&pdev->adapter, &memory);
   if (status < 0 || !tg_gpu_memory_info_valid(&memory)) {
      if (!p_atomic_xchg(&pdev->memory_query_failed, 1))
         vk_logw(VK_LOG_OBJS(log), "KMD memory query returned 0x%08lx (trailer %s); "
                 "heapBudget is not bounded by the KMD's charge", (unsigned long)status,
                 status < 0 ? "not read" : "invalid");
      return false;
   }
   *headroom = tg_gpu_memory_headroom(&memory);
   return true;
}

static void
win_free_va(struct nvkmd_va *base)
{
   struct nvkmd_windows_va *va = container_of(base, struct nvkmd_windows_va, base);
   if (va->wsi.version) {
      va->wsi.free_gpu(va->wsi.context, va->va.reserved_base, va->va.reserved_size);
      va->wsi.release(va->wsi.context);
   } else {
      tg_kmt_free_va(&nvkmd_windows_dev(base->dev)->kmt, &va->va);
   }
   free(va);
}

static VkResult
win_bind_mem(struct nvkmd_va *base, struct vk_object_base *log, uint64_t va_offset,
             struct nvkmd_mem *mem, uint64_t mem_offset, uint64_t size)
{
   struct nvkmd_windows_va *va = container_of(base, struct nvkmd_windows_va, base);
   struct nvkmd_windows_mem *memory = container_of(mem, struct nvkmd_windows_mem, base);
   const bool read_only = mem->flags & NVKMD_MEM_GPU_READ_ONLY;
   if (memory->wsi.version) {
      if (!size || ((va_offset | mem_offset | size) & (TG_KMT_PAGE_SIZE - 1)) ||
          va_offset > va->va.size || size > va->va.size - va_offset ||
          mem_offset > memory->wsi.size || size > memory->wsi.size - mem_offset ||
          (memory->wsi.read_only && !read_only))
         return vk_error(log, VK_ERROR_UNKNOWN);
      if (va->wsi.version && va->wsi.context != memory->wsi.context)
         return vk_error(log, VK_ERROR_UNKNOWN);
      if (!va->wsi.version) {
         va->wsi = memory->wsi;
         va->wsi.retain(va->wsi.context);
      }
      VkResult result = memory->wsi.map_gpu(memory->wsi.context,
         va->va.address + va_offset, mem_offset, size, base->pte_kind, read_only,
         va->va.reserved_base, va->va.reserved_size);
      return result == VK_SUCCESS ? result :
         vk_errorf(log, result, "runtime allocation GPU mapping failed");
   }
   LONG status = tg_kmt_map(&nvkmd_windows_dev(base->dev)->kmt, &va->va, va_offset,
                            &memory->allocation, mem_offset, size, base->pte_kind, read_only);
   return nvkmd_windows_status(log, "D3DKMTMapGpuVirtualAddress", status,
                               VK_ERROR_OUT_OF_DEVICE_MEMORY);
}

static VkResult
win_unbind_mem(struct nvkmd_va *va, struct vk_object_base *log,
               uint64_t offset, uint64_t size)
{
   (void)va;
   (void)offset;
   (void)size;
   return vk_error(log, VK_ERROR_FEATURE_NOT_PRESENT);
}

static const struct nvkmd_va_ops win_va_ops = {
   .free = win_free_va,
   .bind_mem = win_bind_mem,
   .unbind = win_unbind_mem,
};

static VkResult
win_alloc_va(struct nvkmd_dev *dev, struct vk_object_base *log,
             enum nvkmd_va_flags flags, uint8_t kind, uint64_t size,
             uint64_t alignment, uint64_t fixed, struct nvkmd_va **out)
{
   if (flags & NVKMD_VA_SPARSE)
      return vk_error(log, VK_ERROR_FEATURE_NOT_PRESENT);
   struct nvkmd_windows_va *va = calloc(1, sizeof(*va));
   if (!va)
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   LONG status = tg_kmt_reserve(&nvkmd_windows_dev(dev)->kmt, size,
                               MAX2(alignment, TG_KMT_PAGE_SIZE), fixed, &va->va);
   if (status < 0) {
      free(va);
      return nvkmd_windows_status(log, "D3DKMTReserveGpuVirtualAddress", status,
                                  fixed ? VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS :
                                          VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   va->base = (struct nvkmd_va) {
      .ops = &win_va_ops, .dev = dev, .flags = flags, .pte_kind = kind,
      .addr = va->va.address, .size_B = size,
   };
   *out = &va->base;
   return VK_SUCCESS;
}

static bool
win_release_allocation(struct nvkmd_dev *dev, struct nvkmd_windows_mem *mem)
{
   if (mem->wsi.version) {
      struct nvkmd_windows_dev *win = nvkmd_windows_dev(dev);
      LONG status = tg_kmt_close_runtime_alias(&win->kmt, &mem->alias);
      if (status < 0) {
         /* FreeMemory has no error return. Keep the source-owner reference
          * and failed-close handles until device destruction can retire them.
          * Reuse this allocation; cleanup itself must not allocate memory. */
         nvkmd_windows_status(NULL, "defer runtime write-alias cleanup", status,
                              VK_ERROR_DEVICE_LOST);
         AcquireSRWLockExclusive(&win->alias_cleanup_lock);
         mem->next_pending_alias = win->pending_aliases;
         win->pending_aliases = mem;
         ReleaseSRWLockExclusive(&win->alias_cleanup_lock);
         return false;
      }
      mem->wsi.release(mem->wsi.context);
   } else {
      tg_kmt_free(&nvkmd_windows_dev(dev)->kmt, &mem->allocation);
   }
   return true;
}

/* All three hooks are called by the generic BO registry with mems_mutex held.
 * Do not publish in win_finish_mem or unlink in win_free_mem: those are outside
 * the generic list's publication/removal critical sections.  In particular,
 * failed allocation/reserve/bind paths must never become visible to lookup.
 *
 * Ordinary, Win32-imported and WSI-imported memory all reserve a fresh primary
 * VA in win_finish_mem.  Shared backing and runtime write handles are not VA
 * aliases.  Only mem->va is indexed, matching the old list; additional image
 * VA bindings do not silently become new BO lookup aliases.
 */
static void
win_add_mem_locked(struct nvkmd_dev *dev, struct nvkmd_mem *base)
{
   simple_mtx_assert_locked(&dev->mems_mutex);
   if (!base->va)
      return;
   struct nvkmd_windows_mem *mem = container_of(base, struct nvkmd_windows_mem, base);
   win_memory_index_insert(&nvkmd_windows_dev(dev)->mem_index, &mem->index_entry,
                           base->va->addr, base->va->size_B);
}

static void
win_remove_mem_locked(struct nvkmd_dev *dev, struct nvkmd_mem *base)
{
   simple_mtx_assert_locked(&dev->mems_mutex);
   struct nvkmd_windows_mem *mem = container_of(base, struct nvkmd_windows_mem, base);
   win_memory_index_remove(&nvkmd_windows_dev(dev)->mem_index, &mem->index_entry);
}

static struct nvkmd_mem *
win_lookup_mem_by_va_locked(struct nvkmd_dev *dev, uint64_t address,
                            uint64_t *offset_out)
{
   simple_mtx_assert_locked(&dev->mems_mutex);
   struct win_memory_index_entry *entry =
      win_memory_index_lookup(&nvkmd_windows_dev(dev)->mem_index, address, offset_out);
   /* Borrowed: the generic registry acquires the reference before unlocking. */
   return entry ? &container_of(entry, struct nvkmd_windows_mem, index_entry)->base : NULL;
}

static void
win_free_mem(struct nvkmd_mem *base)
{
   struct nvkmd_windows_mem *mem = container_of(base, struct nvkmd_windows_mem, base);
   /* Also true on a bind failure, which was never published.  Unlink must
    * precede VA release/reuse, including deferred runtime-alias cleanup. */
   assert(mem->index_entry.state == WIN_MEMORY_INDEX_UNLINKED);
   nvkmd_va_free(base->va);
   simple_mtx_destroy(&base->map_mutex);
   if (win_release_allocation(base->dev, mem))
      free(mem);
}

static VkResult
win_map_mem(struct nvkmd_mem *base, struct vk_object_base *log,
            enum nvkmd_mem_map_flags flags, void *fixed, void **cpu)
{
   struct nvkmd_windows_mem *mem = container_of(base, struct nvkmd_windows_mem, base);
   if (fixed || (flags & NVKMD_MEM_MAP_FIXED))
      return vk_error(log, VK_ERROR_MEMORY_MAP_FAILED);

   AcquireSRWLockExclusive(&mem->map_lock);
   if (mem->wsi.version) {
      VkResult result = VK_SUCCESS;
      if (!mem->wsi.map_cpu || !mem->wsi.unmap_cpu) {
         ReleaseSRWLockExclusive(&mem->map_lock);
         return vk_error(log, VK_ERROR_MEMORY_MAP_FAILED);
      }
      if (!mem->maps)
         result = mem->wsi.map_cpu(mem->wsi.context, &mem->cpu);
      if (result == VK_SUCCESS) {
         mem->maps++;
         *cpu = mem->cpu;
      }
      ReleaseSRWLockExclusive(&mem->map_lock);
      return result;
   }
   LONG status = 0;
   if (!mem->maps)
      status = tg_kmt_lock(&nvkmd_windows_dev(base->dev)->kmt, &mem->allocation, &mem->cpu);
   if (status >= 0) {
      mem->maps++;
      *cpu = mem->cpu;
   }
   ReleaseSRWLockExclusive(&mem->map_lock);
   return nvkmd_windows_status(log, "D3DKMTLock2", status, VK_ERROR_MEMORY_MAP_FAILED);
}

static void
win_unmap_mem(struct nvkmd_mem *base, enum nvkmd_mem_map_flags flags, void *cpu)
{
   (void)flags;
   (void)cpu;
   struct nvkmd_windows_mem *mem = container_of(base, struct nvkmd_windows_mem, base);
   AcquireSRWLockExclusive(&mem->map_lock);
   if (--mem->maps == 0) {
      if (mem->wsi.version)
         mem->wsi.unmap_cpu(mem->wsi.context);
      else
         tg_kmt_unlock(&nvkmd_windows_dev(base->dev)->kmt, &mem->allocation);
      mem->cpu = NULL;
   }
   ReleaseSRWLockExclusive(&mem->map_lock);
}

static uint32_t
win_log_mem(struct nvkmd_mem *base)
{
   return container_of(base, struct nvkmd_windows_mem, base)->allocation.handle;
}

static const struct nvkmd_mem_ops win_mem_ops = {
   .free = win_free_mem,
   .map = win_map_mem,
   .unmap = win_unmap_mem,
   .log_handle = win_log_mem,
};

static VkResult
win_finish_mem(struct nvkmd_dev *dev, struct vk_object_base *log,
               struct nvkmd_windows_mem *mem, uint64_t alignment, uint8_t kind,
               enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   struct nvkmd_va *va = NULL;
   const uint64_t size = mem->allocation.size;
   VkResult result = win_alloc_va(dev, log, 0, kind, size, alignment, 0, &va);
   if (result != VK_SUCCESS)
      goto fail_allocation;

   nvkmd_mem_init(dev, &mem->base, &win_mem_ops,
                  flags | ((flags & NVKMD_MEM_CAN_MAP) ? NVKMD_MEM_COHERENT : 0),
                  size, TG_KMT_PAGE_SIZE);
   InitializeSRWLock(&mem->map_lock);
   mem->base.va = va;
   result = win_bind_mem(va, log, 0, &mem->base, 0, size);
   if (result != VK_SUCCESS) {
      win_free_mem(&mem->base);
      return result;
   }
   *out = &mem->base;
   return VK_SUCCESS;

fail_allocation:
   if (win_release_allocation(dev, mem))
      free(mem);
   return result;
}

static VkResult
win_alloc_tiled_mem(struct nvkmd_dev *dev, struct vk_object_base *log, uint64_t size,
                    uint64_t alignment, uint8_t kind, uint16_t tile_mode,
                    enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   (void)tile_mode;
   if (flags & NVKMD_MEM_VRAM)
      return vk_error(log, VK_ERROR_FEATURE_NOT_PRESENT);

   struct nvkmd_windows_mem *mem = calloc(1, sizeof(*mem));
   if (!mem)
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   struct tg_kmt_device *kmt = &nvkmd_windows_dev(dev)->kmt;
   const bool cpu_visible = flags & NVKMD_MEM_CAN_MAP;
   LONG status = flags & NVKMD_MEM_SHARED ?
      tg_kmt_allocate_shared(kmt, size, cpu_visible, &mem->allocation) :
      tg_kmt_allocate(kmt, size, cpu_visible, &mem->allocation);
   if (status < 0) {
      free(mem);
      return nvkmd_windows_status(log, "KMT allocation and residency", status,
                                  VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   return win_finish_mem(dev, log, mem, alignment, kind, flags, out);
}

static VkResult
win_import_mem(struct nvkmd_dev *dev, struct vk_object_base *log, void *handle,
                uint64_t size, uint64_t alignment, uint8_t kind,
                enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   struct nvkmd_windows_mem *mem = calloc(1, sizeof(*mem));
   if (!mem)
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   struct tg_kmt_device *kmt = &nvkmd_windows_dev(dev)->kmt;
   LONG status = tg_kmt_import_memory(kmt, handle, &mem->allocation);
   if (status < 0) {
      free(mem);
      return nvkmd_windows_status(log, "open KMT shared storage", status,
                                  VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }
   if (mem->allocation.size != size || (flags & NVKMD_MEM_VRAM) ||
       ((flags & NVKMD_MEM_CAN_MAP) &&
        !(mem->allocation.flags & TG_GPU_ALLOCATION_CPU_VISIBLE))) {
      tg_kmt_free(kmt, &mem->allocation);
      free(mem);
      return vk_error(log, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   }
   return win_finish_mem(dev, log, mem, alignment, kind, flags, out);
}

static VkResult
win_import_wsi_memory(struct nvkmd_dev *dev, struct vk_object_base *log,
                       const struct wsi_win32_memory *memory,
                       uint64_t size, uint64_t alignment, uint8_t kind,
                       enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   const struct tg_gpu_adapter_info *adapter = nvkmd_windows_adapter(dev->pdev);
   const uint64_t luid = (uint64_t)(uint32_t)adapter->luid_high << 32 | adapter->luid_low;
   struct wsi_win32_memory owner;
   if (!wsi_win32_memory_copy(&owner, memory))
      return vk_error(log, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   memory = &owner;
   const struct wsi_win32_runtime *runtime = &nvkmd_windows_dev(dev)->runtime;
   if ((memory->version == WSI_WIN32_MEMORY_RUNTIME_VERSION &&
        (!runtime->version || memory->runtime_device != runtime->device_cookie)) ||
       (memory->version == WSI_WIN32_MEMORY_DISPLAYABLE_VERSION && runtime->version))
      return vk_error(log, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   if (
       !memory->allocation || memory->adapter_luid != luid ||
       !size || size > memory->size || (memory->size & (TG_KMT_PAGE_SIZE - 1)) ||
       !memory->retain || !memory->release || !memory->map_gpu || !memory->free_gpu ||
       (flags & (NVKMD_MEM_VRAM | NVKMD_MEM_SHARED)) ||
       (memory->read_only && !(flags & NVKMD_MEM_GPU_READ_ONLY)) ||
       ((flags & NVKMD_MEM_CAN_MAP) && (!memory->map_cpu || !memory->unmap_cpu)))
      return vk_error(log, VK_ERROR_INVALID_EXTERNAL_HANDLE);

   struct nvkmd_windows_mem *mem = calloc(1, sizeof(*mem));
   if (!mem)
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   mem->wsi = *memory;
   mem->allocation.handle = memory->allocation;
   mem->allocation.size = memory->size;
   memory->retain(memory->context);
   if (memory->version == WSI_WIN32_MEMORY_DISPLAYABLE_VERSION) {
      LONG status = tg_kmt_open_runtime_alias(&nvkmd_windows_dev(dev)->kmt,
         memory->kernel_resource, memory->size, &mem->alias);
      if (status < 0) {
         if (win_release_allocation(dev, mem))
            free(mem);
         return nvkmd_windows_status(log, "open runtime write alias", status,
                                     VK_ERROR_INVALID_EXTERNAL_HANDLE);
      }
   }
   return win_finish_mem(dev, log, mem, alignment, kind, flags, out);
}

uint32_t
nvkmd_windows_written_allocation(struct nvkmd_mem *base)
{
   const struct nvkmd_windows_mem *mem = container_of(base, struct nvkmd_windows_mem, base);
   return mem->wsi.version == WSI_WIN32_MEMORY_RUNTIME_VERSION ? mem->wsi.allocation : mem->alias.allocation;
}

VkResult
nvkmd_windows_set_runtime(struct nvkmd_dev *base, const struct wsi_win32_runtime *runtime)
{
   struct nvkmd_windows_dev *dev = nvkmd_windows_dev(base);
   if (dev->runtime.version || !runtime || runtime->version != WSI_WIN32_RUNTIME_VERSION ||
       !runtime->context || !runtime->device_cookie || !runtime->create_context ||
       !runtime->destroy_context || !runtime->submit || !runtime->gpu_sync ||
       !runtime->create_fence || !runtime->retain_fence || !runtime->release_fence ||
       !runtime->wait_cpu || !runtime->signal_cpu || !runtime->quiesce ||
       !runtime->submit_payload)
      return VK_ERROR_INITIALIZATION_FAILED;
   dev->runtime = *runtime;
   return VK_SUCCESS;
}

VkResult
nvkmd_windows_export_memory(struct nvkmd_mem *base, struct vk_object_base *log,
                            const VkExportMemoryWin32HandleInfoKHR *info, HANDLE *handle)
{
   struct nvkmd_windows_mem *mem = container_of(base, struct nvkmd_windows_mem, base);
   if (mem->wsi.version)
      return vk_error(log, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   /* Only handles returned to the application may be inherited. */
   SECURITY_ATTRIBUTES security = {.nLength = sizeof(security)};
   if (info && info->pAttributes)
      security.lpSecurityDescriptor = info->pAttributes->lpSecurityDescriptor;
   LONG status = info ?
      tg_kmt_export_memory_win32(&mem->allocation, &security, info->dwAccess, info->name, handle) :
      tg_kmt_export_memory(&mem->allocation, handle);
   return nvkmd_windows_status(log, "share KMT storage", status,
                               VK_ERROR_INVALID_EXTERNAL_HANDLE);
}

static VkResult
win_alloc_mem(struct nvkmd_dev *dev, struct vk_object_base *log, uint64_t size,
              uint64_t alignment, enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   return win_alloc_tiled_mem(dev, log, size, alignment, 0, 0, flags, out);
}

static VkResult
win_get_timestamp(struct nvkmd_dev *dev, uint64_t *timestamp)
{
   (void)dev;
   (void)timestamp;
   return VK_ERROR_FEATURE_NOT_PRESENT;
}

static void
win_destroy_device(struct nvkmd_dev *base)
{
   struct nvkmd_windows_dev *dev = nvkmd_windows_dev(base);
   struct nvkmd_windows_mem **link = &dev->pending_aliases;
   while (*link) {
      struct nvkmd_windows_mem *mem = *link;
      if (tg_kmt_close_runtime_alias(&dev->kmt, &mem->alias) >= 0) {
         *link = mem->next_pending_alias;
         mem->wsi.release(mem->wsi.context);
         free(mem);
      } else {
         link = &mem->next_pending_alias;
      }
   }
   LONG status = tg_kmt_close_device(&dev->kmt);
   if (!dev->kmt.handle) {
      /* Closing the kernel device releases any remaining alias references. */
      while (dev->pending_aliases) {
         struct nvkmd_windows_mem *mem = dev->pending_aliases;
         dev->pending_aliases = mem->next_pending_alias;
         mem->wsi.release(mem->wsi.context);
         free(mem);
      }
   }
   if (dev->kmt.handle || dev->kmt.adapter) {
      /* A failed kernel-device teardown is not proof of GPU retirement.
       * Retain these references for OS process cleanup, rather than freeing
       * an owner while kernel aliases may still exist. */
      nvkmd_windows_status(NULL, "kernel device and runtime aliases remain", status,
                           VK_ERROR_DEVICE_LOST);
      return;
   }
   simple_mtx_destroy(&base->mems_mutex);
   free(dev);
}

static const struct nvkmd_dev_ops win_dev_ops = {
   .destroy = win_destroy_device,
   .get_gpu_timestamp = win_get_timestamp,
   .alloc_mem = win_alloc_mem,
   .alloc_tiled_mem = win_alloc_tiled_mem,
   .import_win32_handle = win_import_mem,
   .import_wsi_win32_memory = win_import_wsi_memory,
   .alloc_va = win_alloc_va,
   .create_ctx = nvkmd_windows_create_ctx,
   .add_mem_locked = win_add_mem_locked,
   .remove_mem_locked = win_remove_mem_locked,
   .lookup_mem_by_va_locked = win_lookup_mem_by_va_locked,
};

static VkResult
win_create_device(struct nvkmd_pdev *pdev, struct vk_object_base *log, struct nvkmd_dev **out)
{
   struct nvkmd_windows_dev *dev = calloc(1, sizeof(*dev));
   if (!dev)
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   InitializeSRWLock(&dev->alias_cleanup_lock);
   /* The device counter is bounded by the same ordinary ceiling as the heap;
    * the KMD's adapter-wide charge remains the authority. */
   struct tg_gpu_adapter_info adapter = *nvkmd_windows_adapter(pdev);
   adapter.memory_budget_bytes = nvkmd_windows_memory_ceiling(pdev);
   LONG status = tg_kmt_open_device(&dev->kmt, &adapter);
   if (status < 0) {
      free(dev);
      return nvkmd_windows_status(log, "open KMT device and paging queue", status,
                                  VK_ERROR_INITIALIZATION_FAILED);
   }
   dev->base = (struct nvkmd_dev) {
      .ops = &win_dev_ops, .pdev = pdev, .va_start = TG_KMT_VA_START, .va_end = TG_KMT_VA_END,
   };
   list_inithead(&dev->base.mems);
   win_memory_index_init(&dev->mem_index);
   simple_mtx_init(&dev->base.mems_mutex, mtx_plain);
   *out = &dev->base;
   return VK_SUCCESS;
}

static void
win_destroy_pdev(struct nvkmd_pdev *pdev)
{
   free(container_of(pdev, struct nvkmd_windows_pdev, base));
}

static const struct nvkmd_pdev_ops win_pdev_ops = {
   .destroy = win_destroy_pdev,
   .create_dev = win_create_device,
};

VkResult nvk_enumerate_windows_physical_devices(struct vk_instance *instance);

VkResult
nvk_enumerate_windows_physical_devices(struct vk_instance *vk)
{
   struct nvk_instance *instance = container_of(vk, struct nvk_instance, vk);
   struct tg_kmt_scan scan;
   LONG status = tg_gpu_kmt_scan_system(&scan);
   if (status < 0)
      return nvkmd_windows_status(&vk->base, "KMT adapter scan", status,
                                  VK_ERROR_INITIALIZATION_FAILED);
   if (!scan.native_ready)
      return VK_SUCCESS;

   struct nvkmd_windows_pdev *pdev = calloc(1, sizeof(*pdev));
   if (!pdev)
      return vk_error(vk, VK_ERROR_OUT_OF_HOST_MEMORY);
   pdev->adapter = scan.first_ready;
   /* An older KMD, a failed query or an inconsistent trailer keeps the
    * legacy ceiling that the scan required in the base reply. */
   struct tg_gpu_memory_info memory;
   pdev->memory_trailer = tg_kmt_query_memory(&pdev->adapter, &memory) >= 0 &&
                          tg_gpu_memory_info_valid(&memory);
   pdev->memory_ceiling = tg_gpu_memory_ceiling(pdev->adapter.memory_budget_bytes,
                                                pdev->memory_trailer ? &memory : NULL);
   pdev->budget_group = tg_gpu_parse_budget_group(os_get_option("NVK_WINDOWS_BUDGET_GROUP"));
   pdev->base.ops = &win_pdev_ops;
   pdev->base.debug_flags = instance->debug_flags;
   pdev->base.bind_align_B = TG_KMT_PAGE_SIZE;
   pdev->base.kmd_info.has_win32_memory = true;
   pdev->base.dev_info = (struct nv_device_info) {
      .type = NV_DEVICE_TYPE_SOC, .device_id = 0x0fe0, .chipset = pdev->adapter.chipset,
      .device_name = "NVIDIA Tegra X1 (GM20B)", .chipset_name = "GM20B",
      .sm = pdev->adapter.sm, .gpc_count = 1, .tpc_count = 2, .mp_per_tpc = 1,
      .max_warps_per_mp = 64, .nc_atom_size_B = 128,
      .cls_eng3d = pdev->adapter.gr_class, .cls_compute = 0xb1c0,
      .cls_copy = 0xb0b5, .cls_eng2d = 0x902d, .cls_m2mf = 0xa140, .cls_gpfifo = 0xb06f,
      .max_smem_per_wg_kB = 48, .sm_smem_sizes_kB = {64}, .sm_smem_size_count = 1,
   };
   pdev->binary_type = vk_sync_binary_get_type(&nvkmd_windows_sync_type);
   pdev->sync_types[0] = &pdev->binary_type.sync;
   pdev->sync_types[1] = &nvkmd_windows_sync_type;
   pdev->base.sync_types = pdev->sync_types;

   struct vk_physical_device *device;
   VkResult result = nvk_create_physical_device_from_nvkmd(instance, &pdev->base, &device);
   if (result == VK_SUCCESS)
      list_addtail(&device->link, &vk->physical_devices.list);
   return result;
}
