#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Execute production primary/standard-open/MPO admission with host callbacks.

Like test-adapter-admission.py, this uses explicit ABI/runtime substitutes.
Windows builds exercise the actual WDK declarations; neither is a GPU test.
The unchanged TGSR branch is covered by the full Windows contract executable.
"""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1]
runtime=(root/'tgd3d_runtime.cpp').read_text()
dxgi=(root/'tgd3d_dxgi.cpp').read_text()
def function(text,name):
    begin=text.index(name)
    return text[begin:text.index('\n}',begin)+3]
shared=runtime[runtime.index('HRESULT runtime_shared_open('):runtime.index('\n   if (!args->hKMResource.handle || !args->pPrivateDriverData)')]
shared+='\n   return DXGI_ERROR_UNSUPPORTED; /* TGSR is not this fixture. */\n}\n'
body='\n'.join([function(runtime,'static bool external_primary_extent('),
    function(runtime,'static bool external_primary_supported('),shared,
    function(runtime,'HRESULT runtime_primary_create('),
    'bool runtime_is_primary(const RuntimeResource *p) { return p && p->primary; }',
    function(runtime,'D3DKMT_HANDLE runtime_allocation('),
    function(runtime,'bool runtime_primary_external('),
    function(runtime,'bool runtime_primary_compatible('),
    function(dxgi,'static bool full_rect('),function(dxgi,'static bool scanout_resource('),
    function(dxgi,'bool direct_flip_compatible('),function(dxgi,'static bool mpo_plane(')])
shim=r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#define _Static_assert static_assert
#include "nouveau/vulkan/nvkmd/windows/display_abi.h"
#include "nouveau/vulkan/nvkmd/windows/allocation_abi.h"
using UINT=uint32_t;using LONG=int32_t;using HANDLE=void*;using HRESULT=int32_t;using D3DKMT_HANDLE=uint32_t;
#define S_OK 0
#define E_INVALIDARG (-1)
#define E_OUTOFMEMORY (-2)
#define DXGI_ERROR_UNSUPPORTED (-3)
#define FAILED(h) ((h)<0)
#define SUCCEEDED(h) ((h)>=0)
#define TRUE 1
#define FALSE 0
enum {D3DDDI_ROTATION_IDENTITY=1,D3DDDI_ROTATION_90=2,D3DDDI_ROTATION_180=3,D3DDDI_ROTATION_270=4};
enum {DXGI_DDI_MODE_ROTATION_UNSPECIFIED=0,DXGI_DDI_MODE_ROTATION_IDENTITY=1,DXGI_DDI_MODE_ROTATION_ROTATE90=2,DXGI_DDI_MODE_ROTATION_ROTATE180=3,DXGI_DDI_MODE_ROTATION_ROTATE270=4};
enum {D3DDDIFMT_A8R8G8B8=21,D3DDDIFMT_X8R8G8B8=22,DXGI_FORMAT_B8G8R8A8_UNORM=87,DXGI_FORMAT_B8G8R8X8_UNORM=88};
enum {DXGI_DDI_PRIMARY_OPTIONAL=1,DXGI_DDI_PRIMARY_NONPREROTATED=2,D3D10DDIRESOURCE_TEXTURE2D=3,D3DWDDM2_0_DDI_INTERFACE_VERSION=20};
enum {D3D10_DDI_BIND_SHADER_RESOURCE=8,D3D10_DDI_BIND_RENDER_TARGET=32,D3D10_DDI_BIND_PRESENT=64,D3D10_DDI_USAGE_DEFAULT=0,VK_IMAGE_TYPE_2D=1};
enum {DXGI_DDI_MULTIPLANE_OVERLAY_BLEND_OPAQUE=0,DXGI_DDI_MULIIPLANE_OVERLAY_VIDEO_FRAME_FORMAT_PROGRESSIVE=0,
 DXGI_DDI_MULTIPLANE_OVERLAY_STEREO_FORMAT_MONO=0,DXGI_DDI_MULTIPLANE_OVERLAY_STEREO_FLIP_NONE=0};
struct RECT {LONG left,top,right,bottom;};
struct D3D10DDI_HRTRESOURCE {HANDLE handle;};
struct Mip {UINT TexelWidth,TexelHeight;};
struct Primary {UINT Flags;struct {UINT Rotation,Width,Height;struct {UINT Numerator,Denominator;} RefreshRate;} ModeDesc;UINT VidPnSourceId;};
struct D3D10DDIARG_CREATERESOURCE {Primary *pPrimaryDesc;Mip *pMipInfoList;UINT ResourceDimension,Format,MipLevels,ArraySize;struct {UINT Count,Quality;} SampleDesc;};
struct D3DDDI_OPENALLOCATIONINFO {UINT hAllocation;void *pPrivateDriverData;UINT PrivateDriverDataSize;};
struct D3D10DDIARG_OPENRESOURCE {UINT NumAllocations;D3DDDI_OPENALLOCATIONINFO *pOpenAllocationInfo;UINT PrivateDriverDataSize;struct {HANDLE handle;}hKMResource;};
struct D3DDDICB_QUERYADAPTERINFO {void *pPrivateDriverData;UINT PrivateDriverDataSize;};
struct D3DDDI_ADAPTERCALLBACKS {HRESULT(*pfnQueryAdapterInfoCb)(HANDLE,const D3DDDICB_QUERYADAPTERINFO*);};
struct Adapter {const D3DDDI_ADAPTERCALLBACKS *callbacks{};HANDLE hRTAdapter{};uint64_t luid{7};};
struct D3DDDI_ALLOCATIONINFO2 {void *pPrivateDriverData;UINT PrivateDriverDataSize,VidPnSourceId;struct {bool Primary;}Flags;UINT hAllocation;};
struct D3DDDICB_ALLOCATE {HANDLE hResource;UINT NumAllocations;D3DDDI_ALLOCATIONINFO2 *pAllocationInfo2;HANDLE hKMResource;};
struct Callbacks {HRESULT(*pfnAllocateCb)(HANDLE,D3DDDICB_ALLOCATE*);void *pfnSetDisplayModeCb;};
struct Device {Adapter *adapter;Callbacks kt;bool runtimeQueueAccepted{};UINT interfaceVersion{};HRESULT lost{};};
struct RuntimeResource {bool primary{},associated{},dead{};tg_gpu_primary_allocation_request primary_layout{};
 struct {UINT allocation;}memory;HANDLE device;Callbacks callbacks;};
struct RuntimeSharedDescription {UINT width,height,pitch,format,bind,usage;};
static unsigned live,allocated,deallocated,queries,fault,capability=3;
static HRESULT create_status,allocate_status,ready_status;
static uint64_t ready_bytes;
static HRESULT allocate(HANDLE,D3DDDICB_ALLOCATE *a){++allocated;assert(a->NumAllocations==1&&a->pAllocationInfo2->Flags.Primary);
 a->pAllocationInfo2->hAllocation=0x55;return allocate_status;}
static HRESULT create_owner(Device *d,D3D10DDI_HRTRESOURCE,RuntimeResource **out){
 if(create_status)return create_status;*out=new RuntimeResource();++live;(*out)->callbacks=d->kt;(*out)->device=(void*)1;return S_OK;}
static HRESULT cleanup_failed_create(RuntimeResource *p,HRESULT status){if(p->associated)++deallocated;delete p;--live;return status;}
static HRESULT make_ready(Device*,RuntimeResource*,uint64_t bytes,HANDLE,bool){ready_bytes=bytes;return ready_status;}
template<class...T>static void rt_trace(T...){}
static HRESULT query(HANDLE,const D3DDDICB_QUERYADAPTERINFO *q){
 ++queries;assert(q->PrivateDriverDataSize==168);auto *i=(tg_gpu_adapter_display_info*)q->pPrivateDriverData;
 auto &b=i->engines.resource.base;assert(b.version==1&&b.size==48);
 b.flags=3;b.vendor=0x10de;b.chipset=0x12e;b.luid_low=7;
 if(fault==1)return -9;if(fault==2)return S_OK;
 i->display={TG_DISPLAY_QUERY_ABI,16,TG_DISPLAY_QUERY_DP_SST,capability};
 if(fault==3)i->display.flags=0;if(fault==4)++i->display.version;
 if(fault==5)--i->display.size;if(fault==6)++b.luid_low;
 if(fault==7)i->display.modes=0;if(fault==8)b.flags=1;return S_OK;
}
enum class ResKind {Image,Buffer};
struct Resource {Device *dev;ResKind kind{ResKind::Image};UINT imageType{1};struct {bool image{true};RuntimeResource *runtime;}storage;
 UINT mips{1},arraySize{1},depth{1},format{87},width{},height{},pitch{};};
static Resource *DR(void *p){return (Resource*)p;}
struct DXGI_DDI_PRESENT_MULTIPLANE_OVERLAY {UINT LayerIndex;int Enabled;void *hResource;UINT SubResourceIndex;
 struct {UINT Rotation,Flags;RECT SrcRect,DstRect,ClipRect;UINT Blend,VideoFrameFormat,YCbCrFlags,StereoFormat,StereoFlipMode;}PlaneAttributes;};
'''
tests=r'''
int main(){
 D3DDDI_ADAPTERCALLBACKS cb{query};Adapter adapter{&cb,(void*)1,7};Device dev{&adapter,{allocate,(void*)1}};
 unsigned controls=0;
 for(UINT output:{0u,1u,2u})for(UINT rot=1;rot<=4;++rot)for(UINT flags:{0u,2u}) {
  if(output&&rot!=1)continue;
  UINT storage=flags?1:rot;bool quarter=storage==2||storage==4;
  UINT w=output?(output==1?1280:1920):quarter?1280:720,h=output?(output==1?720:1080):quarter?720:1280;
  Primary primary{};primary.Flags=flags;primary.ModeDesc={rot,output?w:720,output?h:1280,{60,1}};
  Mip mip{w,h};D3D10DDIARG_CREATERESOURCE desc{&primary,&mip,3,87,1,1,{1,0}};
  for(unsigned fail=0;fail<12;++fail) {
   if(!output&&fail&&fail<9)continue;
   fault=fail<9?fail:0;create_status=fail==9?E_OUTOFMEMORY:0;allocate_status=fail==10?E_OUTOFMEMORY:0;ready_status=fail==11?E_OUTOFMEMORY:0;
   unsigned before=allocated;RuntimeResource *p=nullptr;UINT width=0,height=0,pitch=0;
   HRESULT hr=runtime_primary_create(&dev,&desc,{(void*)2},&p,&width,&height,&pitch);
   if(fail){assert(hr<0&&!p&&!live);if(fail<10)assert(allocated==before);}
   else {
    assert(hr==0&&p&&width==w&&height==h&&pitch==w*4&&ready_bytes==uint64_t(w)*h*4);
    assert(p->primary_layout.Rotation==storage&&p->primary_layout.ModeRotation==rot);
    assert(runtime_primary_external(p)==bool(output));
    assert(cleanup_failed_create(p,S_OK)==S_OK&&!live);
   }++controls;
  }
  fault=0;create_status=allocate_status=ready_status=0;
  for(UINT isprimary:{0u,1u}) {
   tg_gpu_primary_allocation_request a{{1,1|(isprimary?2u:0u),uint64_t(w)*h*4},21,{60,1},storage,w,h,w*4,isprimary?rot:0};
   D3DDDI_OPENALLOCATIONINFO ai{0x55,&a,sizeof(a)};D3D10DDIARG_OPENRESOURCE open{1,&ai,0,{(void*)3}};
   RuntimeResource *p=nullptr;RuntimeSharedDescription description{};
   HRESULT hr=runtime_shared_open(&dev,&open,{(void*)2},&p,&description);
   if(!isprimary&&storage!=1){assert(hr==DXGI_ERROR_UNSUPPORTED&&!p);continue;}
   assert(hr==0&&p&&description.width==w&&description.height==h&&description.pitch==w*4);
   if(isprimary) {
    Resource res{};res.dev=&dev;res.storage.runtime=p;res.width=w;res.height=h;res.pitch=w*4;
    assert(direct_flip_compatible(&dev,&res,&res));
    DXGI_DDI_PRESENT_MULTIPLANE_OVERLAY plane{};plane.Enabled=TRUE;plane.hResource=&res;
    plane.PlaneAttributes.Rotation=storage;plane.PlaneAttributes.SrcRect={0,0,(LONG)w,(LONG)h};
    plane.PlaneAttributes.DstRect=plane.PlaneAttributes.ClipRect={0,0,output?(LONG)w:720,output?(LONG)h:1280};
    assert(mpo_plane(&dev,plane));--plane.PlaneAttributes.DstRect.right;assert(!mpo_plane(&dev,plane));
    ++plane.PlaneAttributes.DstRect.right;
    if(output){plane.PlaneAttributes.Rotation=2;assert(!mpo_plane(&dev,plane));}
   }
   cleanup_failed_create(p,0);assert(!live);
   if(output&&(isprimary||w==1920)) {
    for(fault=1;fault<=8;++fault){assert(runtime_shared_open(&dev,&open,{(void*)2},&p,&description)==DXGI_ERROR_UNSUPPORTED&&!p&&!live);++controls;}
    fault=0;
   }
   a.Buffer.bytes+=4;assert(runtime_shared_open(&dev,&open,{(void*)2},&p,&description)==DXGI_ERROR_UNSUPPORTED&&!p);++controls;
  }
 }
 /* A complete old query or an absent Lite capability must retain the old
  * primary opt-out without touching the allocation callback. */
 Primary primary{};primary.ModeDesc={1,1280,720,{60,1}};Mip mip{1280,720};
 D3D10DDIARG_CREATERESOURCE desc{&primary,&mip,3,87,1,1,{1,0}};RuntimeResource *p=nullptr;UINT w,h,pitch;
 unsigned before=allocated;adapter.callbacks=nullptr;
 assert(runtime_primary_create(&dev,&desc,{(void*)2},&p,&w,&h,&pitch)==DXGI_ERROR_UNSUPPORTED&&!p&&allocated==before);
 assert(!live);std::printf("PASS: production primary/Create/Open/MPO extent and capability paths, old-KMD/Lite opt-out, allocation/ready failures and immutable rotation (%u host controls; no Windows/GPU execution)\n",controls);
}
'''
with tempfile.TemporaryDirectory(prefix='tgd3d-display-') as tmp:
    out=Path(tmp);(out/'test.cpp').write_text(shim+body+tests)
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
                    '-I'+str(root.parents[1]),str(out/'test.cpp'),'-o',str(out/'test')],check=True)
    subprocess.run([str(out/'test')],check=True)

    # Exercise the real pfnBlt and copy_color with CPU DDI/backend substitutes.
    legacy = (root/'tgd3d_legacy9_device.cpp').read_text()
    (out/'legacy_blt.inc').write_text('\n'.join(function(legacy, name) for name in (
        'bool valid_rect(', 'HRESULT tgd3d::legacy9::copy_color(', 'HRESULT APIENTRY blt(')))
    (out/'legacy_present.inc').write_text('\n'.join(function(legacy, name) for name in (
        'HRESULT APIENTRY buffer_blt(', 'static HRESULT present_rejected(', 'static HRESULT present_single(',
        'HRESULT APIENTRY present(', 'HRESULT APIENTRY present1(')))
    image = function((root/'tgd3d_resource.cpp').read_text(), 'HRESULT image_create(')
    (out/'image_usage.inc').write_text(image[image.index('ici.usage ='):image.index('ici.sharingMode =')])
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
                    '-I'+str(out),'-I'+str(root.parents[2]/'include'),
                    str(root/'tests/legacy9_blt_host.cpp'),'-o',str(out/'blt')],check=True)
    subprocess.run([str(out/'blt')],check=True)
