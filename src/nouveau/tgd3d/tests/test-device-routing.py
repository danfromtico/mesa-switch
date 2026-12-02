#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Execute production CreateDevice control flow with explicit host substitutes.

This does not emulate Windows ABI or Vulkan. The cross-built contract suite
checks the real Windows declarations; this model covers route/rollback locally.
"""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
source=(root/'tgd3d_device.cpp').read_text()
a=source.index('HRESULT APIENTRY CreateDevice(')
body=source[a:source.index('\n}\n',a)+3]
shim=r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>
#include <cstdio>
using HRESULT=int32_t;
#define APIENTRY
#define S_OK 0
#define E_INVALIDARG (-1)
#define E_OUTOFMEMORY (-2)
#define DXGI_ERROR_UNSUPPORTED (-3)
#define FAILED(v) ((v)<0)
#define D3D11_1_DDI_INTERFACE_VERSION 1u
#define D3DWDDM2_0_DDI_INTERFACE_VERSION 2u
#define D3D10_0_7_DDI_INTERFACE_VERSION 3u
#define TGD3D_TRACE_CREATE_DEVICE 0
#define IS_DXGI_MULTIPLANE_OVERLAY_FUNCTIONS(i,v) false
#define IS_DXGI1_1_BASE_FUNCTIONS(i,v) true
struct Handle {void *pDrvPrivate;};using D3D10DDI_HADAPTER=Handle;
struct RuntimeHandle {void *handle;};
struct Callbacks {void *pfnCreateContextVirtualCb,*pfnEvictCb,*pfnSetErrorCb,*pfnPerformAmortizedProcessingCb;};
struct D3D10DDI_DEVICEFUNCS {};
struct Adapter {struct {bool nvk;int caps;} vk;};
struct Device {Adapter *adapter;RuntimeHandle hRTDevice,hRTCoreLayer;Callbacks kt{},um{};void *performAmortizedProcessing{},*createContextVirtual{},*dxgi{};unsigned interfaceVersion{};int *caps{};bool nvk{};};
struct DeviceSlot {Device *state;};
using Retrieve=void(*)();
struct D3D10DDIARG_CREATEDEVICE {
 Handle hDrvDevice;RuntimeHandle hRTDevice,hRTCoreLayer;
 Callbacks *pKTCallbacks,*pUMCallbacks,*p11UMCallbacks,*pWDDM2_0UMCallbacks;
 D3D10DDI_DEVICEFUNCS *pDeviceFuncs,*p11_1DeviceFuncs,*pWDDM2_0DeviceFuncs;
 struct {void *pDXGIDDIBaseFunctions,*pDXGIDDIBaseFunctions2,*pDXGIDDIBaseFunctions3,*pDXGIDDIBaseFunctions5,*pDXGIBaseCallbacks;} DXGIBaseDDI;
 unsigned Interface,Version,Flags;Retrieve *ppfnRetrieveSubObject;
};
static unsigned initialized,released,tables;static bool used_runtime,allowed_independent,fail_init;
static Adapter *A(Handle h){return static_cast<Adapter*>(h.pDrvPrivate);}
static bool device_interface(Adapter*,unsigned,unsigned,unsigned){return true;}
static unsigned GetEnvironmentVariableW(const wchar_t*,wchar_t*,unsigned){return 0;}
template<class... T> static void trace(T...){}
static void runtime_copy_callbacks(Callbacks *d,const Callbacks *s){*d=*s;}
static HRESULT initialize_graphics_device(Device *d,bool runtime,bool independent){
 ++initialized;used_runtime=runtime;allowed_independent=independent;
 if(fail_init || (runtime && !d->createContextVirtual && !d->kt.pfnCreateContextVirtualCb))return DXGI_ERROR_UNSUPPORTED;
 return S_OK;
}
static void release_device(DeviceSlot *slot){delete slot->state;slot->state=nullptr;++released;}
static void RetrieveSubObject(){}
static void device_fill_table11(void*){++tables;}
static void device_fill_table20(void*){++tables;}
static void device_fill_table(void*){++tables;}
static void resource_fill_table(void*){}
static void state_fill_table(void*){}
static void shader_fill_table(void*){}
static void draw_fill_table(void*){}
static void query_fill_table(void*){}
static void dxgi_fill_presentation12(void*,bool){}
static void dxgi_fill_presentation14(void*){}
static void dxgi_fill_table(void*,bool){}
'''
tests=r'''
int main(){
 for(bool native:{false,true})for(unsigned version:{1u,2u,3u})for(unsigned failure=0;failure<3;++failure){
  Adapter adapter{};adapter.vk.nvk=native;
  Callbacks cb{(void*)1,(void*)2,(void*)3,(void*)4};D3D10DDI_DEVICEFUNCS table{};DeviceSlot slot{};Retrieve retrieve=nullptr;
  D3D10DDIARG_CREATEDEVICE a{};a.hDrvDevice={&slot};a.hRTDevice={(void*)4};a.hRTCoreLayer={(void*)5};
  a.pKTCallbacks=a.pUMCallbacks=a.p11UMCallbacks=a.pWDDM2_0UMCallbacks=&cb;
  a.pDeviceFuncs=a.p11_1DeviceFuncs=a.pWDDM2_0DeviceFuncs=&table;
  a.DXGIBaseDDI={(void*)1,(void*)1,(void*)1,(void*)1,(void*)1};a.Interface=version;a.ppfnRetrieveSubObject=&retrieve;
  initialized=released=tables=0;used_runtime=allowed_independent=false;fail_init=failure==1;
  if(failure==2)cb.pfnCreateContextVirtualCb=nullptr;
  HRESULT hr=CreateDevice({&adapter},&a);
  bool early=version==2 && failure==2;
  bool fails=early || failure==1 || (native && failure==2);
  assert((hr<0)==fails);
  if(early)assert(!initialized&&!slot.state&&!tables);
  else{
   assert(initialized==1 && used_runtime==native && allowed_independent==(native&&(version==1||version==3)));
   if(fails)assert(released==1&&!slot.state&&!tables);
   else{assert(slot.state&&tables==1);assert(slot.state->hRTDevice.handle==(void*)4);assert(slot.state->performAmortizedProcessing==(version==3?nullptr:(void*)4));release_device(&slot);}
  }
 }
 puts("PASS: production CreateDevice native DDI11.1/WDDM2/legacy routes, generic path, callback rejection and initialization rollback (18 host controls)");
}
'''
with tempfile.TemporaryDirectory() as temp:
 out=Path(temp);c=out/'routing.cpp';c.write_text('#include <initializer_list>\n'+shim+body+tests)
 subprocess.run(['c++','-std=c++17','-O2','-Wall','-Wextra','-Werror',str(c),'-o',str(out/'routing')],check=True)
 subprocess.run([str(out/'routing')],check=True)
