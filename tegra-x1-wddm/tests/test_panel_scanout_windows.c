/* SPDX-License-Identifier: MIT
 * Real WDK DDIs and display backend; explicit allocation/MMIO/time substitutes.
 * This does not drive a physical GPU or demonstrate visible hardware rotation.
 */
#include "../windows/adapter.h"
#include "../windows/allocation.h"
#include "../windows/diagnostic_events.h"
#include "../windows/panel_snapshot.h"
#include "../platform/t214_resources.h"
#include <ntimage.h>

__declspec(dllimport) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
static ULONG_PTR cookie=0x2b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={
    .Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&cookie};
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
void *memset(void *p,int value,size_t n)
{ UCHAR *d=p;while(n--)*d++=(UCHAR)value;return p; }
void *memcpy(void *p,const void *s,size_t n)
{ UCHAR *d=p;const UCHAR *b=s;while(n--)*d++=*b++;return p; }
int memcmp(const void *x,const void *y,size_t n)
{const UCHAR*a=x,*b=y;while(n--){if(*a!=*b)return *a-*b;++a;++b;}return 0;}
#define DC_CHECK CHECK
#include "dc_model.h"

KUSER_SHARED_DATA ki_user_shared_data;
static struct display_model model;
static TG_GPU_ADAPTER adapter;
static KIRQL level;
static BOOLEAN dpc_queued, timer_armed;
static ULONGLONG timer_due;
static UINT rearm_events, timer_arms, timer_cancels, dpc_flushes;
extern NTSTATUS TgDockFixtureStopStatus;
static PKDEFERRED_ROUTINE timer_callback;
static VOID NTAPI init_timer_lock(PKSPIN_LOCK lock) { *lock=0; }
static KIRQL NTAPI timer_lock(PKSPIN_LOCK lock)
{ CHECK(!*lock && level<=DISPATCH_LEVEL);*lock=1;KIRQL old=level;level=DISPATCH_LEVEL;return old; }
static VOID NTAPI timer_unlock(PKSPIN_LOCK lock,KIRQL old)
{ CHECK(*lock && level==DISPATCH_LEVEL);*lock=0;level=old; }
__typeof__(&KeInitializeSpinLock) const __imp_KeInitializeSpinLock=init_timer_lock;
__typeof__(&KeAcquireSpinLockRaiseToDpc) const __imp_KeAcquireSpinLockRaiseToDpc=timer_lock;
__typeof__(&KeReleaseSpinLock) const __imp_KeReleaseSpinLock=timer_unlock;
static VOID NTAPI init_timer(PKTIMER timer) { CHECK(timer==&adapter.Panel.VblankTimer); }
static VOID NTAPI init_dpc(PRKDPC dpc,PKDEFERRED_ROUTINE routine,PVOID context)
{ CHECK(dpc==&adapter.Panel.VblankDpc && context==&adapter);timer_callback=routine; }
static BOOLEAN NTAPI queue_retry(PRKDPC dpc,PVOID p,PVOID q)
{ CHECK(dpc==&adapter.Panel.VblankDpc && !p && !q);BOOLEAN old=dpc_queued;dpc_queued=TRUE;return !old; }
static BOOLEAN NTAPI set_timer(PKTIMER timer,LARGE_INTEGER due,PKDPC dpc)
{
    CHECK(level==DISPATCH_LEVEL && timer==&adapter.Panel.VblankTimer && dpc==&adapter.Panel.VblankDpc && due.QuadPart<0);
    ++timer_arms;timer_armed=TRUE; timer_due=KeQueryInterruptTime()-due.QuadPart;return FALSE;
}
static BOOLEAN NTAPI cancel_timer(PKTIMER timer)
{ CHECK(timer==&adapter.Panel.VblankTimer && level==DISPATCH_LEVEL);++timer_cancels;timer_armed=FALSE;return TRUE; }
static VOID fire_dpc(void)
{
    CHECK(dpc_queued || (timer_armed && KeQueryInterruptTime()>=timer_due));
    timer_armed=dpc_queued=FALSE;level=DISPATCH_LEVEL;
    timer_callback(&adapter.Panel.VblankDpc,&adapter,NULL,NULL);level=PASSIVE_LEVEL;
}
static VOID NTAPI flush_dpcs(VOID) { CHECK(level==PASSIVE_LEVEL);++dpc_flushes;if (dpc_queued) fire_dpc(); }
__typeof__(&KeInitializeTimer) const __imp_KeInitializeTimer=init_timer;
__typeof__(&KeInitializeDpc) const __imp_KeInitializeDpc=init_dpc;
__typeof__(&KeInsertQueueDpc) const __imp_KeInsertQueueDpc=queue_retry;
__typeof__(&KeSetTimer) const __imp_KeSetTimer=set_timer;
__typeof__(&KeCancelTimer) const __imp_KeCancelTimer=cancel_timer;
__typeof__(&KeFlushQueuedDpcs) const __imp_KeFlushQueuedDpcs=flush_dpcs;
VOID TgGpuTraceDisplay(const TG_GPU_DISPLAY_EVENT *e)
{ CHECK(level==DISPATCH_LEVEL && e->Operation==TgGpuDisplayVblankRearmed && e->PathId==7);++rearm_events; }
static LONGLONG raster_ticks=100;
static LARGE_INTEGER NTAPI raster_qpc(PLARGE_INTEGER hz)
{
    CHECK(level==3);
    if (hz) hz->QuadPart=78000000;
    return (LARGE_INTEGER){.QuadPart=raster_ticks};
}
__typeof__(&KeQueryPerformanceCounter) const __imp_KeQueryPerformanceCounter=raster_qpc;
static BOOLEAN auto_latch=TRUE;
static BOOLEAN select_dock_during_sync, lose_dc_during_sync, skip_sync;
static BOOLEAN corrupt_active_size_on_latch=FALSE;
static BOOLEAN drop_target_active_on_latch=FALSE;
static UINT stalls, notifications, sync_calls;
static ULONGLONG reported_present;
static UINT64 reported_address;
static DXGK_INTERRUPT_TYPE reported_type;
static BOOLEAN full_scanout_segment;
static BOOLEAN debug_privilege = TRUE;
static void (*on_advance)(void);
static BOOLEAN NTAPI privilege(LUID value, KPROCESSOR_MODE mode)
{ CHECK(value.LowPart==SE_DEBUG_PRIVILEGE && !value.HighPart && mode==UserMode);return debug_privilege; }
static KPROCESSOR_MODE NTAPI previous_mode(VOID) { return UserMode; }
BOOLEAN (NTAPI *const __imp_SeSinglePrivilegeCheck)(LUID,KPROCESSOR_MODE)=privilege;
KPROCESSOR_MODE (NTAPI *const __imp_ExGetPreviousMode)(VOID)=previous_mode;

static KIRQL NTAPI current_irql(VOID) { return level; }
KIRQL (NTAPI *const __imp_KeGetCurrentIrql)(VOID)=current_irql;
static void advance(ULONGLONG ticks)
{
    /* The test variants use the WDK's relocatable shared-time support. */
    *(volatile ULONGLONG *)&ki_user_shared_data.InterruptTime+=ticks;
    if(auto_latch)latch(&model,true);
    if(on_advance) {
        void (*callback)(void)=on_advance;
        on_advance=NULL;
        callback();
    }
    if(corrupt_active_size_on_latch) {
        model.assembly[T214_DC_ACTIVE_SIZE]=0u;
        model.active[T214_DC_ACTIVE_SIZE]=0u;
    }
    if(drop_target_active_on_latch)
        adapter.Panel.TargetActive=FALSE;
}
static VOID NTAPI stall(ULONG us)
{ CHECK((level==PASSIVE_LEVEL || level==15) && us==1);++stalls;advance(1000); }
static NTSTATUS NTAPI delay(KPROCESSOR_MODE mode,BOOLEAN alert,PLARGE_INTEGER interval)
{ CHECK(level==PASSIVE_LEVEL && mode==KernelMode && !alert && interval->QuadPart==-10000);advance(10000);return STATUS_SUCCESS; }
VOID (NTAPI *const __imp_KeStallExecutionProcessor)(ULONG)=stall;
NTSTATUS (NTAPI *const __imp_KeDelayExecutionThread)(KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER)=delay;
static NTSTATUS APIENTRY synchronize(HANDLE handle,PKSYNCHRONIZE_ROUTINE routine,
    PVOID context,ULONG message,PBOOLEAN result)
{
    CHECK(handle==&adapter && !message && level<=DISPATCH_LEVEL);
    if(lose_dc_during_sync){adapter.Panel.Dc.owned=false;lose_dc_during_sync=FALSE;}
    if(skip_sync){*result=FALSE;return STATUS_SUCCESS;}
    if(select_dock_during_sync){adapter.Dock.Selected=TRUE;select_dock_during_sync=FALSE;}
    KIRQL old=level;level=3;++sync_calls;*result=routine(context);level=old;
    return STATUS_SUCCESS;
}
static VOID APIENTRY interrupt(HANDLE handle,DXGKARGCB_NOTIFY_INTERRUPT_DATA *data)
{
    CHECK(handle==&adapter && level==3);
    ++notifications;
    reported_type=data->InterruptType;
    if (reported_type==DXGK_INTERRUPT_CRTC_VSYNC) {
        CHECK(data->CrtcVsync.VidPnTargetId==7);
        reported_address=(UINT64)data->CrtcVsync.PhysicalAddress.QuadPart;
        reported_present=0;
        return;
    }
    CHECK(reported_type==DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2);
    CHECK(data->CrtcVsyncWithMultiPlaneOverlay2.VidPnTargetId==7);
    CHECK(data->CrtcVsyncWithMultiPlaneOverlay2.PhysicalAdapterMask==1);
    CHECK(data->Flags.Value==1); /* Valid mask; ordinary VBlank, not HSync. */
    const UINT count=data->CrtcVsyncWithMultiPlaneOverlay2.MultiPlaneOverlayVsyncInfoCount;
    CHECK(count<=1);
    reported_present=count?data->CrtcVsyncWithMultiPlaneOverlay2.pMultiPlaneOverlayVsyncInfo[0].PresentId:0;
}
static BOOLEAN APIENTRY queue_dpc(HANDLE handle)
{ CHECK(handle==&adapter && level==3);return TRUE; }

/* Child and scanout DDIs are exercised through the display registration. */
NTSTATUS TgGpuCreateScanoutSegment(const DXGKRNL_INTERFACE *dxgk,TG_GPU_TABLE_SEGMENT *tables)
{ (void)dxgk;(void)tables;CHECK(FALSE);return STATUS_NOT_IMPLEMENTED; }
BOOLEAN TgGpuScanoutSupportsDirectFlip(const TG_GPU_TABLE_SEGMENT *tables)
{ CHECK(tables==&adapter.Tables);return full_scanout_segment; }
NTSTATUS APIENTRY TgGpuDdiGetStandardAllocationDriverData(HANDLE context,DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA *args)
{ (void)context;(void)args;CHECK(FALSE);return STATUS_NOT_IMPLEMENTED; }
void TgGpuRegisterPanelVidPn(DRIVER_INITIALIZATION_DATA *ddis)
{ (void)ddis; /* Exercised by test-panel-timings. */ }
NTSTATUS TgGpuDdiStopDevice(PVOID context)
{ (void)context;CHECK(FALSE);return STATUS_NOT_IMPLEMENTED; }
NTSTATUS TgGpuDdiRemoveDevice(PVOID context)
{ (void)context;CHECK(FALSE);return STATUS_NOT_IMPLEMENTED; }

static TG_GPU_PRIMARY_ALLOCATION_REQUEST allocations[4];
/* Real metadata ownership/rejection is covered by test-context. This fixture
 * supplies four known immutable KMD handles to exercise display DDIs. */
NTSTATUS TgGpuGetScanoutSurface(TG_GPU_CONTEXT_ENGINE *engine,HANDLE handle,
    TG_GPU_PRIMARY_ALLOCATION_REQUEST *out)
{
    CHECK(engine==&adapter.Engine && out);
    for(UINT i=0;i<4;++i)if(handle==&allocations[i]){*out=allocations[i];return STATUS_SUCCESS;}
    return STATUS_INVALID_PARAMETER;
}
NTSTATUS TgGpuResolveScanoutAddress(const TG_GPU_TABLE_SEGMENT *tables,
    UINT64 address,UINT64 bytes,UINT64 *out)
{
    CHECK(tables==&adapter.Tables && bytes==T214_GPU_POST_FB_SIZE);
    if((address&4095) || address<0x98000000 || address>0x99000000-bytes)
        return STATUS_INVALID_ADDRESS;
    *out=address;return STATUS_SUCCESS;
}

static void signal_vblank(const DRIVER_INITIALIZATION_DATA *d)
{
    model.assembly[T214_DC_INT_STATUS]|=T214_DC_VBLANK_INT;
    KIRQL old=level;level=3;
    CHECK(d->DxgkDdiInterruptRoutine(&adapter,0));
    level=old;
}
static void active_layout_is(UINT64 address,BOOLEAN visible,enum tg_t214_dc_rotation rotation)
{
    struct tg_t214_dc_scanout active;
    CHECK(tg_t214_dc_latched_surface(&adapter.Panel.Dc,&active));
    CHECK(active.address==address && active.visible==(visible!=FALSE) && active.rotation==rotation);
    struct tg_t214_dc_layout l;
    CHECK(tg_t214_dc_get_layout(rotation,&l));
    CHECK((model.active[T214_DC_WIN_A_OPTIONS]&0x15)==l.options);
    CHECK(model.active[T214_DC_WIN_A_STRIDE]==l.pitch);
    CHECK(model.active[T214_DC_WIN_A_H_OFFSET]==l.h_offset && model.active[T214_DC_WIN_A_V_OFFSET]==l.v_offset);
}
static void active_is(UINT64 address,BOOLEAN visible)
{ active_layout_is(address,visible,TG_T214_DC_IDENTITY); }

static const DRIVER_INITIALIZATION_DATA *race_ddis;
static DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *race_args;
static void interleave_flip(void)
{
    DXGK_MULTIPLANE_OVERLAY_PLANE3 *plane=race_args->ppPlanes[0];
    plane->InputFlags.FlipImmediate=0;
    plane->PresentId=399;
    CHECK(race_ddis->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,race_args)==STATUS_SUCCESS);
}

__declspec(noinline) static void column_controls(const DRIVER_INITIALIZATION_DATA *d)
{
    DXGKARG_SETVIDPNSOURCEADDRESS mode={.PrimarySegment=TG_GPU_SCANOUT_SEGMENT,
        .Flags.ModeChange=1,.PrimaryAddress.QuadPart=0x98800000};
    DXGK_PRIMARYCONTEXTDATA primary={.SegmentId=TG_GPU_SCANOUT_SEGMENT,
        .SegmentAddress.QuadPart=0x98800000};
    DXGK_PRIMARYCONTEXTDATA *contexts[]={&primary};
    DXGK_MULTIPLANE_OVERLAY_PLANE3 plane={.ContextCount=1,.ppContextData=contexts,
        .InputFlags.Enabled=1,.PlaneAttributes={.SrcRect={0,0,1280,720},.DstRect={0,0,720,1280},
        .ColorSpaceType=D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709}};
    DXGK_MULTIPLANE_OVERLAY_PLANE3 *planes[]={&plane};
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 args={.PlaneCount=1,.ppPlanes=planes};
    for(UINT i=0;i<2;++i) {
        const enum tg_t214_dc_rotation rotation=i?TG_T214_DC_CCW270:TG_T214_DC_CCW90;
        allocations[2+i]=(TG_GPU_PRIMARY_ALLOCATION_REQUEST){
            .Buffer={TG_GPU_ALLOCATION_ABI,TG_GPU_ALLOCATION_CPU_VISIBLE|TG_GPU_ALLOCATION_DISPLAY_PRIMARY,T214_GPU_POST_FB_SIZE},
            .Format=D3DDDIFMT_A8R8G8B8,.Rotation=i?D3DDDI_ROTATION_270:D3DDDI_ROTATION_90,
            .Width=1280,.Height=720,.Pitch=5120,.ModeRotation=D3DDDI_ROTATION_180};
        /* ModeRotation deliberately differs. Only immutable storage drives
         * the legacy primary; same address across opposite scan directions. */
        mode.hAllocation=primary.hAllocation=&allocations[2+i];
        CHECK(d->DxgkDdiSetVidPnSourceAddress(&adapter,&mode)==STATUS_SUCCESS);
        active_layout_is(0x98800000,TRUE,rotation);
        struct tg_gpu_panel_snapshot_v2 snapshot={.base={.magic=TG_GPU_PANEL_SNAPSHOT_MAGIC,
            .version=TG_GPU_PANEL_SNAPSHOT_VERSION2,.size=sizeof(snapshot)}};
        CHECK(sizeof(snapshot)==336);
        DXGKARG_ESCAPE query={.Flags.HardwareAccess=1,.pPrivateDriverData=&snapshot,
            .PrivateDriverDataSize=sizeof(snapshot)};
        const UINT snapshot_writes=model.writes;
        const UINT64 next_submission=adapter.Panel.NextSubmission;
        CHECK(d->DxgkDdiEscape(&adapter,&query)==STATUS_SUCCESS);
        CHECK(model.writes==snapshot_writes+2 && adapter.Panel.NextSubmission==next_submission);
        CHECK(snapshot.base.flags==3 && snapshot.base.address==0x98800000 && snapshot.base.rotation==(UINT)rotation);
        CHECK(snapshot.displayed.address==snapshot.base.address && snapshot.displayed.storage.width==1280 &&
            snapshot.displayed.storage.height==720 && snapshot.displayed.storage.pitch==5120 &&
            snapshot.displayed.storage.mode_rotation==D3DDDI_ROTATION_180 &&
            snapshot.displayed.storage.origin==TG_GPU_PANEL_BINDING_LEGACY &&
            snapshot.displayed.physical_rotation==(UINT)rotation &&
            snapshot.displayed.submission==snapshot.completed_submission);
        CHECK(TgGpuPanelSetVisibility(&adapter,FALSE)==STATUS_SUCCESS);
        active_layout_is(0x98800000,FALSE,rotation);
        CHECK(TgGpuPanelSetTargetActive(&adapter,FALSE)==STATUS_SUCCESS);
        CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
        active_layout_is(0x98800000,FALSE,rotation);
        CHECK(TgGpuPanelSetTargetActive(&adapter,TRUE)==STATUS_SUCCESS);
        active_layout_is(0x98800000,TRUE,rotation);

        plane.PlaneAttributes.Rotation=D3DDDI_ROTATION_IDENTITY;
        const UINT writes=model.writes;
        CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_INVALID_PARAMETER);
        CHECK(model.writes==writes); /* no identity fetch on landscape backing */
        plane.PlaneAttributes.Rotation=i?D3DDDI_ROTATION_90:D3DDDI_ROTATION_270;
        plane.PresentId=300+i;
        CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
        const UINT64 pending=adapter.Panel.Pending.Submission;
        CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_RETRY &&
              !args.OutputFlags.PrePresentNeeded && adapter.Panel.Pending.Submission==pending &&
              adapter.Panel.Pending.Rotation==rotation);
        signal_vblank(d);CHECK(reported_present!=plane.PresentId);
        latch(&model,true);signal_vblank(d);CHECK(reported_present==plane.PresentId);
        active_layout_is(0x98800000,TRUE,rotation);

        plane.InputFlags.Enabled=0;plane.ContextCount=0;plane.ppContextData=NULL;
        CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
        latch(&model,true);signal_vblank(d);
        active_layout_is(0x98800000,FALSE,rotation);
        CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
        active_layout_is(0x98800000,TRUE,rotation);
        plane.InputFlags.Enabled=1;plane.ContextCount=1;plane.ppContextData=contexts;
        plane.InputFlags.FlipImmediate=1;plane.PresentId=310+i;
        CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
        CHECK(adapter.Panel.Displayed.PresentId==plane.PresentId && !adapter.Panel.Pending.Address);
        /* A newer same-address request enters after the first real latch but
         * before its synchronous waiter resumes. The old waiter must not
         * erase Pending or overwrite its PresentId when returning success. */
        if(i==1) {
            plane.PresentId=398;
            race_ddis=d;race_args=&args;on_advance=interleave_flip;
            CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
            CHECK(adapter.Panel.Displayed.PresentId==398 && adapter.Panel.Pending.PresentId==399);
            latch(&model,true);signal_vblank(d);
            CHECK(reported_present==399 && !adapter.Panel.Pending.Address);
        }
        plane.InputFlags.FlipImmediate=0;
    }
    /* Return through a real portrait primary and leave fixtures usable. */
    mode.hAllocation=&allocations[0];mode.PrimaryAddress.QuadPart=0x98000000;
    CHECK(d->DxgkDdiSetVidPnSourceAddress(&adapter,&mode)==STATUS_SUCCESS);
    active_is(0x98000000,TRUE);
}

static void snapshot_controls(const DRIVER_INITIALIZATION_DATA *d)
{
    static UINT32 pixels[T214_GPU_POST_FB_SIZE/4];
    struct tg_gpu_panel_snapshot s={.magic=TG_GPU_PANEL_SNAPSHOT_MAGIC,
        .version=TG_GPU_PANEL_SNAPSHOT_VERSION,.size=sizeof(s)};
    CHECK(sizeof(s)==192);
    DXGKARG_ESCAPE request={.Flags={.HardwareAccess=1},.pPrivateDriverData=&s,
        .PrivateDriverDataSize=sizeof(s)};
    const UINT before=model.writes;
    debug_privilege=FALSE;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_PRIVILEGE_NOT_HELD && model.writes==before);
    debug_privilege=TRUE;
    request.Flags.HardwareAccess=0;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_INVALID_PARAMETER && model.writes==before);
    request.Flags.HardwareAccess=1;
    --request.PrivateDriverDataSize;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_INVALID_PARAMETER && model.writes==before);
    ++request.PrivateDriverDataSize;
    ++s.version;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_GRAPHICS_DRIVER_MISMATCH && model.writes==before);
    --s.version;
    adapter.Tables.Scanout=(TG_GPU_PRIVATE_MEMORY){.Handle=&adapter,.CpuAddress=pixels,
        .SystemPhysicalAddress={.QuadPart=0x98c00000},.Bytes=sizeof(pixels)};
    const UINT32 colors[]={0xffff0000,0xff00ff00,0xff0000ff,0xffffff00};
    for(UINT i=0;i<4;++i)pixels[(i&2?960:320)*720+(i&1?540:180)]=colors[i];
    model.assembly[T214_DC_INT_STATUS]=T214_DC_VBLANK_INT | (1u<<8);
    model.assembly[T214_DC_WIN_A_UNDERFLOW]=13;
    /* Assembly is not active scanout. The reader must select and restore the
     * active bank without copying it to armed/active or consuming an IRQ. */
    UINT saved=model.assembly[T214_DC_WIN_A_ADDR];
    model.assembly[T214_DC_WIN_A_ADDR]=0xdead0000;
    const TG_GPU_PANEL_FLIP displayed=adapter.Panel.Displayed;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_SUCCESS);
    CHECK(s.flags==7 && s.address==0x98c00000 && s.rotation==0);
    CHECK(s.width==720 && s.height==1280 && s.pitch==2880 && !s.v_offset);
    for(UINT i=0;i<4;++i)CHECK(s.pixels[i].bgra==colors[i]);
    CHECK(s.underflow==13 && s.interrupt_status==(T214_DC_VBLANK_INT | (1u<<8)));
    CHECK(model.writes==before+2 && model.assembly[T214_DC_STATE_ACCESS]==0);
    CHECK(model.assembly[T214_DC_WIN_A_ADDR]==0xdead0000 &&
        model.assembly[T214_DC_INT_STATUS]==s.interrupt_status &&
        adapter.Panel.Displayed.PresentId==displayed.PresentId && !adapter.Panel.Pending.Address);
    model.assembly[T214_DC_STATE_CONTROL]=T214_DC_WIN_A_ACT_REQ;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_SUCCESS &&
        s.flags==TG_GPU_PANEL_SNAPSHOT_LAYOUT && !s.pixels[0].bgra);
    model.assembly[T214_DC_STATE_CONTROL]=0;
    ++adapter.Tables.Scanout.SystemPhysicalAddress.QuadPart;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_SUCCESS && s.flags==3 && !s.pixels[0].bgra);
    --adapter.Tables.Scanout.SystemPhysicalAddress.QuadPart;
    --adapter.Tables.Scanout.Bytes;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_SUCCESS && s.flags==3);
    adapter.Tables.Scanout=(TG_GPU_PRIVATE_MEMORY){0};
    model.assembly[T214_DC_WIN_A_ADDR]=saved;
    model.assembly[T214_DC_INT_STATUS]=0;
    const UINT stopped_writes=model.writes;
    adapter.Panel.Stopping=TRUE;
    CHECK(d->DxgkDdiEscape(&adapter,&request)==STATUS_DEVICE_NOT_READY && model.writes==stopped_writes);
    adapter.Panel.Stopping=FALSE;
}

static NTSTATUS APIENTRY create_monitor_mode(D3DKMDT_HMONITORSOURCEMODESET set,
    D3DKMDT_MONITOR_SOURCE_MODE **mode)
{
    *mode=(D3DKMDT_MONITOR_SOURCE_MODE *)set;
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY add_monitor_mode(D3DKMDT_HMONITORSOURCEMODESET set,
    D3DKMDT_MONITOR_SOURCE_MODE *mode)
{
    CHECK((PVOID)set==(PVOID)mode && mode->Preference==D3DKMDT_MP_PREFERRED);
    return STATUS_SUCCESS;
}

static void check_reported_child(DRIVER_INITIALIZATION_DATA *d)
{
    struct { DXGK_CHILD_DESCRIPTOR slots[2]; ULONG guard; } out;
    const ULONG slot=sizeof(out.slots[0]);
    DXGK_CHILD_STATUS status={.Type=StatusConnection,.ChildUid=adapter.Panel.Boot.TargetId};
    DXGK_DEVICE_DESCRIPTOR desc={0};
    const UINT writes=model.writes;
    memset(&out,0xa5,sizeof(out));
    CHECK(d->DxgkDdiQueryChildRelations(&adapter,out.slots,slot-1)==STATUS_BUFFER_TOO_SMALL);
    CHECK(d->DxgkDdiQueryChildRelations(&adapter,out.slots,slot)==STATUS_BUFFER_TOO_SMALL);
    CHECK(d->DxgkDdiQueryChildRelations(&adapter,out.slots,slot+1)==STATUS_BUFFER_TOO_SMALL);
    for(UINT i=0;i<sizeof(out);++i) CHECK(((UCHAR *)&out)[i]==0xa5);
    CHECK(d->DxgkDdiQueryChildRelations(&adapter,out.slots,slot*2)==STATUS_SUCCESS);
    CHECK(out.slots[0].ChildDeviceType==TypeVideoOutput && out.slots[0].ChildUid==status.ChildUid &&
          out.slots[0].AcpiUid==adapter.Panel.Boot.AcpiId &&
          out.slots[0].ChildCapabilities.HpdAwareness==HpdAwarenessAlwaysConnected);
    for(UINT i=0;i<slot;++i) CHECK(((UCHAR *)&out.slots[1])[i]==0);
    CHECK(out.guard==0xa5a5a5a5u);
    memset(&out,0xa5,sizeof(out));
    CHECK(d->DxgkDdiQueryChildRelations(&adapter,out.slots,sizeof(out))==STATUS_SUCCESS);
    for(UINT i=0;i<slot;++i) CHECK(((UCHAR *)&out.slots[1])[i]==0);
    CHECK(out.guard==0xa5a5a5a5u);
    CHECK(d->DxgkDdiQueryChildStatus(&adapter,&status,TRUE)==STATUS_SUCCESS && status.HotPlug.Connected);
    CHECK(d->DxgkDdiQueryDeviceDescriptor(&adapter,status.ChildUid,&desc)==STATUS_MONITOR_NO_DESCRIPTOR);
    DXGKARG_UPDATEMONITORLINKINFO link={.VideoPresentTargetId=status.ChildUid};
    link.MonitorLinkInfo.Capabilities.Value=MAXULONG;
    CHECK(d->DxgkDdiUpdateMonitorLinkInfo(&adapter,&link)==STATUS_SUCCESS &&
          !link.MonitorLinkInfo.Capabilities.Value);
    D3DKMDT_MONITOR_SOURCE_MODE mode={0};
    DXGK_MONITORSOURCEMODESET_INTERFACE modes={.pfnCreateNewModeInfo=create_monitor_mode,.pfnAddMode=add_monitor_mode};
    DXGKARG_RECOMMENDMONITORMODES request={.VideoPresentTargetId=status.ChildUid,
        .hMonitorSourceModeSet=(D3DKMDT_HMONITORSOURCEMODESET)&mode,.pMonitorSourceModeSetInterface=&modes};
    CHECK(d->DxgkDdiRecommendMonitorModes(&adapter,&request)==STATUS_SUCCESS &&
          mode.VideoSignalInfo.ActiveSize.cx==TgGpuPanelSignal.ActiveSize.cx);
    request.VideoPresentTargetId=link.VideoPresentTargetId=++status.ChildUid;
    CHECK(d->DxgkDdiUpdateMonitorLinkInfo(&adapter,&link)==STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET);
    CHECK(d->DxgkDdiRecommendMonitorModes(&adapter,&request)==STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET);
    CHECK(d->DxgkDdiQueryChildStatus(&adapter,&status,TRUE)==STATUS_INVALID_PARAMETER);
    CHECK(d->DxgkDdiQueryDeviceDescriptor(&adapter,status.ChildUid,&desc)==STATUS_INVALID_PARAMETER);
    CHECK(model.writes==writes);
}

static __declspec(noinline) void direct_flip_transition(DRIVER_INITIALIZATION_DATA *d)
{
    DXGKARG_SETVIDPNSOURCEADDRESS direct={.PrimarySegment=TG_GPU_SCANOUT_SEGMENT,
        .PrimaryAddress={.QuadPart=0x98000000},.hAllocation=&allocations[0],.ContextCount=1,
        .Flags={.FlipOnNextVSync=1,.SharedPrimaryTransition=1}};
    const UINT64 old_address=adapter.Panel.Displayed.Address;
    const UINT64 old_submission=adapter.Panel.NextSubmission;
    const UINT direct_writes=model.writes;
    allocations[0].Format=D3DDDIFMT_X8R8G8B8;
    CHECK(d->DxgkDdiSetVidPnSourceAddress(&adapter,&direct)==STATUS_INVALID_PARAMETER);
    CHECK(model.writes==direct_writes+2); /* Select and restore the active read bank. */
    allocations[0].Format=D3DDDIFMT_A8R8G8B8;
    allocations[0].Rotation=D3DDDI_ROTATION_180; /* Same dimensions, different addressing. */
    CHECK(d->DxgkDdiSetVidPnSourceAddress(&adapter,&direct)==STATUS_INVALID_PARAMETER);
    CHECK(model.writes==direct_writes+4 && !model.assembly[T214_DC_STATE_CONTROL]);
    CHECK(!adapter.Panel.Pending.Address && adapter.Panel.NextSubmission==old_submission);
    active_is(old_address,TRUE);
    allocations[0].Rotation=D3DDDI_ROTATION_IDENTITY;
    CHECK(d->DxgkDdiSetVidPnSourceAddress(&adapter,&direct)==STATUS_SUCCESS);
    CHECK(adapter.Panel.Pending.Address==(UINT64)direct.PrimaryAddress.QuadPart && adapter.Panel.Displayed.Address==old_address);
    latch(&model,false);signal_vblank(d);
    CHECK(model.active[T214_DC_WIN_A_ADDR]==old_address);
    CHECK(adapter.Panel.CompletedSubmission==old_submission && adapter.Panel.Pending.Address);
    latch(&model,true);signal_vblank(d);
    active_is((UINT64)direct.PrimaryAddress.QuadPart,TRUE);
    CHECK(adapter.Panel.Displayed.Format==D3DDDIFMT_A8R8G8B8 && !adapter.Panel.Pending.Address);
}

static __declspec(noinline) void crtc_vblank_mpo_completion(const DRIVER_INITIALIZATION_DATA *d)
{
    DXGKARG_SETVIDPNSOURCEADDRESS legacy={.PrimarySegment=TG_GPU_SCANOUT_SEGMENT,
        .PrimaryAddress.QuadPart=0x98000000,.hAllocation=&allocations[0],.ContextCount=1,
        .Flags.FlipOnNextVSync=1};
    DXGK_PRIMARYCONTEXTDATA primary={.SegmentId=TG_GPU_SCANOUT_SEGMENT,
        .SegmentAddress.QuadPart=0x98400000,.hAllocation=&allocations[1]};
    DXGK_PRIMARYCONTEXTDATA *contexts[]={&primary};
    DXGK_MULTIPLANE_OVERLAY_PLANE3 plane={.ContextCount=1,.ppContextData=contexts,
        .PresentId=UINT64_C(0x100000007),.InputFlags.Enabled=1,.PlaneAttributes={
            .Rotation=D3DDDI_ROTATION_IDENTITY,.SrcRect={0,0,720,1280},.DstRect={0,0,720,1280},
            .ColorSpaceType=D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709}};
    DXGK_MULTIPLANE_OVERLAY_PLANE3 *planes[]={&plane};
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 args={.PlaneCount=1,.ppPlanes=planes};
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2,FALSE)==STATUS_SUCCESS);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_SUCCESS);
    full_scanout_segment=TRUE;
    signal_vblank(d);
    CHECK(reported_type==DXGK_INTERRUPT_CRTC_VSYNC && reported_address==0x98000000);
    CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    signal_vblank(d);
    CHECK(reported_type==DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 && !reported_present);
    latch(&model,true);signal_vblank(d);
    CHECK(reported_type==DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2 && reported_present==plane.PresentId);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2,TRUE)==STATUS_SUCCESS);
    const UINT before=notifications;
    signal_vblank(d);
    CHECK(notifications==before+1 && reported_present==plane.PresentId);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2,FALSE)==STATUS_SUCCESS);
    CHECK(d->DxgkDdiSetVidPnSourceAddress(&adapter,&legacy)==STATUS_SUCCESS);
    signal_vblank(d);CHECK(reported_present==plane.PresentId);
    latch(&model,true);signal_vblank(d);
    CHECK(reported_type==DXGK_INTERRUPT_CRTC_VSYNC && reported_address==0x98000000);

    /* The compact segment still receives compatibility MPO3 calls. */
    full_scanout_segment=FALSE;
    ++plane.PresentId;
    CHECK(d->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    latch(&model,true);signal_vblank(d);
    CHECK(reported_type==DXGK_INTERRUPT_CRTC_VSYNC && reported_address==0x98400000);
    CHECK(d->DxgkDdiSetVidPnSourceAddress(&adapter,&legacy)==STATUS_SUCCESS);
    latch(&model,true);signal_vblank(d);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,FALSE)==STATUS_SUCCESS);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2,TRUE)==STATUS_SUCCESS);
}

static BOOLEAN observe_sync(PVOID context)
{
    TG_GPU_FAULT_ISR *diag = context;
    CHECK(level==3 && diag->PanelSyncEnterCount==diag->PanelSyncExitCount+1);
    return FALSE;
}

static UINT32 dock_raster;
static bool read_dock_raster(void *ctx,bool sor,uint32_t word,uint32_t *value)
{
    CHECK(level==3 && !sor && ctx==&adapter.Dock && word==T214_DC_DISPLAY_DBG_TIMING);
    *value=dock_raster;return dock_raster!=MAXULONG;
}
static void raster_controls(const DRIVER_INITIALIZATION_DATA *d)
{
    DXGKARG_GETSCANLINE s={.VidPnTargetId=7};
    UINT writes=model.writes;
    model.assembly[T214_DC_DISPLAY_DBG_TIMING]=10+45;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && !s.InVerticalBlank && s.ScanLine==45);
    model.assembly[T214_DC_DISPLAY_DBG_TIMING]=T214_DC_DBG_V_BLANK|1290;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && s.InVerticalBlank && !s.ScanLine);
    model.assembly[T214_DC_DISPLAY_DBG_TIMING]=MAXULONG;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_DEVICE_NOT_READY && writes==model.writes);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_SUCCESS);
    signal_vblank(d); LONGLONG edge=raster_ticks;
    CHECK(adapter.Panel.PanelRate.LastVblankQpc==edge);
    raster_ticks=edge+19999;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && s.InVerticalBlank);
    raster_ticks=edge+20000;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && !s.InVerticalBlank && s.ScanLine==0);
    raster_ticks=edge+1299999;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && s.ScanLine==1279);
    raster_ticks=edge+1300000;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && s.InVerticalBlank);
    raster_ticks=edge+2600000;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_DEVICE_NOT_READY);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,FALSE)==STATUS_SUCCESS);
    adapter.Dock.Reported=TRUE;adapter.Dock.Selected=TRUE;adapter.Dock.Published=TRUE;
    adapter.Dock.Video.owned=adapter.Dock.Video.ready=true;
    adapter.Dock.Target=12;adapter.Dock.Video.io.context=&adapter.Dock;
    adapter.Dock.Video.io.read32=read_dock_raster; s.VidPnTargetId=12;
    for (UINT id=TG_DP_720P60;id<=TG_DP_1080P60;++id) {
        const struct tg_dp_mode *mode=tg_dp_mode(id);adapter.Dock.Video.mode=mode;
        dock_raster=mode->v_sync+mode->v_back+mode->height-1;
        CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && !s.InVerticalBlank && s.ScanLine==mode->height-1);
        dock_raster=T214_DC_DBG_V_BLANK;
        CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && s.InVerticalBlank);
        dock_raster=MAXULONG;adapter.Dock.Video.irq=true;
        adapter.Panel.DockRate.LastVblankQpc=raster_ticks;
        CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && s.InVerticalBlank);
        const UINT blank=mode->v_sync+mode->v_back+mode->v_front;
        const UINT htotal=mode->width+mode->h_sync+mode->h_back+mode->h_front;
        UINT64 hz=(UINT64)mode->pixel_khz*1000;
        raster_ticks+=((UINT64)(blank+17)*htotal*78000000+hz-1)/hz;
        CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_SUCCESS && !s.InVerticalBlank && s.ScanLine==17);
    }
    s.VidPnTargetId=7;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_DEVICE_NOT_READY);
    s.VidPnTargetId=13;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET);
    adapter.Dock=(TG_GPU_DOCK){0};
    s.VidPnTargetId=7; adapter.Panel.TargetActive=FALSE;
    const UINT reads=model.reads;
    CHECK(d->DxgkDdiGetScanLine(&adapter,&s)==STATUS_DEVICE_NOT_READY && model.reads==reads);
    adapter.Panel.TargetActive=TRUE;
}
static void finish_vblank_insertion(void)
{
    CHECK(!adapter.Panel.TimerReady && adapter.Panel.DpcInsertState==(TG_VBLANK_DPC_CLOSED|TG_VBLANK_DPC_INSERTING));
    dpc_queued=TRUE;
    InterlockedAnd(&adapter.Panel.DpcInsertState,~TG_VBLANK_DPC_INSERTING);
}

static void interrupt_controls(const DRIVER_INITIALIZATION_DATA *d)
{
    const UINT before_invalid=model.writes;
    CHECK(d->DxgkDdiControlInterrupt(NULL,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_INVALID_PARAMETER);
    CHECK(d->DxgkDdiControlInterrupt(NULL,DXGK_INTERRUPT_DMA_COMPLETED,TRUE)==STATUS_INVALID_PARAMETER);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_DMA_COMPLETED,TRUE)==STATUS_NOT_IMPLEMENTED);
    CHECK(!adapter.VblankRequests && before_invalid==model.writes);
    TG_GPU_FAULT_ISR *diag=&adapter.Engine.FaultIsr;
    UINT *r=model.assembly;
    const ULONG polled=TG_DC_FRAME_END, underflow=1u<<8;
    LONG entry=diag->PanelSyncEnterCount;
    CHECK(TgGpuPanelSynchronize(&adapter,observe_sync,diag)==STATUS_UNSUCCESSFUL);
    CHECK(diag->PanelSyncEnterCount==entry+1 && diag->PanelSyncExitCount==entry+1);
    skip_sync=TRUE;
    CHECK(TgGpuPanelSynchronize(&adapter,observe_sync,diag)==STATUS_UNSUCCESSFUL);
    skip_sync=FALSE;
    CHECK(diag->PanelSyncEnterCount==entry+2 && diag->PanelSyncExitCount==entry+2);
    lose_dc_during_sync=TRUE;
    const unsigned before_loss=model.writes;
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_SUCCESS);
    CHECK(!adapter.Panel.NotifyVBlank && model.writes==before_loss);
    adapter.Panel.Dc.owned=true;
    CHECK(!d->DxgkDdiInterruptRoutine(NULL,0));
    level=3;
    const unsigned before_io=model.reads+model.writes;
    CHECK(!d->DxgkDdiInterruptRoutine(&adapter,1) && model.reads+model.writes==before_io);
    r[T214_DC_INT_ENABLE]=polled|underflow;
    r[T214_DC_INT_STATUS]=polled|underflow;
    const unsigned before_writes=model.writes;
    CHECK(!d->DxgkDdiInterruptRoutine(&adapter,0) && model.writes==before_writes);
    CHECK(!diag->PanelUnexpectedCount && !notifications);
    r[T214_DC_INT_MASK]=underflow;
    CHECK(d->DxgkDdiInterruptRoutine(&adapter,0));
    CHECK(!r[T214_DC_INT_MASK] && r[T214_DC_INT_ENABLE]==(polled|underflow) &&
          r[T214_DC_INT_STATUS]==polled && diag->PanelUnexpectedCount==1 && !notifications);
    CHECK(!d->DxgkDdiInterruptRoutine(&adapter,0));
    level=PASSIVE_LEVEL;
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_SUCCESS);
    /* Simultaneous unmasked FRAME_END+VBlank are both serviced, with one
     * notify. An underflow latch masked for a diagnostic reader survives. */
    r[T214_DC_INT_MASK]|=polled;
    r[T214_DC_INT_STATUS]|=underflow;
    signal_vblank(d);
    CHECK(r[T214_DC_INT_STATUS]==underflow && r[T214_DC_INT_MASK]==T214_DC_VBLANK_INT &&
          r[T214_DC_INT_ENABLE]==(polled|underflow|T214_DC_VBLANK_INT) &&
          diag->PanelUnexpectedCount==2 && notifications==1);
    r[T214_DC_INT_ENABLE]=MAXULONG;
    r[T214_DC_INT_STATUS]|=polled;
    signal_vblank(d);
    CHECK(r[T214_DC_INT_STATUS]==(underflow|polled) && r[T214_DC_INT_MASK]==T214_DC_VBLANK_INT &&
          adapter.Panel.Dc.invalid_route_count==1 && diag->PanelUnexpectedCount==3 && notifications==2);
    r[T214_DC_INT_ENABLE]=polled|underflow|T214_DC_VBLANK_INT;
    r[T214_DC_INT_STATUS]=0;
    for (UINT i=0;i<120;++i) {
        advance(166667);
        signal_vblank(d);
    }
    CHECK(!diag->PanelStormCount && notifications==122);
    advance(TG_GPU_VBLANK_WINDOW_100NS);
    for (UINT i=0;i<TG_GPU_VBLANK_LIMIT;++i)
        signal_vblank(d);
    const UINT delivered=notifications;
    CHECK(!diag->PanelStormCount && adapter.Panel.Dc.vblank);
    signal_vblank(d);
    CHECK(diag->PanelStormCount==1 && adapter.Panel.PanelRate.Masked &&
          !adapter.Panel.Dc.vblank && !r[T214_DC_INT_MASK] && notifications==delivered);
    CHECK(r[T214_DC_INT_ENABLE]==(polled|underflow) && !r[T214_DC_INT_STATUS]);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_SUCCESS);
    CHECK(!r[T214_DC_INT_MASK] && !adapter.Panel.Dc.vblank && dpc_queued);
    fire_dpc();
    CHECK(timer_armed && !rearm_events);
    advance(TG_GPU_VBLANK_WINDOW_100NS-1);
    CHECK(!adapter.Panel.Dc.vblank);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_SUCCESS);
    fire_dpc(); CHECK(timer_armed && !rearm_events);
    advance(1); fire_dpc(); CHECK(adapter.Panel.Dc.vblank && rearm_events==1 && !timer_armed);
    /* Disabling the last consumer while masked must outlive a stale timer. */
    for (UINT i=0;i<=TG_GPU_VBLANK_LIMIT;++i) signal_vblank(d);
    CHECK(adapter.Panel.PanelRate.Masked && dpc_queued);
    fire_dpc();
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,FALSE)==STATUS_SUCCESS);
    advance(TG_GPU_VBLANK_WINDOW_100NS); fire_dpc();
    CHECK(!adapter.Panel.Dc.vblank && rearm_events==1);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,FALSE)==STATUS_SUCCESS);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,TRUE)==STATUS_SUCCESS);
    signal_vblank(d);
    CHECK(diag->PanelStormCount==2 && notifications==delivered+TG_GPU_VBLANK_LIMIT+1 && !adapter.Panel.PanelRate.Masked);
    CHECK(d->DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC,FALSE)==STATUS_SUCCESS);
    CHECK(diag->InterruptEnterCount==diag->InterruptExitCount &&
          diag->PanelSyncEnterCount==diag->PanelSyncExitCount && diag->IsrProbeEnterCount==0);
    r[T214_DC_INT_ENABLE]=0;
}

void start(void)
{
    DRIVER_INITIALIZATION_DATA d={0};TgGpuRegisterPanelLifecycle(&d);
    DXGK_CHILD_DESCRIPTOR unknown={0};
    DXGK_CHILD_STATUS unknown_status={.Type=StatusConnection};
    DXGK_DEVICE_DESCRIPTOR unknown_desc={0};
    CHECK(d.DxgkDdiQueryChildRelations(&adapter,&unknown,sizeof(unknown))==STATUS_DEVICE_NOT_READY);
    CHECK(d.DxgkDdiQueryChildStatus(&adapter,&unknown_status,TRUE)==STATUS_DEVICE_NOT_READY);
    CHECK(d.DxgkDdiQueryDeviceDescriptor(&adapter,0,&unknown_desc)==STATUS_DEVICE_NOT_READY);
    initialize(&model);
    const struct tg_t214_dc_io io={&model,read_reg,write_reg};
    CHECK(tg_t214_dc_acquire(&adapter.Panel.Dc,&io)==TG_T214_DC_OK);
    latch(&model,true);
    adapter.Panel.Boot.TargetId=7;adapter.Panel.Boot.AcpiId=0x1122;
    adapter.Panel.ChildReported=TRUE; /* The display StartDevice returned one child. */
    adapter.Panel.SourceVisible=adapter.Panel.TargetActive=TRUE;
    adapter.Panel.Displayed=(TG_GPU_PANEL_FLIP){.Address=T214_GPU_POST_FB_BASE,.Visible=TRUE};
    adapter.Engine.Dxgk=(DXGKRNL_INTERFACE){.DeviceHandle=&adapter,
        .DxgkCbSynchronizeExecution=synchronize,.DxgkCbNotifyInterrupt=interrupt,.DxgkCbQueueDpc=queue_dpc};
    TgGpuInitVblankTimer(&adapter);adapter.Panel.TimerReady=TRUE;
    interrupt_controls(&d);
    raster_controls(&d);
    check_reported_child(&d);
    CHECK(d.DxgkDdiControlInterrupt(&adapter,DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2,TRUE)==STATUS_SUCCESS);
    for(UINT r=0;r<4;++r) {
        allocations[r]=(TG_GPU_PRIMARY_ALLOCATION_REQUEST){
            .Buffer={TG_GPU_ALLOCATION_ABI,TG_GPU_ALLOCATION_CPU_VISIBLE|TG_GPU_ALLOCATION_DISPLAY_PRIMARY,T214_GPU_POST_FB_SIZE},
            .Format=D3DDDIFMT_A8R8G8B8,.Rotation=D3DDDI_ROTATION_IDENTITY,.Width=720,.Height=1280,
            .Pitch=2880};
        DXGKARG_SETVIDPNSOURCEADDRESS a={.PrimarySegment=TG_GPU_SCANOUT_SEGMENT,
            .PrimaryAddress={.QuadPart=0x98000000+r*0x400000},.hAllocation=&allocations[r],.ContextCount=1};
        const UINT before=sync_calls, before_writes=model.writes;
        a.Flags.FlipImmediate=1;
        CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&a)==STATUS_NOT_SUPPORTED &&
              model.writes==before_writes && !adapter.Panel.Pending.Address);
        a.Flags.FlipImmediate=0;
        level=3;CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&a)==STATUS_SUCCESS);level=PASSIVE_LEVEL;
        CHECK(sync_calls==before && adapter.Panel.Pending.Address==(UINT64)a.PrimaryAddress.QuadPart);
        const UINT64 first=adapter.Panel.Pending.Submission;
        CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&a)==STATUS_DEVICE_BUSY &&
              adapter.Panel.Pending.Submission==first && adapter.Panel.Pending.Address==(UINT64)a.PrimaryAddress.QuadPart);
        latch(&model,false);
        CHECK(adapter.Panel.Pending.Address && model.assembly[T214_DC_STATE_CONTROL]);
        latch(&model,true);signal_vblank(&d);
        active_is((UINT64)a.PrimaryAddress.QuadPart,TRUE);
        CHECK(!adapter.Panel.Pending.Address && adapter.Panel.Displayed.Address==(UINT64)a.PrimaryAddress.QuadPart);
    }

    snapshot_controls(&d);
    direct_flip_transition(&d);
    crtc_vblank_mpo_completion(&d);

    /* Disabling public overlays must cover both capability queries without
     * changing any active register or ordinary primary operation. */
    DXGKARG_GETMULTIPLANEOVERLAYCAPS caps={.VidPnSourceId=1,.MaxPlanes=99};
    const UINT caps_writes=model.writes;
    CHECK(d.DxgkDdiGetMultiPlaneOverlayCaps(&adapter,&caps)==STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE);
    CHECK(caps.MaxPlanes==99 && model.writes==caps_writes);
    caps.VidPnSourceId=0;
    CHECK(d.DxgkDdiGetMultiPlaneOverlayCaps(&adapter,&caps)==STATUS_SUCCESS);
    CHECK(!caps.MaxPlanes && !caps.MaxRGBPlanes && !caps.MaxYUVPlanes);
    CHECK(!caps.OverlayCaps.Value && caps.MaxStretchFactor==1.0f && caps.MaxShrinkFactor==1.0f);
    CHECK(model.writes==caps_writes);

    DXGK_PRIMARYCONTEXTDATA primary={.hAllocation=&allocations[1],.SegmentId=TG_GPU_SCANOUT_SEGMENT,
        .SegmentAddress={.QuadPart=0x98000000}};
    DXGK_PRIMARYCONTEXTDATA *contexts[]={&primary};
    DXGK_MULTIPLANE_OVERLAY_PLANE3 plane={.ContextCount=1,.ppContextData=contexts,
        .InputFlags={.Enabled=1},.PlaneAttributes={.DstRect={0,0,720,1280},
        .ColorSpaceType=D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709}};
    DXGK_MULTIPLANE_OVERLAY_PLANE3 *planes[]={&plane};
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 args={.PlaneCount=1,.ppPlanes=planes};
    for(UINT r=0;r<4;++r) {
        const UINT slot=(r&1)?1:0;
        primary.hAllocation=&allocations[slot];
        plane.PlaneAttributes.SrcRect=(RECT){0,0,(LONG)allocations[slot].Width,(LONG)allocations[slot].Height};
        plane.PlaneAttributes.Rotation=(D3DDDI_ROTATION)(r+1);
        plane.PresentId=100+r;
        DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE2 check_plane={.hAllocation=primary.hAllocation,
            .PlaneAttributes=plane.PlaneAttributes};
        DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE2 *check_planes[]={&check_plane};
        DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 check={.PlaneCount=1,.ppPlanes=check_planes};
        UINT writes=model.writes;
        CHECK(d.DxgkDdiCheckMultiPlaneOverlaySupport3(&adapter,&check)==STATUS_SUCCESS && check.Supported==!(r&1) && writes==model.writes);
        if(r&1) {
            CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_INVALID_PARAMETER);
            CHECK(writes==model.writes);
            continue;
        }
        CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
        const UINT64 pending=adapter.Panel.Pending.Submission;
        CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_RETRY &&
              !args.OutputFlags.PrePresentNeeded && adapter.Panel.Pending.Submission==pending);
        signal_vblank(&d);CHECK(reported_present!=plane.PresentId);
        latch(&model,true);
        model.active[T214_DC_WIN_A_STRIDE]^=64;
        signal_vblank(&d);CHECK(reported_present!=plane.PresentId && adapter.Panel.Pending.Address);
        model.active[T214_DC_WIN_A_STRIDE]^=64;
        signal_vblank(&d);CHECK(reported_present==plane.PresentId && !adapter.Panel.Pending.Address);
        active_layout_is(0x98000000,TRUE,r==2?TG_T214_DC_CCW180:TG_T214_DC_IDENTITY);
        check_plane.PlaneAttributes.SrcRect.right--;
        CHECK(d.DxgkDdiCheckMultiPlaneOverlaySupport3(&adapter,&check)==STATUS_SUCCESS && !check.Supported);
    }
    /* Same backing with a new receipt still needs a completed activation. */
    plane.PlaneAttributes.Rotation=D3DDDI_ROTATION_IDENTITY;plane.PresentId=200;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    latch(&model,false);signal_vblank(&d);CHECK(reported_present!=200);
    latch(&model,true);signal_vblank(&d);CHECK(reported_present==200);
    active_is(0x98000000,TRUE);

    UINT writes=model.writes;
    allocations[1].Pitch=5120;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_INVALID_PARAMETER && model.writes==writes);
    allocations[1].Pitch=2880;
    primary.SegmentAddress.QuadPart=0x98fff000;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_INVALID_ADDRESS && model.writes==writes);
    primary.SegmentAddress.QuadPart=0x98400000;
    plane.InputFlags.FlipImmediate=1;plane.PresentId=201;
    for (level=APC_LEVEL;level<=3;++level) {
        args.OutputFlags.Value=0;
        CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_RETRY &&
              args.OutputFlags.PrePresentNeeded && !adapter.Panel.Pending.Address && model.writes==writes);
    }
    level=PASSIVE_LEVEL;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS && stalls && !args.OutputFlags.Value);
    CHECK(adapter.Panel.Displayed.PresentId==201 && !adapter.Panel.Pending.Address);
    active_is(0x98400000,TRUE);

    /* No latch means no premature completion, including a new PresentId at the
     * same address. A later retry can finish after the exact state is active. */
    auto_latch=FALSE;plane.PresentId=202;plane.PlaneAttributes.Rotation=D3DDDI_ROTATION_IDENTITY;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_INVALID_PARAMETER);
    CHECK(adapter.Panel.Displayed.PresentId==201 && adapter.Panel.Pending.PresentId==201);
    auto_latch=TRUE;latch(&model,true);
    signal_vblank(&d);CHECK(reported_present==201);
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    CHECK(adapter.Panel.Displayed.PresentId==202 && !adapter.Panel.Pending.Address);

    /* Visibility changes stop/start the assigned primary. They do not replace
     * it with POST: no new flip is required to recover the same surface. */
    plane.InputFlags.FlipImmediate=0;plane.PresentId=203;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    CHECK(TgGpuPanelSetVisibility(&adapter,FALSE)==STATUS_SUCCESS && !adapter.Panel.Pending.Address);
    active_is(0x98400000,FALSE);
    signal_vblank(&d);CHECK(reported_present==203);
    CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
    active_is(0x98400000,TRUE);
    signal_vblank(&d);CHECK(reported_present==203);

    /* Target timings/power and source visibility are independent gates.
     * Re-enabling a target must preserve the OS's hidden source state. */
    CHECK(TgGpuPanelSetVisibility(&adapter,FALSE)==STATUS_SUCCESS);
    CHECK(TgGpuPanelSetTargetActive(&adapter,FALSE)==STATUS_SUCCESS);
    CHECK(TgGpuPanelSetTargetActive(&adapter,TRUE)==STATUS_SUCCESS);
    CHECK(!adapter.Panel.SourceVisible && adapter.Panel.TargetActive);
    active_is(0x98400000,FALSE);
    CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
    CHECK(TgGpuPanelSetTargetActive(&adapter,FALSE)==STATUS_SUCCESS);
    CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
    CHECK(adapter.Panel.SourceVisible && !adapter.Panel.TargetActive);
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    latch(&model,true);signal_vblank(&d);
    active_is(0x98400000,FALSE);
    CHECK(TgGpuPanelSetTargetActive(&adapter,TRUE)==STATUS_SUCCESS);
    active_is(0x98400000,TRUE);
    CHECK(reported_present==203);

    /* MPO disable also has no replacement allocation: only its enable bit
     * changes. Source visibility must still know which primary to show. */
    plane.InputFlags.Enabled=0;plane.ContextCount=0;plane.ppContextData=NULL;
    plane.PresentId=204;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    latch(&model,true);signal_vblank(&d);
    active_is(0x98400000,FALSE);
    CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
    active_is(0x98400000,TRUE);
    plane.InputFlags.Enabled=1;plane.ContextCount=1;plane.ppContextData=contexts;

    /* A replacement primary can be bound while the source is hidden. Keep
     * fetch disabled until the separate source-visibility DDI enables it. */
    CHECK(TgGpuPanelSetVisibility(&adapter,FALSE)==STATUS_SUCCESS);
    static DXGKARG_SETVIDPNSOURCEADDRESS hidden={.PrimarySegment=TG_GPU_SCANOUT_SEGMENT,
        .Flags={.ModeChange=1},.PrimaryAddress={.QuadPart=0x98800000},.hAllocation=&allocations[2]};
    CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&hidden)==STATUS_SUCCESS);
    active_is(0x98800000,FALSE);
    CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
    active_is(0x98800000,TRUE);

    CHECK(TgGpuPanelSetVisibility(&adapter,FALSE)==STATUS_SUCCESS);
    plane.PresentId=205;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    latch(&model,true);
    const UINT hidden_notifications=notifications;
    signal_vblank(&d);
    CHECK(notifications==hidden_notifications+1 && reported_present==205);
    active_is(0x98400000,FALSE);
    CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
    active_is(0x98400000,TRUE);

    /* A blanking timeout does not pretend the old scanout has stopped. */
    auto_latch=FALSE;
    CHECK(TgGpuPanelSetVisibility(&adapter,FALSE)==STATUS_IO_TIMEOUT);
    CHECK(model.active[T214_DC_WIN_A_OPTIONS]&T214_DC_WIN_ENABLE);
    auto_latch=TRUE;latch(&model,true);
    CHECK(TgGpuPanelSetVisibility(&adapter,FALSE)==STATUS_SUCCESS);
    active_is(0x98400000,FALSE);
    CHECK(TgGpuPanelSetVisibility(&adapter,TRUE)==STATUS_SUCCESS);
    active_is(0x98400000,TRUE);

    /* Unlike a scheduled flip, a modeset returns only after the new primary
     * is active. Reuse the same two portrait slots across mode changes. */
    const UINT orientations[] = {0,1,0,1,0};
    DXGKARG_SETVIDPNSOURCEADDRESS modeset = {
        .PrimarySegment=TG_GPU_SCANOUT_SEGMENT,.Flags={.ModeChange=1}};
    for (UINT i=0;i<sizeof(orientations)/sizeof(orientations[0]);++i) {
        UINT r=orientations[i];
        modeset.hAllocation=&allocations[r];
        modeset.PrimaryAddress.QuadPart=0x98000000+r*0x400000;
        CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&modeset)==STATUS_SUCCESS);
        CHECK(!adapter.Panel.Pending.Address);
        active_is((UINT64)modeset.PrimaryAddress.QuadPart,TRUE);
        CHECK(!(model.assembly[T214_DC_REG_ACT_CONTROL]&T214_DC_WIN_A_HCOUNTER));
    }
    /* Drain an older queued MPO flip instead of returning DEVICE_BUSY to the
     * synchronous mode change, then confirm the replacement's full layout. */
    plane.PresentId=206;
    CHECK(d.DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3(&adapter,&args)==STATUS_SUCCESS);
    CHECK(adapter.Panel.Pending.Address);
    CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&modeset)==STATUS_SUCCESS);
    CHECK(!adapter.Panel.Pending.Address);
    active_is(0x98000000,TRUE);

    writes=model.writes;level=DISPATCH_LEVEL;
    CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&modeset)==STATUS_INVALID_PARAMETER && model.writes==writes);
    level=PASSIVE_LEVEL;auto_latch=FALSE;
    modeset.hAllocation=&allocations[1];modeset.PrimaryAddress.QuadPart=0x98400000;
    CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&modeset)==STATUS_IO_TIMEOUT);
    CHECK(adapter.Panel.Pending.Address==0x98000000 && adapter.Panel.Displayed.Address==0x98000000);
    /* Timeout replaced the armed failed binding with the old live one. A
     * late VBlank cannot fetch the allocation whose modeset just failed. */
    latch(&model,true);signal_vblank(&d);
    active_is(0x98000000,TRUE);
    CHECK(!adapter.Panel.Pending.Address);
    auto_latch=TRUE;modeset.hAllocation=&allocations[0];modeset.PrimaryAddress.QuadPart=0x98000000;
    CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&modeset)==STATUS_SUCCESS);
    CHECK(!adapter.Panel.Pending.Address);
    active_is(0x98000000,TRUE);

    column_controls(&d);

    /* B03: Display A VBlank returns TRUE immediately without probing GPU PRI. */
    {
        static ULONG fake_gpu[0x200 / sizeof(ULONG)] = {0};
        static ULONG fake_lic[8] = {0};
        adapter.Engine.FaultIsr.GpuRegs = fake_gpu;
        adapter.Engine.FaultIsr.LicRegs = fake_lic;
        InterlockedExchange(&adapter.Engine.FaultIsr.Armed, 1);
        InterlockedExchange(&adapter.Engine.FaultIsr.IsrProbeEnterCount, 0);
        signal_vblank(&d);
        CHECK(adapter.Engine.FaultIsr.IsrProbeEnterCount == 0);
        InterlockedExchange(&adapter.Engine.FaultIsr.Armed, 0);
        adapter.Engine.FaultIsr.GpuRegs = NULL;
        adapter.Engine.FaultIsr.LicRegs = NULL;
    }

    /* DxgkDdiSystemDisplayEnable / Write: HIGH_LEVEL takeover onto POST FB,
     * strict ACT_REQ/active-bank verification (M3/N2), and 4-angle rotation. */
    {
        static ULONG fake_post_fb[T214_DC_PANEL_WIDTH * T214_DC_PANEL_HEIGHT];
        static ULONG src_patch[4 * 4];
        DXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS sflags = {0};
        UINT sw = 0, sh = 0; D3DDDIFORMAT sfmt = 0;
        CHECK(d.DxgkDdiSystemDisplayEnable && d.DxgkDdiSystemDisplayWrite);
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
        adapter.Panel.PostCpuAddress = fake_post_fb;
        fake_post_fb[0] = 0x11223344u;
        level = 15; /* HIGH_LEVEL */

        /* M3 counterexample: when ACT_REQ stays pending and active address stays
         * on 0x98000000, SystemDisplayEnable MUST return STATUS_IO_TIMEOUT! */
        auto_latch = FALSE;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_IO_TIMEOUT);
        CHECK(model.active[T214_DC_WIN_A_ADDR] == 0x98000000u);
        auto_latch = TRUE;
        latch(&model, true);

        /* N2 / T3 counterexamples: when DSI output is disabled, scanout mode is
         * non-continuous, or TargetActive is FALSE, SystemDisplayEnable MUST
         * return STATUS_DEVICE_NOT_READY (even though Window A can latch)! */
        const ULONG saved_out = model.assembly[T214_DC_OUTPUT_OPTIONS];
        model.assembly[T214_DC_OUTPUT_OPTIONS] = saved_out & ~T214_DC_DSI_ENABLE;
        model.active[T214_DC_OUTPUT_OPTIONS] = model.assembly[T214_DC_OUTPUT_OPTIONS];
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
        model.assembly[T214_DC_OUTPUT_OPTIONS] = saved_out;
        model.active[T214_DC_OUTPUT_OPTIONS] = saved_out;

        const ULONG saved_cmd = model.assembly[T214_DC_COMMAND];
        model.assembly[T214_DC_COMMAND] = saved_cmd & ~T214_DC_MODE_MASK;
        model.active[T214_DC_COMMAND] = model.assembly[T214_DC_COMMAND];
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
        model.assembly[T214_DC_COMMAND] = saved_cmd;
        model.active[T214_DC_COMMAND] = saved_cmd;

        adapter.Panel.TargetActive = FALSE;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
        adapter.Panel.TargetActive = TRUE;

        /* N2 v5 counterexample 1: geometry (ACTIVE_SIZE=0) or TargetActive
         * invalidated DURING latch must fail post-latch verification! */
        corrupt_active_size_on_latch = TRUE;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
        corrupt_active_size_on_latch = FALSE;
        model.assembly[T214_DC_ACTIVE_SIZE] = T214_DC_PANEL_ACTIVE;
        model.active[T214_DC_ACTIVE_SIZE] = T214_DC_PANEL_ACTIVE;

        drop_target_active_on_latch = TRUE;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
        drop_target_active_on_latch = FALSE;
        adapter.Panel.TargetActive = TRUE;

        /* N2 v5/v6 counterexamples: active/submitted GPU work without mapped
         * CarX/Clamp/McFlush or with undrained MC status MUST be rejected
         * BEFORE touching clamp/reset or setting Isolated; with stable MC drain
         * (initial + 5 reads) + clamp + reset, SystemDisplayEnable isolates GPU
         * work at HIGH_LEVEL with zero GPU BAR0 PRI reads! */
        {
            static ULONG fake_clamp[1] = {0};
            static ULONG fake_car[6] = {0};
            static ULONG fake_mc_flush[2] = {0, 1u << 2};
            adapter.Hardware.Power.owned = true;
            adapter.Hardware.Power.ready = true;
            adapter.Hardware.Isolated = FALSE;
            adapter.Platform.PreservedGpuIsolated = FALSE;
            adapter.Engine.Channel.referenced = true;
            adapter.Engine.Channel.submitted = true;
            InterlockedExchange(&adapter.Engine.FaultIsr.IsrProbeEnterCount, 0);
            /* Missing CarX/Clamp -> cannot prove GPU isolation -> reject! */
            CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
            /* N2 v6: Clamp + CarX mapped, but McFlush missing -> MUST reject! */
            adapter.Resources.Mapping[TgGpuClamp] = fake_clamp;
            adapter.Resources.Memory[TgGpuClamp].u.Memory.Length = sizeof(fake_clamp);
            adapter.Resources.Mapping[TgGpuCarX] = fake_car;
            adapter.Resources.Memory[TgGpuCarX].u.Memory.Length = sizeof(fake_car);
            adapter.Resources.Mapping[TgGpuMcFlush] = NULL;
            fake_clamp[0] = 0u;
            fake_car[3] = 1u << 24;
            CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_NOT_READY);
            CHECK(!adapter.Hardware.Isolated && fake_clamp[0] == 0u);
            /* Map SoC MC_FLUSH, test persistently undrained MC_FLUSH_STATUS == 0 -> TIMEOUT before clamp! */
            adapter.Resources.Mapping[TgGpuMcFlush] = fake_mc_flush;
            adapter.Resources.Memory[TgGpuMcFlush].u.Memory.Length = sizeof(fake_mc_flush);
            fake_mc_flush[0] = 0u;
            fake_mc_flush[1] = 0u;
            CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_IO_TIMEOUT);
            CHECK(!adapter.Hardware.Isolated && fake_clamp[0] == 0u && (fake_mc_flush[0] & (1u << 2)) != 0u);
            /* Now provide stable MC_FLUSH_STATUS bit 2, but let CAR_RESET_X stay 0 -> DATA_ERROR! */
            fake_mc_flush[1] = 1u << 2;
            fake_clamp[0] = 0u;
            fake_car[3] = 0u;
            CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_DEVICE_DATA_ERROR);
            CHECK(!adapter.Hardware.Isolated && (fake_clamp[0] & 1u) == 1u && (fake_car[4] & (1u << 24)) != 0u);
            /* Now reflect asserted CAR_RESET_X bit 24 -> isolation proven -> succeeds! */
            fake_car[3] = 1u << 24;
            CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_SUCCESS);
            CHECK(adapter.Hardware.Isolated && adapter.Platform.PreservedGpuIsolated &&
                  !adapter.Hardware.Power.ready &&
                  adapter.Engine.FaultIsr.IsrProbeEnterCount == 0 &&
                  (fake_mc_flush[0] & (1u << 2)) != 0u && (fake_car[2] & (1u << 24)) != 0u);
            /* Already-isolated GPU re-entry also succeeds with 0 BAR0 PRI reads: */
            CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_SUCCESS);
            memset(&adapter.Hardware, 0, sizeof(adapter.Hardware));
            memset(&adapter.Engine.Channel, 0, sizeof(adapter.Engine.Channel));
            adapter.Platform.PreservedGpuIsolated = FALSE;
            adapter.Engine.Stopping = FALSE;
            InterlockedExchange(&adapter.Engine.FaultIsr.GpuUnreachable, 0);
            adapter.Resources.Mapping[TgGpuClamp] = NULL;
            adapter.Resources.Mapping[TgGpuCarX] = NULL;
            adapter.Resources.Mapping[TgGpuMcFlush] = NULL;
        }

        /* Landscape 90-degree handheld mapping: 1280x720, (lx=2, ly=1) -> (px=718, py=2). */
        adapter.Panel.PathRotation = D3DKMDT_VPPR_ROTATE90;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_SUCCESS);
        CHECK(sw == T214_DC_PANEL_HEIGHT && sh == T214_DC_PANEL_WIDTH && sfmt == D3DDDIFMT_A8R8G8B8);
        CHECK(fake_post_fb[0] == 0u);
        active_is(T214_GPU_POST_FB_BASE, TRUE);
        memset(src_patch, 0, sizeof(src_patch));
        src_patch[1 * 4 + 2] = 0xAABBCCDDu;
        d.DxgkDdiSystemDisplayWrite(&adapter, src_patch, 4, 4, 4 * sizeof(ULONG), 0, 0);
        CHECK(fake_post_fb[(SIZE_T)2 * T214_DC_PANEL_WIDTH + (T214_DC_PANEL_WIDTH - 1u - 1u)] == 0xAABBCCDDu);

        /* 270-degree mapping: 1280x720, (lx=2, ly=1) -> (px=1, py=1277). */
        adapter.Panel.PathRotation = D3DKMDT_VPPR_ROTATE270;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_SUCCESS);
        CHECK(sw == T214_DC_PANEL_HEIGHT && sh == T214_DC_PANEL_WIDTH);
        src_patch[1 * 4 + 2] = 0x55667788u;
        d.DxgkDdiSystemDisplayWrite(&adapter, src_patch, 4, 4, 4 * sizeof(ULONG), 0, 0);
        CHECK(fake_post_fb[(SIZE_T)(T214_DC_PANEL_HEIGHT - 1u - 2u) * T214_DC_PANEL_WIDTH + 1u] == 0x55667788u);

        /* Portrait IDENTITY mapping: 720x1280, (lx=2, ly=1) -> (px=2, py=1). */
        adapter.Panel.PathRotation = D3DKMDT_VPPR_IDENTITY;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_SUCCESS);
        CHECK(sw == T214_DC_PANEL_WIDTH && sh == T214_DC_PANEL_HEIGHT);
        src_patch[1 * 4 + 2] = 0x13572468u;
        d.DxgkDdiSystemDisplayWrite(&adapter, src_patch, 4, 4, 4 * sizeof(ULONG), 0, 0);
        CHECK(fake_post_fb[(SIZE_T)1 * T214_DC_PANEL_WIDTH + 2u] == 0x13572468u);

        /* Portrait ROTATE180 mapping: 720x1280, (lx=2, ly=1) -> (px=717, py=1278). */
        adapter.Panel.PathRotation = D3DKMDT_VPPR_ROTATE180;
        CHECK(d.DxgkDdiSystemDisplayEnable(&adapter, 7, &sflags, &sw, &sh, &sfmt) == STATUS_SUCCESS);
        CHECK(sw == T214_DC_PANEL_WIDTH && sh == T214_DC_PANEL_HEIGHT);
        src_patch[1 * 4 + 2] = 0x99887766u;
        d.DxgkDdiSystemDisplayWrite(&adapter, src_patch, 4, 4, 4 * sizeof(ULONG), 0, 0);
        CHECK(fake_post_fb[(SIZE_T)(T214_DC_PANEL_HEIGHT - 1u - 1u) * T214_DC_PANEL_WIDTH +
                           (T214_DC_PANEL_WIDTH - 1u - 2u)] == 0x99887766u);

        adapter.Panel.PostCpuAddress = NULL;
        level = PASSIVE_LEVEL;
    }

    const struct tg_t214_dc_scanout post={.address=T214_GPU_POST_FB_BASE,.visible=true};
    CHECK(tg_t214_dc_queue_surface(&adapter.Panel.Dc,&post,false)==TG_T214_DC_OK);
    latch(&model,true);
    static DXGKARG_SETVIDPNSOURCEADDRESS racing_flip={.PrimarySegment=TG_GPU_SCANOUT_SEGMENT,
        .PrimaryAddress={.QuadPart=0x98000000},.hAllocation=&allocations[0],.ContextCount=1};
    select_dock_during_sync=TRUE;
    CHECK(d.DxgkDdiSetVidPnSourceAddress(&adapter,&racing_flip)==STATUS_DEVICE_NOT_READY);
    adapter.Dock.Selected=FALSE;active_is(T214_GPU_POST_FB_BASE,TRUE);
    CHECK(TgGpuPanelPark(&adapter)==STATUS_SUCCESS&&!adapter.Panel.TargetActive&&adapter.Panel.Dc.owned);
    active_is(T214_GPU_POST_FB_BASE,FALSE);
    CHECK(adapter.Panel.Displayed.Address==T214_GPU_POST_FB_BASE&&!adapter.Panel.Pending.Address&&!adapter.Panel.Displayed.PresentId);
    CHECK(TgGpuPanelSetTargetActive(&adapter,TRUE)==STATUS_SUCCESS);
    active_is(T214_GPU_POST_FB_BASE,TRUE);
    /* Failed POST restoration retains DC ownership, but drains all timer work. */
    const UINT arms=timer_arms,cancels=timer_cancels,flushes=dpc_flushes;
    const struct tg_t214_dc_scanout pending_restore={.address=T214_GPU_POST_FB_BASE,.visible=false};
    CHECK(tg_t214_dc_queue_surface(&adapter.Panel.Dc,&pending_restore,false)==TG_T214_DC_OK);
    dpc_queued=TRUE;skip_sync=TRUE;adapter.Panel.Stopping=TRUE;
    fire_dpc(); CHECK(!timer_armed && timer_arms==arms);
    skip_sync=FALSE;adapter.Panel.Stopping=FALSE;
    timer_armed=TRUE;auto_latch=FALSE;
    adapter.Panel.DpcInsertState=TG_VBLANK_DPC_INSERTING;on_advance=finish_vblank_insertion;
    CHECK(TgGpuPanelStop(&adapter)==STATUS_IO_TIMEOUT && adapter.Panel.Dc.owned);
    CHECK(!adapter.Panel.TimerReady && !timer_armed && !dpc_queued &&
          timer_arms==arms && timer_cancels==cancels+1 && dpc_flushes==flushes+1);
    TgGpuQueueVblankDpc(&adapter.Panel);
    CHECK(!dpc_queued && adapter.Panel.DpcInsertState==TG_VBLANK_DPC_CLOSED);
    auto_latch=TRUE;latch(&model,true);
    CHECK(TgGpuPanelStop(&adapter)==STATUS_SUCCESS && !adapter.Panel.Dc.owned);
    /* Dock failure, released DC, and StartDevice before memset use the same teardown. */
    TgGpuInitVblankTimer(&adapter);adapter.Panel.TimerReady=TRUE;timer_armed=dpc_queued=TRUE;
    TgDockFixtureStopStatus=STATUS_IO_TIMEOUT;
    CHECK(d.DxgkDdiStopDevice(&adapter)==STATUS_IO_TIMEOUT && !timer_armed && !dpc_queued);
    TgGpuInitVblankTimer(&adapter);adapter.Panel.TimerReady=TRUE;timer_armed=dpc_queued=TRUE;
    CHECK(d.DxgkDdiRemoveDevice(&adapter)==STATUS_IO_TIMEOUT && !timer_armed && !dpc_queued);
    TgDockFixtureStopStatus=STATUS_SUCCESS;
    TgGpuInitVblankTimer(&adapter);adapter.Panel.TimerReady=TRUE;timer_armed=dpc_queued=TRUE;
    CHECK(TgGpuPanelStop(&adapter)==STATUS_SUCCESS && !timer_armed && !dpc_queued);
    CHECK(timer_arms==arms && timer_cancels==cancels+4 && dpc_flushes==flushes+4);
    check_reported_child(&d); /* A released DC still identifies the same outlet. */
    CHECK(model.active[T214_DC_WIN_A_STRIDE]==2880 && !(model.active[T214_DC_WIN_A_OPTIONS]&0x15));
    CHECK(notifications && level==PASSIVE_LEVEL);
    TgGpuInitVblankTimer(&adapter);adapter.Panel.TimerReady=TRUE;timer_armed=dpc_queued=TRUE;
    adapter.Resources.PanelAvailable=FALSE;
    CHECK(TgGpuPanelStart(&adapter)==STATUS_DEVICE_CONFIGURATION_ERROR &&
          !timer_armed && !dpc_queued && !adapter.Panel.TimerInitialized &&
          timer_arms==arms && timer_cancels==cancels+5 && dpc_flushes==flushes+5);
    const char text[]="PASS: WDDM four-direction storage/MPO rotation, source visibility and hidden rebinding, modeset retirement, full-layout latch and POST recovery (model only)\r\n";
    ULONG written;WriteFile(GetStdHandle((ULONG)-11),text,sizeof(text)-1,&written,NULL);
    ExitProcess(0);
}
