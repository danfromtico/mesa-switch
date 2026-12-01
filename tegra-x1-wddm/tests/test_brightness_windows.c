/* SPDX-License-Identifier: MIT
 * Actual WDK brightness interface and DCS backend. IRQ, MMIO and time are
 * explicit CPU substitutes; this is not panel/hardware acceptance.
 */
#include "../windows/adapter.h"
#include <ntimage.h>
__declspec(dllimport) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
static ULONG_PTR cookie=0x2b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={.Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&cookie};
#define CHECK(x) do{if(!(x))ExitProcess(__LINE__);}while(0)
void *memset(void *p,int v,size_t n){UCHAR*d=p;while(n--)*d++=(UCHAR)v;return p;}
void *memcpy(void *p,const void*s,size_t n){UCHAR*d=p;const UCHAR*b=s;while(n--)*d++=*b++;return p;}
KUSER_SHARED_DATA ki_user_shared_data;
static TG_GPU_ADAPTER a;
static ULONG dsi[T214_GPU_DSIA_SIZE/4],dc[T214_GPU_DC_SIZE/4],writes;
static BOOLEAN locked,frames=TRUE;
static NTSTATUS gate_result=STATUS_SUCCESS;
static ULONGLONG frame_due;
static KIRQL irql;
static LONG NTAPI release(PRKMUTEX gate,BOOLEAN wait)
{CHECK(gate==&a.Brightness.Gate&&!wait&&locked);locked=FALSE;return 0;}
static NTSTATUS NTAPI gate(PVOID object,KWAIT_REASON why,KPROCESSOR_MODE mode,BOOLEAN alert,PLARGE_INTEGER timeout)
{CHECK(object==&a.Brightness.Gate&&why==Executive&&mode==KernelMode&&!alert&&timeout&&timeout->QuadPart==-10000000LL&&!locked);if(gate_result==STATUS_SUCCESS)locked=TRUE;return gate_result;}
NTSTATUS (NTAPI *const __imp_KeWaitForSingleObject)(PVOID,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER)=gate;
LONG (NTAPI *const __imp_KeReleaseMutex)(PRKMUTEX,BOOLEAN)=release;
static SIZE_T NTAPI compare(const VOID*x,const VOID*y,SIZE_T count)
{const UCHAR*a=x,*b=y;SIZE_T n=0;while(n<count&&a[n]==b[n])++n;return n;}
SIZE_T (NTAPI *const __imp_RtlCompareMemory)(const VOID*,const VOID*,SIZE_T)=compare;
static void advance(ULONGLONG ticks)
{*(volatile ULONGLONG*)&ki_user_shared_data.InterruptTime+=ticks;}
static VOID NTAPI stall(ULONG us){CHECK(!irql&&locked&&us<=300);advance(us*10);}
static NTSTATUS NTAPI delay(KPROCESSOR_MODE mode,BOOLEAN alert,PLARGE_INTEGER interval)
{CHECK(!irql&&locked&&mode==KernelMode&&!alert&&interval->QuadPart==-1000000);advance(1000000);return STATUS_SUCCESS;}
VOID (NTAPI *const __imp_KeStallExecutionProcessor)(ULONG)=stall;
NTSTATUS (NTAPI *const __imp_KeDelayExecutionThread)(KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER)=delay;
static uint32_t read_dc(void*context,uint32_t word)
{
    CHECK(context==dc&&irql==3&&word<T214_GPU_DC_SIZE/4);
    if(word==T214_DC_INT_STATUS&&frames&&frame_due&&KeQueryInterruptTime()>=frame_due){dc[word]|=TG_DC_FRAME_END;frame_due=0;}
    return dc[word];
}
static void write_dc(void*context,uint32_t word,uint32_t value)
{
    CHECK(context==dc&&irql==3&&word<T214_GPU_DC_SIZE/4);++writes;
    if(word==T214_DC_INT_STATUS){CHECK(value==TG_DC_FRAME_END);dc[word]&=~value;frame_due=KeQueryInterruptTime()+166670;}
    else {CHECK(word==T214_DC_INT_ENABLE||word==TG_DC_BRIGHTNESS_SCRATCH);dc[word]=value;}
}
NTSTATUS TgGpuPanelSynchronize(TG_GPU_ADAPTER*adapter,PKSYNCHRONIZE_ROUTINE callback,PVOID ctx)
{CHECK(adapter==&a&&!irql&&locked);irql=3;CHECK(callback(ctx));irql=0;return STATUS_SUCCESS;}
void start(void)
{
    static const GUID id={0xfde5bba4,0xb3f9,0x46fb,{0xbd,0xaa,7,0x28,0xce,0x31,0,0xb4}};
    DXGK_BRIGHTNESS_INTERFACE out;
    QUERY_INTERFACE q={.InterfaceType=(GUID*)&id,.Size=sizeof(out),.Version=1,.Interface=(PINTERFACE)&out,.DeviceUid=7};
    memset(&out,0xa5,sizeof(out));
    CHECK(TgGpuBrightnessQuery(&a,&q)==STATUS_NOT_SUPPORTED);
    CHECK((UCHAR)out.Size==0xa5);
    a.Resources.AulaBrightness=TRUE;a.Resources.DsiRegisters=dsi;a.Resources.DisplayRegisters=dc;
    a.Panel.Dc.owned=TRUE;a.Panel.Dc.io=(struct tg_t214_dc_io){dc,read_dc,write_dc};
    a.Panel.ChildReported=TRUE;a.Panel.Boot.TargetId=7;a.Panel.TargetActive=TRUE;
    dsi[TG_DSI_POWER]=1;dsi[TG_DSI_CONTROL]=2;dc[T214_DC_OUTPUT_OPTIONS]=T214_DC_DSI_ENABLE;
    dc[TG_DC_BRIGHTNESS_SCRATCH]=150;dc[T214_DC_INT_MASK]=dc[T214_DC_INT_ENABLE]=dc[T214_DC_INT_STATUS]=T214_DC_VBLANK_INT;
    CHECK(TgGpuBrightnessStart(&a)==STATUS_SUCCESS&&!writes);
    q.Size=sizeof(out)-1;CHECK(TgGpuBrightnessQuery(&a,&q)==STATUS_BUFFER_TOO_SMALL&&(UCHAR)out.Size==0xa5);
    q.Size=sizeof(out);q.DeviceUid=8;CHECK(TgGpuBrightnessQuery(&a,&q)==STATUS_NOT_SUPPORTED);
    q.DeviceUid=7;q.Version=3;CHECK(TgGpuBrightnessQuery(&a,&q)==STATUS_NOT_SUPPORTED);q.Version=1;
    CHECK(TgGpuBrightnessQuery(&a,&q)==STATUS_SUCCESS&&a.Brightness.References==1&&out.Context==&a);
    UCHAR count=0,levels[102];memset(levels,0xa5,sizeof(levels));
    CHECK(out.GetPossibleBrightness(out.Context,0,&count,NULL)==STATUS_BUFFER_TOO_SMALL&&count==101);
    CHECK(out.GetPossibleBrightness(out.Context,100,&count,levels)==STATUS_BUFFER_TOO_SMALL&&levels[0]==0xa5);
    CHECK(out.GetPossibleBrightness(out.Context,101,&count,levels)==STATUS_SUCCESS&&levels[101]==0xa5);
    for(UINT i=0;i<=100;++i)CHECK(levels[i]==i);
    UCHAR value=0;CHECK(out.GetBrightness(out.Context,&value)==STATUS_SUCCESS&&value==59);
    CHECK(out.SetBrightness(out.Context,101)==STATUS_INVALID_PARAMETER&&!writes);
    CHECK(out.SetBrightness(out.Context,80)==STATUS_SUCCESS&&a.Brightness.Dsi.applied_duty==204);
    CHECK(dsi[TG_DSI_WRITE_DATA]==0x650651&&dc[T214_DC_INT_STATUS]&T214_DC_VBLANK_INT);
    CHECK(out.GetBrightness(out.Context,&value)==STATUS_SUCCESS&&value==80);
    a.Panel.TargetActive=FALSE;CHECK(TgGpuBrightnessPower(&a,FALSE)==STATUS_SUCCESS&&dsi[TG_DSI_WRITE_DATA]==0x51);
    ULONG before=writes;CHECK(out.SetBrightness(out.Context,20)==STATUS_SUCCESS&&writes==before);
    CHECK(out.GetBrightness(out.Context,&value)==STATUS_SUCCESS&&value==20);
    a.Panel.TargetActive=TRUE;CHECK(TgGpuBrightnessPower(&a,TRUE)==STATUS_SUCCESS&&dsi[TG_DSI_WRITE_DATA]==0x990151);
    gate_result=STATUS_TIMEOUT;before=writes;
    CHECK(out.SetBrightness(out.Context,30)==STATUS_IO_TIMEOUT&&!locked&&writes==before);gate_result=STATUS_SUCCESS;
    frames=FALSE;CHECK(out.SetBrightness(out.Context,30)==STATUS_IO_TIMEOUT&&!a.Brightness.Dsi.dirty&&a.Brightness.Requested==20);
    frames=TRUE;out.InterfaceReference(out.Context);CHECK(a.Brightness.References==2);
    CHECK(TgGpuBrightnessStop(&a)==STATUS_SUCCESS&&!a.Brightness.Dsi.valid&&dc[TG_DC_BRIGHTNESS_SCRATCH]==150);
    CHECK(out.GetBrightness(out.Context,&value)==STATUS_DEVICE_NOT_READY);
    out.InterfaceDereference(out.Context);out.InterfaceDereference(out.Context);CHECK(!a.Brightness.References);
    CHECK(TgGpuBrightnessStart(&a)==STATUS_SUCCESS&&a.Brightness.Dsi.applied_duty==51); // desired level survives stop/start
    CHECK(TgGpuBrightnessStop(&a)==STATUS_SUCCESS);
    const char text[]="PASS: real-WDK OLED percent brightness interface, bounds/refcounts, DCS transport, monitor-off preference, timeout and restart (CPU model only)\r\n";
    ULONG written;WriteFile(GetStdHandle((ULONG)-11),text,sizeof(text)-1,&written,NULL);ExitProcess(0);
}
