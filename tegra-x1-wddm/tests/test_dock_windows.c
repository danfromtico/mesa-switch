/* SPDX-License-Identifier: GPL-2.0-only
 * Real WDK coordinator and mode structures. Explicit kernel/IRP/hardware
 * substitutes exercise ownership and ordering, not Windows or physical DP.
 * AUX/SOR/link/video register protocols have separate production-core tests.
 */
#include <ntifs.h>
#include "../windows/adapter.h"
#include <ntimage.h>
__declspec(dllimport) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) int __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
static ULONG_PTR cookie=0x2b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={.Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&cookie};
#define CHECK(x) do{if(!(x))ExitProcess(__LINE__);}while(0)
void *memset(void *p,int v,size_t n){UCHAR*d=p;while(n--)*d++=(UCHAR)v;return p;}
void *memcpy(void *p,const void*s,size_t n){UCHAR*d=p;const UCHAR*b=s;while(n--)*d++=*b++;return p;}
int memcmp(const void *x,const void *y,size_t n){const UCHAR*a=x,*b=y;while(n--){if(*a!=*b)return *a-*b;++a;++b;}return 0;}
KUSER_SHARED_DATA ki_user_shared_data;
static TG_GPU_ADAPTER a;
static FILE_OBJECT provider,battery;
static DEVICE_OBJECT owner;
static LONG provider_refs,battery_refs,owner_refs;
static TG_DOCK_STATUS battery_status;
static ULONG rail_seq,rail_token,claims,releases,stage_fail,stages[128],stage_count;
static BOOLEAN stage_partial,rail_enabled,hpd,auto_latch,irq,thread_done,wake_stop;
static BOOLEAN irq_enable_fail,irq_disable_fail,select_panel_on_gate;
static unsigned panel_visibility_calls;
static ULONG defer_op,fail_op,bad_claim,park_calls,notifications;
static NTSTATUS terminal_status,join_status,close_status,create_status,park_status;
static ULONG dma_config,dma_asid,reported_target;
static UINT64 reported_present;
static UCHAR sink_power,edid[256];
static TG_DOCK_FLIP queued,active;
static BOOLEAN latch_on_restore;
static UINT restore_calls;
static PKSTART_ROUTINE thread_routine;static PVOID thread_context;
static KMUTEX *busy_gate;
static UINT vblank_writes;
static KIRQL level;
static LARGE_INTEGER NTAPI dock_qpc(PLARGE_INTEGER hz)
{ CHECK(level==3 && !hz);return (LARGE_INTEGER){.QuadPart=1+(LONGLONG)KeQueryInterruptTime()}; }
__typeof__(&KeQueryPerformanceCounter) const __imp_KeQueryPerformanceCounter=dock_qpc;
static BOOLEAN NTAPI queue_vblank_retry(PRKDPC dpc,PVOID first,PVOID second)
{ CHECK(level==3 && dpc==&a.Panel.VblankDpc && !first && !second);return TRUE; }
__typeof__(&KeInsertQueueDpc) const __imp_KeInsertQueueDpc=queue_vblank_retry;
static void tick(ULONGLONG t)
{*(volatile ULONGLONG*)&ki_user_shared_data.InterruptTime+=t;if(auto_latch&&queued.Address){active=queued;queued=(TG_DOCK_FLIP){0};}}
static VOID NTAPI init_mutex(PRKMUTEX m,ULONG l){CHECK(!l);m->Header.SignalState=1;}
static NTSTATUS NTAPI wait_one(PVOID p,KWAIT_REASON reason,KPROCESSOR_MODE mode,BOOLEAN alert,PLARGE_INTEGER due)
{
    CHECK(level<=APC_LEVEL);
    CHECK(reason==Executive&&mode==KernelMode&&!alert&&due&&due->QuadPart<=0);
    if(p==&a.Dock.Wake){CHECK(wake_stop);a.Dock.Stopping=TRUE;return STATUS_SUCCESS;}
    CHECK(p==&a.Dock.Gate||p==&a.Dock.LifeGate||p==&a.Queue.DispatchGate);
    if(p==&a.Dock.Gate&&select_panel_on_gate){a.Dock.Selected=FALSE;select_panel_on_gate=FALSE;}
    if(p==busy_gate){tick((ULONGLONG)-due->QuadPart);return STATUS_TIMEOUT;}
    PKMUTEX m=p;CHECK(m->Header.SignalState==1);m->Header.SignalState=0;return STATUS_SUCCESS;
}
static LONG NTAPI release_mutex(PRKMUTEX m,BOOLEAN wait)
{CHECK(!wait&&m->Header.SignalState==0);m->Header.SignalState=1;return 0;}
static VOID NTAPI init_event(PRKEVENT e,EVENT_TYPE t,BOOLEAN s)
{CHECK(t==SynchronizationEvent);e->Header.SignalState=s;}
static LONG NTAPI set_event(PRKEVENT e,KPRIORITY i,BOOLEAN w)
{CHECK(e==&a.Dock.Wake&&!i&&!w);e->Header.SignalState=1;return 0;}
static KIRQL NTAPI spin(PKSPIN_LOCK p){CHECK(level<=DISPATCH_LEVEL && !*p);*p=1;return PASSIVE_LEVEL;}
static VOID NTAPI init_spin(PKSPIN_LOCK p){*p=0;}
static VOID NTAPI unspin(PKSPIN_LOCK p,KIRQL old){CHECK(*p==1&&!old);*p=0;}
static KIRQL NTAPI irql(void){return level;}
static VOID NTAPI stall(ULONG us){tick((ULONGLONG)us*10);}
static NTSTATUS NTAPI delay(KPROCESSOR_MODE m,BOOLEAN alert,PLARGE_INTEGER d)
{CHECK(m==KernelMode&&!alert&&d->QuadPart<0);tick((ULONGLONG)-d->QuadPart);return STATUS_SUCCESS;}
static NTSTATUS NTAPI create_thread(PHANDLE out,ULONG access,POBJECT_ATTRIBUTES attrs,HANDLE process,
    PCLIENT_ID id,PKSTART_ROUTINE routine,PVOID context)
{
    CHECK(access==THREAD_ALL_ACCESS&&attrs->Attributes==OBJ_KERNEL_HANDLE&&!process&&!id&&context==&a.Dock);
    if(create_status!=STATUS_SUCCESS)return create_status;
    *out=(HANDLE)123;thread_routine=routine;thread_context=context;thread_done=FALSE;return STATUS_SUCCESS;
}
static NTSTATUS NTAPI terminate(NTSTATUS status){CHECK(status==STATUS_SUCCESS);thread_done=TRUE;return STATUS_SUCCESS;}
static NTSTATUS NTAPI join(HANDLE h,BOOLEAN alert,PLARGE_INTEGER due)
{
    CHECK(h==(HANDLE)123&&!alert&&due->QuadPart==-10000000&&a.Dock.Stopping);
    if(join_status==STATUS_SUCCESS&&!thread_done)thread_routine(thread_context);
    return join_status;
}
static NTSTATUS NTAPI close_handle(HANDLE h){CHECK(h==(HANDLE)123&&thread_done);return close_status;}
static LONG_PTR FASTCALL dereference(PVOID p)
{
    LONG *refs=p==&provider?&provider_refs:p==&battery?&battery_refs:p==&owner?&owner_refs:NULL;
    CHECK(refs&&*refs>0);return --*refs;
}
static VOID NTAPI unicode(PUNICODE_STRING s,PCWSTR text)
{USHORT n=0;while(text[n])++n;s->Buffer=(PWSTR)text;s->Length=n*2;s->MaximumLength=s->Length+2;}
static NTSTATUS NTAPI device_pointer(PUNICODE_STRING name,ACCESS_MASK access,PFILE_OBJECT *file,PDEVICE_OBJECT *device)
{CHECK(name->Length==42&&access==FILE_READ_DATA&&!battery_refs);*file=&battery;*device=&owner;++battery_refs;return STATUS_SUCCESS;}
#define IMPORT(n,fn) __typeof__(&n) const __imp_##n=fn
IMPORT(KeInitializeMutex,init_mutex);IMPORT(KeWaitForSingleObject,wait_one);IMPORT(KeReleaseMutex,release_mutex);
IMPORT(KeInitializeEvent,init_event);IMPORT(KeSetEvent,set_event);
IMPORT(KeInitializeSpinLock,init_spin);
IMPORT(KeAcquireSpinLockRaiseToDpc,spin);IMPORT(KeReleaseSpinLock,unspin);IMPORT(KeGetCurrentIrql,irql);
IMPORT(KeStallExecutionProcessor,stall);IMPORT(KeDelayExecutionThread,delay);
IMPORT(PsCreateSystemThread,create_thread);IMPORT(PsTerminateSystemThread,terminate);
IMPORT(ZwWaitForSingleObject,join);IMPORT(ZwClose,close_handle);
IMPORT(ObfDereferenceObject,dereference);IMPORT(RtlInitUnicodeString,unicode);IMPORT(IoGetDeviceObjectPointer,device_pointer);
NTSTATUS TgGpuReferencePlatformBridge(TG_GPU_PLATFORM *p,PFILE_OBJECT *file,PDEVICE_OBJECT *device)
{CHECK(p==&a.Platform&&!provider_refs&&!owner_refs);*file=&provider;*device=&owner;++provider_refs;++owner_refs;return STATUS_SUCCESS;}
PULONG TgGpuDockRegister(const TG_GPU_RESOURCES *r,ULONG address,BOOLEAN write)
{CHECK(r==&a.Resources&&!write);return address==0x70019010?&dma_config:address==0x70019244?&dma_asid:NULL;}
NTSTATUS TgGpuPanelSynchronize(TG_GPU_ADAPTER *adapter,PKSYNCHRONIZE_ROUTINE fn,PVOID ctx)
{CHECK(adapter==&a&&level==PASSIVE_LEVEL);level=3;CHECK(fn(ctx));level=PASSIVE_LEVEL;return STATUS_SUCCESS;}
NTSTATUS TgGpuPanelPark(TG_GPU_ADAPTER *adapter)
{CHECK(adapter==&a);++park_calls;if(park_status==STATUS_SUCCESS)a.Panel.TargetActive=FALSE;return park_status;}
NTSTATUS TgGpuPanelSetTargetActive(TG_GPU_ADAPTER *adapter,BOOLEAN on)
{CHECK(adapter==&a&&(!on||!a.Dock.Video.owned));a.Panel.TargetActive=on;return STATUS_SUCCESS;}
NTSTATUS TgGpuPanelSetVisibility(TG_GPU_ADAPTER *adapter,BOOLEAN on)
{CHECK(adapter==&a);++panel_visibility_calls;a.Panel.SourceVisible=on;return STATUS_SUCCESS;}
void tg_t214_dc_set_vblank(struct tg_t214_dc *dc,bool on)
{CHECK(dc==&a.Panel.Dc);(void)on;}
static NTSTATUS APIENTRY indicate(HANDLE h,PDXGK_CHILD_STATUS child)
{CHECK(h==&a&&child->Type==StatusConnection&&child->ChildUid==0&&!a.Dock.CacheLock&&a.Dock.Gate.Header.SignalState==1);++notifications;return STATUS_SUCCESS;}
static VOID APIENTRY interrupt(HANDLE h,DXGKARGCB_NOTIFY_INTERRUPT_DATA *data)
{
    CHECK(h==&a&&level==3);
    if(data->InterruptType==DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2) {
        reported_target=data->CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId;
        reported_present=data->CrtcVsyncWithMultiPlaneOverlay2.MultiPlaneOverlayVsyncInfoCount?
            data->CrtcVsyncWithMultiPlaneOverlay2.pMultiPlaneOverlayVsyncInfo->PresentId:0;
    } else CHECK(FALSE);
}
static BOOLEAN APIENTRY queue_dpc(HANDLE h){CHECK(h==&a);return TRUE;}

struct _TG_DOCK_REQUEST {BOOLEAN complete,submitted,executed;ULONG ioctl,bytes;UCHAR data[48];NTSTATUS result;};
static TG_DOCK_REQUEST receipt;static BOOLEAN request_live;
static void execute_request(void)
{
    CHECK(request_live&&!receipt.executed);receipt.executed=receipt.submitted=TRUE;
    if(receipt.ioctl==TG_DOCK_STATUS_IOCTL){memcpy(receipt.data,&battery_status,48);return;}
    struct tg_gpu_pmic_request *r=(void*)receipt.data;
    switch(r->reg) {
    case TG_GPU_PMIC_DP_QUERY:
        CHECK(r->address==TG_GPU_DP_MAGIC&&!r->write);
        r->address=TG_GPU_RAIL_STATE_ACK|TG_GPU_DP_SHARED_IO|TG_GPU_RAIL_STATE_ISOLATED|(rail_token?1u:0u);
        r->write=(rail_seq<<16)|rail_token;r->value=a.Resources.DockBoard<<16;break;
    case TG_GPU_PMIC_DP_CLAIM:
        CHECK(!rail_token&&r->write==1&&r->value==TG_GPU_DP_ABI);++claims;
        rail_seq=(rail_seq+1)&0xffff;if(!rail_seq)rail_seq=1;if(rail_seq<r->address)rail_seq=r->address;
        rail_token=rail_seq;r->address=TG_GPU_RAIL_STATE_ACK|(bad_claim?rail_token+1:rail_token);break;
    case TG_GPU_PMIC_DP_ENABLE:
        CHECK(rail_token==(r->value>>16)&&r->address==0x3c&&r->write==1);rail_enabled=TRUE;break;
    case TG_GPU_PMIC_DP_RELEASE:
        CHECK(rail_token==(r->value>>16)&&!a.Dock.Clock.owned&&!a.Dock.Aux.owned&&!a.Dock.Video.owned);
        ++releases;rail_enabled=FALSE;rail_token=0;break;
    case TG_GPU_PMIC_DP_SHARED_READ:
        CHECK(r->write==rail_token&&rail_token);
        r->value=r->address==0x7000319c?0x50:r->address==0x6000d700?0:0x1234;break;
    case TG_GPU_PMIC_DP_SHARED_LEVEL2:CHECK(r->write==rail_token&&r->address==0x600060f8);break;
    default:CHECK(FALSE);
    }
}
NTSTATUS TgDockRequestBegin(PFILE_OBJECT f,PDEVICE_OBJECT o,ULONG ioctl,const VOID *in,ULONG n,ULONG bytes,TG_DOCK_REQUEST **out)
{
    CHECK(!request_live&&o==&owner&&n==bytes&&bytes<=48&&(f==&provider||f==&battery));
    memset(&receipt,0,sizeof(receipt));receipt.ioctl=ioctl;receipt.bytes=bytes;receipt.result=STATUS_SUCCESS;
    memcpy(receipt.data,in,n);request_live=TRUE;*out=&receipt;
    ULONG op=ioctl==TG_GPU_IOCTL_PMIC?((const struct tg_gpu_pmic_request*)in)->reg:ioctl;
    execute_request();receipt.complete=op!=defer_op;
    if(op==fail_op)receipt.result=terminal_status;
    return STATUS_SUCCESS;
}
NTSTATUS TgDockRequestWait(TG_DOCK_REQUEST *r,ULONG ms,VOID *out,ULONG n)
{CHECK(r==&receipt&&request_live&&n==receipt.bytes&&ms<=1000);if(!r->complete)return STATUS_IO_TIMEOUT;memcpy(out,r->data,n);return r->result;}
BOOLEAN TgDockRequestCompleted(TG_DOCK_REQUEST *r){CHECK(r==&receipt&&request_live);return r->complete;}
BOOLEAN TgDockRequestSubmitted(TG_DOCK_REQUEST *r){CHECK(r==&receipt&&request_live);return r->submitted;}
VOID TgDockRequestCancel(TG_DOCK_REQUEST *r){CHECK(r==&receipt&&request_live);}
NTSTATUS TgDockRequestRelease(TG_DOCK_REQUEST **r)
{CHECK(*r==&receipt&&request_live);if(!receipt.complete)return STATUS_DEVICE_BUSY;request_live=FALSE;*r=NULL;return STATUS_SUCCESS;}

static BOOLEAN stage(unsigned op)
{CHECK(stage_count<128);stages[stage_count++]=op;return op!=stage_fail;}
enum tg_dock_clock_result tg_dock_clock_start(struct tg_dock_clock *c,const struct tg_dock_clock_io *io,unsigned board)
{CHECK(rail_enabled&&board==a.Resources.DockBoard);c->io=*io;BOOLEAN ok=stage(1);if(ok||stage_partial)c->owned=true;c->ready=ok;return ok?TG_DOCK_CLOCK_OK:TG_DOCK_CLOCK_IO;}
enum tg_dock_clock_result tg_dock_clock_stop(struct tg_dock_clock *c)
{CHECK(!a.Dock.Sor.owned&&!a.Dock.Aux.owned);if(!stage(10))return TG_DOCK_CLOCK_IO;c->owned=c->ready=false;return TG_DOCK_CLOCK_OK;}
bool tg_dock_clock_pad(void *p,bool v){(void)p;(void)v;return true;}
bool tg_dock_clock_spread(void *p,bool v){(void)p;(void)v;return true;}
bool tg_dock_clock_macro(struct tg_dock_clock *p,bool v){(void)p;(void)v;return true;}
enum tg_dpaux_result tg_dpaux_open(struct tg_dpaux *p,const struct tg_dpaux_io *io,bool b01)
{CHECK(a.Dock.Clock.ready&&b01==(a.Resources.DockBoard!=0));p->io=*io;BOOLEAN ok=stage(2);if(ok||stage_partial)p->owned=true;p->ready=ok;return ok?TG_AUX_OK:TG_AUX_IO_ERROR;}
enum tg_dpaux_result tg_dpaux_close(struct tg_dpaux *p)
{CHECK(!a.Dock.Sor.owned&&!a.Dock.Link.owned);if(!stage(9))return TG_AUX_IO_ERROR;p->owned=p->ready=false;return TG_AUX_OK;}
enum tg_dpaux_result tg_dpaux_quiesce(struct tg_dpaux *p){CHECK(p->owned);return TG_AUX_OK;}
enum tg_dpaux_result tg_dpaux_hpd(struct tg_dpaux *p,bool *v){CHECK(p->ready);*v=hpd!=FALSE;return TG_AUX_OK;}
enum tg_dpaux_result tg_dpaux_read(struct tg_dpaux *p,uint32_t addr,uint8_t *out,uint32_t n)
{
    CHECK(p->ready);memset(out,0,n);
    if(addr==0&&n==16){out[0]=0x12;out[1]=20;out[2]=0x82;return TG_AUX_OK;}
    CHECK(addr==0x600&&n==1);*out=sink_power;return TG_AUX_OK;
}
enum tg_dpaux_result tg_dpaux_write(struct tg_dpaux *p,uint32_t addr,const uint8_t *v,uint32_t n)
{CHECK(p->ready&&addr==0x600&&n==1);sink_power=*v;return TG_AUX_OK;}
enum tg_dpaux_result tg_dpaux_retire_write(struct tg_dpaux *p,uint32_t addr,const uint8_t *v,uint32_t n)
{return tg_dpaux_write(p,addr,v,n);}
enum tg_dpaux_result tg_dpaux_edid_block(struct tg_dpaux *p,unsigned block,uint8_t out[128])
{CHECK(p->ready&&block<2&&sink_power==1);memcpy(out,edid+block*128,128);return TG_AUX_OK;}
enum tg_sor_result tg_sor_open(struct tg_sor *p,const struct tg_sor_io *io,unsigned board)
{CHECK(board==a.Resources.DockBoard&&a.Dock.Clock.ready);p->io=*io;BOOLEAN ok=stage(3);if(ok||stage_partial)p->owned=true;p->ready=ok;return ok?TG_SOR_OK:TG_SOR_IO_ERROR;}
enum tg_sor_result tg_sor_close(struct tg_sor *p)
{CHECK(!a.Dock.Video.owned&&!a.Dock.Link.owned);if(!stage(8))return TG_SOR_IO_ERROR;p->owned=p->ready=false;return TG_SOR_OK;}
bool tg_sor_configure(void *p,unsigned r,unsigned l,bool e,bool s){(void)p;(void)r;(void)l;(void)e;(void)s;return true;}
bool tg_sor_pattern(void *p,unsigned pattern,unsigned lanes){(void)p;(void)pattern;(void)lanes;return true;}
bool tg_sor_drive(void *p,const struct tg_dp_drive *drive,unsigned lanes){(void)p;(void)drive;(void)lanes;return true;}
enum tg_dp_link_result tg_dp_link_begin(struct tg_dp_link *p,struct tg_dpaux *aux,const struct tg_dp_link_io *io,unsigned board,unsigned lanes,unsigned pixel)
{CHECK(aux==&a.Dock.Aux&&a.Dock.Sor.ready&&board==a.Resources.DockBoard&&lanes==2&&pixel);p->io=*io;BOOLEAN ok=stage(4);if(ok||stage_partial)p->owned=true;p->rate=20;p->lanes=2;p->enhanced=true;return ok?TG_DP_WAIT:TG_DP_IO_ERROR;}
enum tg_dp_link_result tg_dp_link_step(struct tg_dp_link *p){CHECK(p->owned);p->trained=true;return TG_DP_OK;}
enum tg_dp_link_result tg_dp_link_stop(struct tg_dp_link *p)
{CHECK(!a.Dock.Video.owned);if(!stage(7))return TG_DP_IO_ERROR;p->owned=p->trained=false;return TG_DP_OK;}
enum tg_dp_video_result tg_dp_video_start(struct tg_dp_video *p,const struct tg_dp_video_io *io,unsigned mode,unsigned rate,unsigned lanes,bool e)
{CHECK(a.Dock.Link.trained&&rate==20&&lanes==2&&e);p->io=*io;p->mode=tg_dp_mode(mode);BOOLEAN ok=stage(5);if(ok||stage_partial)p->owned=true;p->ready=ok;return ok?TG_DP_VIDEO_OK:TG_DP_VIDEO_IO;}
enum tg_dp_video_result tg_dp_video_stop(struct tg_dp_video *p)
{if(!stage(6)){p->ready=false;return TG_DP_VIDEO_TIMEOUT;}p->owned=p->ready=false;active=queued=(TG_DOCK_FLIP){0};return TG_DP_VIDEO_OK;}
enum tg_dp_video_result tg_dp_video_queue(struct tg_dp_video *p,uint64_t address,unsigned pitch,bool visible)
{CHECK(p->ready&&level==3&&address&&pitch==p->mode->width*4);if(queued.Address)return TG_DP_VIDEO_BUSY;queued=(TG_DOCK_FLIP){.Address=address,.Pitch=pitch,.Visible=visible};return TG_DP_VIDEO_OK;}
enum tg_dp_video_result tg_dp_video_restore(struct tg_dp_video *p,uint64_t address,unsigned pitch,bool visible)
{CHECK(p->ready&&level==3&&address&&pitch==p->mode->width*4);queued=(TG_DOCK_FLIP){.Address=address,.Pitch=pitch,.Visible=visible};++restore_calls;if(latch_on_restore)auto_latch=TRUE;return TG_DP_VIDEO_OK;}
BOOLEAN TgGpuScanoutSupportsDirectFlip(const TG_GPU_TABLE_SEGMENT *t)
{CHECK(t==&a.Tables);return TRUE;}
bool tg_dp_video_latched(struct tg_dp_video *p,uint64_t *address,unsigned *pitch,bool *visible)
{CHECK(level==3);if(!p->ready||queued.Address)return false;*address=active.Address;*pitch=active.Pitch;*visible=active.Visible!=FALSE;return true;}
bool tg_dp_video_vblank(struct tg_dp_video *p,bool enable){CHECK(level==3);++vblank_writes;if(enable)p->irq=true;
 if(enable?irq_enable_fail:irq_disable_fail)return false;p->irq=enable;return true;}
bool tg_dp_video_ack_vblank(struct tg_dp_video *p){CHECK(level==3);bool v=irq&&p->irq;irq=FALSE;return v;}

/* Access static scheduling/receipt boundaries, leaving production code intact. */
#include "../windows/dock.c"
static void setup(unsigned board)
{
    memset(&a,0,sizeof(a));memset(&ki_user_shared_data,0,sizeof(ki_user_shared_data));
    provider_refs=battery_refs=owner_refs=0;rail_seq=rail_token=claims=releases=0;rail_enabled=FALSE;
    stage_fail=stage_count=defer_op=fail_op=bad_claim=park_calls=notifications=0;stage_partial=FALSE;
    irq_enable_fail=irq_disable_fail=select_panel_on_gate=FALSE;panel_visibility_calls=0;
    terminal_status=STATUS_IO_DEVICE_ERROR;join_status=close_status=create_status=park_status=STATUS_SUCCESS;
    busy_gate=NULL;hpd=auto_latch=TRUE;irq=thread_done=request_live=wake_stop=FALSE;level=0;dma_config=dma_asid=0;sink_power=2;
    active=queued=(TG_DOCK_FLIP){0};a.Panel.Dc.owned=true;a.Panel.TargetActive=a.Panel.SourceVisible=TRUE;a.Panel.Boot.TargetId=7;
    a.Resources.DockAvailable=TRUE;a.Resources.DockBoard=board;
    a.Engine.Dxgk.DeviceHandle=&a;a.Engine.Dxgk.DxgkCbIndicateChildStatus=indicate;
    a.Engine.Dxgk.DxgkCbNotifyInterrupt=interrupt;a.Engine.Dxgk.DxgkCbQueueDpc=queue_dpc;
    init_mutex(&a.Queue.DispatchGate,0);TgGpuDockInitialize(&a);
    a.Dock.Stopping=FALSE;a.Dock.Reported=TRUE;a.Dock.Target=0;
    battery_status=(TG_DOCK_STATUS){.Version=1,.Flags=3,.Board=board,.Epoch=11,.Lanes=2};
    memset(edid,0,sizeof(edid));for(unsigned i=1;i<7;++i)edid[i]=255;edid[18]=1;edid[19]=4;edid[126]=1;
    edid[128]=2;edid[129]=3;edid[130]=7;edid[132]=0x42;edid[133]=4;edid[134]=16;
    for(unsigned block=0;block<2;++block){unsigned sum=0;for(unsigned i=0;i<127;++i)sum+=edid[128*block+i];edid[128*block+127]=(UCHAR)-sum;}
}
static void clean(void)
{
    stage_fail=defer_op=fail_op=0;if(request_live)receipt.complete=TRUE;
    CHECK(retire(&a.Dock)==STATUS_SUCCESS&&!owned(&a.Dock)&&!rail_token&&!rail_enabled&&!request_live);
    close_files(&a.Dock);CHECK(!provider_refs&&!battery_refs&&!owner_refs);
}
void start(void)
{
    for(unsigned b=0;b<4;++b)if(b!=1) {
        setup(b);poll_port(&a.Dock);CHECK(TgGpuDockConnected(&a)&&a.Dock.ModeMask==3&&claims==1&&sink_power==1);
        a.Dock.NotifyReady=TRUE;notify(&a.Dock);CHECK(notifications==1);notify(&a.Dock);CHECK(notifications==1);
        CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)==STATUS_SUCCESS&&a.Dock.Published&&a.Dock.Selected&&park_calls==1&&!a.Panel.TargetActive);
        TG_DOCK_FLIP f={.Address=0x98000000,.Pitch=7680,.PresentId=77,.Visible=TRUE,.Format=D3DDDIFMT_X8R8G8B8};
        auto_latch=FALSE;CHECK(TgGpuDockFlip(&a,&f,FALSE)==STATUS_SUCCESS&&!a.Dock.Displayed.PresentId);
        const UINT64 pending=a.Dock.Pending.Submission;
        TG_DOCK_FLIP second=f; ++second.PresentId;
        CHECK(TgGpuDockFlip(&a,&second,FALSE)==STATUS_DEVICE_BUSY &&
              a.Dock.Pending.Submission==pending && a.Dock.Pending.PresentId==f.PresentId);
        a.Panel.NotifyMpoVBlank=TRUE;level=3;TgGpuDockControlVblank(&a);irq=TRUE;CHECK(TgGpuDockInterrupt(&a));level=0;
        CHECK(reported_target==0&&!reported_present&&a.Dock.Pending.PresentId==77);
        auto_latch=TRUE;tick(166667);level=3;irq=TRUE;CHECK(TgGpuDockInterrupt(&a));level=0;
        CHECK(reported_present==77&&!a.Dock.Pending.Address);
        a.Panel.NotifyMpoVBlank=FALSE;a.Panel.NotifyVBlank=TRUE;
        level=3;irq=TRUE;CHECK(TgGpuDockInterrupt(&a));level=0;
        CHECK(reported_present==77); // Actual MPO IDs on the ordinary CRTC IRQ too.
        TG_DOCK_FLIP incompatible=f;incompatible.SharedPrimaryTransition=TRUE;
        incompatible.Format=D3DDDIFMT_A8R8G8B8;
        CHECK(TgGpuDockFlip(&a,&incompatible,FALSE)==STATUS_INVALID_PARAMETER&&!a.Dock.Pending.Address);
        f.Address+=0x800000;f.PresentId=78;f.SharedPrimaryTransition=TRUE;
        auto_latch=FALSE;latch_on_restore=TRUE;restore_calls=0;
        CHECK(TgGpuDockFlip(&a,&f,TRUE)==STATUS_IO_TIMEOUT&&restore_calls==1);
        CHECK(a.Dock.Displayed.Address==0x98000000&&a.Dock.Displayed.PresentId==77&&!a.Dock.Pending.Address);
        latch_on_restore=FALSE;
        CHECK(TgGpuDockSetVisibility(&a,FALSE)==STATUS_SUCCESS&&!a.Dock.Displayed.Visible);
        CHECK(TgGpuDockSetVisibility(&a,TRUE)==STATUS_SUCCESS&&a.Dock.Displayed.Visible);
        CHECK(TgGpuDockSetTarget(&a,7,0,FALSE)==STATUS_SUCCESS&&a.Dock.Published);
        CHECK(TgGpuDockSetTarget(&a,0,2,FALSE)==STATUS_SUCCESS&&!a.Dock.Published&&a.Dock.DesiredMode==2);
        CHECK(TgGpuDockSetTarget(&a,0,a.Dock.DesiredMode,TRUE)==STATUS_SUCCESS&&a.Dock.Published);
        CHECK(TgGpuDockSetTarget(&a,7,0,TRUE)==STATUS_SUCCESS&&!a.Dock.Selected&&a.Panel.TargetActive);
        UCHAR descriptor[128];DXGK_DEVICE_DESCRIPTOR desc={.DescriptorBuffer=descriptor,.DescriptorLength=128,.DescriptorOffset=128};
        CHECK(TgGpuDockDescriptor(&a,&desc)==STATUS_SUCCESS&&descriptor[0]==2);
        desc.DescriptorOffset=256;CHECK(TgGpuDockDescriptor(&a,&desc)==STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA);
        clean();CHECK(sink_power==2);
    }
    // A timed-out first primary is retired by a confirmed disabled Window A.
    // It has UNKNOWN format, so visibility cannot re-enable the failed backing.
    setup(2);poll_port(&a.Dock);CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)==STATUS_SUCCESS);
    TG_DOCK_FLIP first={.Address=0x98000000,.Pitch=7680,.PresentId=90,.Visible=TRUE,.Format=D3DDDIFMT_X8R8G8B8};
    auto_latch=FALSE;latch_on_restore=TRUE;
    CHECK(TgGpuDockFlip(&a,&first,TRUE)==STATUS_IO_TIMEOUT&&!a.Dock.Pending.Address);
    CHECK(!a.Dock.Displayed.Visible&&a.Dock.Displayed.Format==D3DDDIFMT_UNKNOWN);
    CHECK(TgGpuDockSetVisibility(&a,TRUE)==STATUS_SUCCESS&&!active.Visible&&!queued.Address);
    latch_on_restore=FALSE;clean();
    setup(2);hpd=FALSE;poll_port(&a.Dock);CHECK(a.Dock.Aux.ready&&!TgGpuDockConnected(&a)&&claims==1);
    hpd=TRUE;poll_port(&a.Dock);CHECK(TgGpuDockConnected(&a)&&claims==1);clean();
    setup(2);edid[7]=1;poll_port(&a.Dock);CHECK(!TgGpuDockConnected(&a)&&claims==1&&releases==1);
    poll_port(&a.Dock);CHECK(claims==1);clean();
    setup(2);dma_config=1;dma_asid=0x80000000;poll_port(&a.Dock);CHECK(!a.Dock.Clock.owned&&releases==1&&!TgGpuDockConnected(&a));clean();
    setup(2);battery_status.Board=3;poll_port(&a.Dock);CHECK(!claims&&!TgGpuDockConnected(&a));clean();
    setup(2);battery_status.SampleAgeMs=2001;poll_port(&a.Dock);CHECK(!claims);clean();
    for(unsigned op=1;op<=5;++op)for(unsigned partial=0;partial<2;++partial) {
        setup(2);stage_fail=op;stage_partial=partial;
        poll_port(&a.Dock);
        if(op>2)CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)!=STATUS_SUCCESS);
        CHECK(!a.Dock.Published&&!owned(&a.Dock)&&releases==1);clean();
    }
    for(unsigned op=6;op<=10;++op) {
        setup(2);poll_port(&a.Dock);CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)==STATUS_SUCCESS);
        stage_fail=op;cache_disconnected(&a.Dock);CHECK(retire(&a.Dock)!=STATUS_SUCCESS&&owned(&a.Dock)&&!releases);
        CHECK(TgGpuDockConnected(&a)==(op==6)); /* never free the live primary */
        clean();CHECK(!TgGpuDockConnected(&a));
    }
    setup(2);defer_op=TG_GPU_PMIC_DP_CLAIM;poll_port(&a.Dock);
    CHECK(request_live&&a.Dock.Request&&rail_token&&!a.Dock.Token&&!releases);
    CHECK(retire(&a.Dock)==STATUS_IO_TIMEOUT&&!releases);
    receipt.complete=TRUE;CHECK(retire(&a.Dock)==STATUS_SUCCESS&&!owned(&a.Dock)&&releases==1);clean();
    setup(2);bad_claim=TRUE;poll_port(&a.Dock);CHECK(!owned(&a.Dock)&&releases==1);clean();
    setup(2);fail_op=TG_GPU_PMIC_DP_CLAIM;poll_port(&a.Dock);CHECK(!owned(&a.Dock)&&releases==1);clean();
    setup(2);defer_op=TG_GPU_PMIC_DP_CLAIM;poll_port(&a.Dock);receipt.complete=TRUE;bad_claim=TRUE;
    ((struct tg_gpu_pmic_request*)receipt.data)->address=TG_GPU_RAIL_STATE_ACK|9;rail_seq=rail_token=9;
    CHECK(retire(&a.Dock)==STATUS_DEVICE_BUSY&&a.Dock.ClaimUncertain&&!releases);
    rail_seq=rail_token=a.Dock.ExpectedToken;clean();
    setup(2);defer_op=TG_GPU_PMIC_DP_ENABLE;poll_port(&a.Dock);CHECK(request_live&&a.Dock.Token&&rail_enabled&&!a.Dock.Clock.owned);
    receipt.complete=TRUE;clean();CHECK(releases==1);
    setup(2);CHECK(TgGpuDockStart(&a)==STATUS_SUCCESS);poll_port(&a.Dock);
    join_status=STATUS_TIMEOUT;CHECK(TgGpuDockStop(&a)==STATUS_IO_TIMEOUT&&a.Dock.Thread&&owned(&a.Dock)&&provider_refs);
    join_status=STATUS_SUCCESS;close_status=STATUS_IO_DEVICE_ERROR;
    CHECK(TgGpuDockStop(&a)==STATUS_IO_DEVICE_ERROR&&a.Dock.Thread&&!owned(&a.Dock)&&!provider_refs);
    close_status=STATUS_SUCCESS;CHECK(TgGpuDockStop(&a)==STATUS_SUCCESS&&!a.Dock.Thread);
    setup(2);create_status=STATUS_NO_MEMORY;CHECK(TgGpuDockStart(&a)==STATUS_NO_MEMORY&&!a.Dock.Thread);clean();
    setup(2);busy_gate=&a.Dock.Gate;CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)==STATUS_IO_TIMEOUT&&!claims);busy_gate=NULL;clean();
    setup(2);poll_port(&a.Dock);busy_gate=&a.Queue.DispatchGate;
    CHECK(retire(&a.Dock)==STATUS_IO_TIMEOUT&&a.Dock.Clock.owned&&rail_token&&!releases);
    busy_gate=NULL;clean();
    setup(2);a.Dock.Notified=TRUE;a.Dock.NotifyReady=TRUE;wake_stop=TRUE;
    CHECK(TgGpuDockStart(&a)==STATUS_SUCCESS);thread_routine(thread_context);
    CHECK(thread_done&&notifications==2&&!owned(&a.Dock)&&!provider_refs);
    CHECK(TgGpuDockStop(&a)==STATUS_SUCCESS&&!a.Dock.Thread);
    /* Lite has no dock. A failed external publish can also retain cleanup
     * ownership with Selected still false. Neither case may enter video
     * register access or take a PASSIVE/DISPATCH lock at DIRQL. */
    setup(1);a.Resources.DockAvailable=FALSE;a.Dock.Reported=FALSE;
    level=3;
    unsigned writes=vblank_writes;
    CHECK(TgGpuDockControlVblank(&a)==STATUS_SUCCESS && vblank_writes==writes);
    a.Dock.Published=TRUE;
    CHECK(TgGpuDockControlVblank(&a)==STATUS_SUCCESS && vblank_writes==writes);
    a.Dock.Published=FALSE;level=0;
    setup(2);poll_port(&a.Dock);a.Panel.NotifyMpoVBlank=TRUE;
    CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)==STATUS_SUCCESS && a.Dock.Video.irq);
    level=3;
    for(UINT i=0;i<TG_GPU_VBLANK_LIMIT;++i){irq=TRUE;CHECK(TgGpuDockInterrupt(&a));}
    CHECK(a.Dock.Video.irq && !a.Engine.FaultIsr.DockStormCount);
    irq_disable_fail=TRUE;irq=TRUE;CHECK(TgGpuDockInterrupt(&a));
    CHECK(a.Dock.Video.irq && a.Dock.Published && a.Engine.FaultIsr.DockStormCount==1);
    irq_disable_fail=FALSE;irq=TRUE;CHECK(TgGpuDockInterrupt(&a));
    CHECK(!a.Dock.Video.irq && a.Panel.DockRate.Masked && a.Engine.FaultIsr.DockStormCount==1);
    CHECK(TgGpuDockControlVblank(&a)==STATUS_SUCCESS && !a.Dock.Video.irq);
    level=0;clean();
    setup(2);a.Dock.Selected=TRUE;select_panel_on_gate=TRUE;
    CHECK(TgGpuDockSetVisibility(&a,FALSE)==STATUS_SUCCESS&&panel_visibility_calls==1&&!a.Panel.SourceVisible);clean();
    setup(2);poll_port(&a.Dock);a.Panel.NotifyMpoVBlank=TRUE;
    CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)==STATUS_SUCCESS&&a.Dock.Video.irq);
    irq_disable_fail=TRUE;cache_disconnected(&a.Dock);unsigned before=stage_count;
    CHECK(retire(&a.Dock)==STATUS_IO_DEVICE_ERROR&&a.Dock.Published&&a.Dock.Video.ready&&TgGpuDockConnected(&a)&&stage_count==before);
    level=3;irq=TRUE;CHECK(TgGpuDockInterrupt(&a));level=0;
    irq_disable_fail=FALSE;clean();
    setup(2);poll_port(&a.Dock);a.Panel.NotifyMpoVBlank=TRUE;irq_enable_fail=irq_disable_fail=TRUE;
    CHECK(TgGpuDockSetTarget(&a,0,2,TRUE)==STATUS_IO_DEVICE_ERROR&&a.Dock.Published&&owned(&a.Dock)&&!a.Dock.Selected);
    level=3;irq=TRUE;CHECK(TgGpuDockInterrupt(&a));level=0;
    irq_enable_fail=irq_disable_fail=FALSE;clean();
    const char text[]="PASS: real WDK dock coordinator; board/PD/HPD/EDID/DMA gates, modes/latched flip receipts, hidden source, reverse retirement, 20 stage failures, late and uncertain tokens, callback/thread/handle lifetime (CPU only)\r\n";
    ULONG n;WriteFile(GetStdHandle((ULONG)-11),text,sizeof(text)-1,&n,NULL);ExitProcess(0);
}
