/* SPDX-License-Identifier: MIT
 * The actual TDR reset, isolation and restart code on a register model, with
 * injected MC drain, clamp/reset, clock-restore and rail-release failures.
 *
 * Three questions are kept apart, each answered from the model rather than
 * from a driver flag:
 *   isolation     - ResetFromTimeout returns success only while the model's
 *                   GPU is clamped and in reset;
 *   DMA retirement- in-flight work, fences and GPU-visible memory are released
 *                   only after that, and are retained on every failure;
 *   safe restart  - hardware is started again only after the rail claim was
 *                   returned and the GPU still read back as isolated; a
 *                   borrowed rail or clock image that cannot be resolved
 *                   refuses the restart instead of being forgotten.
 * With TG_RESET_OBSERVE_ONLY the same scenarios only report, for a tree that
 * predates this contract. Host model only: no Windows kernel, Dxgkrnl,
 * scheduler, timing, SPB, firmware, GPU or device. */
#include "reset_isolation_model.h"
#include TG_EVENT_FRAGMENT
#include TG_RESET_SITE_FRAGMENT
#include TG_NVDEC_STEP_FRAGMENT

static inline NTSTATUS TgNvdecAdapterStopEx(TG_GPU_ADAPTER *a,enum tg_nvdec_stop_step *step)
{(void)a;if(step)*step=TgNvdecStopNone;return STATUS_SUCCESS;}
static inline NTSTATUS TgGpuRequestEngineRecoveryAt(TG_GPU_CONTEXT_ENGINE *e,NTSTATUS status,
    enum tg_gpu_recovery_source source,const void *argument)
{(void)e;(void)status;(void)source;(void)argument;++model.recoveries;return STATUS_SUCCESS;}
static inline VOID TgGpuTraceExecutionState(TG_GPU_CONTEXT_ENGINE *e,enum tg_gpu_execution_source source,
    NTSTATUS status,UINT value,const void *argument)
{(void)e;(void)source;(void)status;(void)value;(void)argument;}
static inline BOOLEAN TgGpuTraceTdrEnabled(VOID){return model.trace;}
static TG_GPU_TDR_EVENT model_tdr[16];static unsigned model_tdr_count;
static inline VOID TgGpuTraceTdr(const TG_GPU_TDR_EVENT *record)
{
    assert(record && record->Version==1 && !model_spin_depth && model_tdr_count<16);
    model_tdr[model_tdr_count++]=*record;
}

#include "dispatch_wait.h"
#include TG_CONTEXT_FRAGMENT
#include TG_SUBMIT_FRAGMENT
#include TG_QUEUE_FRAGMENT
#include TG_HARDWARE_FRAGMENT
#include TG_BACKEND_FRAGMENT
#include TG_ADAPTER_FRAGMENT

#ifdef TG_RESET_OBSERVE_ONLY
#define RELEASE_PENDING(power) 0
#define OBSERVE_ONLY 1
#else
#define RELEASE_PENDING(power) ((power).release_pending)
#define OBSERVE_ONLY 0
_Static_assert(TgGpuResetSiteDeferredRail==14 && TgGpuResetSiteDeferredClock==15,"TGDB v4 wire values");
#endif
_Static_assert(TgGpuResetSiteWorkQueue==11 && TgGpuResetSiteStopQueue==12 && TgGpuResetSiteIsolate==13 &&
    TgGpuRestartGuard==1 && TgGpuRestartRestoreResult==2 && TgGpuRestartStartHw==5 &&
    TgGpuRestartStartWorker==10,"site wire values");
static const char *const reset_names[]={"None","Guard","DockStop","DisarmIsr","VideoGate","VideoDispatch",
    "VideoClose","Backend","BackendArgs","StopWorker","DispatchGate","WorkQueue","StopQueue","Isolate",
    "DeferredRail","DeferredClock"};
static const char *const restart_names[]={"None","Guard","RestoreResult","StopHw","FreeMem","StartHw",
    "IoStatus","InitQueue","Gate","Arm","StartWorker","EpochUnhealthy","Preflight","Firmware"};
#define NAME(table,i) ((unsigned)(i)<sizeof(table)/sizeof((table)[0])?(table)[i]:"?")
enum {SiteWorkQueue=11,SiteStopQueue=12,SiteIsolate=13,SiteRail=14,SiteClock=15};
enum {RestartGuard=1,RestartRestore=2,RestartStartHw=5,RestartStartWorker=10};

static unsigned failures;
/* Always evaluated: several checks contain the call under test. */
#define CHECK(x) do{const int ok_=!!(x);if(!OBSERVE_ONLY && !ok_){fprintf(stderr,\
    "%s:%d: %s: CHECK(%s) failed\n",__FILE__,__LINE__,scenario_name,#x);++failures;}}while(0)
/* Required of the setup itself, in either mode. */
#define REQUIRE(x) do{if(!(x)){fprintf(stderr,"%s:%d: %s: REQUIRE(%s) failed\n",__FILE__,__LINE__,\
    scenario_name,#x);exit(2);}}while(0)

static const char *scenario_name="setup";
static TG_GPU_ADAPTER a;
static TG_GPU_PROCESS process;
static TG_GPU_DEVICE device;
static TG_GPU_CONTEXT context;
static TG_GPU_QUEUE_ENTRY borrowed_entry;
static unsigned char commands[TG_GPU_COMMAND_BYTES];
enum load {LoadIdle,LoadBusy,LoadPaging};
static enum load arranged;

/* Everything a scenario can leave behind, without going through the counted
 * substitutes. */
static void release_scenario(void)
{
    if(a.Queue.Pending.Flink) {
        while(!IsListEmpty(&a.Queue.Pending)) {
            TG_GPU_QUEUE_ENTRY *entry=CONTAINING_RECORD(a.Queue.Pending.Flink,TG_GPU_QUEUE_ENTRY,Link);
            (VOID)RemoveEntryList(&entry->Link);
            if(entry->Owned)free(entry);
        }
    }
    free(a.Hardware.Boot.CpuAddress);free(a.Hardware.Work.CpuAddress);
    free(a.Engine.Graphics.Memory.CpuAddress);
    memset(&a,0,sizeof(a));
}

/* A cold start through the actual TgGpuStartHardware, then one of:
 *   idle   - nothing in flight;
 *   busy   - one application submission on the channel and two captured ones
 *            behind it, an owned and a borrowed record;
 *   paging - one started paging operation on the channel. */
static void arrange(enum load load,BOOLEAN paging_only)
{
    TG_GPU_CONTEXT_ENGINE *e=&a.Engine;UCHAR address=0;struct tg_gpu_power_io io;
    TG_GPU_FIRMWARE firmware={0};
    release_scenario();
    memset(&model,0,sizeof(model));model_tdr_count=0;model_spin_depth=0;model.trace=TRUE;
    memset(&process,0,sizeof(process));memset(&borrowed_entry,0,sizeof(borrowed_entry));
    model_cold_boot();
    arranged=load;
    InitializeListHead(&e->Contexts);
    e->Commands=(TG_GPU_PRIVATE_MEMORY){.Handle=commands,.CpuAddress=commands,
        .SystemPhysicalAddress={.QuadPart=0x90000000LL},.Bytes=sizeof(commands)};
    e->AdapterIdentityReady=TRUE;e->AdapterLuid=(LUID){0x1234u,2};e->PagingOnly=paging_only;
    a.Platform.Resources=&a.Resources;
    a.Resources.Mapping[TgGpuRegisters]=&hw;a.Resources.LicMapping=&hw;
    a.Resources.Memory[TgGpuRegisters].u.Memory.Length=T214_GPU_REG_SIZE;
    a.Resources.Lic.u.Memory.Length=T214_GPU_LIC_SIZE;
    REQUIRE(TgGpuPlatformPreflight(&a.Platform,&address)==STATUS_SUCCESS);
    io=TgGpuPlatformIo(&a.Platform);
    REQUIRE(TgGpuStartHardware(&a.Hardware,e,&io,address,&firmware.payload)==STATUS_SUCCESS);
    REQUIRE(a.Hardware.Ready && a.Hardware.GpuOwned && a.Hardware.Power.owned && a.Hardware.Power.ready &&
        a.Hardware.Clock.owned && a.Hardware.Clock.running &&
        a.Hardware.Clock.measured_khz==TG_GPU_RENDER_KHZ && model_reachable() && hw.rail_claimed);
    REQUIRE(TgGpuInitializeWorkQueue(&a.Queue,e)==STATUS_SUCCESS);
    a.Queue.Paused=FALSE;
    REQUIRE(TgGpuStartWorker(&a.Worker,&a.Queue,&a.Hardware)==STATUS_SUCCESS);
    a.Hardware.Dvfs.Configured=1;
    a.EngineReady=a.QueueReady=TRUE;a.State=TgGpuAdapterReady;
    e->SubmittedFenceValid=TRUE;e->LastSubmittedFence=41;e->LastCompletedFence=e->EngineQueryFence=37;
    device=(TG_GPU_DEVICE){.Engine=e,.Process=&process};
    memset(&context,0,sizeof(context));
    context.Device=&device;context.Root.Valid=TRUE;context.Flags.VirtualAddressing=1;
    InsertTailList(&e->Contexts,&context.Link);
    if(load!=LoadIdle) {
        TG_GPU_CONTEXT_WORK *w=&a.Queue.Current;
        w->Engine=e;w->Attempted=w->Submitted=TRUE;w->SubmissionFence=41;
        if(load==LoadBusy){w->Context=&context;++context.References;w->Expected=1;}
        else w->Paging=w->PagingStarted=TRUE;
        e->Active=w;
        e->Channel.referenced=e->Channel.bound=e->Channel.submitted=true;
        e->Channel.owner=w;e->Channel.power=&a.Hardware.Power;
        hw.channel_live=true;
    }
    if(load==LoadBusy) {
        TG_GPU_QUEUE_ENTRY *owned=calloc(1,sizeof(*owned));
        REQUIRE(owned);
        owned->Owned=TRUE;owned->Work.Engine=e;owned->Work.Context=&context;++context.References;
        InsertTailList(&a.Queue.Pending,&owned->Link);
        borrowed_entry.Work.Engine=e;borrowed_entry.Work.Context=&context;++context.References;
        InsertTailList(&a.Queue.Pending,&borrowed_entry.Link);
    }
    /* Count from here: the cold start above is not under test. */
    hw.gpu_accesses=hw.soc_writes=hw.pmic_writes=0;
    REQUIRE(!hw.gpu_unreachable && !hw.unexpected_io && !hw.io_under_lock && !hw.unclamp_unclaimed);
}

/* ---- Injected failures ---------------------------------------------------- */
static void none(void){}
static void clock_image(void){hw.stuck_gpu_reg=0x137004u;}          /* COEFF restore is dropped */
static void clock_enable(void){hw.stuck_gpu_reg=0x137000u;hw.pll_survives_reset=true;} /* PLL stays enabled */
static void rail_once(void){hw.fail_releases=1;}
static void rail_twice(void){hw.fail_releases=2;}
static void rail_always(void){hw.fail_releases=UINT_MAX;}
static void rail_once_clock(void){rail_once();clock_image();}
static void rail_always_clock_creating(void){rail_always();clock_image();a.Engine.Creating=1;}
static void mc_timeout(void){hw.fail_mc=true;}
static void clamp_stuck(void){hw.clamp_stuck=true;}
static void reset_stuck(void){hw.reset_stuck=true;}
static void reset_unstuck(void){hw.reset_stuck=false;}
static void stuck_reset_and_clock(void){reset_stuck();clock_image();}
static void lift_stuck_reset_and_clock(void){reset_unstuck();hw.stuck_gpu_reg=0;}
static void proof_clamp(void){hw.glitch_clamp=true;hw.glitch_after_releases=1;}
static void proof_reset(void){hw.glitch_reset=true;hw.glitch_after_releases=1;}
static void rail_proof_clamp(void){rail_once();proof_clamp();}
static void rail_proof_reset(void){rail_once();proof_reset();}
static void rail_always_proof_clamp(void){rail_always();proof_clamp();}
static void rail_always_clock_proof(void){rail_always();clock_image();proof_clamp();}
/* Between the reset and the restart. */
static void unstick(void){hw.stuck_gpu_reg=0;}
static void lose_clamp(void){unstick();hw.clamp&=~1u;}
static void lose_reset(void){unstick();hw.reset&=~MODEL_GPU_GATE;}
static void unreadable_clamp(void){unstick();hw.glitch_clamp=true;hw.glitch_after_releases=0;}
static void worker_fails_rail_once(void){model.start_worker=STATUS_UNSUCCESSFUL;hw.fail_releases=1;}
static void worker_starts(void){model.start_worker=STATUS_SUCCESS;}
static void creating_done(void){a.Engine.Creating=0;}

static const TG_GPU_TDR_EVENT *last_return(ULONG operation)
{
    for(unsigned i=model_tdr_count;i-->0;)
        if(model_tdr[i].Operation==operation && model_tdr[i].Phase==1)return &model_tdr[i];
    return NULL;
}
static unsigned unsafe_total(void)
{
    return hw.gpu_unreachable+hw.release_unisolated+hw.release_unclaimed+hw.free_unisolated+
        hw.claim_over_claim+hw.unclamp_unclaimed+hw.io_under_lock+hw.unexpected_io;
}
static void print_unsafe(void)
{
    printf(" | gpu_mmio_isolated=%u release_unisolated=%u release_unclaimed=%u free_unisolated=%u"
        " claim_over_claim=%u unclamp_unclaimed=%u io_under_lock=%u\n",hw.gpu_unreachable,
        hw.release_unisolated,hw.release_unclaimed,hw.free_unisolated,hw.claim_over_claim,
        hw.unclamp_unclaimed,hw.io_under_lock);
}
/* Every live GPU-visible allocation is still held by its owner's record. */
static BOOLEAN backing_tracked(void)
{
    return model.live_memory==(unsigned)(!!a.Hardware.Boot.Handle+!!a.Hardware.Work.Handle+
        !!a.Engine.Graphics.Memory.Handle) && model.allocations-model.frees==model.live_memory;
}
static BOOLEAN work_retained(void)
{
    return arranged!=LoadIdle && a.Engine.Active==&a.Queue.Current &&
        (arranged==LoadPaging || (a.Queue.Current.Context==&context && context.References==3));
}
static BOOLEAN work_retired(void)
{
    return !a.Engine.Active && !context.References && !a.Engine.Channel.referenced &&
        (!a.Queue.Pending.Flink || IsListEmpty(&a.Queue.Pending)) && !borrowed_entry.Work.Context &&
        model.entry_frees==(arranged==LoadBusy?1u:0u);
}

/* One ResetFromTimeout. What a successful return may claim is decided by the
 * model: the GPU is clamped and in reset, and nothing is fetching. */
static void reset_once(NTSTATUS expected,int expected_site)
{
    const unsigned frees=model.frees,events=model_tdr_count,releases=hw.releases;
    const unsigned soc_writes=hw.soc_writes,pmic_writes=hw.pmic_writes,gpu_accesses=hw.gpu_accesses;
    const BOOLEAN was_isolated=a.Hardware.Isolated,returned=!hw.rail_claimed;
    const NTSTATUS status=TgGpuDdiResetFromTimeout(&a);
    const LONG site=a.Engine.DiagResetSite;
    const TG_GPU_TDR_EVENT *ret=last_return(TgGpuTdrResetAdapter);
    const BOOLEAN deferred=site==SiteRail || site==SiteClock;
    printf(" reset=%08x@%s",(unsigned)status,NAME(reset_names,site));
    CHECK(status==expected && site==expected_site);
    CHECK(a.Engine.DiagResetStatus==(site?(deferred?STATUS_DEVICE_DATA_ERROR:status):STATUS_SUCCESS));
    CHECK(model_tdr_count==events+2 && ret && ret->Status==status &&
        !!(ret->Flags&TgGpuTdrResetSiteValid)==(site!=0) && ret->Result==(ULONG)site &&
        !(ret->Flags&TgGpuTdrResultValid));
    CHECK(!a.Queue.DispatchGate.depth && !model_spin_depth);
    CHECK(model.frees==frees); /* a reset frees nothing: the OS cleanup interval follows */
    /* A reset of an adapter it already isolated only reads the proof again. */
    if(was_isolated || returned)
        CHECK(hw.releases==releases && hw.soc_writes==soc_writes && hw.pmic_writes==pmic_writes &&
            hw.gpu_accesses==gpu_accesses);
    CHECK(a.State==TgGpuAdapterResetting && a.Engine.Resetting && !a.Hardware.Dvfs.Configured);
    if(status==STATUS_SUCCESS) {
        /* Isolation, from the model. */
        CHECK(model_isolated() && !hw.channel_live);
        CHECK(a.Hardware.Isolated && !a.Hardware.Ready && !a.Hardware.Power.ready && !a.Engine.UserdBar1Ready);
        /* DMA retirement follows it. */
        CHECK(work_retired() && !a.Queue.Engine && !a.Engine.QueueOwner && !a.QueueReady && !a.Worker.Thread);
        CHECK(a.Engine.LastCompletedFence==41 && a.Engine.EngineQueryFence==41);
        CHECK(!context.Root.Valid && context.RootStatus==STATUS_DEVICE_NOT_READY);
        CHECK(!a.Hardware.Clock.owned && !a.Hardware.Clock.running && !a.Hardware.Execution.owned);
        /* Anything not returned is named and still owned. */
        CHECK(deferred==(a.Hardware.Power.owned || a.Hardware.Status.restore_result!=0));
        if(site==SiteRail)
            CHECK(a.Hardware.Power.owned && RELEASE_PENDING(a.Hardware.Power) && hw.rail_claimed &&
                (a.Hardware.Status.restore_result&0xffffu)==TG_GPU_POWER_PMIC_ERROR);
        else CHECK(!a.Hardware.Power.owned && !hw.rail_claimed);
        if(site==SiteClock)
            CHECK(a.Hardware.Status.restore_result==((UINT32)TG_GPU_CLOCK_READBACK_ERROR<<16));
    } else {
        CHECK(!deferred && site!=0);
        CHECK(a.Engine.LastCompletedFence==37 && a.Engine.EngineQueryFence==37);
        CHECK(!a.Hardware.Isolated);
        if(site==SiteWorkQueue)CHECK(work_retained() && a.Queue.Engine==&a.Engine && a.Queue.Failure==status);
    }
}
/* One RestartFromTimeout. A successful return is checked against the model:
 * powered, clocked at the requested rate, on a rail claimed for this epoch. */
static void restart_once(NTSTATUS expected,int expected_site)
{
    const unsigned frees=model.frees,claims=hw.claims;
    const unsigned soc_writes=hw.soc_writes,pmic_writes=hw.pmic_writes,gpu_accesses=hw.gpu_accesses;
    const BOOLEAN was_isolated=model_isolated();
    const NTSTATUS status=TgGpuDdiRestartFromTimeout(&a);
    const LONG site=a.Engine.DiagRestartSite;
    printf(" restart=%08x@%s",(unsigned)status,NAME(restart_names,site));
    if(a.Engine.DiagRestartCleanup)printf("(cleanup=%08x)",(unsigned)a.Engine.DiagRestartCleanup);
    CHECK(status==expected && site==expected_site);
    CHECK(a.Engine.DiagRestartStatus==(site?status:STATUS_SUCCESS));
    CHECK(!a.Queue.DispatchGate.depth && !model_spin_depth);
    if(status==STATUS_SUCCESS) {
        CHECK(a.State==TgGpuAdapterReady && a.Hardware.Ready && !a.Hardware.Isolated);
        CHECK(a.Hardware.Power.owned && a.Hardware.Power.ready && !RELEASE_PENDING(a.Hardware.Power));
        CHECK(a.Hardware.Clock.owned && a.Hardware.Clock.running &&
            a.Hardware.Clock.measured_khz==TG_GPU_RENDER_KHZ);
        CHECK(!a.Hardware.Status.restore_result && model_reachable() && hw.rail_claimed);
        CHECK(hw.claims==claims+1 && model.frees==frees+3); /* old boot, work and template backing */
        CHECK(!a.Engine.Resetting && !a.Engine.RecoveryPending && a.Engine.UserdBar1Ready);
        CHECK(a.Queue.Engine==&a.Engine && a.QueueReady && a.Worker.Thread && a.Engine.FaultIsr.armed);
        CHECK(model.attaches==1);
    } else {
        CHECK(a.State==TgGpuAdapterResetting && a.Engine.Resetting && !a.Worker.Thread);
        if(site==RestartGuard || site==RestartRestore) {
            /* Refused before anything was claimed, freed or written. */
            CHECK(hw.claims==claims && model.frees==frees && was_isolated==model_isolated() &&
                hw.soc_writes==soc_writes && hw.pmic_writes==pmic_writes && hw.gpu_accesses==gpu_accesses);
        } else {
            /* Started and failed: the cleanup left the GPU isolated again, and
             * reports an error exactly when it could not return everything. */
            CHECK(model_isolated() && a.Hardware.Isolated && !a.Hardware.Ready && !a.Queue.Engine);
            CHECK(a.Engine.DiagRestartCleanup==((a.Hardware.Power.owned || a.Hardware.Status.restore_result)?
                STATUS_DEVICE_DATA_ERROR:STATUS_SUCCESS));
        }
        if(site==RestartRestore)
            CHECK(status==STATUS_DEVICE_DATA_ERROR && a.Hardware.Isolated && !a.Hardware.Ready &&
                (a.Hardware.Power.owned || a.Hardware.Status.restore_result));
    }
}

static const struct scenario {
    const char *name;enum load load;
    void (*inject)(void),(*between_resets)(void),(*before_restart)(void),(*between_restarts)(void);
    unsigned resets,restarts;
    NTSTATUS reset[2];int site[2];
    NTSTATUS restart[2];int restart_site[2];
    BOOLEAN ready,claimed;unsigned releases,claims;
} scenarios[]={
#define OK STATUS_SUCCESS
#define DATA STATUS_DEVICE_DATA_ERROR
#define GUARD STATUS_INVALID_DEVICE_STATE
    /* No failure. */
    {"idle",LoadIdle,none,none,none,none,1,1,{OK},{0},{OK},{0},TRUE,TRUE,1,2},
    {"busy",LoadBusy,none,none,none,none,1,1,{OK},{0},{OK},{0},TRUE,TRUE,1,2},
    {"paging",LoadPaging,none,none,none,none,1,1,{OK},{0},{OK},{0},TRUE,TRUE,1,2},
    /* The saved clock image is not restored. The GPU is isolated all the
     * same; restart re-reads clamp and reset before dropping the image. */
    {"idle-clock",LoadIdle,clock_image,none,unstick,none,1,1,{OK},{SiteClock},{OK},{0},TRUE,TRUE,1,2},
    {"busy-clock",LoadBusy,clock_image,none,unstick,none,1,1,{OK},{SiteClock},{OK},{0},TRUE,TRUE,1,2},
    {"paging-clock",LoadPaging,clock_image,none,unstick,none,1,1,{OK},{SiteClock},{OK},{0},TRUE,TRUE,1,2},
    /* The rail release fails after clamp and reset were read back. */
    {"idle-rail-once",LoadIdle,rail_once,none,none,none,1,1,{OK},{SiteRail},{OK},{0},TRUE,TRUE,2,2},
    {"busy-rail-once",LoadBusy,rail_once,none,none,none,1,1,{OK},{0},{OK},{0},TRUE,TRUE,2,2},
    {"idle-rail-twice",LoadIdle,rail_twice,none,none,none,1,2,{OK},{SiteRail},{DATA,OK},{RestartRestore,0},
        TRUE,TRUE,3,2},
    {"busy-rail-twice",LoadBusy,rail_twice,none,none,none,1,1,{OK},{SiteRail},{OK},{0},TRUE,TRUE,3,2},
    {"idle-rail-always",LoadIdle,rail_always,none,none,none,1,2,{OK},{SiteRail},{DATA,DATA},
        {RestartRestore,RestartRestore},FALSE,TRUE,3,1},
    {"busy-rail-always",LoadBusy,rail_always,none,none,none,1,2,{OK},{SiteRail},{DATA,DATA},
        {RestartRestore,RestartRestore},FALSE,TRUE,4,1},
    {"idle-rail-clock",LoadIdle,rail_once_clock,none,unstick,none,1,1,{OK},{SiteRail},{OK},{0},TRUE,TRUE,2,2},
    {"busy-rail-clock",LoadBusy,rail_once_clock,none,unstick,none,1,1,{OK},{SiteClock},{OK},{0},TRUE,TRUE,2,2},
    /* The record survives a reset that failed for another reason. */
    {"busy-rail-clock-queue-busy",LoadBusy,rail_always_clock_creating,creating_done,unstick,none,2,1,
        {STATUS_DEVICE_BUSY,OK},{SiteStopQueue,SiteRail},{DATA},{RestartRestore},FALSE,TRUE,3,1},
    /* A retried reset finds the GPU already isolated with the clock image
     * and the rail still owned: it must not touch a GPU register again. */
    {"busy-rail-clock-proof-retry",LoadBusy,rail_always_clock_proof,none,unstick,none,2,1,
        {DATA,OK},{SiteWorkQueue,SiteRail},{DATA},{RestartRestore},FALSE,TRUE,4,1},
    /* A second reset before the restart reports the same record and touches
     * neither the rail nor a register. */
    {"idle-rail-again",LoadIdle,rail_always,none,none,none,2,1,{OK,OK},{SiteRail,SiteRail},{DATA},
        {RestartRestore},FALSE,TRUE,2,1},
    {"busy-clock-again",LoadBusy,clock_image,none,unstick,none,2,1,{OK,OK},{SiteClock,SiteClock},{OK},{0},
        TRUE,TRUE,1,2},
    /* Restart resolves nothing it cannot observe. */
    {"idle-rail-lost-clamp",LoadIdle,rail_once,none,lose_clamp,none,1,1,{OK},{SiteRail},{DATA},
        {RestartRestore},FALSE,TRUE,1,1},
    {"idle-rail-lost-reset",LoadIdle,rail_once,none,lose_reset,none,1,1,{OK},{SiteRail},{DATA},
        {RestartRestore},FALSE,TRUE,1,1},
    {"busy-clock-lost-reset",LoadBusy,clock_image,none,lose_reset,none,1,1,{OK},{SiteClock},{DATA},
        {RestartRestore},FALSE,FALSE,1,1},
    {"idle-clock-unreadable",LoadIdle,clock_image,none,unreadable_clamp,none,1,2,{OK},{SiteClock},{DATA,OK},
        {RestartRestore,0},TRUE,TRUE,1,2},
    /* A PLL that the reset did not clear is refused by the cold start itself. */
    {"busy-clock-pll-kept",LoadBusy,clock_enable,none,unstick,none,1,1,{OK},{SiteClock},{DATA},
        {RestartStartHw},FALSE,FALSE,2,2},
    /* A failed restart whose cleanup reset could not return the rail. */
    {"idle-restart-fails",LoadIdle,none,none,worker_fails_rail_once,worker_starts,1,2,{OK},{0},
        {STATUS_UNSUCCESSFUL,OK},{RestartStartWorker,0},TRUE,TRUE,3,3},
    /* Isolation not observed: every one of these still fails the reset,
     * keeps the work and its backing, and refuses the restart. */
    {"idle-mc-timeout",LoadIdle,mc_timeout,none,none,none,1,1,{STATUS_IO_TIMEOUT},{SiteIsolate},{GUARD},
        {RestartGuard},FALSE,TRUE,0,1},
    {"busy-mc-timeout",LoadBusy,mc_timeout,none,none,none,1,1,{STATUS_IO_TIMEOUT},{SiteWorkQueue},{GUARD},
        {RestartGuard},FALSE,TRUE,0,1},
    {"idle-clamp-stuck",LoadIdle,clamp_stuck,none,none,none,1,1,{DATA},{SiteIsolate},{GUARD},
        {RestartGuard},FALSE,TRUE,0,1},
    {"busy-clamp-stuck",LoadBusy,clamp_stuck,none,none,none,1,1,{DATA},{SiteWorkQueue},{GUARD},
        {RestartGuard},FALSE,TRUE,0,1},
    {"idle-reset-stuck",LoadIdle,reset_stuck,none,none,none,1,1,{DATA},{SiteIsolate},{GUARD},
        {RestartGuard},FALSE,TRUE,0,1},
    {"paging-reset-stuck",LoadPaging,reset_stuck,none,none,none,1,1,{DATA},{SiteWorkQueue},{GUARD},
        {RestartGuard},FALSE,TRUE,0,1},
    {"idle-proof-clamp",LoadIdle,proof_clamp,none,none,none,1,1,{DATA},{SiteIsolate},{GUARD},
        {RestartGuard},FALSE,FALSE,1,1},
    {"busy-proof-reset",LoadBusy,proof_reset,none,none,none,1,1,{DATA},{SiteWorkQueue},{GUARD},
        {RestartGuard},FALSE,FALSE,1,1},
    /* A lost independent readback does not undo the successful release.
     * Recheck isolation on retry, without writing SoC registers or releasing
     * the same rail again. A second failed read must retain ownership. */
    {"idle-proof-retry",LoadIdle,proof_clamp,none,none,none,2,1,{DATA,OK},{SiteIsolate,0},
        {OK},{0},TRUE,TRUE,1,2},
    {"busy-proof-retry",LoadBusy,proof_reset,none,none,none,2,1,{DATA,OK},{SiteWorkQueue,0},
        {OK},{0},TRUE,TRUE,1,2},
    {"paging-proof-retry",LoadPaging,proof_clamp,proof_reset,none,none,2,1,{DATA,DATA},
        {SiteWorkQueue,SiteWorkQueue},{GUARD},{RestartGuard},FALSE,FALSE,1,1},
    /* The first reset has clamped the GPU but the reset bit did not take.
     * Neither channel nor clock nor execution teardown may access it again. */
    {"idle-reset-retry",LoadIdle,reset_stuck,reset_unstuck,none,none,2,1,{DATA,OK},{SiteIsolate,0},
        {OK},{0},TRUE,TRUE,1,2},
    {"paging-reset-retry",LoadPaging,reset_stuck,reset_unstuck,none,none,2,1,{DATA,OK},{SiteWorkQueue,0},
        {OK},{0},TRUE,TRUE,1,2},
    {"busy-clock-reset-retry",LoadBusy,stuck_reset_and_clock,lift_stuck_reset_and_clock,none,none,2,1,
        {DATA,OK},{SiteWorkQueue,SiteClock},{OK},{0},TRUE,TRUE,1,2},
    {"idle-rail-proof-reset",LoadIdle,rail_proof_reset,none,none,none,1,1,{DATA},{SiteIsolate},{GUARD},
        {RestartGuard},FALSE,TRUE,1,1},
    {"busy-rail-proof-clamp",LoadBusy,rail_proof_clamp,none,none,none,1,1,{DATA},{SiteWorkQueue},{GUARD},
        {RestartGuard},FALSE,TRUE,1,1},
    /* Nor does a retry: an unreadable clamp before the repeated release is
     * a failure of that reset too, and the release is not attempted. */
    {"busy-rail-proof-retry",LoadBusy,rail_always_proof_clamp,proof_clamp,none,none,2,1,{DATA,DATA},
        {SiteWorkQueue,SiteWorkQueue},{GUARD},{RestartGuard},FALSE,TRUE,1,1},
};

static void run_scenario(const struct scenario *s)
{
    scenario_name=s->name;
    arrange(s->load,FALSE);
    s->inject();
    printf("OBS %-27s",s->name);
    for(unsigned i=0;i<s->resets;++i) {
        if(i)s->between_resets();
        reset_once(s->reset[i],s->site[i]);
    }
    s->before_restart();
    for(unsigned i=0;i<s->restarts;++i) {
        if(i)s->between_restarts();
        restart_once(s->restart[i],s->restart_site[i]);
    }
    printf(" ready=%d rail=%s releases=%u claims=%u",a.State==TgGpuAdapterReady,
        hw.rail_claimed?"claimed":"returned",hw.releases,hw.claims);
    print_unsafe();
    CHECK((a.State==TgGpuAdapterReady)==s->ready && hw.rail_claimed==(bool)s->claimed);
    CHECK(hw.releases==s->releases && hw.claims==s->claims);
    CHECK(!unsafe_total());
    CHECK(backing_tracked());
}

/* DxgkDdiSetPowerState for the adapter. */
static NTSTATUS set_power(DEVICE_POWER_STATE state,POWER_ACTION action)
{
    const NTSTATUS status=TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,state,action);
    printf(" %s=%08x",state==PowerDeviceD0?"D0":action==PowerActionShutdown?"shutdown":"D3",(unsigned)status);
    return status;
}
static void finish_power(const char *note)
{
    printf(" %s isolated=%d rail=%s releases=%u handoff=%u",note,a.Hardware.Isolated,
        hw.rail_claimed?"claimed":"returned",hw.releases,model.handoffs);
    print_unsafe();
    CHECK(!unsafe_total() && !a.Queue.DispatchGate.depth && !model_spin_depth && backing_tracked());
}
/* Terminal shutdown may meet a rail owner that already left D0. The existing
 * allowance for that applies with work in flight as well, and to nothing else. */
static void test_terminal_shutdown(void)
{
    static const struct {const char *name;enum load load;void (*inject)(void);NTSTATUS status;
        unsigned releases,handoffs;} cases[]={
        {"shutdown-idle",LoadIdle,none,STATUS_SUCCESS,1,0},
        {"shutdown-idle-rail",LoadIdle,rail_always,STATUS_SUCCESS,1,1},
        {"shutdown-busy-rail",LoadBusy,rail_always,STATUS_SUCCESS,2,1},
        {"shutdown-busy-rail-proof",LoadBusy,rail_always_proof_clamp,STATUS_DEVICE_DATA_ERROR,1,0},
        {"shutdown-busy-mc-timeout",LoadBusy,mc_timeout,STATUS_IO_TIMEOUT,0,0},
    };
    for(unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);++i) {
        scenario_name=cases[i].name;
        arrange(cases[i].load,FALSE);cases[i].inject();
        printf("OBS %-27s",cases[i].name);
        const NTSTATUS status=set_power(PowerDeviceD3,PowerActionShutdown);
        CHECK(status==cases[i].status && a.ShutdownFinal && a.Engine.ShutdownFinal);
        CHECK(hw.releases==cases[i].releases && model.handoffs==cases[i].handoffs &&
            model.handoffs_isolated==cases[i].handoffs);
        if(status==STATUS_SUCCESS) {
            CHECK(model_isolated() && a.Hardware.Isolated && work_retired() && !hw.channel_live);
            CHECK(a.Hardware.Power.owned==(cases[i].handoffs!=0) && hw.rail_claimed==(cases[i].handoffs!=0));
            CHECK(a.Platform.PreservedGpuIsolated==(cases[i].handoffs!=0));
        } else CHECK(!a.Hardware.Isolated && work_retained());
        /* One-way: neither D0 nor a restart leaves terminal shutdown. */
        CHECK(set_power(PowerDeviceD0,PowerActionNone)==STATUS_INVALID_DEVICE_STATE);
        CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_INVALID_DEVICE_STATE && hw.claims==1);
        finish_power("");
    }
}
/* Suspend keeps reporting what it could not return: a D3 that left the rail
 * claimed must not look like a completed transition. The wake goes through
 * the same resolution as a TDR restart. */
static void test_suspend(void)
{
    scenario_name="suspend-rail";
    arrange(LoadIdle,TRUE);rail_once();
    printf("OBS %-27s",scenario_name);
    CHECK(set_power(PowerDeviceD3,PowerActionSleep)==STATUS_DEVICE_DATA_ERROR);
    CHECK(!a.Hardware.Isolated && a.Hardware.Power.owned && hw.rail_claimed && a.State==TgGpuAdapterSuspended);
    CHECK(set_power(PowerDeviceD0,PowerActionNone)==STATUS_INVALID_DEVICE_STATE &&
        a.Engine.DiagRestartSite==RestartGuard && hw.releases==1 && hw.claims==1);
    finish_power("");

    scenario_name="suspend-clock";
    arrange(LoadIdle,TRUE);clock_image();
    printf("OBS %-27s",scenario_name);
    CHECK(set_power(PowerDeviceD3,PowerActionSleep)==STATUS_DEVICE_DATA_ERROR);
    CHECK(model_isolated() && a.Hardware.Isolated && !a.Hardware.Power.owned && !hw.rail_claimed &&
        a.Hardware.Status.restore_result==((UINT32)TG_GPU_CLOCK_READBACK_ERROR<<16) &&
        a.State==TgGpuAdapterSuspended && context.Root.Valid);
    unstick();
    CHECK(set_power(PowerDeviceD0,PowerActionNone)==STATUS_SUCCESS && a.State==TgGpuAdapterReady &&
        a.Hardware.Ready && !a.Hardware.Status.restore_result && hw.rail_claimed && model_reachable() &&
        a.Hardware.Clock.measured_khz==TG_GPU_RENDER_KHZ && hw.claims==2);
    finish_power("");

    scenario_name="suspend";
    arrange(LoadIdle,TRUE);
    printf("OBS %-27s",scenario_name);
    CHECK(set_power(PowerDeviceD3,PowerActionSleep)==STATUS_SUCCESS && a.Hardware.Isolated && model_isolated());
    CHECK(set_power(PowerDeviceD0,PowerActionNone)==STATUS_SUCCESS && a.Hardware.Ready && hw.claims==2);
    finish_power("");
}

/* What may follow a reset that left a return for restart, other than that
 * restart: terminal shutdown and a device stop. Neither drops the record. */
static void test_after_deferral(void)
{
    struct tg_gpu_power_io io;TG_GPU_FIRMWARE firmware={0};

    /* The rail is handed to its owner as isolated, exactly as when the
     * release fails during the shutdown itself. */
    scenario_name="deferred-rail-shutdown";
    arrange(LoadIdle,FALSE);rail_always();
    printf("OBS %-27s",scenario_name);
    reset_once(STATUS_SUCCESS,SiteRail);
    CHECK(set_power(PowerDeviceD3,PowerActionShutdown)==STATUS_SUCCESS && a.ShutdownFinal);
    CHECK(model_isolated() && a.Hardware.Isolated && a.Hardware.Power.owned && hw.rail_claimed &&
        hw.releases==1 && model.handoffs==1 && model.handoffs_isolated==1 && a.Platform.PreservedGpuIsolated);
    CHECK(set_power(PowerDeviceD0,PowerActionNone)==STATUS_INVALID_DEVICE_STATE);
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_INVALID_DEVICE_STATE && hw.claims==1);
    finish_power("");

    /* An unrestored clock image is still reported by the shutdown, as it is
     * when the clock stop fails during the shutdown itself. */
    scenario_name="deferred-clock-shutdown";
    arrange(LoadBusy,FALSE);clock_image();
    printf("OBS %-27s",scenario_name);
    reset_once(STATUS_SUCCESS,SiteClock);
    CHECK(set_power(PowerDeviceD3,PowerActionShutdown)==STATUS_DEVICE_DATA_ERROR && a.ShutdownFinal);
    CHECK(model_isolated() && a.Hardware.Isolated && !a.Hardware.Power.owned && !hw.rail_claimed &&
        a.Hardware.Status.restore_result==((UINT32)TG_GPU_CLOCK_READBACK_ERROR<<16) &&
        hw.releases==1 && !model.handoffs);
    finish_power("");

    /* StopHardware frees the backing of the isolated GPU and reports the
     * rail it still holds; no cold start is accepted over that claim. */
    scenario_name="deferred-rail-stop";
    arrange(LoadBusy,FALSE);rail_always();
    printf("OBS %-27s",scenario_name);
    reset_once(STATUS_SUCCESS,SiteRail);
    {
        const unsigned frees=model.frees,claims=hw.claims,releases=hw.releases;
        const unsigned soc_writes=hw.soc_writes,pmic_writes=hw.pmic_writes,gpu_accesses=hw.gpu_accesses;
        const NTSTATUS status=TgGpuStopHardware(&a.Hardware);
        printf(" stop=%08x",(unsigned)status);
        CHECK(status==STATUS_DEVICE_DATA_ERROR && !a.Hardware.Engine && !a.Engine.HardwareOwner &&
            !a.Hardware.Boot.Handle && !a.Hardware.Work.Handle && model.frees==frees+2);
        CHECK(model_isolated() && a.Hardware.Isolated && a.Hardware.Power.owned &&
            RELEASE_PENDING(a.Hardware.Power) && hw.rail_claimed && hw.releases==releases);
        io=TgGpuPlatformIo(&a.Platform);
        CHECK(TgGpuStartHardware(&a.Hardware,&a.Engine,&io,0x33,&firmware.payload)==STATUS_INVALID_PARAMETER);
        CHECK(!a.Hardware.Engine && a.Hardware.Power.owned && hw.rail_claimed && model_isolated() &&
            hw.claims==claims && hw.releases==releases && model.frees==frees+2 &&
            hw.soc_writes==soc_writes && hw.pmic_writes==pmic_writes && hw.gpu_accesses==gpu_accesses);
    }
    finish_power("");
}

#ifndef TG_RESET_OBSERVE_ONLY
/* TgGpuResolveIsolatedHardware on states the flows above do not produce. */
static void test_resolve_guards(void)
{
    TG_GPU_HARDWARE *h=&a.Hardware;
    scenario_name="resolve-guards";
    CHECK(TgGpuResolveIsolatedHardware(NULL)==STATUS_INVALID_PARAMETER);
    /* Not isolated: not this function's decision; the restart guard refuses. */
    arrange(LoadIdle,FALSE);
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_SUCCESS && !hw.releases && h->Power.owned && h->Power.ready);
    /* Isolated with nothing outstanding. */
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && hw.releases==1);
    hw.gpu_accesses=hw.soc_writes=hw.pmic_writes=0;
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_SUCCESS && hw.releases==1);
    /* Ownership that power_down did not leave behind is never released here. */
    h->Power.owned=true;h->Power.ready=false;h->Power.release_pending=false;
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_INVALID_DEVICE_STATE && hw.releases==1);
    h->Power.ready=true;h->Power.release_pending=true;
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_INVALID_DEVICE_STATE && hw.releases==1);
    h->Power.owned=h->Power.ready=h->Power.release_pending=false;
    /* A power result other than the rail release has no resolution. */
    h->Status.restore_result=TG_GPU_POWER_RESET_ERROR;
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_DEVICE_DATA_ERROR &&
        h->Status.restore_result==TG_GPU_POWER_RESET_ERROR);
    h->Status.restore_result=((UINT32)TG_GPU_CLOCK_READBACK_ERROR<<16)|TG_GPU_POWER_MC_TIMEOUT;
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_DEVICE_DATA_ERROR && h->Status.restore_result);
    /* No other clock error can be silently discarded as a failed restore. */
    h->Status.restore_result=(UINT32)TG_GPU_CLOCK_BAD_STATE<<16;
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_DEVICE_DATA_ERROR &&
        h->Status.restore_result==((UINT32)TG_GPU_CLOCK_BAD_STATE<<16));
    /* A clock image is dropped only for a GPU this hardware record reset. */
    h->Status.restore_result=(UINT32)TG_GPU_CLOCK_READBACK_ERROR<<16;h->GpuOwned=FALSE;
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_DEVICE_DATA_ERROR && h->Status.restore_result);
    h->GpuOwned=TRUE;
    for(unsigned i=0;i<4;++i) {
        const uint32_t clamp=hw.clamp,reset=hw.reset;
        if(i==0)hw.clamp&=~1u;else if(i==1)hw.reset&=~MODEL_GPU_GATE;
        else if(i==2){hw.glitch_clamp=true;hw.glitch_after_releases=0;}
        else {hw.glitch_reset=true;hw.glitch_after_releases=0;}
        CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_DEVICE_DATA_ERROR && h->Status.restore_result);
        hw.clamp=clamp;hw.reset=reset;
    }
    CHECK(TgGpuResolveIsolatedHardware(h)==STATUS_SUCCESS && !h->Status.restore_result);
    CHECK(hw.releases==1 && !hw.soc_writes && !hw.pmic_writes && !hw.gpu_accesses && !unsafe_total());

    /* A repeated reset cannot reuse a stale clock-only proof. */
    scenario_name="clock-proof-lost";
    arrange(LoadIdle,FALSE);
    clock_image();
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS &&
        a.Engine.DiagResetSite==SiteClock && model_isolated());
    lose_clamp();
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_DEVICE_DATA_ERROR &&
        a.Engine.DiagResetSite==SiteIsolate && h->Status.restore_result && !unsafe_total());
}
#endif

int main(void)
{
    const unsigned count=sizeof(scenarios)/sizeof(scenarios[0]);
    for(unsigned i=0;i<count;++i)run_scenario(&scenarios[i]);
    test_terminal_shutdown();
    test_suspend();
    test_after_deferral();
#ifndef TG_RESET_OBSERVE_ONLY
    test_resolve_guards();
#endif
    release_scenario();
    if(OBSERVE_ONLY) {
        puts("OBSERVED: outcomes reported without expectations");
        return 0;
    }
    if(failures) {
        fprintf(stderr,"FAIL: %u reset isolation checks\n",failures);
        return 1;
    }
    printf("PASS: %u reset/restart flows, terminal shutdown, suspend and stop: success only on observed"
        " isolation, work and backing retired only after it, restart only after the rail and clock"
        " record were resolved (host model)\n",count);
    return 0;
}
