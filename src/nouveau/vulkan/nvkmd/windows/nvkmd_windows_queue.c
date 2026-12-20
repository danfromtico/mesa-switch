/* SPDX-License-Identifier: MIT */
#include "nvkmd_windows.h"
#include "exec_transport.h"
#include "indirect_payload.h"
#include "nvk_device.h"
#include "submit_abi.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "vk_log.h"
#include "vk_sync_binary.h"
#include "vk_semaphore.h"
#include "vk_common_entrypoints.h"
#include "vk_internal_exts.h"
#include "nvk_entrypoints.h"

struct windows_sync {
   struct vk_sync base;
   struct tg_kmt_fence fence;
   HANDLE export_handle;
   bool export_inherit;
   bool d3d12_fence; /* UINT64_MAX is removal only for this external contract. */
   struct wsi_win32_runtime_fence runtime_fence;
};

struct windows_ctx {
   struct nvkmd_ctx base;
   uint32_t context;
   struct tg_kmt_fence idle;
   uint64_t idle_value;
   void *runtime_context;
   struct wsi_win32_runtime_fence runtime_idle;
};

static const struct wsi_win32_runtime *
ctx_runtime(struct nvkmd_dev *dev)
{
   const struct wsi_win32_runtime *runtime = &nvkmd_windows_dev(dev)->runtime;
   return runtime->version ? runtime : NULL;
}

static const struct wsi_win32_runtime *
sync_runtime(struct vk_device *device)
{
   struct nvk_device *nvk = container_of(device, struct nvk_device, vk);
   return ctx_runtime(nvk->nvkmd);
}

static struct tg_kmt_device *
sync_device(struct vk_device *device)
{
   struct nvk_device *nvk = container_of(device, struct nvk_device, vk);
   return &nvkmd_windows_dev(nvk->nvkmd)->kmt;
}

static struct tg_kmt_fence *
sync_fence(struct vk_sync *sync)
{
   assert(sync->type == &nvkmd_windows_sync_type);
   return &container_of(sync, struct windows_sync, base)->fence;
}

static VkResult
win_sync_init(struct vk_device *device, struct vk_sync *sync, uint64_t initial)
{
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   if (runtime) {
      struct windows_sync *win = container_of(sync, struct windows_sync, base);
      VkResult result = runtime->create_fence(runtime->context, initial, &win->runtime_fence);
      if (result == VK_SUCCESS)
         win->fence = (struct tg_kmt_fence){win->runtime_fence.handle, win->runtime_fence.value};
      return result;
   }
   LONG status = sync->flags & VK_SYNC_IS_SHAREABLE ?
      tg_kmt_create_shared_fence(sync_device(device), initial, sync_fence(sync)) :
      tg_kmt_create_fence(sync_device(device), initial, sync_fence(sync));
   return nvkmd_windows_status(&device->base, "create monitored fence", status,
                               VK_ERROR_OUT_OF_DEVICE_MEMORY);
}

static void
win_sync_finish(struct vk_device *device, struct vk_sync *sync)
{
   (void)device;
   struct windows_sync *win = container_of(sync, struct windows_sync, base);
   if (win->export_handle) {
      CloseHandle(win->export_handle);
      win->export_handle = NULL;
   }
   win->d3d12_fence = false;
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   if (win->runtime_fence.token) {
      runtime->release_fence(runtime->context, win->runtime_fence.token);
      win->runtime_fence = (struct wsi_win32_runtime_fence){0};
      win->fence = (struct tg_kmt_fence){0};
   } else {
      tg_kmt_destroy_fence(sync_fence(sync));
   }
}

static VkResult
win_sync_import(struct vk_device *device, struct vk_sync *sync,
                 void *handle, const wchar_t *name)
{
   if (sync_runtime(device))
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   struct tg_kmt_fence imported;
   LONG status = tg_kmt_import_fence(sync_device(device), handle, name, &imported);
   if (status < 0)
      return nvkmd_windows_status(&device->base, "import monitored fence", status,
                                  VK_ERROR_INVALID_EXTERNAL_HANDLE);
   /* A failed import must not discard the existing payload. The new KMT
    * reference survives the application's CloseHandle after import. */
   win_sync_finish(device, sync);
   *sync_fence(sync) = imported;
   return VK_SUCCESS;
}

static VkResult
win_sync_export(struct vk_device *device, struct vk_sync *sync, void **handle)
{
   struct windows_sync *win = container_of(sync, struct windows_sync, base);
   *handle = NULL;
   if (win->export_handle) {
      if (!DuplicateHandle(GetCurrentProcess(), win->export_handle,
                           GetCurrentProcess(), handle, 0, win->export_inherit,
                            DUPLICATE_SAME_ACCESS)) {
         const DWORD error = GetLastError();
         return nvkmd_windows_status(&device->base, "duplicate monitored fence handle",
                                      util_win32_error_to_ntstatus(error), VK_ERROR_UNKNOWN);
      }
      return VK_SUCCESS;
   }
   LONG status = tg_kmt_export_fence_win32(&win->fence, NULL, GENERIC_ALL,
                                           NULL, handle);
   return nvkmd_windows_status(&device->base, "export monitored fence", status,
                               VK_ERROR_OUT_OF_HOST_MEMORY);
}

static VkResult
win_sync_export_params(struct vk_device *device, struct vk_sync *sync,
                        const void *security_attributes, uint32_t access,
                        const wchar_t *name)
{
   struct windows_sync *win = container_of(sync, struct windows_sync, base);
   const SECURITY_ATTRIBUTES *security = security_attributes;
   /* Materialize the named/security-qualified handle during creation. Do not
    * retain caller-owned SECURITY_DESCRIPTOR or UTF-16 pointers. */
   HANDLE handle;
   LONG status = tg_kmt_export_fence_win32(&win->fence, security, access, name, &handle);
   if (status < 0)
      return nvkmd_windows_status(&device->base, "prepare monitored fence export", status,
                                  VK_ERROR_OUT_OF_HOST_MEMORY);
   win->export_handle = handle;
   win->export_inherit = security && security->bInheritHandle;
   return VK_SUCCESS;
}

static VkResult
win_sync_signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   if (runtime) {
      struct windows_sync *win = container_of(sync, struct windows_sync, base);
      return runtime->signal_cpu(runtime->context, win->runtime_fence.token, value);
   }
   LONG status = tg_kmt_signal_cpu(sync_device(device), sync_fence(sync)->handle, value);
   return nvkmd_windows_status(&device->base, "CPU signal monitored fence", status,
                               VK_ERROR_DEVICE_LOST);
}

static VkResult
win_sync_value(struct vk_device *device, struct vk_sync *sync, uint64_t *value)
{
   (void)device;
   *value = p_atomic_read(sync_fence(sync)->value);
   const struct windows_sync *win = container_of(sync, struct windows_sync, base);
   if ((sync_runtime(device) || win->d3d12_fence) && *value == UINT64_MAX)
      return VK_ERROR_DEVICE_LOST;
   return VK_SUCCESS;
}

static VkResult
win_sync_wait(struct vk_device *device, struct vk_sync *sync, uint64_t value,
              enum vk_sync_wait_flags flags, uint64_t deadline)
{
   assert(!(flags & VK_SYNC_WAIT_PENDING));
   struct tg_kmt_fence *fence = sync_fence(sync);
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   const struct windows_sync *win = container_of(sync, struct windows_sync, base);
   const bool removal_sentinel = runtime || win->d3d12_fence;
   /* D3D12 fence imports (including tgd3d's runtime fences) use all ones
    * for device removal. Ordinary Vulkan timelines retain the full uint64
    * value domain; a maximum value alone must not remove those devices. */
   if (removal_sentinel && p_atomic_read(fence->value) == UINT64_MAX)
      return VK_ERROR_DEVICE_LOST;
   if (runtime) {
      DWORD timeout = INFINITE;
      if (deadline != OS_TIMEOUT_INFINITE) {
         uint64_t now = os_time_get_nano();
         uint64_t remaining = deadline > now ? deadline - now : 0;
         timeout = MIN2(remaining / 1000000 + (remaining % 1000000 != 0), INFINITE - 1);
      }
      struct windows_sync *win = container_of(sync, struct windows_sync, base);
      VkResult result = runtime->wait_cpu(runtime->context, win->runtime_fence.token, value, timeout);
      if (result == VK_SUCCESS && p_atomic_read(fence->value) == UINT64_MAX)
         return VK_ERROR_DEVICE_LOST;
      return result;
   }
   for (;;) {
      const uint64_t completed = p_atomic_read(fence->value);
      if (removal_sentinel && completed == UINT64_MAX)
         return VK_ERROR_DEVICE_LOST;
      if (completed >= value)
         return VK_SUCCESS;
      DWORD timeout = INFINITE;
      if (deadline != OS_TIMEOUT_INFINITE) {
         uint64_t now = os_time_get_nano();
         if (now >= deadline)
            return VK_TIMEOUT;
         uint64_t remaining = deadline - now;
         timeout = MIN2(remaining / 1000000 + (remaining % 1000000 != 0),
                        INFINITE - 1);
      }
      LONG status = tg_kmt_wait_fences(sync_device(device), 1, &fence->handle,
                                       &value, false, timeout);
      if (status < 0)
         return nvkmd_windows_status(&device->base, "CPU wait monitored fence", status,
                                     VK_ERROR_DEVICE_LOST);
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_ImportSemaphoreWin32HandleKHR(VkDevice device, const VkImportSemaphoreWin32HandleInfoKHR *info)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   const struct wsi_win32_runtime *runtime = sync_runtime(&dev->vk);
   if (!runtime) {
      VkResult result = vk_common_ImportSemaphoreWin32HandleKHR(device, info);
      if (result == VK_SUCCESS) {
         VK_FROM_HANDLE(vk_semaphore, semaphore, info->semaphore);
         struct vk_sync *sync = vk_semaphore_get_active_sync(semaphore);
         if (sync->type == &nvkmd_windows_sync_type) {
            struct windows_sync *win = container_of(sync, struct windows_sync, base);
            win->d3d12_fence = info->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
         }
      }
      return result;
   }
   const struct wsi_win32_runtime_fence_import *import =
      vk_find_struct_const(info->pNext, WSI_WIN32_RUNTIME_FENCE_IMPORT_MESA);
   VK_FROM_HANDLE(vk_semaphore, semaphore, info->semaphore);
   if (!import || import->version != 1 || import->device_cookie != runtime->device_cookie ||
       !import->fence_token || info->flags || info->name ||
       info->handleType != VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT ||
       !semaphore || semaphore->base.device != &dev->vk ||
       semaphore->type != VK_SEMAPHORE_TYPE_TIMELINE || semaphore->temporary ||
       semaphore->permanent.type != &nvkmd_windows_sync_type)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   struct wsi_win32_runtime_fence fence = {0};
   VkResult result = runtime->retain_fence(runtime->context, import->fence_token, &fence);
   if (result != VK_SUCCESS) return result;
   /* Import the frontend's already-owned reference. Do not reopen it on the
    * unrelated KMT allocator device: GPU waits validate the context device. */
   struct windows_sync *win = container_of(&semaphore->permanent, struct windows_sync, base);
   win_sync_finish(&dev->vk, &win->base);
   win->runtime_fence = fence;
   win->fence = (struct tg_kmt_fence){fence.handle, fence.value};
   return VK_SUCCESS;
}

const struct vk_sync_type nvkmd_windows_sync_type = {
   .size = sizeof(struct windows_sync),
   .features = VK_SYNC_FEATURE_TIMELINE | VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_WAIT_BEFORE_SIGNAL,
   .init = win_sync_init,
   .finish = win_sync_finish,
   .signal = win_sync_signal,
   .get_value = win_sync_value,
   .wait = win_sync_wait,
   .import_win32_handle = win_sync_import,
   .export_win32_handle = win_sync_export,
   .set_win32_export_params = win_sync_export_params,
};

static struct tg_kmt_fence *
queue_fence(struct vk_sync *sync, uint64_t *value)
{
   struct vk_sync_binary *binary = vk_sync_as_binary(sync);
   if (binary) {
      sync = &binary->timeline;
      *value = binary->next_point;
   }
   return sync->type == &nvkmd_windows_sync_type ? sync_fence(sync) : NULL;
}

static VkResult
win_ctx_submit_syncs(struct windows_ctx *ctx, struct vk_object_base *log,
                     bool signal, uint32_t count,
                     const uint32_t *handles, const uint64_t *values)
{
   const struct wsi_win32_runtime *runtime = ctx_runtime(ctx->base.dev);
   if (runtime)
      return runtime->gpu_sync(runtime->context, ctx->runtime_context,
                               signal, count, handles, values);

   LONG status = signal ?
      tg_kmt_signal_gpu(ctx->context, count, handles, values) :
      tg_kmt_wait_gpu(ctx->context, count, handles, values);
   return nvkmd_windows_status(log, signal ? "GPU signal monitored fence" :
                               "GPU wait monitored fence", status,
                               VK_ERROR_DEVICE_LOST);
}

static VkResult
win_ctx_wait(struct nvkmd_ctx *base, struct vk_object_base *log,
             uint32_t count, const struct vk_sync_wait *waits)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   for (uint32_t i = 0; i < count; i++) {
      uint64_t value = waits[i].wait_value;
      if (!queue_fence(waits[i].sync, &value))
         return vk_error(log, VK_ERROR_FEATURE_NOT_PRESENT);
   }
   for (uint32_t offset = 0; offset < count; ) {
      uint32_t handles[WSI_WIN32_RUNTIME_MAX_SYNCS];
      uint64_t values[WSI_WIN32_RUNTIME_MAX_SYNCS];
      const uint32_t batch = MIN2(count - offset, (uint32_t)WSI_WIN32_RUNTIME_MAX_SYNCS);
      for (uint32_t i = 0; i < batch; i++) {
         uint64_t value = waits[offset + i].wait_value;
         struct tg_kmt_fence *fence = queue_fence(waits[offset + i].sync, &value);
         handles[i] = fence->handle;
         values[i] = value;
      }
      VkResult result = win_ctx_submit_syncs(ctx, log, false, batch, handles, values);
      if (result != VK_SUCCESS)
         return result;
      offset += batch;
   }
   return VK_SUCCESS;
}

static VkResult
win_ctx_signal(struct nvkmd_ctx *base, struct vk_object_base *log,
               uint32_t count, const struct vk_sync_signal *signals)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   for (uint32_t i = 0; i < count; i++) {
      uint64_t value = signals[i].signal_value;
      if (!queue_fence(signals[i].sync, &value))
         return vk_error(log, VK_ERROR_FEATURE_NOT_PRESENT);
   }
   for (uint32_t offset = 0; offset < count; ) {
      uint32_t handles[WSI_WIN32_RUNTIME_MAX_SYNCS];
      uint64_t values[WSI_WIN32_RUNTIME_MAX_SYNCS];
      const uint32_t batch = MIN2(count - offset, (uint32_t)WSI_WIN32_RUNTIME_MAX_SYNCS);
      for (uint32_t i = 0; i < batch; i++) {
         uint64_t value = signals[offset + i].signal_value;
         struct tg_kmt_fence *fence = queue_fence(signals[offset + i].sync, &value);
         handles[i] = fence->handle;
         values[i] = value;
      }
      VkResult result = win_ctx_submit_syncs(ctx, log, true, batch, handles, values);
      if (result != VK_SUCCESS)
         return result;
      offset += batch;
   }
   return VK_SUCCESS;
}

static VkResult
copy_exec_cpu_words(struct nvkmd_dev *dev, struct vk_object_base *log,
                    uint64_t addr, uint32_t size_B, void *dst)
{
   uint64_t offset = 0;
   struct nvkmd_mem *mem = nvkmd_dev_lookup_mem_by_va(dev, addr, &offset);
   if (!mem)
      return vk_error(log, VK_ERROR_DEVICE_LOST);

   VkResult result = VK_ERROR_DEVICE_LOST;
   if (win_memory_range_valid(addr, size_B, offset, mem->size_B)) {
      void *cpu = NULL;
      result = nvkmd_mem_map(mem, log, NVKMD_MEM_MAP_RD, NULL, &cpu);
      if (result == VK_SUCCESS) {
         memcpy(dst, (const uint8_t *)cpu + offset, size_B);
         nvkmd_mem_unmap(mem, 0);
      } else {
         result = vk_error(log, result);
      }
   } else {
      result = vk_error(log, VK_ERROR_DEVICE_LOST);
   }
   nvkmd_mem_unref(mem);
   return result;
}

static bool
exec_va_range_live(struct nvkmd_dev *dev, uint64_t addr, uint32_t size_B)
{
   uint64_t offset = 0;
   struct nvkmd_mem *mem = nvkmd_dev_lookup_mem_by_va(dev, addr, &offset);
   if (!mem)
      return false;
   const bool ok = win_memory_range_valid(addr, size_B, offset, mem->size_B);
   nvkmd_mem_unref(mem);
   return ok;
}

struct indirect_payload_context {
   struct nvkmd_dev *dev;
   struct vk_object_base *log;
   VkResult result;
};

static bool
copy_indirect_payload_words(void *data, uint64_t address, uint32_t bytes, void *dst)
{
   struct indirect_payload_context *ctx = data;
   ctx->result = copy_exec_cpu_words(ctx->dev, ctx->log, address, bytes, dst);
   return ctx->result == VK_SUCCESS;
}

static bool
indirect_payload_range_live(void *data, uint64_t address, uint32_t bytes)
{
   struct indirect_payload_context *ctx = data;
   return exec_va_range_live(ctx->dev, address, bytes);
}

static VkResult
win_ctx_exec_indirect(struct nvkmd_ctx *base, struct vk_object_base *log,
                      const struct nvkmd_ctx_exec *execs, uint32_t remaining,
                      uint32_t *consumed)
{
   struct tg_win_exec_slice slices[3];
   const uint32_t count = MIN2(remaining, ARRAY_SIZE(slices));
   for (uint32_t i = 0; i < count; i++) {
      slices[i] = (struct tg_win_exec_slice) {
         .addr = execs[i].addr, .size_B = execs[i].size_B,
         .incomplete = execs[i].incomplete, .no_prefetch = execs[i].no_prefetch,
      };
   }
   enum tg_win_exec_status status = tg_win_exec_check_head(slices, 0, count);
   if (status != TG_WIN_EXEC_INDIRECT)
      return vk_errorf(log, VK_ERROR_FEATURE_NOT_PRESENT, "%s", tg_win_exec_status_str(status));

   struct indirect_payload_context copy_ctx = {.dev = base->dev, .log = log};
   struct tg_win_indirect_payload payload;
   switch (tg_win_indirect_payload_build(slices, count, copy_indirect_payload_words,
                                         indirect_payload_range_live, &copy_ctx, &payload)) {
   case TG_WIN_PAYLOAD_SUCCESS:
      break;
   case TG_WIN_PAYLOAD_NO_MEMORY:
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   case TG_WIN_PAYLOAD_COPY_FAILED:
      return copy_ctx.result;
   case TG_WIN_PAYLOAD_INDIRECT_NOT_LIVE:
      return vk_error(log, VK_ERROR_DEVICE_LOST);
   case TG_WIN_PAYLOAD_INVALID_EXEC:
      return vk_errorf(log, VK_ERROR_FEATURE_NOT_PRESENT, "%s (MME slot %u)",
                       tg_win_exec_status_str(payload.packet.status), payload.packet.mme_slot);
   }

   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   const struct wsi_win32_runtime *runtime = ctx_runtime(base->dev);
   VkResult result;
   if (runtime) {
      /* A runtime-owned context sends the same private payload that
       * D3DKMTSubmitCommand would carry. The KMD captures either one. */
      result = runtime->submit_payload(runtime->context, ctx->runtime_context,
                                       slices[0].addr, payload.data, payload.size_B,
                                       execs[0].written_count,
                                       execs[0].written_allocations);
   } else {
      LONG submit = tg_kmt_submit_payload(ctx->context, slices[0].addr, payload.data,
                                         payload.size_B, execs[0].written_count,
                                         execs[0].written_allocations);
      result = nvkmd_windows_status(log, "D3DKMTSubmitCommand (indirect)", submit,
                                    VK_ERROR_DEVICE_LOST);
   }
   *consumed = payload.packet.consumed;
   free(payload.data);
   return result;
}

#define TG_WIN_EXEC_MAX_WRITTEN 16u

static bool
merge_written_allocations(uint32_t *merged_count, uint32_t *merged,
                          uint32_t add_count, const uint32_t *add_allocs)
{
   if (!add_count)
      return true;
   if (!add_allocs || add_count > TG_WIN_EXEC_MAX_WRITTEN)
      return false;
   for (uint32_t i = 0; i < add_count; i++) {
      if (!add_allocs[i])
         return false;
      for (uint32_t j = 0; j < i; j++)
         if (add_allocs[i] == add_allocs[j])
            return false;
   }
   uint32_t count = *merged_count;
   for (uint32_t i = 0; i < add_count; i++) {
      bool present = false;
      for (uint32_t j = 0; j < count; j++) {
         if (merged[j] == add_allocs[i]) {
            present = true;
            break;
         }
      }
      if (!present) {
         if (count >= TG_WIN_EXEC_MAX_WRITTEN)
            return false;
         merged[count++] = add_allocs[i];
      }
   }
   *merged_count = count;
   return true;
}

static VkResult
submit_linear_words(struct windows_ctx *ctx, struct vk_object_base *log,
                    uint64_t addr, const void *words, uint32_t size_B,
                    uint32_t written_count, const uint32_t *written_allocations)
{
   const struct wsi_win32_runtime *runtime = ctx_runtime(ctx->base.dev);
   if (runtime)
      return runtime->submit(runtime->context, ctx->runtime_context, addr,
                             words, size_B, written_count, written_allocations);

   LONG status = tg_kmt_submit_primaries(ctx->context, addr, words, size_B,
                                         written_count, written_allocations);
   return nvkmd_windows_status(log, "D3DKMTSubmitCommand", status,
                               VK_ERROR_DEVICE_LOST);
}

static bool
exec_is_coalesceable_linear(const struct nvkmd_ctx_exec *exec, uint32_t remaining_B)
{
   return !exec->incomplete && !exec->no_prefetch &&
          exec->addr && !(exec->addr & 3u) &&
          exec->size_B && !(exec->size_B & 3u) &&
          exec->size_B <= remaining_B;
}

static VkResult
win_ctx_exec(struct nvkmd_ctx *base, struct vk_object_base *log,
             uint32_t count, const struct nvkmd_ctx_exec *execs)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   for (uint32_t i = 0; i < count; ) {
      const struct nvkmd_ctx_exec *exec = &execs[i];
      if (exec->incomplete || exec->no_prefetch) {
         uint32_t consumed;
         VkResult result = win_ctx_exec_indirect(base, log, exec, count - i, &consumed);
         if (result != VK_SUCCESS)
            return result;
         i += consumed;
         continue;
      }
      if (!exec->size_B || exec->size_B > TG_GPU_SUBMIT_MAX_BYTES)
         return vk_errorf(log, VK_ERROR_FEATURE_NOT_PRESENT,
                          "Windows NVK requires complete CPU-visible push buffers");

      uint64_t offset0 = 0;
      struct nvkmd_mem *mem0 = nvkmd_dev_lookup_mem_by_va(base->dev, exec->addr, &offset0);
      if (!mem0)
         return vk_error(log, VK_ERROR_DEVICE_LOST);
      if (!win_memory_range_valid(exec->addr, exec->size_B, offset0, mem0->size_B)) {
         nvkmd_mem_unref(mem0);
         return vk_error(log, VK_ERROR_DEVICE_LOST);
      }

      uint32_t written[TG_WIN_EXEC_MAX_WRITTEN];
      uint32_t written_count = 0;
      const bool can_coalesce = exec_is_coalesceable_linear(exec, TG_GPU_SUBMIT_MAX_BYTES) &&
         merge_written_allocations(&written_count, written,
                                   exec->written_count, exec->written_allocations);
      uint32_t batch_bytes = exec->size_B;
      uint32_t j = i + 1;

      while (can_coalesce && j < count) {
         const struct nvkmd_ctx_exec *next = &execs[j];
         if (!exec_is_coalesceable_linear(next, TG_GPU_SUBMIT_MAX_BYTES - batch_bytes))
            break;
         if (exec->addr > UINT64_MAX - batch_bytes ||
             next->addr != exec->addr + batch_bytes ||
             !win_memory_range_valid(exec->addr, (uint64_t)batch_bytes + next->size_B,
                                     offset0, mem0->size_B))
            break;
         uint32_t next_written[TG_WIN_EXEC_MAX_WRITTEN];
         uint32_t next_written_count = written_count;
         if (written_count)
            memcpy(next_written, written, written_count * sizeof(*written));
         if (!merge_written_allocations(&next_written_count, next_written,
                                        next->written_count, next->written_allocations))
            break;
         written_count = next_written_count;
         if (written_count)
            memcpy(written, next_written, written_count * sizeof(*written));
         batch_bytes += next->size_B;
         j++;
      }

      void *cpu0 = NULL;
      VkResult result = nvkmd_mem_map(mem0, log, NVKMD_MEM_MAP_RD, NULL, &cpu0);
      if (result != VK_SUCCESS) {
         nvkmd_mem_unref(mem0);
         return result;
      }

      const uint32_t submit_written_count = can_coalesce ? written_count : exec->written_count;
      const uint32_t *submit_written = can_coalesce ?
         (written_count ? written : NULL) : exec->written_allocations;
      result = submit_linear_words(ctx, log, exec->addr,
                                   (const uint8_t *)cpu0 + offset0, batch_bytes,
                                   submit_written_count, submit_written);
      nvkmd_mem_unmap(mem0, 0);
      nvkmd_mem_unref(mem0);
      if (result != VK_SUCCESS)
         return result;
      i = j;
   }
   return VK_SUCCESS;
}

static VkResult
win_ctx_bind(struct nvkmd_ctx *base, struct vk_object_base *log,
             uint32_t count, const struct nvkmd_ctx_bind *binds)
{
   (void)base;
   for (uint32_t i = 0; i < count; i++) {
      const struct nvkmd_ctx_bind *bind = &binds[i];
      VkResult result;
      if (bind->op == NVKMD_BIND_OP_BIND)
         result = nvkmd_va_bind_mem(bind->va, log, bind->va_offset_B,
                                    bind->mem, bind->mem_offset_B, bind->range_B);
      else
         result = nvkmd_va_unbind(bind->va, log, bind->va_offset_B, bind->range_B);
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

static VkResult
win_ctx_flush(struct nvkmd_ctx *base, struct vk_object_base *log)
{
   (void)base;
   (void)log;
   return VK_SUCCESS;
}

static VkResult
win_ctx_sync(struct nvkmd_ctx *base, struct vk_object_base *log)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   uint64_t value = ++ctx->idle_value;
   const struct wsi_win32_runtime *runtime = ctx_runtime(base->dev);
   if (runtime) {
      VkResult result = runtime->gpu_sync(runtime->context, ctx->runtime_context,
                                         true, 1, &ctx->runtime_idle.handle, &value);
      if (result == VK_SUCCESS)
         result = runtime->wait_cpu(runtime->context, ctx->runtime_idle.token, value, INFINITE);
      return result;
   }
   LONG status = tg_kmt_signal_gpu(ctx->context, 1, &ctx->idle.handle, &value);
   if (status >= 0)
      status = tg_kmt_wait_fences(&nvkmd_windows_dev(base->dev)->kmt, 1,
                                  &ctx->idle.handle, &value, false, INFINITE);
   return nvkmd_windows_status(log, "wait for KMT context idle", status,
                               VK_ERROR_DEVICE_LOST);
}

static void
win_destroy_ctx(struct nvkmd_ctx *base)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   const struct wsi_win32_runtime *runtime = ctx_runtime(base->dev);
   if (runtime) {
      runtime->destroy_context(runtime->context, ctx->runtime_context);
      runtime->release_fence(runtime->context, ctx->runtime_idle.token);
      free(ctx);
      return;
   }
   tg_kmt_destroy_context(ctx->context);
   tg_kmt_destroy_fence(&ctx->idle);
   free(ctx);
}

static const struct nvkmd_ctx_ops win_ctx_ops = {
   .destroy = win_destroy_ctx,
   .wait = win_ctx_wait,
   .exec = win_ctx_exec,
   .bind = win_ctx_bind,
   .signal = win_ctx_signal,
   .flush = win_ctx_flush,
   .sync = win_ctx_sync,
};

VkResult
nvkmd_windows_create_ctx(struct nvkmd_dev *dev, struct vk_object_base *log,
                         enum nvkmd_engines engines, struct nvkmd_ctx **out)
{
   struct windows_ctx *ctx = calloc(1, sizeof(*ctx));
   if (!ctx)
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   const struct wsi_win32_runtime *runtime = ctx_runtime(dev);
   if (runtime) {
      uint32_t types = 0;
      if (engines & (NVKMD_ENGINE_3D | NVKMD_ENGINE_2D)) types |= WSI_WIN32_RUNTIME_3D;
      if (engines & NVKMD_ENGINE_COMPUTE) types |= WSI_WIN32_RUNTIME_COMPUTE;
      if (engines & (NVKMD_ENGINE_COPY | NVKMD_ENGINE_M2MF | NVKMD_ENGINE_BIND)) types |= WSI_WIN32_RUNTIME_COPY;
      VkResult result = runtime->create_context(runtime->context, types, &ctx->runtime_context);
      if (result == VK_SUCCESS) result = runtime->create_fence(runtime->context, 0, &ctx->runtime_idle);
      if (result != VK_SUCCESS) {
         if (ctx->runtime_context) runtime->destroy_context(runtime->context, ctx->runtime_context);
         free(ctx); return result;
      }
      ctx->base = (struct nvkmd_ctx){.ops = &win_ctx_ops, .dev = dev};
      *out = &ctx->base;
      return VK_SUCCESS;
   }
   struct tg_kmt_device *kmt = &nvkmd_windows_dev(dev)->kmt;
   LONG status = tg_kmt_create_context(kmt, &ctx->context);
   if (status >= 0)
      status = tg_kmt_create_fence(kmt, 0, &ctx->idle);
   if (status < 0) {
      if (ctx->context)
         tg_kmt_destroy_context(ctx->context);
      free(ctx);
      return nvkmd_windows_status(log, "create KMT context and idle fence", status,
                                  VK_ERROR_INITIALIZATION_FAILED);
   }
   ctx->base = (struct nvkmd_ctx){ .ops = &win_ctx_ops, .dev = dev };
   *out = &ctx->base;
   return VK_SUCCESS;
}
