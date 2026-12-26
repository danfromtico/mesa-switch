#!/usr/bin/env python3
"""Host-executable CPU control extracting real production C++ functions for
amortized-processing dispatch and OOM-safe resource/slice retirement."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
tgd3d_h = (root / "tgd3d.h").read_text()
device_cpp = (root / "tgd3d_device.cpp").read_text()
cmd_cpp = (root / "tgd3d_cmd.cpp").read_text()
upload_cpp = (root / "tgd3d_upload.cpp").read_text()
resource_cpp = (root / "tgd3d_resource.cpp").read_text()
dxgi_cpp = (root / "tgd3d_dxgi.cpp").read_text()
runtime_cpp = (root / "tgd3d_runtime.cpp").read_text()
shader_cache_cpp = (root / "tgd3d_shader_cache.cpp").read_text()


def slice_between(text: str, start: str, end: str, include_end: bool = False) -> str:
    i = text.index(start)
    j = text.index(end, i + len(start))
    if include_end:
        j += len(end)
    return text[i:j]


h_chunk_slice = slice_between(tgd3d_h, "struct Chunk {", "enum class ResKind : uint8_t {")
h_mutex_slice = slice_between(tgd3d_h, "struct DeviceDdiMutex {", "struct FrameStats {")
h_scope_slice = slice_between(tgd3d_h, "struct DeviceDdiScope {", "static inline Resource *R(")
h_deferred_slice = slice_between(tgd3d_h, "struct DeferredSlice {", "/* Trim notifications can enter from a runtime worker")
h_reserve_scope = slice_between(tgd3d_h, "struct DeferredReserveScope {", "void defer(")

dev_flush = slice_between(device_cpp, "static void APIENTRY Flush(", "static void APIENTRY RelocateDeviceFuncs(")
dev_amortized = slice_between(device_cpp, "void mark_amortized_processing(", "static void APIENTRY DestroyDevice(")
dev_cb_select = slice_between(
    device_cpp,
    "   /* Read fields through the negotiated type;",
    "   dev->dxgi = args->DXGIBaseDDI.pDXGIBaseCallbacks;",
    include_end=True,
)

cmd_completed = slice_between(cmd_cpp, "Device::Device()", "/* ------------------------------------------------------------------ */\n\nHRESULT sync_create(")
cmd_defer_wait = slice_between(cmd_cpp, "static void destroy_deferred(", "bool cleanup_idle(")
cmd_flush = cmd_cpp[cmd_cpp.index("static HRESULT flush_recorded(Device *dev, bool waitForSpace)\n{"):cmd_cpp.rindex("\n}")]
cmd_wait_sequence = slice_between(cmd_cpp, "HRESULT wait_sequence(Device *dev, uint64_t seq, tgd3d_wait_reason reason)\n{", "\n}\n", include_end=True)

upload_funcs = upload_cpp[upload_cpp.index("enum : VkDeviceSize {"):upload_cpp.rindex("\n}")]

res_image_storage = slice_between(resource_cpp, "HRESULT image_create(Device *dev, Resource *res)\n{", "/* ------------------------------------------------------------------ */\n/* Texel transfer helpers")
res_retire_image = slice_between(resource_cpp, "static void retire_resource_image(", "static void resource_fail(")
res_view_get = slice_between(resource_cpp, "VkImageView view_get(", "static View *view_init(")
res_view_destroy = slice_between(resource_cpp, "static void view_destroy(", "   view->~View();\n}", include_end=True)

dxgi_present = slice_between(dxgi_cpp, "static HRESULT present_result(", "static bool inside(")
dxgi_present1 = slice_between(dxgi_cpp, "static HRESULT APIENTRY Present1(", "static bool mpo_plane(")

shader_layout = slice_between(shader_cache_cpp, "VkResult create_compute_shader_layout(", "static bool buffer_kind(")

# R7 substitutes the runtime owner's WDDM side. Its premise: nothing in
# tgd3d_runtime.cpp reserves a retirement record, so the one a storage's
# runtime owner needs is image_create's to reserve whoever made that owner.
assert "DeferredReserveScope" not in runtime_cpp
assert not re.search(r"(?<!un)reserve_deferred\(", runtime_cpp)
rt_lifetime = slice_between(runtime_cpp, "bool runtime_requires_resource_lifetime(", "bool runtime_is_offered(")
rt_park = slice_between(runtime_cpp, "void park_image(Device *dev, ImageStorage &storage)\n{", "void seal_runtime_owners(")

source = r'''
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <limits>
#include <list>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>
#include <vector>

static int g_fail_new_after = -1;
static void program_fail_new_after(int count) { g_fail_new_after = count; }
void *operator new(std::size_t size) {
   if (g_fail_new_after >= 0) {
      if (g_fail_new_after == 0) throw std::bad_alloc();
      --g_fail_new_after;
   }
   void *p = std::malloc(size ? size : 1);
   if (!p) throw std::bad_alloc();
   return p;
}
void *operator new[](std::size_t size) { return ::operator new(size); }
void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
   if (g_fail_new_after >= 0) {
      if (g_fail_new_after == 0) return nullptr;
      --g_fail_new_after;
   }
   return std::malloc(size ? size : 1);
}
void operator delete(void *p) noexcept { std::free(p); }
void operator delete[](void *p) noexcept { std::free(p); }
void operator delete(void *p, std::size_t) noexcept { std::free(p); }
void operator delete[](void *p, std::size_t) noexcept { std::free(p); }

#define APIENTRY
#define VKAPI_CALL
#define VKAPI_PTR
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

using UINT = uint32_t;
using UINT64 = uint64_t;
using LONG = long;
using DWORD = uint32_t;
using BOOL = int;
using SIZE_T = size_t;
using HANDLE = void *;
using D3DKMT_HANDLE = uint32_t;
using HRESULT = int32_t;
struct RECT { LONG left, top, right, bottom; };
struct wchar_stub { wchar_stub(const wchar_t *) {} };

constexpr HRESULT S_OK = 0;
constexpr HRESULT E_FAIL = (int32_t)0x80004005u;
constexpr HRESULT E_INVALIDARG = (int32_t)0x80070057u;
constexpr HRESULT E_OUTOFMEMORY = (int32_t)0x8007000Eu;
constexpr HRESULT E_PENDING = (int32_t)0x8000000Au;
constexpr HRESULT DXGI_ERROR_UNSUPPORTED = (int32_t)0x887A0004u;
constexpr HRESULT DXGI_ERROR_DEVICE_REMOVED = (int32_t)0x887A0005u;
constexpr HRESULT DXGI_ERROR_DEVICE_RESET = (int32_t)0x887A0007u;
constexpr HRESULT DXGI_ERROR_INVALID_CALL = (int32_t)0x887A0001u;
constexpr HRESULT D3DDDIERR_DEVICEREMOVED = (int32_t)0x88760868u;
static inline bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
static inline bool FAILED(HRESULT hr) { return hr < 0; }

constexpr UINT D3D10_0_DDI_INTERFACE_VERSION = 0x00030001u;
constexpr UINT D3D11_1_DDI_INTERFACE_VERSION = 0x00070001u;
constexpr UINT D3DWDDM2_0_DDI_INTERFACE_VERSION = 0x00080001u;
constexpr DWORD INFINITE = 0xFFFFFFFFu;
constexpr UINT D3D10_DDI_USAGE_DEFAULT = 0, D3D10_DDI_USAGE_IMMUTABLE = 1, D3D10_DDI_USAGE_DYNAMIC = 2, D3D10_DDI_USAGE_STAGING = 3;
constexpr uint64_t TGD3D_MAX_IN_FLIGHT = 8;
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))

using CRITICAL_SECTION = std::recursive_mutex;
using CONDITION_VARIABLE = std::condition_variable_any;
using SRWLOCK = std::mutex;
static void InitializeCriticalSection(CRITICAL_SECTION *) {}
static void DeleteCriticalSection(CRITICAL_SECTION *) {}
static void EnterCriticalSection(CRITICAL_SECTION *p) { p->lock(); }
static void LeaveCriticalSection(CRITICAL_SECTION *p) { p->unlock(); }
static void WakeAllConditionVariable(CONDITION_VARIABLE *cv) { cv->notify_all(); }
static void SleepConditionVariableCS(CONDITION_VARIABLE *cv, CRITICAL_SECTION *cs, DWORD) { cv->wait(*cs); }
static void AcquireSRWLockExclusive(SRWLOCK *m) { m->lock(); }
static void ReleaseSRWLockExclusive(SRWLOCK *m) { m->unlock(); }
static DWORD GetCurrentThreadId() {
   return static_cast<DWORD>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}
template<typename T> static inline LONG InterlockedIncrement(volatile T *p) {
   return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST);
}
template<typename T> static inline LONG InterlockedDecrement(volatile T *p) {
   return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST);
}
static const wchar_t *latencySetting = L"", *dedupSetting = L"";
static unsigned settingReads = 0;
static inline DWORD GetEnvironmentVariableW(const wchar_t *name, wchar_t *out, DWORD capacity) {
   const wchar_t *value;
   if (std::wcscmp(name, L"TGD3D_FRAME_LATENCY") == 0) value = latencySetting;
   else if (std::wcscmp(name, L"TGD3D_BARRIER_DEDUP") == 0) value = dedupSetting;
   else return 0;
   ++settingReads;
   const DWORD n = std::wcslen(value);
   if (n >= capacity) return n+1;
   std::wcscpy(out, value); return n;
}

/* Minimal Vulkan/DDI ABI stand-ins for macOS host compilation. */
using VkDeviceSize = uint64_t;
constexpr VkDeviceSize TG_GPU_MEMORY_BUDGET_BYTES = UINT64_C(256) * 1024 * 1024;
using VkFlags = uint32_t;
using VkBuffer = uintptr_t;
using VkDeviceMemory = uintptr_t;
using VkImage = uintptr_t;
using VkImageView = uintptr_t;
using VkBufferView = uintptr_t;
using VkSampler = uintptr_t;
using VkShaderEXT = uintptr_t;
using VkPipelineLayout = uintptr_t;
using VkDescriptorSetLayout = uintptr_t;
using VkQueryPool = uintptr_t;
using VkDescriptorPool = uintptr_t;
using VkCommandBuffer = uintptr_t;
using VkSemaphore = uintptr_t;
using VkDevice = uintptr_t;
using VkPhysicalDevice = uintptr_t;
using VkQueue = uintptr_t;
constexpr uintptr_t VK_NULL_HANDLE = 0;
constexpr VkDeviceSize VK_WHOLE_SIZE = ~VkDeviceSize(0);
[[maybe_unused]] constexpr uint32_t VK_QUEUE_FAMILY_IGNORED = ~0u;
constexpr uint32_t VK_QUEUE_FAMILY_EXTERNAL = ~1u;
constexpr uint32_t VK_REMAINING_MIP_LEVELS = ~0u;
constexpr uint32_t VK_REMAINING_ARRAY_LAYERS = ~0u;

enum VkResult {
   VK_SUCCESS = 0,
   VK_TIMEOUT = 2,
   VK_ERROR_OUT_OF_HOST_MEMORY = -1,
   VK_ERROR_OUT_OF_DEVICE_MEMORY = -2,
   VK_ERROR_DEVICE_LOST = -4,
};
enum VkStructureType {
   VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12,
   VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5,
   VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO = 14,
   VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15,
   VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO = 13,
   VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32,
   VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 30,
   VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO = 1000147000,
   VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO = 1000072001,
   VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA = 1000001000,
   VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2 = 1000059004,
   VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 = 1000059003,
   VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 = 1000314002,
   VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 = 1000314000,
   VK_STRUCTURE_TYPE_DEPENDENCY_INFO = 1000314003,
   VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO = 1000207004,
   VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO = 1000314007,
   VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO = 1000314008,
   VK_STRUCTURE_TYPE_SUBMIT_INFO_2 = 1000314009,
   VK_STRUCTURE_TYPE_WSI_WIN32_WRITTEN_PRIMARIES_MESA = 1000001001,
};
struct wsi_win32_written_primaries {
   VkStructureType sType;
   const void *pNext;
   uint32_t version;
   uint32_t count;
   uint32_t allocations[16];
};
enum VkFormat { VK_FORMAT_UNDEFINED = 0, VK_FORMAT_R8G8B8A8_UNORM = 37 };
enum VkImageType { VK_IMAGE_TYPE_2D = 1, VK_IMAGE_TYPE_3D = 2 };
enum VkImageViewType { VK_IMAGE_VIEW_TYPE_2D = 1, VK_IMAGE_VIEW_TYPE_3D = 2, VK_IMAGE_VIEW_TYPE_CUBE = 3, VK_IMAGE_VIEW_TYPE_2D_ARRAY = 5 };
enum VkImageTiling { VK_IMAGE_TILING_OPTIMAL = 0, VK_IMAGE_TILING_LINEAR = 1 };
enum VkImageLayout { VK_IMAGE_LAYOUT_UNDEFINED = 0, VK_IMAGE_LAYOUT_GENERAL = 1, VK_IMAGE_LAYOUT_PREINITIALIZED = 8 };
enum VkSampleCountFlagBits { VK_SAMPLE_COUNT_1_BIT = 1 };
enum VkSharingMode { VK_SHARING_MODE_EXCLUSIVE = 0 };
enum VkDescriptorType { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER = 6 };
using VkImageAspectFlags = uint32_t;
using VkImageUsageFlags = uint32_t;
constexpr VkImageAspectFlags VK_IMAGE_ASPECT_COLOR_BIT = 1;
constexpr VkImageAspectFlags VK_IMAGE_ASPECT_DEPTH_BIT = 2;
constexpr VkImageAspectFlags VK_IMAGE_ASPECT_STENCIL_BIT = 4;
constexpr uint32_t VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 0x80, VK_BUFFER_USAGE_INDEX_BUFFER_BIT = 0x40;
constexpr uint32_t VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT = 0x10, VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT = 4;
constexpr uint32_t VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 1, VK_BUFFER_USAGE_TRANSFER_DST_BIT = 2;
constexpr uint32_t VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT = 0x100, VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT = 8;
constexpr uint32_t VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x20;
constexpr uint32_t VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT = 0x800;
constexpr uint32_t VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT = 0x1000;
constexpr uint32_t VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 1, VK_IMAGE_USAGE_TRANSFER_DST_BIT = 2;
constexpr uint32_t VK_IMAGE_USAGE_SAMPLED_BIT = 4, VK_IMAGE_USAGE_STORAGE_BIT = 8;
constexpr uint32_t VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 16, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT = 32;
constexpr uint32_t VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT = 0x1000;
constexpr uint32_t VK_IMAGE_CREATE_ALIAS_BIT = 0x400, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT = 0x10;
constexpr uint32_t VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT = 0x20, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT = 8;
constexpr uint32_t VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT = 0x80;
constexpr uint32_t VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 2, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 4, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 1;
constexpr uint32_t VK_SHADER_STAGE_COMPUTE_BIT = 0x20;
constexpr uint64_t VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT = 0x10000, VK_PIPELINE_STAGE_2_NONE = 0, VK_PIPELINE_STAGE_2_HOST_BIT = 0x4000;
constexpr uint64_t VK_ACCESS_2_MEMORY_WRITE_BIT = 0x10000, VK_ACCESS_2_MEMORY_READ_BIT = 0x8000, VK_ACCESS_2_HOST_READ_BIT = 0x2000;

struct VkAllocationCallbacks {};
struct VkExtent3D { uint32_t width, height, depth; };
struct VkImageSubresourceRange { VkImageAspectFlags aspectMask; uint32_t baseMipLevel, levelCount, baseArrayLayer, layerCount; };
struct VkImageSubresource { VkImageAspectFlags aspectMask; uint32_t mipLevel, arrayLayer; };
struct VkSubresourceLayout { VkDeviceSize offset, size, rowPitch, arrayPitch, depthPitch; };
struct VkMemoryRequirements { VkDeviceSize size, alignment; uint32_t memoryTypeBits; };
struct VkBufferCreateInfo { VkStructureType sType; const void *pNext; uint32_t flags; VkDeviceSize size; uint32_t usage; VkSharingMode sharingMode; uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; };
struct VkMemoryAllocateInfo { VkStructureType sType; const void *pNext; VkDeviceSize allocationSize; uint32_t memoryTypeIndex; };
struct VkImageCreateInfo { VkStructureType sType; const void *pNext; uint32_t flags; VkImageType imageType; VkFormat format; VkExtent3D extent; uint32_t mipLevels, arrayLayers; VkSampleCountFlagBits samples; VkImageTiling tiling; uint32_t usage; VkSharingMode sharingMode; uint32_t queueFamilyIndexCount; const uint32_t *pQueueFamilyIndices; VkImageLayout initialLayout; };
struct VkImageFormatListCreateInfo { VkStructureType sType; const void *pNext; uint32_t viewFormatCount; const VkFormat *pViewFormats; };
struct wsi_image_create_info { VkStructureType sType; const void *pNext; bool scanout; uint32_t win32_row_pitch; };
struct VkExternalMemoryImageCreateInfo { VkStructureType sType; const void *pNext; uint32_t handleTypes; };
struct VkPhysicalDeviceImageFormatInfo2 { VkStructureType sType; const void *pNext; VkFormat format; VkImageType type; VkImageTiling tiling; uint32_t usage; uint32_t flags; };
struct VkImageFormatProperties { VkExtent3D maxExtent; uint32_t maxMipLevels, maxArrayLayers, sampleCounts; VkDeviceSize maxResourceSize; };
struct VkImageFormatProperties2 { VkStructureType sType; void *pNext; VkImageFormatProperties imageFormatProperties; };
struct VkImageViewCreateInfo { VkStructureType sType; const void *pNext; uint32_t flags; VkImage image; VkImageViewType viewType; VkFormat format; uint32_t components; VkImageSubresourceRange subresourceRange; };
struct VkBufferViewCreateInfo { VkStructureType sType; const void *pNext; uint32_t flags; VkBuffer buffer; VkFormat format; VkDeviceSize offset, range; };
struct VkDescriptorSetLayoutBinding { uint32_t binding; VkDescriptorType descriptorType; uint32_t descriptorCount; uint32_t stageFlags; const void *pImmutableSamplers; };
struct VkDescriptorSetLayoutCreateInfo { VkStructureType sType; const void *pNext; uint32_t flags; uint32_t bindingCount; const VkDescriptorSetLayoutBinding *pBindings; };
struct VkPipelineLayoutCreateInfo { VkStructureType sType; const void *pNext; uint32_t flags; uint32_t setLayoutCount; const VkDescriptorSetLayout *pSetLayouts; uint32_t pushConstantRangeCount; const void *pPushConstantRanges; };
struct VkImageMemoryBarrier2 { VkStructureType sType; const void *pNext; uint64_t srcStageMask, srcAccessMask, dstStageMask, dstAccessMask; VkImageLayout oldLayout, newLayout; uint32_t srcQueueFamilyIndex, dstQueueFamilyIndex; VkImage image; VkImageSubresourceRange subresourceRange; };
struct VkMemoryBarrier2 { VkStructureType sType; const void *pNext; uint64_t srcStageMask, srcAccessMask, dstStageMask, dstAccessMask; };
struct VkDependencyInfo { VkStructureType sType; const void *pNext; uint32_t dependencyFlags, memoryBarrierCount; const VkMemoryBarrier2 *pMemoryBarriers; uint32_t bufferMemoryBarrierCount; const void *pBufferMemoryBarriers; uint32_t imageMemoryBarrierCount; const VkImageMemoryBarrier2 *pImageMemoryBarriers; };
struct VkSemaphoreWaitInfo { VkStructureType sType; const void *pNext; uint32_t flags, semaphoreCount; const VkSemaphore *pSemaphores; const uint64_t *pValues; };
struct VkSemaphoreSubmitInfo { VkStructureType sType; const void *pNext; VkSemaphore semaphore; uint64_t value; uint64_t stageMask; uint32_t deviceIndex; };
struct VkCommandBufferSubmitInfo { VkStructureType sType; const void *pNext; VkCommandBuffer commandBuffer; uint32_t deviceMask; };
struct VkSubmitInfo2 { VkStructureType sType; const void *pNext; uint32_t flags, waitSemaphoreInfoCount; const VkSemaphoreSubmitInfo *pWaitSemaphoreInfos; uint32_t commandBufferInfoCount; const VkCommandBufferSubmitInfo *pCommandBufferInfos; uint32_t signalSemaphoreInfoCount; const VkSemaphoreSubmitInfo *pSignalSemaphoreInfos; };

enum DXGI_FORMAT { DXGI_FORMAT_UNKNOWN = 0, DXGI_FORMAT_R8G8B8A8_UNORM = 28 };
enum D3D10_DDI_BIND_FLAG {
   D3D10_DDI_BIND_SHADER_RESOURCE = 8,
   D3D10_DDI_BIND_RENDER_TARGET = 0x20,
   D3D10_DDI_BIND_DEPTH_STENCIL = 0x40,
   D3D10_DDI_BIND_PRESENT = 0x80000000u,
   D3D11_DDI_BIND_UNORDERED_ACCESS = 0x80,
};
enum D3D10DDIRESOURCE_TYPE { D3D10DDIRESOURCE_BUFFER = 1, D3D10DDIRESOURCE_TEXTURE2D = 3 };
struct D3D10DDI_HRTRESOURCE { void *handle = nullptr; };
struct D3D10DDI_HRESOURCE { void *pDrvPrivate = nullptr; };
struct D3D10DDI_HDEVICE { void *pDrvPrivate = nullptr; };
struct D3D10DDI_HADAPTER { void *pDrvPrivate = nullptr; };
struct D3D10DDI_HRTDEVICE { void *handle = nullptr; };
struct D3D10DDI_HRTCORELAYER { void *handle = nullptr; };
using DXGI_DDI_HDEVICE = void *;
using DXGI_DDI_HRESOURCE = uintptr_t;

using PFND3D10DDI_SETERROR_CB = void (APIENTRY *)(D3D10DDI_HRTCORELAYER, HRESULT);
using PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB = void (APIENTRY *)(D3D10DDI_HRTCORELAYER);
using PFND3DWDDM2_0DDI_CREATECONTEXTVIRTUAL_CB = HRESULT (APIENTRY *)(D3D10DDI_HRTDEVICE, void *);

/* Distinct D3D10 (shorter), D3D11_1 (medium), and WDDM2_0 callback tables:
 * verifies CreateDevice never misreads a smaller runtime callback table. */
struct D3D10DDI_CORELAYER_DEVICECALLBACKS { PFND3D10DDI_SETERROR_CB pfnSetErrorCb = nullptr; };
struct D3D11_1DDI_CORELAYER_DEVICECALLBACKS {
   PFND3D10DDI_SETERROR_CB pfnSetErrorCb = nullptr;
   PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB pfnPerformAmortizedProcessingCb = nullptr;
};
struct D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS {
   PFND3D10DDI_SETERROR_CB pfnSetErrorCb = nullptr;
   PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB pfnPerformAmortizedProcessingCb = nullptr;
   PFND3DWDDM2_0DDI_CREATECONTEXTVIRTUAL_CB pfnCreateContextVirtualCb = nullptr;
};
struct DXGIDDICB_PRESENT {
   D3DKMT_HANDLE hSrcAllocation, hDstAllocation;
   void *pDXGIContext;
   HANDLE hContext;
};
struct D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU {
   HANDLE hContext;
   UINT ObjectCount;
   const VkSemaphore *ObjectHandleArray;
   const UINT64 *MonitoredFenceValueArray;
};
struct D3DDDI_DEVICECALLBACKS {
   HRESULT (APIENTRY *pfnSignalSynchronizationObjectFromGpuCb)(HANDLE, D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *) = nullptr;
};
struct DXGI_DDI_BASE_CALLBACKS {
   HRESULT (APIENTRY *pfnPresentCb)(HANDLE, DXGIDDICB_PRESENT *) = nullptr;
};
struct DXGI_DDI_PRESENT_FLAGS {
   UINT Blt : 1; UINT Flip : 1; UINT PreferRight : 1; UINT TemporaryMono : 1;
   UINT AllowTearing : 1; UINT AllowFlexibleRefresh : 1; UINT NoScanoutTransform : 1; UINT Reserved : 25;
   UINT Value = 0;
};
enum DXGI_DDI_FLIP_INTERVAL_TYPE { DXGI_DDI_FLIP_INTERVAL_IMMEDIATE = 0, DXGI_DDI_FLIP_INTERVAL_ONE = 1, DXGI_DDI_FLIP_INTERVAL_FOUR = 4 };
struct DXGI_DDI_ARG_PRESENT {
   DXGI_DDI_HDEVICE hDevice;
   DXGI_DDI_HRESOURCE hSurfaceToPresent, hDstResource;
   UINT SrcSubResourceIndex, DstSubResourceIndex;
   void *pDXGIContext;
   DXGI_DDI_PRESENT_FLAGS Flags;
   DXGI_DDI_FLIP_INTERVAL_TYPE FlipInterval;
};
struct DXGI_DDI_ARG_PRESENT_MULTIPLANE_OVERLAY {};
struct DXGI_DDI_PRIMARY_DESC {};
struct DXGI_DDI_ARG_PRESENT1_SURFACE { DXGI_DDI_HRESOURCE hSurface; UINT SubResourceIndex; };
struct DXGI_DDI_ARG_PRESENT1 {
   DXGI_DDI_HDEVICE hDevice;
   const DXGI_DDI_ARG_PRESENT1_SURFACE *phSurfacesToPresent;
   UINT SurfacesToPresent;
   DXGI_DDI_HRESOURCE hDstResource;
   UINT DstSubResourceIndex;
   void *pDXGIContext;
   DXGI_DDI_PRESENT_FLAGS Flags;
   DXGI_DDI_FLIP_INTERVAL_TYPE FlipInterval;
   UINT Reserved;
};
struct D3D10DDIARG_CREATEDEVICE {
   D3D10DDI_HRTDEVICE hRTDevice;
   UINT Interface;
   D3D10DDI_HRTCORELAYER hRTCoreLayer;
   const D3D10DDI_CORELAYER_DEVICECALLBACKS *pUMCallbacks;
   const D3D11_1DDI_CORELAYER_DEVICECALLBACKS *p11UMCallbacks;
   const D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS *pWDDM2_0UMCallbacks;
   struct { const DXGI_DDI_BASE_CALLBACKS *pDXGIBaseCallbacks; } DXGIBaseDDI;
};

namespace tgd3d {

struct Device;
struct Resource;
struct RuntimeResource {
   uint32_t alloc = 0x10; bool offered = false; bool primary = false;
   /* Only runtime_private_create makes a device-owned allocation; every other
    * owner lives exactly as long as its DDI resource. */
   bool device_owned = false;
   RuntimeResource *next_parked = nullptr;
   VkImage parked_image = VK_NULL_HANDLE;
   VkDeviceMemory parked_memory = VK_NULL_HANDLE;
   VkImageView parked_blit_views[4]{};
};
struct RuntimeQueueState {};
struct VideoSession {};
struct ShaderProgram {};
struct DeviceSlot { Device *state = nullptr; };

enum tgd3d_wait_reason { TGD3D_WAIT_SYNC_CONTROL, TGD3D_WAIT_BACKPRESSURE, TGD3D_WAIT_DESTROY };
enum {
   TGD3D_TRACE_RESOURCE_PHASE, TGD3D_TRACE_RESOURCE_SLICE_CACHE, TGD3D_TRACE_SUBMIT,
   TGD3D_TRACE_SUBMIT_PHASE, TGD3D_TRACE_CPU_WAIT_BEGIN,
   TGD3D_TRACE_CPU_WAIT, TGD3D_TRACE_COMPLETION_DEVICE, TGD3D_TRACE_COMPLETION_QUERY,
   TGD3D_TRACE_TIMING_PRESENT, TGD3D_TRACE_PRESENT1_BATCH, TGD3D_TRACE_PRESENT1
};
#define TGD3D_TIMING_CPU_WAIT_BEGIN 1
#define TGD3D_TIMING_CPU_WAIT 2
#define TGD3D_TIMING_SUBMIT 3
#define TGD3D_TIMING_PRESENT 4
#define TGD3D_TIMING_RESIDENCY_SCAN 5
#define TGD3D_TIMING_FRAME 6

enum { FMT_R_AS_ALPHA = 1, FMT_DEPTH = 2, FMT_STENCIL = 4, FMT_TYPELESS = 8 };
struct FormatInfo { VkFormat vk; uint16_t flags; uint16_t family; };
static const FormatInfo *format_info(DXGI_FORMAT fmt) {
   static const FormatInfo rgba{VK_FORMAT_R8G8B8A8_UNORM, 0, 7};
   return fmt == DXGI_FORMAT_R8G8B8A8_UNORM ? &rgba : nullptr;
}
static bool family_formats(Device *, DXGI_FORMAT, std::vector<VkFormat> *) { return false; }
static VkImageViewType arrayed_type(VkImageViewType t, bool) { return t; }

''' + h_chunk_slice + r'''
/* Device::chunks stand-in that counts indexed element visits, so a control can
 * measure how many chunk entries retire() touches without timing. */
struct ChunkList : std::vector<Chunk *> {
   uint64_t visits = 0;
   Chunk *&operator[](size_t i) { ++visits; return std::vector<Chunk *>::operator[](i); }
};
enum class ResKind : uint8_t { Buffer, Image, Staging };
struct ImageStorage {
   VkImage image = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   RuntimeResource *runtime = nullptr;
   uint32_t writtenAllocation = 0;
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
   bool win32ColorTarget = false;
   bool layoutReady = false;
   bool preinitialized = false;
   bool externalShared = false;
   uint64_t acquireSeq = 0;
   uint64_t lastUse = 0;
   uint64_t writeSerial = 0;
   struct BlitView {
      VkImageView handle = VK_NULL_HANDLE;
      VkFormat format = VK_FORMAT_UNDEFINED;
      UINT mip = 0, layer = 0;
      bool sampled = false;
   } blitViews[4];
};
struct View;
struct Resource {
   Device *dev = nullptr;
   Resource *next = nullptr;
   D3D10DDI_HRTRESOURCE hRT = {};
   UINT bind = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT mips = 1, arraySize = 1;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   UINT width = 32, height = 32, depth = 1;
   ResKind kind = ResKind::Buffer;
   UINT misc = 0, usage = 0;
   bool primary = false, opened = false, tiledShared = false, cube = false;
   uint32_t pitch = 0;
   Slice slice;
   VkDeviceSize size = 0;
   uint64_t sliceLastUse = 0;
   Chunk *idleSlices = nullptr;
   uint32_t idleSliceCount = 0;
   ImageStorage storage;
   VkFormat vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   VkImageType imageType = VK_IMAGE_TYPE_2D;
   View *views = nullptr;
   UINT subresources() const { return mips * arraySize; }
};
enum class ViewType : uint8_t { SRV, RTV, DSV, UAV };
struct View {
   Device *dev = nullptr;
   Resource *res = nullptr;
   View *next = nullptr;
   ViewType type = ViewType::SRV;
   struct Entry { VkImage image = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; bool arrayed = false; };
   Entry cache[4]{};
   VkImageViewCreateInfo info{};
   VkBufferView bufferView = VK_NULL_HANDLE;
   VkBuffer bufferViewBuffer = VK_NULL_HANDLE;
   VkDeviceSize bufferViewOffset = 0, bufferOffset = 0, bufferRange = 64;
   VkFormat bufferFormat = VK_FORMAT_R8G8B8A8_UNORM;
   Slice counter;
};
struct VulkanCaps { bool transformFeedback = false; uint32_t queueFamily = 0; };
struct Adapter {
   struct {
      struct { VkResult (*GetPhysicalDeviceImageFormatProperties2)(VkPhysicalDevice, const VkPhysicalDeviceImageFormatInfo2 *, VkImageFormatProperties2 *) = nullptr; } vk;
      VkPhysicalDevice pdev = 0;
      uint32_t (*findMemoryType)(uint32_t, uint32_t) = [](uint32_t, uint32_t) -> uint32_t { return 0; };
      VulkanCaps caps{};
   } vk;
   SRWLOCK teardownLock;
   Device *undrainedDevices = nullptr;
};
struct VkDeviceApi {
   VkResult (*CreateBuffer)(VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *) = nullptr;
   void (*GetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *) = nullptr;
   void (*DestroyBuffer)(VkDevice, VkBuffer, const VkAllocationCallbacks *) = nullptr;
   VkResult (*CreateImage)(VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *) = nullptr;
   void (*GetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements *) = nullptr;
   void (*GetImageSubresourceLayout)(VkDevice, VkImage, const VkImageSubresource *, VkSubresourceLayout *) = nullptr;
   void (*DestroyImage)(VkDevice, VkImage, const VkAllocationCallbacks *) = nullptr;
   VkResult (*AllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *) = nullptr;
   void (*FreeMemory)(VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) = nullptr;
   VkResult (*BindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) = nullptr;
   VkResult (*BindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) = nullptr;
   VkResult (*MapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, uint32_t, void **) = nullptr;
   void (*UnmapMemory)(VkDevice, VkDeviceMemory) = nullptr;
   VkResult (*CreateImageView)(VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *) = nullptr;
   void (*DestroyImageView)(VkDevice, VkImageView, const VkAllocationCallbacks *) = nullptr;
   VkResult (*CreateBufferView)(VkDevice, const VkBufferViewCreateInfo *, const VkAllocationCallbacks *, VkBufferView *) = nullptr;
   void (*DestroyBufferView)(VkDevice, VkBufferView, const VkAllocationCallbacks *) = nullptr;
   VkResult (*CreateSampler)(VkDevice, const void *, const VkAllocationCallbacks *, VkSampler *) = nullptr;
   void (*DestroySampler)(VkDevice, VkSampler, const VkAllocationCallbacks *) = nullptr;
   VkResult (*CreateShaderEXT)(VkDevice, uint32_t, const void *, const VkAllocationCallbacks *, VkShaderEXT *) = nullptr;
   void (*DestroyShaderEXT)(VkDevice, VkShaderEXT, const VkAllocationCallbacks *) = nullptr;
   VkResult (*CreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *) = nullptr;
   void (*DestroyDescriptorSetLayout)(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks *) = nullptr;
   VkResult (*CreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *, VkPipelineLayout *) = nullptr;
   void (*DestroyPipelineLayout)(VkDevice, VkPipelineLayout, const VkAllocationCallbacks *) = nullptr;
   VkResult (*CreateQueryPool)(VkDevice, const void *, const VkAllocationCallbacks *, VkQueryPool *) = nullptr;
   void (*DestroyQueryPool)(VkDevice, VkQueryPool, const VkAllocationCallbacks *) = nullptr;
   VkResult (*ResetCommandBuffer)(VkCommandBuffer, uint32_t) = nullptr;
   VkResult (*ResetDescriptorPool)(VkDevice, VkDescriptorPool, uint32_t) = nullptr;
   void (*FreeCommandBuffers)(VkDevice, uintptr_t, uint32_t, const VkCommandBuffer *) = nullptr;
   void (*DestroyDescriptorPool)(VkDevice, VkDescriptorPool, const VkAllocationCallbacks *) = nullptr;
   VkResult (*GetSemaphoreCounterValue)(VkDevice, VkSemaphore, uint64_t *) = nullptr;
   VkResult (*WaitSemaphores)(VkDevice, const VkSemaphoreWaitInfo *, uint64_t) = nullptr;
   void (*CmdPipelineBarrier2)(VkCommandBuffer, const VkDependencyInfo *) = nullptr;
   VkResult (*EndCommandBuffer)(VkCommandBuffer) = nullptr;
   VkResult (*QueueSubmit2)(VkQueue, uint32_t, const VkSubmitInfo2 *, uintptr_t) = nullptr;
};
struct FramePacerStub {
   HRESULT prepare() { return S_OK; }
   HRESULT finish(uint64_t *ns) { *ns = 0; return S_OK; }
   uint64_t fps() const { return 60; }
};
struct ShaderBinding { uint32_t binding; VkDescriptorType type; };
enum { DIRTY_GRAPHICS_UAVS = 1, DIRTY_TEXTURES = 2, DIRTY_TEXEL_BUFFERS = 4, DIRTY_BLEND = 8, DIRTY_DEPTH_STENCIL = 16 };
''' + h_deferred_slice + "\n" + h_mutex_slice + r'''
struct Device : DeviceSlot {
   Device();
   Device(const Device &) = delete;
   Device &operator=(const Device &) = delete;
   DeviceDdiMutex ddiMutex;
   CONDITION_VARIABLE amortizedCv;
   volatile LONG ddiRefs = 1;
   bool destroying = false;
   Device *nextUndrained = nullptr;
   Adapter *adapter = nullptr;
   D3D10DDI_HRTDEVICE hRTDevice = {};
   D3D10DDI_HRTCORELAYER hRTCoreLayer = {};
   D3DDDI_DEVICECALLBACKS kt = {};
   D3D10DDI_CORELAYER_DEVICECALLBACKS um = {};
   PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB performAmortizedProcessing = nullptr;
   PFND3DWDDM2_0DDI_CREATECONTEXTVIRTUAL_CB createContextVirtual = nullptr;
   const DXGI_DDI_BASE_CALLBACKS *dxgi = nullptr;
   HANDLE hContext = nullptr;
   UINT interfaceVersion = 0;
   HRESULT lost = S_OK;
   FramePacerStub framePacer;
   bool removalOnlyErrors = false;
   VkDevice vkdev = 1;
   VkQueue queue = 1;
   VkDeviceApi vk;
   const VulkanCaps *caps = nullptr;
   bool nvk = false;
   bool hasA8 = false;
   uintptr_t cmdPool = 1;
   VkCommandBuffer cmd = 0;
   bool cmdHasWork = false;
   std::vector<VkCommandBuffer> freeCommands;
   std::list<SubmittedCommands> submittedCommands;
   std::vector<VkDescriptorPool> framePools, freePools;
   VkSemaphore fence = 1, runtimeFence = 1, ingress = 0, runtimeIngress = 0;
   bool uncertainSubmit = false;
   uint64_t submitted = 0, completedCache = 0, presentSeq[4]{};
   unsigned presentCursor = 0, presentLatency = 2;
   bool barrierDedup = true;
   FrameCounters frame;
   uint64_t *runtimeFenceValue = nullptr;
   bool runtimeQueueAccepted = false;
   UINT writtenCount = 0;
   uint32_t writtenAllocations[16]{};
   uint64_t firstCommandQpc = 0;
   ChunkList chunks;
   Chunk *currentChunk = nullptr, *currentStaticChunk = nullptr, *idleChunks = nullptr, *idleDedicated[29]{};
   uint32_t idleChunkCount = 0;
   VkDeviceSize idleDedicatedBytes = 0;
   int resourceSliceReusePolicy = -1;
   VkDeviceSize idleResourceSliceBytes = 0, peakResourceSliceBytes = 0;
   uint32_t idleResourceSliceCount = 0, peakResourceSliceCount = 0;
   uint64_t resourceSliceAllocations = 0, resourceSliceReuses = 0;
   std::list<DeferredSlice> deferredSlices;
   std::list<DeferredSlice> freeDeferredSlices;
   size_t liveSlices = 0;
   size_t unqueuedDeferredChunks = 0;
   std::list<Deferred> deferred;
   std::list<Deferred> freeDeferred;
   size_t deferredReserved = 0;
   bool unqueuedDeferredHandles = false;
   std::vector<View *> views;
   Resource *resources = nullptr;
   RuntimeResource *parkedImages = nullptr;
   std::vector<VkImage> sharedImages;
   struct { View *srv[16]{}; } stage[1]{};
   View *computeUav[4]{}, *graphicsUav[4]{}, *rtv[4]{}, *dsv = nullptr;
   uint32_t dirty = 0;
   uint32_t dirtyUavs = 0;
   struct {
      uint32_t draws = 0, renderPasses = 0, submits = 0;
      uint64_t uploadBytes = 0, copyBytes = 0, readbackBytes = 0, backpressureNs = 0;
   } stats;
   bool allowTeardown = true;
   bool forceGateFail = false;

   uint64_t recordingSeq() const { return cmd && cmdHasWork ? submitted + 1 : submitted; }
   uint64_t lastSeq() const { return recordingSeq(); }
   void setError(HRESULT hr, const char *file, int line);
   uint64_t completed();
};

static inline void trace(int, HRESULT = 0, uint64_t = 0, uint64_t = 0) {}
static inline void trace_error(HRESULT, const char *, unsigned) {}
static inline void trace_message(const char *) {}
static bool timingEnabled;
static unsigned frameEvents;
static uint64_t frameValues[6];
static inline void trace_timing(int kind, HRESULT, uint64_t, uint64_t, const uint64_t *, const uint64_t *values) {
   if (kind == TGD3D_TIMING_FRAME) {
      ++frameEvents;
      std::copy_n(values, 6, frameValues);
   }
}
static inline bool trace_timing_enabled() { return timingEnabled; }
static inline uint64_t qpc_now() { return 1; }
static inline uint64_t qpc_nanoseconds(uint64_t dt) { return dt; }
#define TG_ERROR(dev, hr) ((dev)->setError((hr), __FILE__, __LINE__))
static inline Device *D(D3D10DDI_HDEVICE h) { return static_cast<Device *>(h.pDrvPrivate); }
static inline Device *DD(DXGI_DDI_HDEVICE h) { return static_cast<Device *>(h); }
static inline Resource *DR(DXGI_DDI_HRESOURCE h) { return reinterpret_cast<Resource *>(h); }

/* Forward declarations for slices */
void mark_amortized_processing(Device *dev);
bool reserve_deferred(Device *dev, size_t count = 1);
void unreserve_deferred(Device *dev, size_t count = 1);
void defer(Device *dev, DeferredType type, uint64_t handle, uint64_t seq, VkImage image = VK_NULL_HANDLE);
void retire(Device *dev, bool force = false);
void slice_release(Device *dev, Slice slice, uint64_t lastUse);
HRESULT slice_alloc(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *slice);
HRESULT slice_map(Device *dev, Slice slice);
HRESULT flush(Device *dev, bool waitForSpace);

static HRESULT resource_result(VkResult r) {
   return r == VK_SUCCESS ? S_OK : r == VK_ERROR_OUT_OF_HOST_MEMORY || r == VK_ERROR_OUT_OF_DEVICE_MEMORY ? E_OUTOFMEMORY : DXGI_ERROR_DEVICE_REMOVED;
}
static bool device_teardown(Device *dev) { return dev->allowTeardown; }
static void seal_runtime_owners(Device *) {}
static bool g_fail_runtime_bind = false;
static bool g_fail_runtime_destroy = false;
static bool g_fail_tiled_check = false;
static bool g_cleanup_idle = true;
static int g_runtime_destroys = 0;
static int g_owner_ends = 0, g_owner_releases = 0;
static unsigned g_runtime_bound = 0;
/* Outside the range of the counted handles the Vulkan substitutes hand out. */
constexpr VkDeviceMemory RUNTIME_MEMORY = ~VkDeviceMemory(0x901);
static HRESULT g_last_set_error = S_OK;
static bool runtime_private_allocations(const Device *dev) {
   return dev->nvk && dev->interfaceVersion >= D3D11_1_DDI_INTERFACE_VERSION;
}
static bool runtime_is_offered(const RuntimeResource *r) { return r && r->offered; }
static bool runtime_is_primary(const RuntimeResource *r) { return r && r->primary; }
static uint32_t runtime_allocation(const RuntimeResource *r) { return r ? r->alloc : 0; }
static HRESULT runtime_make_resident(Device *, RuntimeResource *) { return S_OK; }
static HRESULT runtime_destroy(RuntimeResource *r) {
   ++g_runtime_destroys;
   delete r;
   return g_fail_runtime_destroy ? DXGI_ERROR_DEVICE_REMOVED : S_OK;
}
static HRESULT runtime_private_create(Device *, D3D10DDI_HRTRESOURCE, VkDeviceSize, RuntimeResource **out) {
   *out = new RuntimeResource(); (*out)->device_owned = true; return S_OK;
}
static HRESULT runtime_bind_buffer(Device *, RuntimeResource *, VkBuffer, VkDeviceMemory *m) { *m = 0x900; return S_OK; }
static HRESULT runtime_bind_image(Device *, RuntimeResource *, VkImage, VkDeviceMemory *m, uint32_t *w) {
   if (g_fail_runtime_bind) return E_OUTOFMEMORY;
   *m = RUNTIME_MEMORY; *w = 1; ++g_runtime_bound; return S_OK;
}
static HRESULT runtime_shared_tiled_check(Device *, RuntimeResource *, const VkImageCreateInfo &, const VkMemoryRequirements &) {
   return g_fail_tiled_check ? DXGI_ERROR_UNSUPPORTED : S_OK;
}
/* park_image and release_parked_images are the production functions; only
 * the WDDM owner teardown underneath them is substituted. */
static HRESULT end_owner(RuntimeResource *, bool) { ++g_owner_ends; return S_OK; }
static void owner_release(void *p) { ++g_owner_releases; delete static_cast<RuntimeResource *>(p); }
static bool cleanup_idle(Device *) { return g_cleanup_idle; }
static HRESULT runtime_shared_tiled_create(Device *, Resource *, const VkImageCreateInfo &, const VkMemoryRequirements &, RuntimeResource **out) { *out = new RuntimeResource(); return S_OK; }
static void end_rendering(Device *) {}
static void flush_pending_clears(Device *, const View *) {}
struct ResidencyScan { uint64_t scanned = 0, used = 0, makeResidentTicks = 0; };
static HRESULT prepare_resource_residency(Device *, ResidencyScan *) { return S_OK; }
static HRESULT gate_runtime(Device *dev) { return dev->forceGateFail ? DXGI_ERROR_DEVICE_REMOVED : S_OK; }
static void retire_shader_programs(Device *, uint64_t) {}
static VkResult reset_descriptor_pool_noop(VkDevice, VkDescriptorPool, uint32_t) { return VK_SUCCESS; }

''' + h_scope_slice + "\n" + h_reserve_scope + "\n" + dev_amortized + "\n" + dev_flush + "\n" + cmd_completed + "\n" + cmd_defer_wait + "\n" + cmd_wait_sequence + "\n" + upload_funcs + "\n" + cmd_flush + "\n" + res_image_storage + "\n" + rt_lifetime + "\n" + rt_park + "\n" + res_retire_image + "\n" + res_view_get + "\n" + res_view_destroy + "\n" + dxgi_present + "\n" + dxgi_present1 + "\n" + shader_layout + r'''

static void negotiate_callbacks(Device *dev, const D3D10DDIARG_CREATEDEVICE *args, bool modern, bool ddi11) {
''' + dev_cb_select + r'''
}

} // namespace tgd3d
using namespace tgd3d;

static uint64_t g_completed = 0;
static unsigned g_images_live = 0, g_mems_live = 0, g_ivs_live = 0, g_bvs_live = 0;
static unsigned g_dsets_live = 0, g_playouts_live = 0;
static unsigned g_views_destroyed = 0, g_images_destroyed = 0, g_mems_destroyed = 0;
static std::vector<unsigned> g_order;
static int g_fail_stage = 0;
static unsigned g_next_handle = 1;
static uint8_t g_dummy_buf[65536];
static VkDeviceSize g_row_pitch = 128;

static void setup_device(Device &dev, Adapter &adapter) {
   dev.adapter = &adapter;
   dev.caps = &adapter.vk.caps;
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *v) -> VkResult {
      *v = g_completed; return VK_SUCCESS;
   };
   dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) -> VkResult {
      return VK_SUCCESS;
   };
   dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) -> VkResult {
      if (g_fail_stage == 1) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      ++g_images_live; *out = ++g_next_handle; return VK_SUCCESS;
   };
   dev.vk.DestroyImage = [](VkDevice, VkImage img, const VkAllocationCallbacks *) {
      if (img) { --g_images_live; ++g_images_destroyed; g_order.push_back(2); }
   };
   dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *req) {
      req->size = 4096; req->alignment = 256; req->memoryTypeBits = 1;
   };
   dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) -> VkResult {
      if (g_fail_stage == 2) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      ++g_mems_live; *out = ++g_next_handle; return VK_SUCCESS;
   };
   dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory mem, const VkAllocationCallbacks *) {
      if (mem == RUNTIME_MEMORY) { CHECK(g_runtime_bound); --g_runtime_bound; ++g_mems_destroyed; g_order.push_back(3); }
      else if (mem) { --g_mems_live; ++g_mems_destroyed; g_order.push_back(3); }
   };
   dev.vk.GetImageSubresourceLayout = [](VkDevice, VkImage, const VkImageSubresource *, VkSubresourceLayout *got) {
      *got = {0, 0, g_row_pitch, 0, 0};
   };
   dev.vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) -> VkResult {
      return g_fail_stage == 3 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
   };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *out) -> VkResult {
      if (g_fail_stage == 4) return VK_ERROR_OUT_OF_HOST_MEMORY;
      ++g_ivs_live; *out = ++g_next_handle; return VK_SUCCESS;
   };
   dev.vk.DestroyImageView = [](VkDevice, VkImageView v, const VkAllocationCallbacks *) {
      if (v) { --g_ivs_live; ++g_views_destroyed; g_order.push_back(1); }
   };
   dev.vk.CreateBufferView = [](VkDevice, const VkBufferViewCreateInfo *, const VkAllocationCallbacks *, VkBufferView *out) -> VkResult {
      if (g_fail_stage == 5) return VK_ERROR_OUT_OF_HOST_MEMORY;
      ++g_bvs_live; *out = ++g_next_handle; return VK_SUCCESS;
   };
   dev.vk.DestroyBufferView = [](VkDevice, VkBufferView bv, const VkAllocationCallbacks *) {
      if (bv) { --g_bvs_live; }
   };
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *out) -> VkResult {
      if (g_fail_stage == 6) return VK_ERROR_OUT_OF_HOST_MEMORY;
      ++g_dsets_live; *out = ++g_next_handle; return VK_SUCCESS;
   };
   dev.vk.DestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout d, const VkAllocationCallbacks *) {
      if (d) --g_dsets_live;
   };
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *, VkPipelineLayout *out) -> VkResult {
      if (g_fail_stage == 7) return VK_ERROR_OUT_OF_HOST_MEMORY;
      ++g_playouts_live; *out = ++g_next_handle; return VK_SUCCESS;
   };
   dev.vk.DestroyPipelineLayout = [](VkDevice, VkPipelineLayout p, const VkAllocationCallbacks *) {
      if (p) --g_playouts_live;
   };
   dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *out) -> VkResult {
      *out = ++g_next_handle; return VK_SUCCESS;
   };
   dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *req) {
      req->size = 65536; req->alignment = 256; req->memoryTypeBits = 1;
   };
   dev.vk.BindBufferMemory = [](VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) -> VkResult { return VK_SUCCESS; };
   dev.vk.MapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, uint32_t, void **cpu) -> VkResult {
      *cpu = g_dummy_buf; return VK_SUCCESS;
   };
   dev.vk.UnmapMemory = [](VkDevice, VkDeviceMemory) {};
   dev.vk.DestroyBuffer = [](VkDevice, VkBuffer, const VkAllocationCallbacks *) {};
   dev.vk.ResetCommandBuffer = [](VkCommandBuffer, uint32_t) -> VkResult { return VK_SUCCESS; };
   dev.vk.ResetDescriptorPool = reset_descriptor_pool_noop;
   dev.vk.FreeCommandBuffers = [](VkDevice, uintptr_t, uint32_t, const VkCommandBuffer *) {};
   dev.vk.DestroyDescriptorPool = [](VkDevice, VkDescriptorPool, const VkAllocationCallbacks *) {};
   dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo *) {};
   dev.vk.EndCommandBuffer = [](VkCommandBuffer) -> VkResult { return VK_SUCCESS; };
   dev.vk.QueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, uintptr_t) -> VkResult { return VK_SUCCESS; };
}

/* ---- R7: image storages that hold a runtime allocation ----
 * Every storage with an image, its memory and a runtime owner retires three
 * records; a plain image retires two. The runtime owner is made either by
 * image_create (private, tiled shared) or before it by the caller (linear
 * shared and back buffers, the primary, every opened surface). */
enum class Backing { Plain, Private, TiledCreated, TiledOpened, Linear, LinearHost, Primary, OpenedLinear };
static const Backing kBackings[] = {Backing::Plain, Backing::Private, Backing::TiledCreated, Backing::TiledOpened,
                                    Backing::Linear, Backing::LinearHost, Backing::Primary, Backing::OpenedLinear};
static const char *name_of(Backing b) {
   switch (b) {
   case Backing::Plain: return "plain";
   case Backing::Private: return "private";
   case Backing::TiledCreated: return "tiled-created";
   case Backing::TiledOpened: return "tiled-opened";
   case Backing::Linear: return "linear";
   case Backing::LinearHost: return "linear-host";
   case Backing::Primary: return "primary";
   case Backing::OpenedLinear: return "opened-linear";
   }
   return "?";
}
static size_t records_of(Backing b) { return b == Backing::Plain ? 2 : 3; }
static bool has_runtime(Backing b) { return b != Backing::Plain; }
/* Only a device-owned (private) allocation may outlive DestroyResource. */
static bool lifetime_bound(Backing b) { return b != Backing::Plain && b != Backing::Private; }
static bool runtime_precedes_image(Backing b) {
   return b == Backing::TiledOpened || b == Backing::Linear || b == Backing::LinearHost ||
          b == Backing::Primary || b == Backing::OpenedLinear;
}

constexpr size_t R7_OTHERS = 5; /* records held by other live objects of the device */
static unsigned g_r7_mismatches = 0;
static bool g_r7_wait_times_out = false;

struct R7Object {
   Backing backing = Backing::Plain;
   Resource res;
   View view;
   size_t records = 0; /* what this object holds reserved while it is alive */
   bool hasView = false;
};

static void r7_device(Device &dev, Adapter &adapter, bool nvk = true, size_t others = R7_OTHERS) {
   setup_device(dev, adapter);
   dev.nvk = nvk;
   dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
   dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *info, uint64_t) -> VkResult {
      if (g_r7_wait_times_out) return VK_TIMEOUT;
      g_completed = info->pValues[0]; /* the GPU finishes while the DDI waits */
      return VK_SUCCESS;
   };
   CHECK(reserve_deferred(&dev, others));
}

/* Reservation accounting is reported, not asserted, so that one run lists
 * every departure; main() fails on the count. */
static void r7_expect(const Device &dev, size_t expected, Backing b, const char *scenario, const char *step) {
   const bool capacity = dev.freeDeferred.size() >= dev.deferredReserved;
   if (dev.deferredReserved == expected && capacity)
      return;
   ++g_r7_mismatches;
   std::printf("R7 MISMATCH %-13s %-22s %-18s reserved=%zu expected=%zu free=%zu\n",
               name_of(b), scenario, step, dev.deferredReserved, expected, dev.freeDeferred.size());
}

static void r7_describe(Device &dev, Resource &res, Backing b) {
   res.dev = &dev; res.kind = ResKind::Image;
   res.format = DXGI_FORMAT_R8G8B8A8_UNORM; res.bind = D3D10_DDI_BIND_SHADER_RESOURCE;
   switch (b) {
   case Backing::Plain: break;
   case Backing::Private: res.hRT = {(void *)0x1234}; break;
   case Backing::TiledCreated: res.tiledShared = true; break;
   case Backing::TiledOpened: res.tiledShared = true; res.opened = true; break;
   case Backing::Linear: case Backing::LinearHost: res.pitch = 128; break;
   case Backing::Primary: res.pitch = 128; res.primary = true; break;
   case Backing::OpenedLinear: res.pitch = 128; res.opened = true; break;
   }
   /* runtime_shared_create, runtime_primary_create and runtime_shared_open
    * hand CreateResource/OpenResource the owner before image_create runs. */
   if (runtime_precedes_image(b)) {
      res.storage.runtime = new RuntimeResource();
      res.storage.runtime->primary = res.primary;
   }
}

static HRESULT r7_create(Device &dev, R7Object &o, Backing b, bool withView) {
   o.backing = b;
   r7_describe(dev, o.res, b);
   const HRESULT hr = image_create(&dev, &o.res);
   if (FAILED(hr))
      return hr;
   CHECK(o.res.storage.image && o.res.storage.memory && !o.res.storage.runtime == !has_runtime(b));
   o.records = records_of(b);
   if (withView) {
      o.view.dev = &dev; o.view.res = &o.res; o.view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      o.view.info.viewType = VK_IMAGE_VIEW_TYPE_2D; o.view.info.format = VK_FORMAT_R8G8B8A8_UNORM;
      o.view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      CHECK(view_get(&o.view, false) != VK_NULL_HANDLE);
      dev.views.push_back(&o.view);
      o.hasView = true;
      ++o.records;
   }
   return hr;
}

/* The image part of DestroyResource and of a failed Create/OpenResource. */
static void r7_retire(Device &dev, R7Object &o) {
   if (o.res.storage.image || o.res.storage.runtime)
      retire_resource_image(&dev, o.res.storage);
}
static void r7_forget_view(Device &dev, R7Object &o) {
   if (o.hasView)
      std::erase(dev.views, &o.view);
   o.hasView = false;
}

struct R7Live { unsigned images, memories, bound, views; int runtimeDestroys, ownerEnds, ownerReleases; };
static R7Live r7_live() {
   return {g_images_live, g_mems_live, g_runtime_bound, g_ivs_live, g_runtime_destroys, g_owner_ends, g_owner_releases};
}

int main() {
   Adapter adapter;
   static int amortized_calls = 0;
   auto amortized_cb = [](D3D10DDI_HRTCORELAYER) { ++amortized_calls; };
   auto set_err_cb = [](D3D10DDI_HRTCORELAYER, HRESULT) {};

   /* 1. Versioned callback reading: never overread D3D10 short table. */
   {
      D3D10DDI_CORELAYER_DEVICECALLBACKS um10{set_err_cb};
      D3D11_1DDI_CORELAYER_DEVICECALLBACKS um11{set_err_cb, amortized_cb};
      D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS um20{set_err_cb, amortized_cb, nullptr};
      DXGI_DDI_BASE_CALLBACKS dxgi{};
      Device d10, d11, d20;
      D3D10DDIARG_CREATEDEVICE a10{{}, D3D10_0_DDI_INTERFACE_VERSION, {}, &um10, nullptr, nullptr, {&dxgi}};
      D3D10DDIARG_CREATEDEVICE a11{{}, D3D11_1_DDI_INTERFACE_VERSION, {}, nullptr, &um11, nullptr, {&dxgi}};
      D3D10DDIARG_CREATEDEVICE a20{{}, D3DWDDM2_0_DDI_INTERFACE_VERSION, {}, nullptr, nullptr, &um20, {&dxgi}};
      negotiate_callbacks(&d10, &a10, false, false);
      negotiate_callbacks(&d11, &a11, false, true);
      negotiate_callbacks(&d20, &a20, true, false);
      CHECK(!d10.performAmortizedProcessing);
      CHECK(d11.performAmortizedProcessing == +amortized_cb);
      CHECK(d20.performAmortizedProcessing == +amortized_cb);
   }

   /* 2. Flush (non-Present submit), Present, Present1, and failed submit gating. */
   {
      Device dev; setup_device(dev, adapter);
      dev.hContext = (HANDLE)1;
      DXGI_DDI_BASE_CALLBACKS dxgi{[](HANDLE, DXGIDDICB_PRESENT *) -> HRESULT { return S_OK; }};
      dev.dxgi = &dxgi;
      dev.performAmortizedProcessing = amortized_cb;
      struct { void (*pfnFlush)(D3D10DDI_HDEVICE); HRESULT (*pfnPresent)(DXGI_DDI_ARG_PRESENT *); HRESULT (*pfnPresent1)(DXGI_DDI_ARG_PRESENT1 *); } t{};
      TGD3D_DEVICE_ENTRY(&t, pfnFlush, Flush);
      TGD3D_DEVICE_ENTRY(&t, pfnPresent, Present);
      TGD3D_DEVICE_ENTRY(&t, pfnPresent1, Present1);

      amortized_calls = 0;
      dev.cmd = 0x10; dev.cmdHasWork = true;
      t.pfnFlush({&dev});
      CHECK(amortized_calls == 1 && dev.submitted == 1);

      amortized_calls = 0;
      RuntimeResource rt{};
      Resource surf{}; surf.dev = &dev; surf.storage.runtime = &rt;
      DXGI_DDI_ARG_PRESENT p{}; p.hDevice = &dev; p.hSurfaceToPresent = (DXGI_DDI_HRESOURCE)&surf; p.Flags.Blt = 1;
      CHECK(t.pfnPresent(&p) == S_OK && amortized_calls == 1);

      amortized_calls = 0;
      DXGI_DDI_ARG_PRESENT1_SURFACE s1{(DXGI_DDI_HRESOURCE)&surf, 0};
      DXGI_DDI_ARG_PRESENT1 p1{}; p1.hDevice = &dev; p1.phSurfacesToPresent = &s1; p1.SurfacesToPresent = 1; p1.Flags.Blt = 1;
      CHECK(t.pfnPresent1(&p1) == S_OK && amortized_calls == 1);

      /* Failed submit must NOT trigger amortized callback. */
      amortized_calls = 0;
      dev.forceGateFail = true;
      dev.cmd = 0x11; dev.cmdHasWork = true;
      t.pfnFlush({&dev});
      CHECK(FAILED(dev.lost) && amortized_calls == 0);
      retire(&dev, true);
      dev.submittedCommands.clear();
   }

   for (auto test : {std::pair{L"1", 1u}, {L"4", 4u}, {L"0", 2u}, {L"5", 2u}, {L"12", 2u}, {L"", 2u}}) {
      latencySetting = dedupSetting = test.first;
      const unsigned before = settingReads;
      Device dev; setup_device(dev, adapter);
      CHECK(settingReads == before + 2 && dev.presentLatency == test.second);
      CHECK(dev.barrierDedup == (std::wcscmp(test.first, L"0") != 0));
      latencySetting = L"3"; dedupSetting = L"0";
      CHECK(flush_present(&dev, nullptr) == S_OK && flush_present(&dev, nullptr) == S_OK);
      CHECK(settingReads == before + 2 && dev.presentLatency == test.second);
      CHECK(dev.barrierDedup == (std::wcscmp(test.first, L"0") != 0));
   }
   latencySetting = dedupSetting = L"";
   // A successful empty Present polls in retire once. Both known callback loss
   // and a removal sentinel observed by flush must still reach the caller.
   for (unsigned mode = 0; mode < 6; ++mode) {
      Device dev; setup_device(dev, adapter);
      static unsigned reads, callbacks;
      reads = callbacks = 0;
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *v) {
         ++reads; *v = g_completed; return VK_SUCCESS;
      };
      RuntimeResource rt; Resource surf; surf.dev = &dev; surf.storage.runtime = &rt;
      dev.hContext = (HANDLE)1; dev.hRTDevice.handle = &dev;
      DXGI_DDI_BASE_CALLBACKS cb{[](HANDLE h, DXGIDDICB_PRESENT *) -> HRESULT {
         ++callbacks; auto *d = static_cast<Device *>(h);
         if (d->submitted == 2) d->lost = DXGI_ERROR_DEVICE_REMOVED;
         if (d->submitted == 4) return DXGI_ERROR_DEVICE_RESET;
         if (d->submitted == 5) return D3DDDIERR_DEVICEREMOVED;
         if (d->submitted == 6) g_completed = UINT64_MAX; // First observable at the next real fence poll.
         return S_OK;
      }};
      dev.dxgi = &cb; dev.submitted = mode + 1; g_completed = mode == 2 ? UINT64_MAX : dev.submitted;
      DXGI_DDI_ARG_PRESENT present{}; present.hDevice = &dev;
      present.hSurfaceToPresent = (DXGI_DDI_HRESOURCE)&surf; present.Flags.Blt = 1;
      const HRESULT expected[] = {S_OK, DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_REMOVED,
                                  DXGI_ERROR_DEVICE_RESET, D3DDDIERR_DEVICEREMOVED, S_OK};
      CHECK(Present(&present) == expected[mode] && dev.lost == expected[mode]);
      CHECK(reads == 1 && callbacks == (mode != 2));
      if (!mode) CHECK(dev.completedCache == dev.submitted);
      if (mode == 5) {
         CHECK(Present(&present) == DXGI_ERROR_DEVICE_REMOVED && reads == 2 && callbacks == 1);
      }
   }
   g_completed = 0;
   // Exercise both the timing keyword and the actual DXGI submission boundary.
   {
      Device dev; setup_device(dev, adapter);
      RuntimeResource rt;
      Resource surf; surf.dev = &dev; surf.storage.runtime = &rt;
      DXGI_DDI_BASE_CALLBACKS cb{[](HANDLE, DXGIDDICB_PRESENT *) -> HRESULT { return S_OK; }};
      dev.dxgi = &cb; dev.hContext = (HANDLE)1;
      DXGI_DDI_ARG_PRESENT present{}; present.hDevice = &dev;
      present.hSurfaceToPresent = (DXGI_DDI_HRESOURCE)&surf; present.Flags.Blt = 1;
      Slice slice;
      for (bool enabled : {false, true}) {
         timingEnabled = enabled;
         for (unsigned i = 0; i < 2; ++i) {
            CHECK(slice_alloc(&dev, 300000, 16, &slice) == S_OK);
            CHECK(slice.chunk->size == 320 * 1024);
            slice_release(&dev, slice, 0);
            dev.cmd = 0x10; dev.cmdHasWork = true;
            dev.stats.draws = 3; dev.stats.renderPasses = 2;
            if (!i) CHECK(flush(&dev, false) == S_OK);
         }
         CHECK(Present(&present) == S_OK);
         CHECK(frameEvents == unsigned(enabled));
         if (enabled) {
            CHECK(frameValues[0] == 2 && frameValues[1] == 4 && frameValues[2] == 6);
            CHECK(frameValues[3] == 2 && frameValues[4] == 0);
         }
         CHECK(!dev.frame.submits && !dev.frame.sliceReuse);
      }
      timingEnabled = false;
      CHECK(dev.chunks.size() == 1 && dev.idleDedicatedBytes);
      upload_trim(&dev);
      CHECK(dev.chunks.empty() && !dev.idleDedicatedBytes);
      upload_destroy(&dev);
   }

   {
      Device dev; setup_device(dev, adapter);
      static VkDeviceSize capacity;
      dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *info, const VkAllocationCallbacks *, VkBuffer *out) {
         capacity = info->size; *out = ++g_next_handle; return VK_SUCCESS;
      };
      dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *req) {
         *req = {capacity, 4096, 1};
      };
      Slice a, b;
      CHECK(slice_alloc(&dev, 17u<<20, 16, &a) == S_OK && a.chunk->size == (20u<<20));
      CHECK(slice_alloc(&dev, 32u<<20, 16, &b) == S_OK && b.chunk != a.chunk);
      slice_release(&dev, a, 1); // Current recording still owns it.
      slice_release(&dev, b, 0);
      upload_trim(&dev);
      CHECK(dev.chunks.size() == 1 && a.chunk->live && !dev.idleDedicatedBytes);
      dev.submitted = g_completed = 1; retire(&dev);
      CHECK(dev.idleDedicatedBytes == (20u<<20));
      CHECK(slice_alloc(&dev, 13u<<20, 16, &b) == S_OK);
      slice_release(&dev, b, 0);
      CHECK(dev.chunks.size() == 1 && dev.idleDedicatedBytes == (20u<<20));
      CHECK(slice_alloc(&dev, 20u<<20, 16, &b) == S_OK && b.chunk == a.chunk);
      slice_release(&dev,b,0); upload_trim(&dev);
      std::vector<Slice> live(80);
      for (auto &slice : live) CHECK(slice_alloc(&dev, (1u<<18)-16, 16, &slice) == S_OK);
      CHECK(dev.chunks.size() == 20);
      for (auto slice : live) slice_release(&dev, slice, 0);
      CHECK(dev.idleChunkCount == 15 && dev.chunks.size() == 16);
      live.resize(5);
      for (auto &slice : live) CHECK(slice_alloc(&dev, (1u<<18)-16, 16, &slice) == S_OK);
      CHECK(dev.idleChunkCount == 14 && dev.chunks.size() == 16);
      for (auto slice : live) slice_release(&dev,slice,0);
      upload_trim(&dev);
      CHECK(!dev.idleChunkCount && dev.chunks.empty() && !dev.currentChunk);
      Resource res; res.dev = &dev; res.size = 4; res.kind = ResKind::Buffer;
      Slice white, fixed, dynamic, staging;
      res.usage = D3D10_DDI_USAGE_IMMUTABLE; CHECK(resource_slice_alloc(&res, &white) == S_OK);
      res.usage = D3D10_DDI_USAGE_DEFAULT; CHECK(resource_slice_alloc(&res, &fixed) == S_OK);
      res.usage = D3D10_DDI_USAGE_DYNAMIC; CHECK(resource_slice_alloc(&res, &dynamic) == S_OK);
      res.usage = D3D10_DDI_USAGE_STAGING; CHECK(resource_slice_alloc(&res, &staging) == S_OK);
      CHECK(white.chunk == fixed.chunk && dynamic.chunk == staging.chunk && white.chunk != dynamic.chunk);
      res.usage = D3D10_DDI_USAGE_DEFAULT;
      res.slice = fixed;
      for (unsigned i = 0; i < 2; ++i) {
         Slice replacement;
         CHECK(resource_slice_alloc(&res, &replacement) == S_OK && replacement.chunk == dynamic.chunk);
         slice_release(&dev, res.slice, 0);
         res.slice = replacement;
      }
      slice_release(&dev, res.slice, 0); slice_release(&dev, dynamic, 0); slice_release(&dev, staging, 0);
      upload_trim(&dev);
      CHECK(!dev.currentChunk && dev.chunks.size() == 1 && dev.currentStaticChunk == white.chunk && white.chunk->live == 1);
      slice_release(&dev, white, 0); upload_trim(&dev);
      CHECK(!dev.currentStaticChunk && dev.chunks.empty());
      upload_destroy(&dev);
   }

   /* 3. R1: Balanced reservation via DeferredReserveScope across image, views, and compute layout + exception unwind. */
   {
      Device dev; setup_device(dev, adapter);
      g_images_live = g_mems_live = g_ivs_live = g_bvs_live = g_dsets_live = g_playouts_live = 0;
      size_t stable_free = 0;
      for (int i = 0; i < 12; ++i) {
         g_fail_stage = 1 + (i % 3);
         Resource r{}; r.dev = &dev; r.format = DXGI_FORMAT_R8G8B8A8_UNORM; r.bind = D3D10_DDI_BIND_SHADER_RESOURCE;
         CHECK(FAILED(image_create(&dev, &r)));
         CHECK(dev.deferredReserved == 0 && !g_images_live && !g_mems_live);
         if (!i) stable_free = dev.freeDeferred.size();
         CHECK(dev.freeDeferred.size() == stable_free);
      }
      g_fail_stage = 0;
      Resource r{}; r.dev = &dev; r.format = DXGI_FORMAT_R8G8B8A8_UNORM; r.bind = D3D10_DDI_BIND_SHADER_RESOURCE;
      CHECK(SUCCEEDED(image_create(&dev, &r)));
      CHECK(dev.deferredReserved == 2 && g_images_live == 1 && g_mems_live == 1);

      View v{}; v.dev = &dev; v.res = &r; v.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      v.info.viewType = VK_IMAGE_VIEW_TYPE_2D; v.info.format = VK_FORMAT_R8G8B8A8_UNORM;
      v.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      g_fail_stage = 4;
      for (int i = 0; i < 4; ++i) CHECK(view_get(&v, false) == VK_NULL_HANDLE);
      CHECK(dev.deferredReserved == 2 && !g_ivs_live);

      /* BufferView rebind failure must NOT consume the existing view's reservation! */
      Chunk chunk{}; chunk.buffer = 0x555;
      Resource buf{}; buf.dev = &dev; buf.slice = {&chunk, 0, 64};
      View bv{}; bv.dev = &dev; bv.res = &buf;
      g_fail_stage = 0;
      CHECK(view_get_buffer(&bv) != VK_NULL_HANDLE && dev.deferredReserved == 3 && g_bvs_live == 1);
      buf.slice.offset = 64;
      g_fail_stage = 5;
      CHECK(view_get_buffer(&bv) == VK_NULL_HANDLE && dev.deferredReserved == 3 && g_bvs_live == 1);
      g_fail_stage = 0;

      /* Compute layout failures (set fails, then pipeline fails after set succeeds). */
      std::vector<ShaderBinding> bindings{{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER}};
      VkDescriptorSetLayout ds = 0; VkPipelineLayout pl = 0;
      g_fail_stage = 6;
      CHECK(create_compute_shader_layout(&dev, bindings, ds, pl) != VK_SUCCESS);
      CHECK(dev.deferredReserved == 3 && !g_dsets_live && !g_playouts_live);
      g_fail_stage = 7;
      CHECK(create_compute_shader_layout(&dev, bindings, ds, pl) != VK_SUCCESS);
      CHECK(dev.deferredReserved == 3 && !g_dsets_live && !g_playouts_live);
      g_fail_stage = 0;

      /* Simulated C++ exception unwind restores deferredReserved. */
      try {
         DeferredReserveScope scope(&dev, 3);
         CHECK(scope.ok() && dev.deferredReserved == 6);
         throw std::bad_alloc();
      } catch (const std::bad_alloc &) {}
      CHECK(dev.deferredReserved == 3);

      storage_destroy(&dev, r.storage, true);
      alignas(View) uint8_t bv_bytes[sizeof(View)]{};
      View *bv_ptr = new (bv_bytes) View(bv);
      bv_ptr->next = nullptr; buf.views = bv_ptr; dev.views.push_back(bv_ptr);
      view_destroy(&dev, bv_ptr);
      retire(&dev, false);
      CHECK(dev.deferredReserved == 0 && !g_images_live && !g_mems_live && !g_bvs_live && dev.deferred.empty());

      /* R6: Failed runtime-backed image_create preserves caller cleanup ownership
       * and lets caller storage_destroy propagate runtime_destroy failure via TG_ERROR
       * without underflowing preexisting deferredReserved. */
      {
         Device rt_dev; setup_device(rt_dev, adapter);
         rt_dev.nvk = true;
         rt_dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
         rt_dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) { g_last_set_error = hr; };
         CHECK(reserve_deferred(&rt_dev, 2));
         g_fail_runtime_bind = true;
         g_fail_runtime_destroy = true;
         g_runtime_destroys = 0;
         g_last_set_error = S_OK;
         Resource rt_img{};
         rt_img.dev = &rt_dev; rt_img.hRT = {(void *)0x1234};
         rt_img.format = DXGI_FORMAT_R8G8B8A8_UNORM; rt_img.bind = D3D10_DDI_BIND_SHADER_RESOURCE;
         CHECK(image_create(&rt_dev, &rt_img) == E_OUTOFMEMORY);
         CHECK(rt_img.storage.image == VK_NULL_HANDLE && rt_img.storage.memory == VK_NULL_HANDLE);
         CHECK(rt_img.storage.runtime != nullptr && g_runtime_destroys == 0);
         CHECK(rt_dev.deferredReserved == 2 && !g_images_live && !g_mems_live);

         storage_destroy(&rt_dev, rt_img.storage, true);
         CHECK(rt_img.storage.runtime == nullptr && g_runtime_destroys == 1);
         CHECK(rt_dev.lost == DXGI_ERROR_DEVICE_REMOVED && g_last_set_error == D3DDDIERR_DEVICEREMOVED);
         CHECK(rt_dev.deferredReserved == 2);
         unreserve_deferred(&rt_dev, 2);
         g_fail_runtime_bind = false;
         g_fail_runtime_destroy = false;
      }
   }

   /* 4. R2: Completion-advancing defer() OOM preserves View -> Image -> Memory order. */
   {
      Device dev; setup_device(dev, adapter);
      g_images_live = g_mems_live = g_ivs_live = 0;
      g_views_destroyed = g_images_destroyed = g_mems_destroyed = 0;
      g_order.clear();
      dev.submitted = 5;
      g_completed = 4;
      const VkImage img = 0x3001; const VkImageView iv = 0x3002; const VkDeviceMemory mem = 0x3003;
      g_ivs_live = g_images_live = g_mems_live = 1;
      defer(&dev, DeferredType::ImageView, (uint64_t)iv, 5, img);
      CHECK(dev.deferred.size() == 1 && dev.freeDeferred.empty() && !g_views_destroyed);

      g_completed = 5;
      program_fail_new_after(0);
      defer(&dev, DeferredType::Image, (uint64_t)img, 5);
      defer(&dev, DeferredType::Memory, (uint64_t)mem, 5);
      program_fail_new_after(-1);
      retire(&dev, false);
      CHECK(SUCCEEDED(dev.lost) && !dev.unqueuedDeferredHandles);
      CHECK(g_order == std::vector<unsigned>({1, 2, 3}) && dev.deferred.empty());

      /* Pending higher-seq ImageView blocks out-of-order immediate Image destruction on seq==0 OOM. */
      g_order.clear(); g_views_destroyed = g_images_destroyed = 0;
      g_completed = 5; dev.submitted = 6;
      defer(&dev, DeferredType::ImageView, (uint64_t)iv, 6, img);
      program_fail_new_after(0);
      defer(&dev, DeferredType::Image, (uint64_t)img, 0);
      program_fail_new_after(-1);
      CHECK(dev.lost == DXGI_ERROR_DEVICE_REMOVED && dev.unqueuedDeferredHandles);
      CHECK(!g_images_destroyed && !g_views_destroyed && dev.deferred.size() == 1);
      retire(&dev, true);
      CHECK(g_views_destroyed == 1);
   }

   /* 5. R3 + timeout/UINT64_MAX contracts: O(1) liveSlices, slice_release OOM, and real fences. */
   {
      Device dev; setup_device(dev, adapter);
      Slice s1{}, s2{}, s3{};
      CHECK(SUCCEEDED(slice_alloc(&dev, 128, 16, &s1)));
      CHECK(SUCCEEDED(slice_alloc(&dev, 128, 16, &s2)));
      CHECK(SUCCEEDED(slice_alloc(&dev, 256 * 1024, 16, &s3)));
      CHECK(dev.liveSlices == 3);
      dev.submitted = 9;
      g_completed = 8;

      program_fail_new_after(0);
      /* Force freeDeferredSlices exhausted first so slice_release hits bad_alloc on 2nd? No: freeDeferredSlices has >=4 nodes; drain first to test fallback! */
      program_fail_new_after(-1);
      slice_release(&dev, s1, 9);
      slice_release(&dev, s2, 9);
      dev.freeDeferredSlices.clear();
      program_fail_new_after(0);
      slice_release(&dev, s3, 9);
      program_fail_new_after(-1);
      CHECK(dev.lost == DXGI_ERROR_DEVICE_REMOVED && s3.chunk->unqueuedDeferred == 1 && s3.chunk->unqueuedSeq == 9);
      CHECK(dev.liveSlices == 3 && dev.unqueuedDeferredChunks == 1);
      g_completed = 9;
      retire(&dev, false); /* does NOT retire while lost */
      CHECK(dev.liveSlices == 3 && dev.unqueuedDeferredChunks == 1);
      retire(&dev, true); /* idle teardown drains */
      CHECK(dev.liveSlices == 0 && dev.unqueuedDeferredChunks == 0);
      upload_destroy(&dev);
      CHECK(dev.unqueuedDeferredChunks == 0);

      /* Teardown can destroy a chunk that still holds an unqueued release. */
      Device dev4; setup_device(dev4, adapter);
      Slice s4{};
      CHECK(SUCCEEDED(slice_alloc(&dev4, 256 * 1024, 16, &s4)));
      dev4.submitted = 3; g_completed = 2;
      dev4.freeDeferredSlices.clear();
      program_fail_new_after(0);
      slice_release(&dev4, s4, 3);
      program_fail_new_after(-1);
      CHECK(dev4.unqueuedDeferredChunks == 1 && s4.chunk->unqueuedDeferred == 1);
      upload_destroy(&dev4);
      CHECK(dev4.chunks.empty() && dev4.unqueuedDeferredChunks == 0);

      /* Preserve original UINT64_MAX removal & wait_cpu timeout rejection. */
      Device dev2; setup_device(dev2, adapter);
      dev2.submitted = 1;
      g_completed = UINT64_MAX;
      CHECK(dev2.completed() == 0 && dev2.lost == DXGI_ERROR_DEVICE_REMOVED);

      Device dev3; setup_device(dev3, adapter);
      dev3.submitted = 1;
      g_completed = 0;
      dev3.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) -> VkResult { return VK_TIMEOUT; };
      CHECK(wait_cpu(&dev3, 1, TGD3D_WAIT_SYNC_CONTROL) == DXGI_ERROR_DEVICE_REMOVED);
      CHECK(dev3.lost == DXGI_ERROR_DEVICE_REMOVED);
   }

   /* 6. retire() must not walk every chunk while none holds an unqueued
    * release. DDI11.1 gives each buffer its own chunk; retire runs per flush. */
   {
      Device dev; setup_device(dev, adapter);
      constexpr unsigned chunkCount = 64, retires = 100;
      std::vector<Slice> slices(chunkCount);
      for (auto &slice : slices) CHECK(SUCCEEDED(slice_alloc(&dev, 256 * 1024, 16, &slice)));
      CHECK(dev.chunks.size() >= chunkCount && dev.unqueuedDeferredChunks == 0);
      dev.submitted = 4; g_completed = 4;
      dev.chunks.visits = 0;
      for (unsigned i = 0; i < retires; ++i) retire(&dev, false);
      const uint64_t idleVisits = dev.chunks.visits;
      std::printf("CONTROL retire chunk visits: %llu for %zu chunks x %u non-force retires\n",
                  (unsigned long long)idleVisits, dev.chunks.size(), retires);
      CHECK(idleVisits == 0);
      for (auto &slice : slices) slice_release(&dev, slice, 4);
      CHECK(dev.liveSlices == 0 && SUCCEEDED(dev.lost));
      upload_destroy(&dev);
   }

   /* 7. R7: a storage that holds a runtime allocation returns exactly the
    * records it reserved, whoever made the runtime owner, on every way out. */
   {
      g_images_live = g_mems_live = g_ivs_live = 0;
      g_fail_stage = 0; g_row_pitch = 128;
      for (Backing b : kBackings) {
         const bool nvk = b != Backing::LinearHost;
         const size_t held = R7_OTHERS + records_of(b) + 1;

         /* 7a. Destroyed after the GPU has passed its last use. */
         {
            Device dev; r7_device(dev, adapter, nvk);
            const R7Live before = r7_live();
            R7Object o;
            CHECK(SUCCEEDED(r7_create(dev, o, b, true)));
            r7_expect(dev, held, b, "ready", "created");
            r7_retire(dev, o); r7_forget_view(dev, o);
            const R7Live after = r7_live();
            CHECK(after.images == before.images && after.memories == before.memories &&
                  after.bound == before.bound && after.views == before.views);
            CHECK(after.runtimeDestroys == before.runtimeDestroys + has_runtime(b));
            CHECK(dev.deferred.empty() && SUCCEEDED(dev.lost) && !o.res.storage.runtime);
            r7_expect(dev, R7_OTHERS, b, "ready", "destroyed");
         }

         /* 7b. Destroyed while its last use is in flight. A device-owned or
          * plain storage queues its records; a resource-lifetime owner makes
          * DestroyResource wait and is then destroyed in place. */
         {
            Device dev; r7_device(dev, adapter, nvk);
            const R7Live before = r7_live();
            R7Object o;
            CHECK(SUCCEEDED(r7_create(dev, o, b, true)));
            dev.submitted = 7; g_completed = 6; o.res.storage.lastUse = 7;
            r7_retire(dev, o); r7_forget_view(dev, o);
            if (!lifetime_bound(b)) {
               const R7Live queued = r7_live();
               CHECK(dev.deferred.size() == records_of(b) + 1 && g_completed == 6);
               CHECK(queued.images == before.images + 1 && queued.views == before.views + 1 &&
                     queued.runtimeDestroys == before.runtimeDestroys);
               r7_expect(dev, R7_OTHERS, b, "in flight", "queued");
               g_completed = 7; retire(&dev);
            } else {
               CHECK(g_completed == 7); /* waited instead */
            }
            const R7Live after = r7_live();
            CHECK(after.images == before.images && after.memories == before.memories &&
                  after.bound == before.bound && after.views == before.views);
            CHECK(after.runtimeDestroys == before.runtimeDestroys + has_runtime(b));
            CHECK(dev.deferred.empty() && SUCCEEDED(dev.lost));
            r7_expect(dev, R7_OTHERS, b, "in flight", "destroyed");
            g_completed = 0;
         }

         /* 7c. The wait fails. An idle device destroys in place; otherwise
          * the image is parked with its owner until device teardown. */
         for (int parked = 0; lifetime_bound(b) && parked < 2; ++parked) {
            Device dev; r7_device(dev, adapter, nvk);
            const char *scenario = parked ? "wait failed, parked" : "wait failed, idle";
            R7Object o;
            CHECK(SUCCEEDED(r7_create(dev, o, b, true)));
            size_t extra = 0;
            if (b == Backing::Primary) {
               /* blit_view (tgd3d_blit.cpp) commits one record per rotation
                * view it stores in the storage. */
               CHECK(reserve_deferred(&dev, 1));
               o.res.storage.blitViews[0].handle = ++g_next_handle; ++g_ivs_live;
               extra = 1;
            }
            const R7Live before = r7_live();
            dev.submitted = 7; g_completed = 6; o.res.storage.lastUse = 7;
            g_r7_wait_times_out = true; g_cleanup_idle = !parked;
            r7_retire(dev, o);
            g_r7_wait_times_out = false; g_cleanup_idle = true;
            CHECK(FAILED(dev.lost) && !o.res.storage.image && !o.res.storage.runtime);
            if (parked) {
               const R7Live kept = r7_live();
               CHECK(dev.parkedImages && kept.images == before.images && kept.bound == before.bound &&
                     kept.views == before.views && kept.runtimeDestroys == before.runtimeDestroys &&
                     kept.ownerEnds == before.ownerEnds + 1 && kept.ownerReleases == before.ownerReleases);
               r7_expect(dev, held + extra, b, scenario, "parked");
               retire(&dev, true); release_parked_images(&dev); /* device teardown order */
               CHECK(!dev.parkedImages && r7_live().ownerReleases == before.ownerReleases + 1);
            } else {
               CHECK(!dev.parkedImages && r7_live().runtimeDestroys == before.runtimeDestroys + 1);
            }
            r7_forget_view(dev, o);
            const R7Live after = r7_live();
            CHECK(after.images == before.images - 1 && after.bound == before.bound - 1 &&
                  after.views == before.views - 1 - extra && dev.deferred.empty());
            r7_expect(dev, R7_OTHERS, b, scenario, "destroyed");
            g_completed = 0;
         }

         /* 7d. Creation fails at each step. Nothing stays reserved, the
          * record pool stops growing, and the caller still owns the runtime
          * it brought (or the one image_create had already made). */
         for (int step = 0; step < 4; ++step) {
            const bool applies =
               step == 0 ? true :                                              /* CreateImage */
               step == 1 ? true :                                              /* backing: allocate or bind */
               step == 2 ? !has_runtime(b) || b == Backing::TiledOpened :      /* BindImageMemory / tiled check */
                           b == Backing::Linear || b == Backing::LinearHost ||
                           b == Backing::Primary || b == Backing::OpenedLinear; /* row pitch */
            if (!applies) continue;
            Device dev; r7_device(dev, adapter, nvk);
            static const char *const names[] = {"fails: CreateImage", "fails: backing", "fails: bind/check", "fails: row pitch"};
            size_t pool = 0;
            for (int repeat = 0; repeat < 3; ++repeat) {
               const R7Live before = r7_live();
               g_fail_stage = step == 0 ? 1 : (!has_runtime(b) && step == 1) ? 2 : (!has_runtime(b) && step == 2) ? 3 : 0;
               g_fail_runtime_bind = has_runtime(b) && step == 1;
               g_fail_tiled_check = b == Backing::TiledOpened && step == 2;
               g_row_pitch = step == 3 ? 64 : 128;
               R7Object o;
               CHECK(FAILED(r7_create(dev, o, b, true)));
               g_fail_stage = 0; g_fail_runtime_bind = g_fail_tiled_check = false; g_row_pitch = 128;
               CHECK(!o.res.storage.image && !o.res.storage.memory);
               CHECK(!runtime_precedes_image(b) || o.res.storage.runtime); /* still the caller's */
               r7_expect(dev, R7_OTHERS, b, names[step], "failed");
               const bool owner = o.res.storage.runtime != nullptr;
               r7_retire(dev, o);
               const R7Live after = r7_live();
               CHECK(after.images == before.images && after.memories == before.memories &&
                     after.bound == before.bound && after.views == before.views);
               CHECK(after.runtimeDestroys == before.runtimeDestroys + owner && !o.res.storage.runtime);
               CHECK(dev.deferred.empty() && SUCCEEDED(dev.lost));
               r7_expect(dev, R7_OTHERS, b, names[step], "cleaned up");
               if (!repeat) pool = dev.freeDeferred.size();
               CHECK(dev.freeDeferred.size() == pool);
            }
         }
      }

      /* 7e. Many objects of every kind, created and destroyed interleaved,
       * ready and in flight. The reservation always equals what the live
       * objects will retire. */
      {
         Device dev; r7_device(dev, adapter);
         const R7Live before = r7_live();
         static const Backing kinds[] = {
            Backing::Plain, Backing::Linear, Backing::Private, Backing::Primary, Backing::TiledOpened,
            Backing::TiledCreated, Backing::OpenedLinear, Backing::Plain, Backing::Linear, Backing::Primary,
            Backing::Private, Backing::TiledOpened, Backing::Linear, Backing::Plain};
         static const unsigned order[] = {1, 0, 3, 2, 12, 5, 4, 7, 6, 9, 8, 11, 10, 13};
         std::list<R7Object> objects;
         std::vector<R7Object *> byIndex;
         size_t model = R7_OTHERS;
         int runtimes = 0;
         auto create = [&](Backing b) {
            objects.emplace_back();
            CHECK(SUCCEEDED(r7_create(dev, objects.back(), b, true)));
            byIndex.push_back(&objects.back());
            model += objects.back().records;
            runtimes += has_runtime(b);
            r7_expect(dev, model, b, "many objects", "created");
         };
         auto destroy = [&](R7Object &o, bool inFlight) {
            if (inFlight) { g_completed = dev.submitted; o.res.storage.lastUse = ++dev.submitted; }
            r7_retire(dev, o); r7_forget_view(dev, o);
            model -= o.records;
            r7_expect(dev, model, o.backing, "many objects", inFlight ? "destroyed in flight" : "destroyed ready");
         };
         for (Backing b : kinds) create(b);
         for (unsigned i = 0; i < ARRAYSIZE(order); ++i) {
            destroy(*byIndex[order[i]], i & 1);
            if (i == 6) { create(Backing::Linear); create(Backing::Plain); create(Backing::Private); }
         }
         for (unsigned i = ARRAYSIZE(kinds); i < byIndex.size(); ++i) destroy(*byIndex[i], !(i & 1));
         g_completed = dev.submitted; retire(&dev);
         const R7Live after = r7_live();
         CHECK(after.images == before.images && after.memories == before.memories &&
               after.bound == before.bound && after.views == before.views);
         CHECK(after.runtimeDestroys == before.runtimeDestroys + runtimes);
         CHECK(dev.deferred.empty() && SUCCEEDED(dev.lost) && !dev.unqueuedDeferredHandles);
         r7_expect(dev, R7_OTHERS, Backing::Plain, "many objects", "all retired");
         g_completed = 0;
      }

      /* 7f. Memory pressure. A window is resized a hundred times while forty
       * textures stay alive; then every texture is destroyed in flight while
       * the host cannot allocate. Each texture reserved its two records when
       * it was created, so this must queue eighty records without allocating
       * and without losing the device. */
      {
         Device dev; r7_device(dev, adapter, true, 0);
         std::list<R7Object> textures(40);
         for (auto &t : textures) CHECK(SUCCEEDED(r7_create(dev, t, Backing::Plain, false)));
         CHECK(dev.deferredReserved == 80);
         unsigned firstDeparture = 0;
         for (unsigned cycle = 1; cycle <= 100; ++cycle) {
            R7Object back;
            CHECK(SUCCEEDED(r7_create(dev, back, Backing::Linear, false)));
            back.res.storage.lastUse = ++dev.submitted; /* presented once */
            r7_retire(dev, back);                         /* waits, then destroys */
            retire(&dev);
            if (!firstDeparture && dev.deferredReserved != 80) firstDeparture = cycle;
         }
         if (firstDeparture)
            std::printf("R7 resize storm: reservation first departs from 80 in cycle %u\n", firstDeparture);
         r7_expect(dev, 80, Backing::Linear, "resize storm", "100 back buffers");
         g_completed = dev.submitted; ++dev.submitted;
         for (auto &t : textures) t.res.storage.lastUse = dev.submitted;
         program_fail_new_after(0);
         for (auto &t : textures) r7_retire(dev, t);
         program_fail_new_after(-1);
         if (FAILED(dev.lost) || dev.unqueuedDeferredHandles || dev.deferred.size() != 80) {
            ++g_r7_mismatches;
            std::printf("R7 MISMATCH resize storm under host OOM: lost=%08x unqueued=%d queued=%zu of 80\n",
                        (unsigned)dev.lost, (int)dev.unqueuedDeferredHandles, dev.deferred.size());
         }
         g_completed = dev.submitted; retire(&dev, FAILED(dev.lost));
         if (SUCCEEDED(dev.lost)) {
            CHECK(!g_images_live && !g_mems_live && dev.deferred.empty());
            r7_expect(dev, 0, Backing::Plain, "resize storm", "all retired");
         }
         g_images_live = g_mems_live = 0; g_completed = 0;
      }
      CHECK(!g_r7_mismatches);
   }

   std::puts("PASS host controls: callback negotiation, Flush/Present/Present1, fail-submit exclusion, R1 balance/unwind, R2 View->Image->Memory order, R3 O(1) liveSlices/OOM, idle retire skips chunk walk, UINT64_MAX & timeout removal, R7 runtime-backed storages return what they reserved (ready, in flight, parked, failed creation, many objects, host OOM)");
   return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="tgd3d-amortized-retirement-") as temp:
    cpp = Path(temp) / "test.cpp"
    exe = Path(temp) / "test"
    cpp.write_text(source)
    subprocess.run(
        [
            os.environ.get("CXX", "clang++"),
            "-std=c++20",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wno-missing-field-initializers",
            "-fsanitize=address,undefined",
            "-pthread",
            "-O1",
            str(cpp),
            "-o",
            str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True, timeout=15)
