#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Execute production adapter admission with host ABI/Vulkan loader substitutes."""
from pathlib import Path
import subprocess, tempfile

root = Path(__file__).resolve().parents[1]
source = (root/'tgd3d_entry.cpp').read_text()
start = source.index('HRESULT tgd3d::open_native_adapter(')
body = source[start:source.index('\n}\n', start)+3].replace('tgd3d::open_native_adapter', 'open_native_adapter', 1)
shim = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <new>
#include <initializer_list>
using HRESULT=int32_t; using HANDLE=void*; using LPCWSTR=const wchar_t*;
#define S_OK 0
#define E_INVALIDARG (-1)
#define E_OUTOFMEMORY (-2)
#define DXGI_ERROR_UNSUPPORTED (-3)
#define FAILED(h) ((h)<0)
#define TG_GPU_ADAPTER_ABI 1u
#define TG_GPU_ADAPTER_LUID_VALID 1u
#define TG_GPU_ADAPTER_NATIVE_SUBMIT 2u
#define TG_GPU_MEMORY_BUDGET_BYTES (uint64_t(512)*1024*1024)
#define TGD3D_TRACE_ADAPTER_INFO 1
#define TGD3D_TRACE_VULKAN 2
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4
#define HRESULT_FROM_WIN32(v) (-(v))
struct tg_gpu_adapter_info {unsigned version,size,flags,vendor,chipset,reserved,luid_low;int luid_high;uint64_t memory_budget_bytes;};
struct D3DDDICB_QUERYADAPTERINFO {void *pPrivateDriverData;unsigned PrivateDriverDataSize;};
using Query=HRESULT(*)(HANDLE,D3DDDICB_QUERYADAPTERINFO*);
struct D3DDDI_ADAPTERCALLBACKS {Query pfnQueryAdapterInfoCb;};
static tg_gpu_adapter_info returned;
static unsigned opened,closed,live,referenced;static HRESULT query_status,open_status;static bool ref_ok;
struct Adapter {
 struct Vulkan {struct Caps {unsigned formatA8{},maintenance5{},apiVersion{};} caps;bool nvk{true};const char *failure="";
  HRESULT open(uint64_t luid){assert(luid==7);++opened;return open_status;}
  void close(){++closed;}
 } vk;
 HANDLE hRTAdapter{},umdReference{};const D3DDDI_ADAPTERCALLBACKS *callbacks{};tg_gpu_adapter_info info{};uint64_t luid{};
 bool desktopMpo3Ddi{};
 Adapter(){++live;}~Adapter(){--live;}
};
// Admission controls run as an ordinary client.
static bool is_system_dwm(){return false;}
static bool query_desktop_mpo3_ddi(uint64_t){assert(false);return false;}
template<class... A> static void trace(A...){}
static void trace_message(const char*){}
static void CloseAdapter(){}
static bool GetModuleHandleExW(unsigned flags,LPCWSTR p,HANDLE *out){assert(flags==4 && p);++referenced;*out=(void*)1;return ref_ok;}
static int GetLastError(){return 4;}
static HRESULT query(HANDLE h,D3DDDICB_QUERYADAPTERINFO *a){
 assert(h==(void*)1 && a->PrivateDriverDataSize==sizeof(returned));
 auto *out=static_cast<tg_gpu_adapter_info*>(a->pPrivateDriverData);assert(out->version==1 && out->size==sizeof(returned));
 *out=returned;return query_status;
}
static void reset(unsigned chip){
 assert(live==0);opened=closed=referenced=0;query_status=open_status=0;ref_ok=true;
 returned={1,sizeof(returned),3,0x10de,chip,0,7,0,TG_GPU_MEMORY_BUDGET_BYTES};
}
'''
tests = r'''
int main(){
 D3DDDI_ADAPTERCALLBACKS cb{query};unsigned cases=0;
 for(unsigned chip:{0x12bu,0x12eu}){
  for(unsigned failure=0;failure<14;++failure){
   reset(chip);Adapter *adapter=nullptr;
   switch(failure){
    case 1:returned.vendor=0x1234;break;
    case 2:returned.flags=1;break;
    case 3:returned.version=2;break;
    case 4:--returned.size;break;
    case 5:returned.reserved=1;break;
    case 6:returned.memory_budget_bytes=0;break;
    case 7:++returned.memory_budget_bytes;break;
    case 8:returned.luid_low=0;break;
    case 9:returned.chipset=0x12c;break;
    case 10:query_status=-8;break;
    case 11:open_status=-9;break;
    case 12:ref_ok=false;break;
    case 13:cb.pfnQueryAdapterInfoCb=nullptr;break;
   }
   HRESULT h=open_native_adapter((void*)1,&cb,&adapter);
   if(!failure){assert(h==0 && adapter && opened==1 && live==1 && referenced==1);assert(adapter->info.chipset==chip);delete adapter;}
   else {assert(h<0 && !adapter && !live);if(failure==11)assert(opened==1&&!referenced);else if(failure==12)assert(opened==1&&closed==1&&referenced==1);else assert(!opened&&!referenced);}
   cb.pfnQueryAdapterInfoCb=query;++cases;
  }
 }
 puts("PASS: production T210/T210B01 native adapter admission, invalid identities/ABI/callbacks and loader rollback (28 host controls)");
 assert(cases==28);
}
'''
with tempfile.TemporaryDirectory(prefix='tgd3d-adapter-') as tmp:
    out = Path(tmp)
    (out/'test.cpp').write_text(shim+body+tests)
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',str(out/'test.cpp'),'-o',str(out/'test')],check=True)
    subprocess.run([str(out/'test')],check=True)
