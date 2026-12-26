/* SPDX-License-Identifier: MIT
 * Actual ResetFromTimeout, reset backend and NVDEC stop fragments with
 * scripted callee results. Each fatal return must keep its exact status,
 * name its step in the resident words and the TDR return event, release
 * every gate it took and run no later step. Host model only: no Windows
 * kernel, dxgkrnl, scheduler timing, GPU, firmware or device. */
#include "reset_attribution_model.h"
#include TG_RESET_SITE_FRAGMENT
#include TG_NVDEC_STEP_FRAGMENT
#include "dispatch_wait.h"
#include TG_NVDEC_FRAGMENT
#include TG_BACKEND_FRAGMENT
#include TG_ADAPTER_FRAGMENT
#include TG_QUERY_GROUP_FRAGMENT

static TG_GPU_ADAPTER a;
static TG_GPU_PROCESS video_process;
static TG_GPU_DEVICE video_device={.Process=&video_process};
static int backend_object,lease_object;
static unsigned failures;
#define CHECK(x) do{if(!(x)){fprintf(stderr,"%s:%d: CHECK(%s) failed\n",__FILE__,__LINE__,#x);++failures;}}while(0)

static void arrange_ready(void)
{
    memset(&a,0,sizeof(a));memset(&model,0,sizeof(model));
    model_log_count=model_tdr_count=model_dereferences=model_spin_depth=0;
    model.trace=TRUE; /* every scripted callee status starts as STATUS_SUCCESS */
    a.State=TgGpuAdapterReady;a.EngineReady=a.QueueReady=TRUE;
    a.Engine.Commands.Handle=(HANDLE)1;InitializeListHead(&a.Engine.Contexts);
    a.Engine.SubmittedFenceValid=a.Engine.AdapterIdentityReady=TRUE;
    a.Engine.LastSubmittedFence=41;a.Engine.LastCompletedFence=a.Engine.EngineQueryFence=37;
    a.Engine.AdapterLuid=(LUID){0x1234u,2};
    a.Queue.Engine=&a.Engine;InitializeListHead(&a.Queue.Pending);
    a.Queue.DispatchGate=(KMUTEX){.acquire_log=CallDispatchGate,.release_log=CallDispatchGateRelease};
    a.Hardware.Engine=&a.Engine;a.Hardware.Power.owned=a.Hardware.Power.ready=true;
    a.Hardware.Dvfs.Configured=1;
    a.Video.Gate=(KMUTEX){.acquire_log=CallVideoGate,.release_log=CallVideoGateRelease};
    a.Video.Initialized=TRUE;a.Video.Backend=(struct tg_nvdec_win *)&backend_object;
    a.Video.Clock=(TG_HOST1X_CLOCK_LEASE *)&lease_object;a.Video.Device=&video_device;
}
static void guard_state(void){a.State=TgGpuAdapterSuspended;}
static void guard_shutdown(void){a.ShutdownFinal=TRUE;}
static void guard_engine(void){a.EngineReady=FALSE;}
static void dock_busy(void){model.dock=STATUS_DEVICE_BUSY;}
static void dock_timeout(void){model.dock=STATUS_IO_TIMEOUT;}
static void disarm_error(void){model.disarm=STATUS_DEVICE_DATA_ERROR;}
static void video_gate(void){a.Video.Gate.fail_at=1;}
static void video_dispatch(void){a.Queue.DispatchGate.fail_at=1;}
static void video_destroy(void){model.destroy=STATUS_DEVICE_BUSY;}
static void video_clock(void){model.clock_release=STATUS_IO_TIMEOUT;}
static void video_relock(void){a.Queue.DispatchGate.fail_at=2;}
static void backend_args(void){a.Engine.Commands.Handle=NULL;}
static void stop_worker(void){model.stop_worker=STATUS_DEVICE_BUSY;}
static void backend_gate(void){a.Queue.DispatchGate.fail_at=3;}
static void reset_queue(void){model.reset_queue=STATUS_DEVICE_BUSY;}
static void stop_queue(void){model.stop_queue=STATUS_DEVICE_BUSY;}
static void isolate_error(void){model.isolate=STATUS_DEVICE_DATA_ERROR;}
static void isolate_busy(void){model.isolate=STATUS_DEVICE_BUSY;}
static void detached_not_isolated(void){a.Hardware.Engine=NULL;}
/* TgGpuIsolateHardware reports STATUS_DEVICE_DATA_ERROR both when isolation
 * was not observed and when it was but something was not returned. Only the
 * state it leaves tells the two apart. */
static void leaves_rail(TG_GPU_HARDWARE *h)
{h->Power.owned=true;h->Power.ready=false;h->Power.release_pending=true;
 h->Status.restore_result=TG_GPU_POWER_PMIC_ERROR;}
static void leaves_clock(TG_GPU_HARDWARE *h)
{h->Isolated=TRUE;h->Ready=FALSE;h->Power.owned=h->Power.ready=false;h->Status.restore_result=4u<<16;}
static void leaves_rail_and_clock(TG_GPU_HARDWARE *h){leaves_rail(h);h->Status.restore_result|=4u<<16;}
static void leaves_unmarked_rail(TG_GPU_HARDWARE *h){leaves_rail(h);h->Power.release_pending=false;}
static void leaves_unknown_clock(TG_GPU_HARDWARE *h){leaves_clock(h);h->Status.restore_result=1u<<16;}
static void leaves_reset_error(TG_GPU_HARDWARE *h)
{h->Power.owned=true;h->Status.restore_result=2u;} /* any power result but the rail release */
static void leaves_isolated_power_error(TG_GPU_HARDWARE *h){leaves_clock(h);h->Status.restore_result|=2u;}
static void isolate_data_error(void (*leaves)(TG_GPU_HARDWARE *))
{
    model.isolate=STATUS_DEVICE_DATA_ERROR;model.isolate_leaves=leaves;
    a.Hardware.GpuOwned=TRUE;a.Hardware.Io.read32=model_read32;
    model.clamp=0x81u;model.reset=0x01000000u;
}
static void deferred_rail(void){isolate_data_error(leaves_rail);}
static void deferred_rail_and_clock(void){isolate_data_error(leaves_rail_and_clock);}
static void deferred_clock(void){isolate_data_error(leaves_clock);}
static void rail_unclamped(void){isolate_data_error(leaves_rail);model.clamp=0x80u;}
static void rail_not_reset(void){isolate_data_error(leaves_rail);model.reset=0;}
static void rail_unreadable(void){isolate_data_error(leaves_rail);model.clamp=UINT32_MAX;}
static void rail_no_readback(void){isolate_data_error(leaves_rail);a.Hardware.Io.read32=NULL;}
static void rail_not_gpu_owner(void){isolate_data_error(leaves_rail);a.Hardware.GpuOwned=FALSE;}
static void unmarked_rail(void){isolate_data_error(leaves_unmarked_rail);}
static void unknown_clock(void){isolate_data_error(leaves_unknown_clock);}
static void reset_error(void){isolate_data_error(leaves_reset_error);}
static void isolated_power_error(void){isolate_data_error(leaves_isolated_power_error);}
static void no_video(void){a.Video.Initialized=FALSE;}
static void detached_isolated(void)
{
    a.Queue.Engine=NULL;a.Hardware.Engine=NULL;a.Hardware.Isolated=TRUE;
    a.Hardware.Power.owned=a.Hardware.Power.ready=false;
}
static void no_op(void){}

#define VIDEO_OK CallVideoGate,CallDispatchGate,CallDestroy,CallDispatchGateRelease,CallClockRelease,\
    CallDispatchGate,CallDereference,CallDispatchGateRelease,CallVideoGateRelease
#define BACKEND_TO_GATE CallExecBegin,CallStopFaultWork,CallSignalStop,CallStopWorker,CallDispatchGate
#define QUEUE_OK CallTraceResetWork,CallResetQueue,CallStopQueue,CallDispatchGateRelease
static const struct scenario {
    const char *name;void (*arrange)(void);NTSTATUS status;enum tg_gpu_reset_site site;int calls[40];
} scenarios[]={
    {"success",no_op,STATUS_SUCCESS,TgGpuResetSiteNone,{CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,
        BACKEND_TO_GATE,QUEUE_OK,CallIsolate,CallExecEnd,CallTdrReturn}},
    {"guard-state",guard_state,STATUS_INVALID_DEVICE_STATE,TgGpuResetSiteGuard,{0}},
    {"guard-shutdown",guard_shutdown,STATUS_INVALID_DEVICE_STATE,TgGpuResetSiteGuard,{0}},
    {"guard-engine",guard_engine,STATUS_INVALID_DEVICE_STATE,TgGpuResetSiteGuard,{0}},
    {"dock-busy",dock_busy,STATUS_DEVICE_BUSY,TgGpuResetSiteDockStop,{CallTdrEntry,CallDockStop,CallTdrReturn}},
    {"dock-timeout",dock_timeout,STATUS_IO_TIMEOUT,TgGpuResetSiteDockStop,{CallTdrEntry,CallDockStop,CallTdrReturn}},
    {"disarm",disarm_error,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteDisarmIsr,
        {CallTdrEntry,CallDockStop,CallDisarm,CallTdrReturn}},
    {"video-gate",video_gate,STATUS_DEVICE_BUSY,TgGpuResetSiteVideoGate,
        {CallTdrEntry,CallDockStop,CallDisarm,CallVideoGate,CallTdrReturn}},
    {"video-dispatch",video_dispatch,STATUS_DEVICE_BUSY,TgGpuResetSiteVideoDispatch,
        {CallTdrEntry,CallDockStop,CallDisarm,CallVideoGate,CallDispatchGate,CallVideoGateRelease,CallTdrReturn}},
    {"video-destroy",video_destroy,STATUS_DEVICE_BUSY,TgGpuResetSiteVideoClose,
        {CallTdrEntry,CallDockStop,CallDisarm,CallVideoGate,CallDispatchGate,CallDestroy,
         CallDispatchGateRelease,CallVideoGateRelease,CallTdrReturn}},
    {"video-clock",video_clock,STATUS_DEVICE_BUSY,TgGpuResetSiteVideoClose,
        {CallTdrEntry,CallDockStop,CallDisarm,CallVideoGate,CallDispatchGate,CallDestroy,
         CallDispatchGateRelease,CallClockRelease,CallDispatchGate,CallDispatchGateRelease,
         CallVideoGateRelease,CallTdrReturn}},
    {"video-relock",video_relock,STATUS_DEVICE_BUSY,TgGpuResetSiteVideoClose,
        {CallTdrEntry,CallDockStop,CallDisarm,CallVideoGate,CallDispatchGate,CallDestroy,
         CallDispatchGateRelease,CallClockRelease,CallDispatchGate,CallVideoGateRelease,CallTdrReturn}},
    {"backend-args",backend_args,STATUS_INVALID_PARAMETER,TgGpuResetSiteBackendArgs,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,CallExecBegin,CallExecEnd,CallTdrReturn}},
    {"stop-worker",stop_worker,STATUS_DEVICE_BUSY,TgGpuResetSiteStopWorker,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,CallExecBegin,CallStopFaultWork,CallSignalStop,
         CallStopWorker,CallExecEnd,CallTdrReturn}},
    {"backend-gate",backend_gate,STATUS_DEVICE_BUSY,TgGpuResetSiteDispatchGate,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,BACKEND_TO_GATE,CallExecEnd,CallTdrReturn}},
    {"reset-queue",reset_queue,STATUS_DEVICE_BUSY,TgGpuResetSiteWorkQueue,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,BACKEND_TO_GATE,CallTraceResetWork,CallResetQueue,
         CallDispatchGateRelease,CallExecEnd,CallTdrReturn}},
    {"stop-queue",stop_queue,STATUS_DEVICE_BUSY,TgGpuResetSiteStopQueue,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,BACKEND_TO_GATE,QUEUE_OK,CallExecEnd,CallTdrReturn}},
    {"isolate-error",isolate_error,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,BACKEND_TO_GATE,QUEUE_OK,CallIsolate,CallExecEnd,CallTdrReturn}},
    {"isolate-busy",isolate_busy,STATUS_DEVICE_BUSY,TgGpuResetSiteIsolate,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,BACKEND_TO_GATE,QUEUE_OK,CallIsolate,CallExecEnd,CallTdrReturn}},
    {"detached-not-isolated",detached_not_isolated,STATUS_DEVICE_NOT_READY,TgGpuResetSiteIsolate,
        {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,BACKEND_TO_GATE,QUEUE_OK,CallExecEnd,CallTdrReturn}},
#define ISOLATED {CallTdrEntry,CallDockStop,CallDisarm,VIDEO_OK,BACKEND_TO_GATE,QUEUE_OK,CallIsolate,\
    CallExecEnd,CallTdrReturn}
    /* Observed isolation with the rail or the clock image not returned is a
     * successful reset that names what restart still has to resolve. */
    {"deferred-rail",deferred_rail,STATUS_SUCCESS,TgGpuResetSiteDeferredRail,ISOLATED},
    {"deferred-rail-and-clock",deferred_rail_and_clock,STATUS_SUCCESS,TgGpuResetSiteDeferredRail,ISOLATED},
    {"deferred-clock",deferred_clock,STATUS_SUCCESS,TgGpuResetSiteDeferredClock,ISOLATED},
    /* The same status without that observation stays the fatal failure. */
    {"rail-unclamped",rail_unclamped,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"rail-not-reset",rail_not_reset,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"rail-unreadable",rail_unreadable,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"rail-no-readback",rail_no_readback,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"rail-not-gpu-owner",rail_not_gpu_owner,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"unmarked-rail",unmarked_rail,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"unknown-clock",unknown_clock,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"reset-error",reset_error,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"isolated-power-error",isolated_power_error,STATUS_DEVICE_DATA_ERROR,TgGpuResetSiteIsolate,ISOLATED},
    {"no-video",no_video,STATUS_SUCCESS,TgGpuResetSiteNone,{CallTdrEntry,CallDockStop,CallDisarm,
        BACKEND_TO_GATE,QUEUE_OK,CallIsolate,CallExecEnd,CallTdrReturn}},
    {"detached-isolated",detached_isolated,STATUS_SUCCESS,TgGpuResetSiteNone,{CallTdrEntry,CallDockStop,
        CallDisarm,VIDEO_OK,CallExecBegin,CallStopFaultWork,CallStopWorker,CallExecEnd,CallTdrReturn}},
};

static BOOLEAN same_log(const int *expected)
{
    unsigned n=0;
    while(n<40 && expected[n])++n;
    return n==model_log_count && !memcmp(expected,model_log,n*sizeof(*expected));
}
static void check_scenario(const struct scenario *s)
{
    arrange_ready();s->arrange();
    const BOOLEAN guarded=s->site==TgGpuResetSiteGuard;
    const BOOLEAN early=s->site>=TgGpuResetSiteDockStop && s->site<=TgGpuResetSiteVideoClose;
    const BOOLEAN success=s->status==STATUS_SUCCESS;
    /* A Deferred site accompanies success; every other site a failure. */
    const BOOLEAN deferred=TgGpuResetSiteIsDeferral(s->site);
    CHECK(deferred?success:(s->site==TgGpuResetSiteNone)==success);
    a.Engine.DiagResetSite=TgGpuResetSiteIsolate;a.Engine.DiagResetStatus=STATUS_UNSUCCESSFUL; /* stale */
    const int state=a.State;const BOOLEAN queue_ready=a.QueueReady;
    NTSTATUS status=TgGpuDdiResetFromTimeout(&a);
    CHECK(status==s->status);
    CHECK(a.Engine.DiagResetSite==(LONG)s->site);
    CHECK(a.Engine.DiagResetStatus==(deferred?STATUS_DEVICE_DATA_ERROR:s->site?s->status:STATUS_SUCCESS));
    /* The unresolved record is what refuses the next restart. */
    CHECK(deferred==(success && (a.Hardware.Power.owned || a.Hardware.Status.restore_result)));
    if(success)CHECK(a.Hardware.Isolated && !a.Hardware.Ready && !a.Hardware.Power.ready);
    else if(s->site==TgGpuResetSiteIsolate && a.Hardware.Engine &&
            model.isolate_leaves!=leaves_isolated_power_error && model.isolate_leaves!=leaves_unknown_clock)
        CHECK(!a.Hardware.Isolated);
    if(!same_log(s->calls)) {
        fprintf(stderr,"%s: calls ",s->name);model_print_log(stderr);fputc('\n',stderr);++failures;
    }
    CHECK(!a.Video.Gate.depth && !a.Queue.DispatchGate.depth && !model_spin_depth);
    CHECK(a.Engine.LastCompletedFence==(success?41u:37u));
    CHECK(a.State==(guarded?state:TgGpuAdapterResetting));
    CHECK(a.QueueReady==(guarded||early?queue_ready:a.Queue.Engine==&a.Engine));
    CHECK(model_tdr_count==(guarded?0u:2u));
    /* DVFS admission closes before the first bounded teardown wait, so no
     * PMIC rail step can start while DockStop, the ISR and NVDEC stop run. */
    CHECK(model.dvfs_at_dock==(guarded?0:1));
    CHECK(a.Hardware.Dvfs.Configured==(guarded?1:0));
    if(!guarded) {
        const TG_GPU_TDR_EVENT *entry=&model_tdr[0],*ret=&model_tdr[1];
        CHECK(entry->Operation==TgGpuTdrResetAdapter && !entry->Phase && !entry->Status &&
            !(entry->Flags&TgGpuTdrResetSiteValid) && !entry->Result);
        CHECK(ret->Operation==TgGpuTdrResetAdapter && ret->Phase==1 && ret->Status==s->status &&
            (ret->Flags&(TgGpuTdrEngineSnapshot|TgGpuTdrIdentityValid))==
                (TgGpuTdrEngineSnapshot|TgGpuTdrIdentityValid) &&
            !(ret->Flags&TgGpuTdrResultValid) && ret->LastSubmittedFence==41u &&
            ret->LastCompletedFence==(success?41u:37u));
        CHECK(!!(ret->Flags&TgGpuTdrResetSiteValid)==(s->site!=TgGpuResetSiteNone) &&
            ret->Result==(ULONG)s->site);
    }
    /* With tracing disabled the resident words still name the same step. */
    arrange_ready();s->arrange();model.trace=FALSE;
    CHECK(TgGpuDdiResetFromTimeout(&a)==s->status && a.Engine.DiagResetSite==(LONG)s->site && !model_tdr_count);
    CHECK(!a.Video.Gate.depth && !a.Queue.DispatchGate.depth && !model_spin_depth);
}

int main(void)
{
    const unsigned count=sizeof(scenarios)/sizeof(scenarios[0]);
    unsigned covered=0;
    for(unsigned i=0;i<count;++i) {
        check_scenario(&scenarios[i]);
        covered|=1u<<scenarios[i].site;
    }
    /* Every non-None site value is produced by at least one actual path,
     * except the generic Backend fallback for an unattributed backend status. */
    CHECK(covered==((((1u<<(TgGpuResetSiteDeferredClock+1))-1u))&~(1u<<TgGpuResetSiteBackend)));
    CHECK(TgGpuDdiResetFromTimeout(NULL)==STATUS_INVALID_DEVICE_STATE);

    /* A later successful reset clears the previous failure. */
    arrange_ready();backend_gate();
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_DEVICE_BUSY && a.Engine.DiagResetSite==TgGpuResetSiteDispatchGate);
    a.Queue.DispatchGate.fail_at=0;a.State=TgGpuAdapterResetting;a.Hardware.Isolated=FALSE;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && !a.Engine.DiagResetSite && !a.Engine.DiagResetStatus);

    /* Unattributed callers keep their statuses and never touch reset words. */
    arrange_ready();model.stop_worker=STATUS_DEVICE_BUSY;a.Engine.DiagResetSite=0x55;
    CHECK(TgGpuResetBackend(&a.Engine,&a.Queue,&a.Hardware,&a.Worker)==STATUS_DEVICE_BUSY);
    CHECK(a.Engine.DiagResetSite==0x55 && !a.Engine.DiagResetStatus);
    enum tg_gpu_reset_site site=TgGpuResetSiteGuard;
    model.stop_worker=STATUS_SUCCESS;model.isolate=STATUS_IO_TIMEOUT;
    CHECK(TgGpuResetBackendEx(&a.Engine,&a.Queue,&a.Hardware,&a.Worker,&site)==STATUS_IO_TIMEOUT &&
        site==TgGpuResetSiteIsolate && a.Engine.DiagResetSite==0x55);
    model.isolate=STATUS_SUCCESS;
    CHECK(TgGpuResetBackendEx(&a.Engine,&a.Queue,&a.Hardware,&a.Worker,&site)==STATUS_SUCCESS &&
        site==TgGpuResetSiteNone);
    arrange_ready();a.Engine.PagingOnly=TRUE;a.Queue.Current.Engine=&a.Engine;a.Engine.DiagResetSite=0x55;
    CHECK(TgGpuSuspendBackend(&a.Engine,&a.Queue,&a.Hardware,&a.Worker)==STATUS_DEVICE_BUSY &&
        a.Engine.DiagResetSite==0x55 && !model_log_count);
    arrange_ready();model.isolate=STATUS_DEVICE_DATA_ERROR;a.Engine.DiagResetSite=0x55;
    CHECK(TgGpuShutdownBackend(&a.Engine,&a.Queue,&a.Hardware,&a.Worker)==STATUS_DEVICE_DATA_ERROR &&
        a.Engine.DiagResetSite==0x55 && a.Engine.ShutdownFinal);

    /* Video stop variants return the same status; only Ex names the step. */
    static void (*const video_failures[])(void)={video_gate,video_dispatch,video_destroy,video_clock,video_relock};
    static const enum tg_nvdec_stop_step video_steps[]={TgNvdecStopVideoGate,TgNvdecStopDispatchGate,
        TgNvdecStopClose,TgNvdecStopClose,TgNvdecStopClose};
    for(unsigned i=0;i<sizeof(video_steps)/sizeof(video_steps[0]);++i) {
        enum tg_nvdec_stop_step step=TgNvdecStopNone;NTSTATUS plain,shutdown;
        arrange_ready();video_failures[i]();plain=TgNvdecAdapterStop(&a);
        arrange_ready();video_failures[i]();shutdown=TgNvdecAdapterShutdown(&a);
        arrange_ready();video_failures[i]();
        CHECK(TgNvdecAdapterStopEx(&a,&step)==plain && plain==shutdown && plain!=STATUS_SUCCESS &&
            step==video_steps[i]);
        arrange_ready();video_failures[i]();CHECK(TgNvdecAdapterStopEx(&a,NULL)==plain);
        CHECK(!a.Video.Gate.depth && !a.Queue.DispatchGate.depth);
    }
    enum tg_nvdec_stop_step step=TgNvdecStopClose;
    arrange_ready();CHECK(TgNvdecAdapterStopEx(&a,&step)==STATUS_SUCCESS && step==TgNvdecStopNone &&
        !a.Video.Backend && !a.Video.Clock && !a.Video.Device && model_dereferences==1);
    arrange_ready();a.Video.Initialized=FALSE;step=TgNvdecStopClose;
    CHECK(TgNvdecAdapterStopEx(&a,&step)==STATUS_SUCCESS && step==TgNvdecStopNone && !model_log_count);
    CHECK(TgNvdecAdapterStopEx(NULL,&step)==STATUS_SUCCESS && step==TgNvdecStopNone);

    /* Bug check 0x119 parameter 1 = 0x8 (INVALID_NODE_MASK) means the node
     * causing the reset lacked its own bit. The single reported node 0 has it. */
    DXGKARG_QUERYDEPENDENTENGINEGROUP group={0};
    CHECK(query_group(&a,&group)==STATUS_SUCCESS && group.DependentNodeOrdinalMask==1u);
    group=(DXGKARG_QUERYDEPENDENTENGINEGROUP){.NodeOrdinal=1};
    CHECK(query_group(&a,&group)==STATUS_INVALID_PARAMETER);
    group=(DXGKARG_QUERYDEPENDENTENGINEGROUP){.EngineOrdinal=1};
    CHECK(query_group(&a,&group)==STATUS_INVALID_PARAMETER && query_group(NULL,&group)==STATUS_INVALID_PARAMETER);

    if(failures) {
        fprintf(stderr,"FAIL: %u reset attribution checks\n",failures);
        return 1;
    }
    printf("PASS: %u actual ResetFromTimeout paths keep status, name the step, release gates and stop;"
        " the dependent-node mask keeps its own bit\n",count);
    return 0;
}
