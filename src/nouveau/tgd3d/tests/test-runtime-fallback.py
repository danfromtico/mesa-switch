#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise production queue admission and graphics initialization together.

This checks callback compatibility/rollback, not Windows or GPU execution.
"""
from pathlib import Path
import subprocess, tempfile
root=Path(__file__).resolve().parents[1]
def function(file,start,end):
 s=(root/file).read_text();a=s.index(start);return s[a:s.index(end,a)]
prepare=function('tgd3d_runtime_queue.cpp','HRESULT runtime_queue_prepare(', '\nHRESULT runtime_queue_finish(')
initialize=function('tgd3d_device.cpp','HRESULT initialize_graphics_device(', '\nHRESULT APIENTRY CreateDevice(')
runtime_header=root.parents[1]/'vulkan/util/vk_wsi_win32_runtime.h'
runtime_version=next(line for line in runtime_header.read_text().splitlines()
                     if line.startswith('#define WSI_WIN32_RUNTIME_VERSION '))
shim=runtime_version+r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <new>
using HRESULT=int32_t;using VkResult=int;using UINT=unsigned;
#define S_OK 0
#define E_PENDING (-1)
#define E_INVALIDARG (-2)
#define E_OUTOFMEMORY (-3)
#define DXGI_ERROR_UNSUPPORTED (-4)
#define DXGI_ERROR_INVALID_CALL (-5)
#define E_FAIL (-6)
#define SUCCEEDED(x) ((x)>=0)
#define FAILED(x) ((x)<0)
#define VK_SUCCESS 0
#define VK_ERROR_OUT_OF_HOST_MEMORY (-1)
#define D3DWDDM2_0_DDI_INTERFACE_VERSION 2
#define D3D11_1_DDI_INTERFACE_VERSION 1
#define D3D10_0_7_DDI_INTERFACE_VERSION 3
#define D3D9_RUNTIME_INTERFACE 4
#define TGD3D_TRACE_DEVICE_STAGE 1
#define TGD3D_TRACE_RUNTIME_TRANSPORT 2
#define TGD3D_TRACE_CREATE_DEVICE 3
struct Device;
struct wsi_win32_runtime {unsigned version;void *state,*device;void(*ops[11])();};
struct RuntimeQueueState {Device *device;};
static void create_context(){}static void destroy_context(){}static void submit(){}static void gpu_sync(){}
static void create_fence(){}static void retain_fence(){}static void release_fence(){}static void wait_cpu(){}static void signal_cpu(){}static void quiesce(){}
static void submit_payload(){}
struct Callbacks {void *pfnCreateContextVirtualCb,*pfnDestroyContextCb,*pfnSubmitCommandCb,
 *pfnCreateSynchronizationObject2Cb,*pfnDestroySynchronizationObjectCb,*pfnWaitForSynchronizationObjectFromGpuCb,
 *pfnSignalSynchronizationObjectFromGpuCb,*pfnWaitForSynchronizationObjectFromCpuCb,*pfnSignalSynchronizationObjectFromCpuCb;};
struct Caps{bool formatA8;};
static unsigned vk_calls,late_calls;static bool adopted;static VkResult vk_result;static HRESULT context_result;
struct Adapter{struct Vk {VkResult createDevice(void**,int*,void**,wsi_win32_runtime *p){++vk_calls;adopted=p!=nullptr;return vk_result;}}vk;};
struct Device {Adapter *adapter;Callbacks kt;unsigned interfaceVersion;bool nvk;
 struct {void *handle;}hRTDevice,hRTCoreLayer;void *createContextVirtual;
 RuntimeQueueState *runtimeQueue{};wsi_win32_runtime runtimeTransport{};void *vkdev{},*queue{};int vk{};
 bool runtimeQueueAccepted{},hasA8{};Caps *caps;};
template<class... T>static void trace(T...){}
static HRESULT runtime_device_create(Device*){return context_result;}
static HRESULT sync_create(Device*){++late_calls;return S_OK;}
static HRESULT cmd_create(Device*){++late_calls;return S_OK;}
static HRESULT device_layouts_create(Device*){++late_calls;return S_OK;}
'''
# Flatten the function table initializer without altering admission/ownership logic.
prepare=prepare.replace('create_context, destroy_context, submit, gpu_sync,','{create_context, destroy_context, submit, gpu_sync,').replace('wait_cpu, signal_cpu, quiesce, submit_payload};','wait_cpu, signal_cpu, quiesce, submit_payload}};')
tests=r'''
int main(){unsigned checks=0;
 for(unsigned missing=0;missing<9;++missing)for(bool independent:{false,true}) {
  Adapter a;Caps caps{true};Device d{};d.adapter=&a;d.caps=&caps;d.interfaceVersion=1;d.nvk=true;d.hRTDevice.handle=&d;
  d.kt={(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1};
  switch(missing){case 1:d.kt.pfnSubmitCommandCb=nullptr;break;case 2:d.kt.pfnCreateSynchronizationObject2Cb=nullptr;break;
   case 3:d.kt.pfnDestroySynchronizationObjectCb=nullptr;break;case 4:d.kt.pfnWaitForSynchronizationObjectFromGpuCb=nullptr;break;
   case 5:d.kt.pfnSignalSynchronizationObjectFromGpuCb=nullptr;break;case 6:d.kt.pfnSignalSynchronizationObjectFromCpuCb=nullptr;break;
   case 7:d.kt.pfnDestroyContextCb=nullptr;break;case 8:d.kt.pfnWaitForSynchronizationObjectFromCpuCb=nullptr;break;}
  // runtime_device_create already requires destroy-context and CPU-wait.
  context_result=missing>=7?DXGI_ERROR_UNSUPPORTED:S_OK;vk_result=VK_SUCCESS;vk_calls=late_calls=0;adopted=false;
  HRESULT h=initialize_graphics_device(&d,true,independent);
  bool success=missing<7 && (!missing||independent);
  assert((h==S_OK)==success);assert(vk_calls==(success?1u:0u));assert(late_calls==(success?3u:0u));
  assert(adopted==(missing==0));assert((d.runtimeQueue!=nullptr)==(missing==0));
  if(adopted)assert(d.runtimeTransport.version==2u && d.runtimeTransport.ops[10]==submit_payload);
  delete d.runtimeQueue;++checks;
 }
 // A real context/device failure must not become the compatibility fallback.
 for(unsigned failure=0;failure<3;++failure){
  Adapter a;Caps caps{true};Device d{};d.adapter=&a;d.caps=&caps;d.interfaceVersion=1;d.nvk=true;d.hRTDevice.handle=&d;
  d.kt={(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1,(void*)1};
  context_result=failure==0?E_FAIL:S_OK;vk_result=failure==1?VK_ERROR_OUT_OF_HOST_MEMORY:-2;vk_calls=late_calls=0;
  HRESULT h=initialize_graphics_device(&d,true,true);assert(h==(failure==0?E_FAIL:failure==1?E_OUTOFMEMORY:DXGI_ERROR_UNSUPPORTED));
  assert(!late_calls);delete d.runtimeQueue;++checks;
 }
 printf("PASS: %u production queue-admission/initialization controls; optional DDI11 fallback, complete shared ownership, mandatory callback and GPU errors preserved (host only)\n",checks);
}
'''
with tempfile.TemporaryDirectory()as tmp:
 out=Path(tmp);c=out/'test.cpp';c.write_text('#include <initializer_list>\n'+shim+prepare+initialize+tests)
 subprocess.run(['c++','-std=c++17','-O2','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(c),'-o',str(out/'test')],check=True)
 subprocess.run([str(out/'test')],check=True)
