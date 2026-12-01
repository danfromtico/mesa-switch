/* SPDX-License-Identifier: MIT
 * Actual error boundary, KMT wait and tgd3d CPU wait with event/runtime APIs
 * substituted. No KMT call or Windows handle is created on the host. */
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "windows.h"
#include "vulkan/vulkan_core.h"
#include "util/u_win32_error.h"
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #x); std::abort(); } } while (0)
#define TG_KMT_TIMEOUT ((LONG)0x102)
#define TG_KMT_NO_MEMORY ((LONG)0xc0000017)
#define TG_KMT_NO_VIDEO_MEMORY ((LONG)0xc01e0100)
#define TG_KMT_DEVICE_REMOVED ((LONG)0xc00002b6)
struct vk_object_base {};
static char diagnostic[256];
static VkResult errorf(VkResult result, const char *fmt, ...) {
   va_list args; va_start(args,fmt); std::vsnprintf(diagnostic,sizeof(diagnostic),fmt,args); va_end(args); return result;
}
#define vk_errorf(log,result,...) errorf(result,__VA_ARGS__)
/* @source src/nouveau/vulkan/nvkmd/windows/nvkmd_windows.c:nvkmd_windows_status */

static DWORD last_error, event_error, wait_error, wait_result;
static LONG native_result;
static int events, closed, waits;
static uint64_t fence_value;
DWORD GetLastError(void) { return last_error; }
void SetLastError(DWORD error) { last_error = error; }
static HANDLE CreateEventW(void *attr, BOOL manual, BOOL initial, void *name) {
   if (event_error) { last_error = event_error; return nullptr; }
   ++events; return &events;
}
static DWORD WaitForSingleObject(HANDLE event, DWORD timeout) {
   ++waits; last_error = wait_error;
   if (wait_result == WAIT_OBJECT_0) fence_value = 1;
   return wait_result;
}
static BOOL CloseHandle(HANDLE event) { CHECK(events == 1); --events; ++closed; last_error = 999; return TRUE; }
struct tg_kmt_device { uint32_t handle; };
struct D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU {
   uint32_t hDevice, ObjectCount; const uint32_t *ObjectHandleArray; const uint64_t *FenceValueArray;
   HANDLE hAsyncEvent; struct { bool WaitAny; } Flags;
};
static LONG D3DKMTWaitForSynchronizationObjectFromCpu(const D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *args) { return native_result; }
/* @source src/nouveau/vulkan/nvkmd/windows/kmt_native.c:tg_kmt_wait_fences */

using HRESULT = int32_t; using UINT64 = uint64_t;
#define SUCCEEDED(x) ((HRESULT)(x) >= 0)
#define FAILED(x) ((HRESULT)(x) < 0)
#define E_OUTOFMEMORY ((HRESULT)0x8007000e)
#define E_INVALIDARG ((HRESULT)0x80070057)
#define E_FAIL ((HRESULT)0x80004005)
#define D3DDDIERR_OUTOFVIDEOMEMORY ((HRESULT)0x8876017c)
#define D3DDDIERR_DEVICEREMOVED ((HRESULT)0x88760870)
#define DXGI_ERROR_UNSUPPORTED ((HRESULT)0x887a0004)
#define DXGI_ERROR_DEVICE_REMOVED ((HRESULT)0x887a0005)
#define DXGI_ERROR_DEVICE_RESET ((HRESULT)0x887a0007)
#define HRESULT_FROM_WIN32(x) ((HRESULT)((x) ? 0x80070000u | ((x) & 0xffffu) : 0))
#define MemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
enum { TGD3D_TRACE_RUNTIME_TRANSPORT = 22 };
static HRESULT trace_hr; static uint64_t trace_op, trace_error;
static void trace(int event,HRESULT hr,uint64_t op,uint64_t error) { trace_hr=hr;trace_op=op;trace_error=error; }
struct D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU {
   uint32_t ObjectCount; const uint32_t *ObjectHandleArray; const UINT64 *FenceValueArray; HANDLE hAsyncEvent;
};
static HRESULT runtime_result;
static HRESULT wait_callback(HANDLE device, D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *args) { return runtime_result; }
struct Device {
   struct { HRESULT (*pfnWaitForSynchronizationObjectFromCpuCb)(HANDLE,D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *); } kt;
   struct { HANDLE handle; } hRTDevice;
};
struct RuntimeQueueState { Device *device; };
struct RuntimeSubmitFence { uint32_t handle; const volatile UINT64 *value; unsigned refs; };
static RuntimeSubmitFence fence{1,&fence_value,1};
static RuntimeSubmitFence *fence_ref(RuntimeQueueState *state,void *token) {
   if (token != &fence) return nullptr; ++fence.refs; return &fence;
}
static void release_fence(void *state,void *token) { CHECK(token==&fence && fence.refs==2); --fence.refs; }
/* @source src/nouveau/tgd3d/tgd3d_runtime_queue.cpp:result */
/* @source src/nouveau/tgd3d/tgd3d_runtime_queue.cpp:wait_win32_error */
/* @source src/nouveau/tgd3d/tgd3d_runtime_queue.cpp:wait_cpu_result */
/* @source src/nouveau/tgd3d/tgd3d_runtime_queue.cpp:wait_cpu */

int main() {
   const DWORD oom[] = {8,14,1450,1451,1452,1453,1454,1455,1816};
   for (DWORD error:oom) CHECK(nvkmd_windows_status(nullptr,"test",util_win32_error_to_ntstatus(error),VK_ERROR_UNKNOWN)==VK_ERROR_OUT_OF_HOST_MEMORY);
   const uint32_t nt_oom[] = {0xc0000007,0xc0000017,0xc0000044,0xc000009a,0xc00000a1,0xc000012c,0xc000012d};
   for (uint32_t status:nt_oom) CHECK(nvkmd_windows_status(nullptr,"test",(LONG)status,VK_ERROR_UNKNOWN)==VK_ERROR_OUT_OF_HOST_MEMORY);
   CHECK(nvkmd_windows_status(nullptr,"test",(LONG)0xc0000022,VK_ERROR_OUT_OF_DEVICE_MEMORY)==VK_ERROR_UNKNOWN);
   CHECK(nvkmd_windows_status(nullptr,"test",(LONG)0xc0000008,VK_ERROR_INVALID_EXTERNAL_HANDLE)==VK_ERROR_INVALID_EXTERNAL_HANDLE);
   CHECK(nvkmd_windows_status(nullptr,"test",TG_KMT_DEVICE_REMOVED,VK_ERROR_UNKNOWN)==VK_ERROR_DEVICE_LOST);
   CHECK(nvkmd_windows_status(nullptr,"test",TG_KMT_NO_VIDEO_MEMORY,VK_ERROR_UNKNOWN)==VK_ERROR_OUT_OF_DEVICE_MEMORY);
   CHECK(nvkmd_windows_status(nullptr,"test",TG_KMT_TIMEOUT,VK_ERROR_UNKNOWN)==VK_TIMEOUT);
   CHECK(nvkmd_windows_status(nullptr,"test",util_win32_error_to_ntstatus(0),VK_ERROR_OUT_OF_HOST_MEMORY)==VK_ERROR_UNKNOWN);
   tg_kmt_device device{1}; uint32_t handle=1; uint64_t value=1;
   event_error=ERROR_ACCESS_DENIED;
   CHECK(tg_kmt_wait_fences(&device,1,&handle,&value,false,1)==util_win32_error_to_ntstatus(ERROR_ACCESS_DENIED));
   CHECK(!events && !closed && !waits);
   event_error=0; wait_result=WAIT_FAILED; wait_error=ERROR_INVALID_HANDLE;
   CHECK(tg_kmt_wait_fences(&device,1,&handle,&value,false,1)==util_win32_error_to_ntstatus(ERROR_INVALID_HANDLE));
   CHECK(!events && closed==1);
   Device runtime{{wait_callback},{nullptr}}; RuntimeQueueState state{&runtime};
   for (unsigned mode=0;mode<5;++mode) {
      fence_value=0; event_error=mode==0?ERROR_ACCESS_DENIED:mode==1?ERROR_NOT_ENOUGH_MEMORY:0;
      wait_result=mode==2?WAIT_FAILED:mode==3?WAIT_TIMEOUT:WAIT_OBJECT_0; wait_error=ERROR_INVALID_HANDLE;
      VkResult expected=mode==0||mode==2?VK_ERROR_UNKNOWN:mode==1?VK_ERROR_OUT_OF_HOST_MEMORY:mode==3?VK_TIMEOUT:VK_SUCCESS;
      CHECK(wait_cpu(&state,&fence,1,1)==expected && fence.refs==1 && !events);
      if (mode<3) CHECK(FAILED(trace_hr) && trace_error==(mode==2?wait_error:event_error) && trace_op==(uint64_t(mode==2?8:7)<<32));
   }
   /* The CPU-wait DDI mapping is separate from the general submit/queue
    * mapping: unknown and permission failures must not become device loss. */
   CHECK(result(E_FAIL)==VK_ERROR_DEVICE_LOST);
   CHECK(result(E_INVALIDARG)==VK_ERROR_FEATURE_NOT_PRESENT);
   const struct { HRESULT hr; VkResult expected; } cpu_failures[] = {
      {E_FAIL, VK_ERROR_UNKNOWN},
      {E_OUTOFMEMORY, VK_ERROR_OUT_OF_HOST_MEMORY},
      {D3DDDIERR_OUTOFVIDEOMEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY},
      {D3DDDIERR_DEVICEREMOVED, VK_ERROR_DEVICE_LOST},
      {DXGI_ERROR_DEVICE_REMOVED, VK_ERROR_DEVICE_LOST},
      {DXGI_ERROR_DEVICE_RESET, VK_ERROR_DEVICE_LOST},
      {E_INVALIDARG, VK_ERROR_UNKNOWN},
      {HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED), VK_ERROR_UNKNOWN},
   };
   for (const auto &failure:cpu_failures) {
      fence_value=0; event_error=0; runtime_result=failure.hr;
      const int closed_before=closed;
      CHECK(wait_cpu(&state,&fence,1,1)==failure.expected && fence.refs==1 && !events);
      CHECK(closed==closed_before+1);
      CHECK(trace_hr==failure.hr && trace_op==(uint64_t(9)<<32) &&
            trace_error==(uint32_t)failure.hr);
   }
   runtime_result=0;
   fence_value=UINT64_MAX; CHECK(wait_cpu(&state,&fence,1,1)==VK_ERROR_DEVICE_LOST && fence.refs==1);
   std::puts("PASS Win32 errors: 9 Win32 + 7 NT OOM classes; permission/handle/removal/timeout, KMT and runtime cleanup");
}
