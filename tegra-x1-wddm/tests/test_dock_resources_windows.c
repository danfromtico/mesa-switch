/* Actual WDK resource descriptors and production acquisition/cleanup. */
#include "../windows/resources.h"
#include "../platform/t214_dc.h"
#include <ntimage.h>
__declspec(dllimport) __declspec(noreturn) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) int __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
static ULONG_PTR cookie=0x2b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={.Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&cookie};
#define CHECK(x) do{if(!(x))ExitProcess(__LINE__);}while(0)
void *memset(void*p,int v,size_t n){UCHAR*d=p;while(n--)*d++=(UCHAR)v;return p;}
void *memcpy(void*p,const void*s,size_t n){UCHAR*d=p;const UCHAR*a=s;while(n--)*d++=*a++;return p;}
static TG_GPU_RESOURCES resources;
static _Alignas(8) UCHAR storage[8192];
static ULONG memory[64][4096],base[64],maps,live,fail_base,fail_unmap,chip,odm;
static BOOLEAN used[64],null_success;
static PCM_PARTIAL_RESOURCE_LIST list;
static const ULONG dock[][3]={
#define DOCK(n,b,s,w) {b,s,w},
 T210_DOCK_RESOURCES(DOCK)
#undef DOCK
};
static const ULONG nvdec[][3]={
#define NV(n,b,s,w) {b,s,w},
 T214_NVDEC_RESOURCES(NV)
#undef NV
};
static CM_PARTIAL_RESOURCE_DESCRIPTOR *add(ULONG b,ULONG size,BOOLEAN writable){
 CM_PARTIAL_RESOURCE_DESCRIPTOR *r=&list->PartialDescriptors[list->Count++];
 r->Type=CmResourceTypeMemory;r->ShareDisposition=CmResourceShareDeviceExclusive;
 r->u.Memory.Start.QuadPart=b;r->u.Memory.Length=size;r->Flags=writable?0:CM_RESOURCE_MEMORY_READ_ONLY;return r;
}
static CM_PARTIAL_RESOURCE_DESCRIPTOR *find(ULONG b){for(ULONG i=0;i<list->Count;++i)if(list->PartialDescriptors[i].Type==CmResourceTypeMemory&&list->PartialDescriptors[i].u.Memory.Start.QuadPart==b)return &list->PartialDescriptors[i];return NULL;}
static VOID remove_memory(ULONG b){CM_PARTIAL_RESOURCE_DESCRIPTOR *r=find(b);CHECK(r);ULONG i=(ULONG)(r-list->PartialDescriptors);for(;i+1<list->Count;++i)list->PartialDescriptors[i]=list->PartialDescriptors[i+1];--list->Count;}
static VOID boot(ULONG *r){
 r[T214_DC_COMMAND]=T214_DC_MODE_CONTINUOUS;r[T214_DC_OUTPUT_OPTIONS]=T214_DC_DSI_ENABLE;
 r[T214_DC_ACTIVE_SIZE]=T214_DC_PANEL_ACTIVE;r[T214_DC_SYNC_WIDTH]=T214_DC_PANEL_SYNC;
 r[T214_DC_BACK_PORCH]=T214_DC_PANEL_BACK;r[T214_DC_FRONT_PORCH]=T214_DC_PANEL_FRONT;
 r[T214_DC_WIN_A_OPTIONS]=T214_DC_WIN_ENABLE;r[T214_DC_WIN_A_COLOR]=T214_DC_COLOR_BGRA8888;
 r[T214_DC_WIN_A_SIZE]=T214_DC_PANEL_ACTIVE;r[T214_DC_WIN_A_PRESCALED]=T214_DC_PANEL_PRESCALED;
 r[T214_DC_WIN_A_DDA]=T214_DC_DDA_IDENTITY;r[T214_DC_WIN_A_STRIDE]=T214_DC_PANEL_PITCH;r[T214_DC_WIN_A_ADDR]=T214_GPU_POST_FB_BASE;
}
static NTSTATUS APIENTRY info(HANDLE h,DXGK_DEVICE_INFO *out){CHECK(h==(HANDLE)1);out->TranslatedResourceList=(PCM_RESOURCE_LIST)storage;return STATUS_SUCCESS;}
static NTSTATUS APIENTRY map(HANDLE h,PHYSICAL_ADDRESS physical,ULONG bytes,BOOLEAN io,BOOLEAN user,MEMORY_CACHING_TYPE cache,PVOID *out){
 CHECK(h==(HANDLE)1&&!io&&!user&&cache==MmNonCached&&find((ULONG)physical.QuadPart)&&bytes==find((ULONG)physical.QuadPart)->u.Memory.Length);
 if(physical.QuadPart==fail_base){*out=NULL;return null_success?STATUS_SUCCESS:STATUS_INSUFFICIENT_RESOURCES;}
 for(ULONG i=0;i<maps;++i)CHECK(!used[i]||base[i]!=(ULONG)physical.QuadPart);
 CHECK(maps<64);ULONG k=maps++;base[k]=(ULONG)physical.QuadPart;used[k]=TRUE;++live;*out=memory[k];memset(memory[k],0,sizeof(memory[k]));
 if(base[k]==0x70000804)memory[k][0]=chip;if(base[k]==T214_GPU_ODM4_BASE)memory[k][0]=odm;
 if(base[k]==T214_GPU_DC_BASE)boot(memory[k]);return STATUS_SUCCESS;
}
static NTSTATUS APIENTRY unmap(HANDLE h,PVOID p){CHECK(h==(HANDLE)1);for(ULONG i=0;i<maps;++i)if(p==memory[i]){CHECK(used[i]);if(base[i]==fail_unmap)return STATUS_UNSUCCESSFUL;used[i]=FALSE;--live;return STATUS_SUCCESS;}ExitProcess(__LINE__);}
static const DXGKRNL_INTERFACE dxgk={.DeviceHandle=(HANDLE)1,.DxgkCbGetDeviceInformation=info,.DxgkCbMapMemory=map,.DxgkCbUnmapMemory=unmap};
static VOID init(BOOLEAN with_dock,BOOLEAN with_nvdec,BOOLEAN with_dsi){
 CHECK(!live);memset(&resources,0,sizeof(resources));memset(storage,0,sizeof(storage));memset(used,0,sizeof(used));maps=fail_base=fail_unmap=0;null_success=FALSE;chip=0x2120;odm=0x40000;
 ((PCM_RESOURCE_LIST)storage)->Count=1;list=&((PCM_RESOURCE_LIST)storage)->List[0].PartialResourceList;
 add(T214_GPU_REG_BASE,T214_GPU_REG_SIZE,TRUE);add(T214_GPU_BAR1_BASE,T214_GPU_BAR1_SIZE,TRUE);add(T214_GPU_AUX_BASE,T214_GPU_AUX_SIZE,TRUE);
#define CORE(b,s) add(b,s,TRUE);
 T214_GPU_EXTRA_RESOURCES(CORE)
#undef CORE
 add(T214_GPU_LIC_BASE,T214_GPU_LIC_SIZE,TRUE);add(T214_GPU_POST_FB_BASE,T214_GPU_POST_FB_SIZE,TRUE);add(T214_GPU_DC_BASE,T214_GPU_DC_SIZE,TRUE);
 if(with_dock||with_dsi)add(T214_GPU_ODM4_BASE,4,FALSE);if(with_dsi)add(T214_GPU_DSIA_BASE,T214_GPU_DSIA_SIZE,TRUE);
 if(with_dock)for(ULONG i=0;i<TgDockApertureCount;++i)add(dock[i][0],dock[i][1],(BOOLEAN)dock[i][2]);
 if(with_nvdec)for(ULONG i=0;i<TgNvdecApertureCount;++i)if(!find(nvdec[i][0]))add(nvdec[i][0],nvdec[i][1],(BOOLEAN)nvdec[i][2]);
 for(ULONG i=0;i<(with_dock?4u:3u);++i){CM_PARTIAL_RESOURCE_DESCRIPTOR*r=&list->PartialDescriptors[list->Count++];r->Type=CmResourceTypeInterrupt;r->ShareDisposition=CmResourceShareDeviceExclusive;r->u.Interrupt.Vector=0x200+i;r->u.Interrupt.Level=5;r->u.Interrupt.Affinity=1;}
}
static VOID clear(void){CHECK(TgGpuReleaseResources(&dxgk,&resources)==STATUS_SUCCESS&&!live&&!resources.DockAvailable);}
void start(void){
 for(ULONG b=0;b<4;++b)if(b!=1)for(ULONG n=0;n<2;++n){init(TRUE,(BOOLEAN)n,b==3);chip=b==0?0x2110:0x2120;odm=b==0?4:b==2?0x10000:0x40000;
  CHECK(TgGpuAcquireResources(&dxgk,&resources)==STATUS_SUCCESS&&resources.DockAvailable&&resources.DockBoard==b&&resources.AulaBrightness==(b==3));
  CHECK(resources.PanelAvailable&&resources.DisplayRegisters&&resources.LicMapping&&resources.Lic.u.Memory.Length==T214_GPU_LIC_SIZE);
  CHECK(TgGpuDockRegister(&resources,0x6000655c,FALSE)&&!TgGpuDockRegister(&resources,0x6000655c,TRUE));
  CHECK(!TgGpuDockRegister(&resources,0x600060e0,TRUE)&&TgGpuDockRegister(&resources,0x60006290,TRUE));
  if(n){CHECK(resources.DockMapping[TgDockPmc]==resources.NvdecMapping[TgNvdecPmc]&&!(resources.DockOwnedMaps&(1u<<TgDockPmc)));}clear();
 }
 /* Incomplete, duplicate, wrong-access and bad-IRQ bundles fail before MMIO. */
 for(ULONG c=0;c<4;++c){init(TRUE,FALSE,FALSE);if(c==0)remove_memory(0x54580000);if(c==1)add(0x54580000,0x40000,TRUE);if(c==2)find(0x70019244)->Flags=0;if(c==3)--list->Count;CHECK(TgGpuAcquireResources(&dxgk,&resources)==STATUS_DEVICE_CONFIGURATION_ERROR&&!maps);}
 init(TRUE,FALSE,FALSE);odm=0x20000;CHECK(TgGpuAcquireResources(&dxgk,&resources)==STATUS_DEVICE_CONFIGURATION_ERROR&&!live);
 /* The Hoag panel+LIC profile has no DC-B/AUX/DSI resource to access. */
 init(FALSE,FALSE,FALSE);odm=0x20000;
 CHECK(TgGpuAcquireResources(&dxgk,&resources)==STATUS_SUCCESS&&resources.PanelAvailable&&
       resources.DisplayRegisters&&resources.LicMapping&&!resources.DockAvailable&&!resources.AulaBrightness&&
       !TgGpuDockRegister(&resources,0x54240000,TRUE)&&!TgGpuDockRegister(&resources,0x54040000,FALSE));clear();
 /* A malformed optional decoder remains optional on the old Lite profile. */
 init(FALSE,TRUE,FALSE);find(0x60006298)->u.Memory.Length=4;CHECK(TgGpuAcquireResources(&dxgk,&resources)==STATUS_SUCCESS&&!resources.DockAvailable&&resources.NvdecInfo.status==TG_NVDEC_RESOURCES_INVALID);clear();
 ULONG failures=0;
 for(ULONG n=0;n<2;++n)for(ULONG i=0;i<TgDockApertureCount;++i){init(TRUE,FALSE,FALSE);fail_base=dock[i][0];null_success=(BOOLEAN)n;CHECK(TgGpuAcquireResources(&dxgk,&resources)!=STATUS_SUCCESS&&!live&&!resources.DockAvailable);++failures;}
 init(TRUE,FALSE,FALSE);CHECK(TgGpuAcquireResources(&dxgk,&resources)==STATUS_SUCCESS);fail_unmap=0x54580000;CHECK(TgGpuReleaseResources(&dxgk,&resources)==STATUS_UNSUCCESSFUL&&live==1&&resources.DockMapping[TgDockSor]);CHECK(TgGpuAcquireResources(&dxgk,&resources)==STATUS_INVALID_DEVICE_STATE);fail_unmap=0;clear();CHECK(failures==42);
 const char text[]="PASS: actual WDK dock resources, 3 boards, shared NVDEC maps once, old Lite optional-decoder semantics, incomplete/invalid/IRQ/board rejection, 42 map failures and retained unmap retry (CPU model)\r\n";
 ULONG written;WriteFile(GetStdHandle((ULONG)-11),text,sizeof(text)-1,&written,NULL);ExitProcess(0);
}
