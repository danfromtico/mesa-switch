/* SPDX-License-Identifier: MIT
 * Host substitutes for the production adapter reset, isolation and restart
 * flow. test_reset_isolation.py slices the actual functions out of
 * adapter_reset.c, reset_backend.c, hardware.c, work_queue.c, submit_worker.c
 * and context.c together with the actual record layouts, and links the
 * unmodified platform/t214_power.c and platform/t214_clock.c.
 *
 * Substituted here: the NT dispatcher and spin locks, Dxgkrnl contiguous
 * memory, the fault ISR, the worker thread, firmware loading, the dock, NVDEC,
 * the bridge to the rail owner, and one register model for PMC/CAR/MC, the
 * PMIC and the GPU clock registers. The model counts what the driver did to
 * it; it never asserts, so a tree without the fix can be observed as well.
 *
 * This is not a Windows kernel, Dxgkrnl, scheduler, timing, SPB, firmware or
 * device test, and the register model is not evidence of hardware behavior. */
#ifndef TG_RESET_ISOLATION_MODEL_H
#define TG_RESET_ISOLATION_MODEL_H
#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "platform/t214_power.h"
#include "platform/t214_clock.h"
#include "platform/t214_ptimer.h"
#include "platform/t214_resources.h"
#include "core/execute.h"
#include "core/submission.h"

typedef void VOID,*PVOID,*HANDLE;
typedef uint8_t UCHAR,UINT8;typedef int BOOLEAN,KIRQL;
typedef int32_t LONG,NTSTATUS;typedef uint32_t ULONG,UINT,UINT32;
typedef int64_t LONGLONG;typedef uint64_t ULONGLONG,UINT64;typedef uintptr_t ULONG_PTR;
typedef size_t SIZE_T;
typedef int KSPIN_LOCK;
typedef struct {ULONG LowPart;LONG HighPart;} LUID;
typedef struct {LONGLONG QuadPart;} LARGE_INTEGER,*PLARGE_INTEGER,PHYSICAL_ADDRESS;
typedef struct _LIST_ENTRY {struct _LIST_ENTRY *Flink,*Blink;} LIST_ENTRY;
typedef struct {unsigned depth,acquisitions;} KMUTEX,*PKMUTEX;
typedef struct {int signaled;} KEVENT,*PKEVENT;
typedef struct {int drained;} EX_RUNDOWN_REF;
typedef enum {PowerDeviceUnspecified,PowerDeviceD0,PowerDeviceD1,PowerDeviceD2,PowerDeviceD3} DEVICE_POWER_STATE;
typedef enum {PowerActionNone,PowerActionReserved,PowerActionSleep,PowerActionHibernate,
    PowerActionShutdown,PowerActionShutdownReset,PowerActionShutdownOff} POWER_ACTION;
#define TRUE 1
#define FALSE 0
#define APIENTRY
#define PAGED_CODE() ((void)0)
#define C_ASSERT(x) _Static_assert(x,#x)
#define CONTAINING_RECORD(a,t,f) ((t *)((char *)(a)-offsetof(t,f)))
#define UNREFERENCED_PARAMETER(x) ((void)(x))
#define Executive 0
#define KernelMode 0
#define WaitAny 0
#define IO_NO_INCREMENT 0
#define MAXULONG 0xffffffffu
#define DISPLAY_ADAPTER_HW_ID 0xffffffffu
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_WAIT_0 ((NTSTATUS)0)
#define STATUS_ABANDONED_WAIT_0 ((NTSTATUS)0x80)
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011u)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001u)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000du)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xc000009cu)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3u)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5u)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bbu)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120u)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184u)
#define NT_SUCCESS(x) ((NTSTATUS)(x)>=0)
#define TG_GPU_QUEUE_TAG 0x51674754u
#define TG_GPU_PMC_INTR_0 0x000100u /* windows/fault_isr.h */

/* ---- Register, PMIC and rail-owner model ---------------------------------
 * GPU registers answer only while the GPU is unclamped and out of reset, and
 * asserting its reset returns them to their cold values. Whether a real
 * GM20B does the latter while its rail is retained is not known here;
 * pll_survives_reset selects the other answer. */
#define MODEL_GPU_BASE 0x57000000u
#define MODEL_GPU_SIZE 0x00140000u
#define MODEL_GPU_GATE 0x01000000u
static struct {
    uint32_t hidrev,clocks,reset,out5,clamp,flush;
    uint8_t pmic_enable,pmic_voltage;
    uint32_t gpu[MODEL_GPU_SIZE/4];
    bool channel_live;           /* a channel may still be fetching */
    bool rail_claimed;           /* the rail owner holds a GPU claim */
    /* failure injection */
    bool fail_mc;                /* MC never reports the GPU client flushed */
    bool clamp_stuck,reset_stuck;/* the isolation write has no effect */
    uint32_t stuck_gpu_reg;      /* this GPU register ignores writes */
    bool pll_survives_reset;
    unsigned fail_releases;      /* rail releases that still fail; UINT_MAX: all */
    bool glitch_clamp,glitch_reset; /* one read returns UINT32_MAX ... */
    unsigned glitch_after_releases; /* ... once this many releases were tried */
    /* what the driver did */
    unsigned gpu_accesses,gpu_unreachable; /* GPU MMIO; while clamped or in reset */
    unsigned soc_writes,pmic_writes;
    unsigned claims,releases,release_failures;
    unsigned claim_over_claim;   /* a new claim while the old one was not returned */
    unsigned release_unisolated; /* rail release before clamp + reset */
    unsigned release_unclaimed;  /* confirmed release of a rail not claimed */
    unsigned unclamp_unclaimed;  /* GPU unclamped without a rail claim */
    unsigned free_unisolated;    /* GPU-visible memory freed before clamp + reset */
    unsigned io_under_lock;      /* register or PMIC I/O under a spin lock */
    unsigned unexpected_io;
} hw;
static unsigned model_spin_depth;
static inline bool model_isolated(void){return (hw.clamp&1u) && (hw.reset&MODEL_GPU_GATE);}
static inline bool model_reachable(void){return !(hw.clamp&1u) && !(hw.reset&MODEL_GPU_GATE);}
static inline void model_gpu_cold(void)
{
    const uint32_t cfg=hw.gpu[0x137000/4],vco=hw.gpu[0x137100/4];
    memset(hw.gpu,0,sizeof(hw.gpu));
    hw.gpu[0]=0x12e000b1;          /* GM20B-B identity */
    hw.gpu[0x137000/4]=2;          /* GPCPLL in IDDQ, disabled */
    hw.gpu[0x020798/4]=0x105;hw.gpu[0x020160/4]=0x00220000;
    if(hw.pll_survives_reset){hw.gpu[0x137000/4]=cfg;hw.gpu[0x137100/4]=vco;}
    hw.channel_live=false;
}
static inline void model_cold_boot(void)
{
    memset(&hw,0,sizeof(hw));
    hw.hidrev=0x00012127;hw.clocks=0x40;hw.reset=MODEL_GPU_GATE;hw.out5=0x00fc1234;
    hw.clamp=0x81;hw.flush=0x80;hw.pmic_enable=0x50;hw.pmic_voltage=70;
    model_gpu_cold();
}
static inline bool model_glitch(bool *armed)
{
    if(!*armed || hw.releases<hw.glitch_after_releases)return false;
    *armed=false;return true;
}
static uint32_t model_read32(void *context,uint32_t address)
{
    (void)context;
    if(model_spin_depth)++hw.io_under_lock;
    if(address>=MODEL_GPU_BASE && address<MODEL_GPU_BASE+MODEL_GPU_SIZE) {
        ++hw.gpu_accesses;
        if(!model_reachable()){++hw.gpu_unreachable;return UINT32_MAX;}
        return hw.gpu[(address-MODEL_GPU_BASE)/4];
    }
    switch(address) {
    case 0x70000804u:return hw.hidrev;
    case 0x600060a0u:return 0x48000000u; /* PLLP enabled, locked, not bypassed */
    case 0x60006280u:return hw.clocks;
    case 0x6000628cu:return model_glitch(&hw.glitch_reset)?UINT32_MAX:hw.reset;
    case 0x6000667cu:return hw.out5;
    case 0x7000e6d4u:return model_glitch(&hw.glitch_clamp)?UINT32_MAX:hw.clamp;
    case 0x70019970u:return hw.flush;
    case 0x70019974u:return hw.fail_mc?0:hw.flush;
    case 0x7000f930u:return 1400u;       /* GPU speedo fuse */
    case 0x7000fb04u:return 0;           /* no fused ADC calibration */
    default:++hw.unexpected_io;return UINT32_MAX;
    }
}
static void model_write32(void *context,uint32_t address,uint32_t value)
{
    (void)context;
    if(model_spin_depth)++hw.io_under_lock;
    if(address>=MODEL_GPU_BASE && address<MODEL_GPU_BASE+MODEL_GPU_SIZE) {
        const uint32_t reg=address-MODEL_GPU_BASE;
        ++hw.gpu_accesses;
        if(!model_reachable()){++hw.gpu_unreachable;return;}
        if(hw.stuck_gpu_reg && reg==hw.stuck_gpu_reg)return;
        hw.gpu[reg/4]=value;
        if(reg==0x137000u && (value&1u)) { /* PLL enabled: calibration completes */
            hw.gpu[0x137014/4]|=1u<<31;hw.gpu[0x137018/4]|=20u<<24;
        }
        if(reg==0x134124u && value==0x00110320u) { /* GPCCLK frequency counter */
            const uint32_t coeff=hw.gpu[0x137004/4];
            const uint32_t m=coeff&0xffu,n=(coeff>>8)&0xffu,p=(coeff>>16)&0x3fu;
            hw.gpu[0x134128/4]=(m && p)?38400u*n/m/p/2u/48u:0;
        }
        return;
    }
    ++hw.soc_writes;
    switch(address) {
    case 0x60006284u:hw.clocks|=value;break;
    case 0x60006288u:hw.clocks&=~value;break;
    case 0x60006290u:
        if(hw.reset_stuck)break;
        hw.reset|=value;if(value&MODEL_GPU_GATE)model_gpu_cold();
        break;
    case 0x60006294u:hw.reset&=~value;break;
    case 0x6000667cu:hw.out5=value;break;
    case 0x7000e6d4u:
        if((value&1u) && hw.clamp_stuck)break;
        if(!(value&1u) && (hw.clamp&1u) && !hw.rail_claimed)++hw.unclamp_unclaimed;
        hw.clamp=value;break;
    case 0x70019970u:hw.flush=value;break;
    default:++hw.unexpected_io;
    }
}
static bool model_read_pmic(void *context,uint8_t address,uint8_t reg,uint8_t *value)
{
    (void)context;
    if(model_spin_depth)++hw.io_under_lock;
    if(address!=0x33u || (reg!=0x06u && reg!=0x23u)){++hw.unexpected_io;return false;}
    *value=reg==0x06u?hw.pmic_enable:hw.pmic_voltage;return true;
}
static bool model_write_pmic(void *context,uint8_t address,uint8_t reg,uint8_t value)
{
    (void)context;
    if(model_spin_depth)++hw.io_under_lock;
    if(address!=0x33u || (reg!=0x06u && reg!=0x23u)){++hw.unexpected_io;return false;}
    ++hw.pmic_writes;
    if(reg==0x06u)hw.pmic_enable=value;else hw.pmic_voltage=value;
    return true;
}
static void model_delay(void *context,uint32_t us){(void)context;(void)us;}
/* The rail owner's RELEASE_RAIL: confirmed, or failed with the claim intact. */
static bool model_release_pmic(void *context,uint8_t address,uint8_t enable,uint8_t voltage)
{
    (void)context;
    if(model_spin_depth)++hw.io_under_lock;
    if(address!=0x33u)++hw.unexpected_io;
    ++hw.releases;
    if(!model_isolated())++hw.release_unisolated;
    if(hw.fail_releases) {
        if(hw.fail_releases!=UINT_MAX)--hw.fail_releases;
        ++hw.release_failures;return false;
    }
    if(!hw.rail_claimed)++hw.release_unclaimed;
    hw.rail_claimed=false;hw.pmic_enable=enable;hw.pmic_voltage=voltage;
    return true;
}
static inline struct tg_gpu_power_io model_io(void)
{
    return (struct tg_gpu_power_io){&hw,model_read32,model_write32,model_read_pmic,
        model_write_pmic,model_delay,model_release_pmic};
}

/* ---- NT substitutes ------------------------------------------------------ */
static inline VOID KeAcquireSpinLock(KSPIN_LOCK *l,KIRQL *irql){assert(!*l);*l=1;++model_spin_depth;*irql=0;}
static inline VOID KeReleaseSpinLock(KSPIN_LOCK *l,KIRQL irql){assert(*l && !irql && model_spin_depth);*l=0;--model_spin_depth;}
static inline LONG InterlockedExchange(volatile LONG *p,LONG v){LONG old=*p;*p=v;return old;}
static inline LONG InterlockedCompareExchange(volatile LONG *p,LONG v,LONG compare)
{LONG old=*p;if(old==compare)*p=v;return old;}
static inline BOOLEAN IsListEmpty(const LIST_ENTRY *h){return h->Flink==h;}
static inline VOID InitializeListHead(LIST_ENTRY *h){h->Flink=h->Blink=h;}
static inline VOID InsertTailList(LIST_ENTRY *h,LIST_ENTRY *e)
{e->Flink=h;e->Blink=h->Blink;h->Blink->Flink=e;h->Blink=e;}
static inline BOOLEAN RemoveEntryList(LIST_ENTRY *e)
{e->Blink->Flink=e->Flink;e->Flink->Blink=e->Blink;return e->Flink==e->Blink;}
static inline VOID RtlZeroMemory(PVOID p,SIZE_T n){memset(p,0,n);}
static inline VOID KeMemoryBarrier(VOID){}
static inline NTSTATUS KeWaitForSingleObject(PVOID object,int reason,int mode,BOOLEAN alertable,PLARGE_INTEGER timeout)
{
    KMUTEX *m=object;
    assert(!reason && !mode && !alertable && timeout && !model_spin_depth && !m->depth);
    ++m->acquisitions;++m->depth;return STATUS_SUCCESS;
}
static inline NTSTATUS KeWaitForMultipleObjects(ULONG n,PVOID *objects,int type,int reason,int mode,
    BOOLEAN alertable,PLARGE_INTEGER timeout,PVOID blocks)
{(void)n;(void)objects;(void)type;(void)reason;(void)mode;(void)alertable;(void)timeout;(void)blocks;abort();}
static inline LONG KeReleaseMutex(PKMUTEX m,BOOLEAN wait){assert(!wait && m->depth);--m->depth;return 0;}
static inline LONG KeSetEvent(PKEVENT e,LONG increment,BOOLEAN wait){assert(!increment && !wait);e->signaled=1;return 0;}
static inline VOID ExWaitForRundownProtectionRelease(EX_RUNDOWN_REF *r){assert(!model_spin_depth);r->drained=1;}
static inline VOID ExReInitializeRundownProtection(EX_RUNDOWN_REF *r){r->drained=0;}

/* ---- Records ------------------------------------------------------------- */
typedef struct {int unused;} DXGKRNL_INTERFACE;
typedef struct {HANDLE Handle;PVOID CpuAddress;PHYSICAL_ADDRESS SystemPhysicalAddress;SIZE_T Bytes;} TG_GPU_PRIVATE_MEMORY;
typedef struct {volatile LONG Configured;} TG_GPU_DVFS;
typedef struct {BOOLEAN Valid;} TG_GPU_ROOT_TABLE;
typedef struct {BOOLEAN latched,armed;LONG epoch;} TG_GPU_FAULT_ISR;
typedef struct {
    ULONG Epoch,FifoIntr,MmuFaultMask,Pbdma0,Pbdma1;
    ULONG FaultId,FaultInst,FaultAddrLo,FaultAddrHi,FaultInfo;
    LUID AdapterLuid;
} TG_GPU_FAULT_ISR_EVENT;
typedef struct {ULONG Id,Inst,AddrLo,AddrHi,Info;} TG_GPU_MMU_FAULT_ENTRY;
typedef struct _TG_GPU_COMMAND_SNAPSHOT TG_GPU_COMMAND_SNAPSHOT;
typedef struct _TG_GPU_CONTEXT_ENGINE TG_GPU_CONTEXT_ENGINE;
typedef struct _TG_GPU_CONTEXT TG_GPU_CONTEXT;
typedef struct _TG_GPU_CONTEXT_WORK TG_GPU_CONTEXT_WORK;
typedef struct _TG_GPU_PROCESS {BOOLEAN Closing;struct {unsigned SystemProcess:1;} Flags;} TG_GPU_PROCESS;
typedef struct _TG_GPU_DEVICE {TG_GPU_CONTEXT_ENGINE *Engine;TG_GPU_PROCESS *Process;BOOLEAN Closing;} TG_GPU_DEVICE;
struct _TG_GPU_CONTEXT {
    LIST_ENTRY Link;TG_GPU_DEVICE *Device;TG_GPU_ROOT_TABLE Root;
    struct {unsigned SystemContext:1,VirtualAddressing:1,GdiContext:1;} Flags;
    NTSTATUS RootStatus;UINT References,GraphicsGeneration;BOOLEAN Closing;
};
/* The fields of the engine that the sliced functions use. */
struct _TG_GPU_CONTEXT_ENGINE {
    KSPIN_LOCK Lock;LIST_ENTRY Contexts;BOOLEAN Stopping;DXGKRNL_INTERFACE Dxgk;
    TG_GPU_CONTEXT_WORK *Active,*Notification;PVOID QueueOwner,HardwareOwner;
    TG_GPU_PRIVATE_MEMORY Commands;
    struct {TG_GPU_PRIVATE_MEMORY Memory;SIZE_T ImageBytes;} Graphics;
    UINT GraphicsGeneration;UINT32 UserdBar1Offset;BOOLEAN UserdBar1Ready;
    struct tg_gpu_channel Channel;
    volatile UINT LastCompletedFence;UINT LastSubmittedFence,EngineQueryFence;
    BOOLEAN SubmittedFenceValid;UINT Creating;LUID AdapterLuid;ULONG GpuChipset;
    BOOLEAN AdapterIdentityReady,PagingOnly;NTSTATUS RecoveryStatus;
    BOOLEAN RecoveryPending,RecoverySending,RecoveryNotified,Resetting,ShutdownFinal;
    ULONG RecoveryActiveToken;
    volatile LONG DiagRestartSite,DiagRestartStatus,DiagRestartCleanup;
    volatile LONG DiagRestartPmcIntr,DiagRestartPmcSampled;
    volatile LONG DiagResetSite,DiagResetStatus;
    TG_GPU_FAULT_ISR FaultIsr;
};
/* Actual layouts: context work, queue entry and queue, hardware, worker. */
#include TG_WORK_RECORD_FRAGMENT
#include TG_QUEUE_RECORD_FRAGMENT
#include TG_HARDWARE_RECORD_FRAGMENT
#include TG_WORKER_RECORD_FRAGMENT
typedef struct {struct tg_gpu_gr_payload payload;} TG_GPU_FIRMWARE;
enum {TgGpuRegisters,TgGpuModelResources};
typedef struct {struct {struct {ULONG Length;} Memory;} u;} CM_PARTIAL_RESOURCE_DESCRIPTOR;
typedef struct {
    PVOID Mapping[TgGpuModelResources],LicMapping;
    CM_PARTIAL_RESOURCE_DESCRIPTOR Memory[TgGpuModelResources],Lic;
    BOOLEAN DockAvailable;
} TG_GPU_RESOURCES;
typedef struct _TG_GPU_PLATFORM {
    const TG_GPU_RESOURCES *Resources;NTSTATUS IoStatus;BOOLEAN PreservedGpuIsolated;
} TG_GPU_PLATFORM;
enum {TgGpuAdapterStopped,TgGpuAdapterReady,TgGpuAdapterResetting,TgGpuAdapterSuspended};
typedef struct _TG_GPU_ADAPTER {
    BOOLEAN ShutdownFinal,EngineReady,QueueReady;int State;
    TG_GPU_CONTEXT_ENGINE Engine;TG_GPU_WORK_QUEUE Queue;TG_GPU_HARDWARE Hardware;
    TG_GPU_WORKER Worker;TG_GPU_PLATFORM Platform;TG_GPU_RESOURCES Resources;
    struct {BOOLEAN ChildReported;} Panel;struct {HANDLE Thread;} Dock;
} TG_GPU_ADAPTER;

/* ---- Scripted callees outside the sliced functions ------------------------ */
static struct {
    NTSTATUS start_worker,preflight,firmware,arm;
    BOOLEAN trace;
    unsigned handoffs,handoffs_isolated,abandons,attaches,recoveries;
    unsigned allocations,frees,live_memory,entry_frees;
} model;
static inline NTSTATUS TgGpuAllocatePrivateMemory(const DXGKRNL_INTERFACE *d,SIZE_T bytes,
    UINT64 lowest,UINT64 highest,TG_GPU_PRIVATE_MEMORY *m)
{
    (void)d;(void)lowest;(void)highest;
    assert(m && !m->Handle && bytes && !model_spin_depth);
    m->CpuAddress=calloc(1,bytes);assert(m->CpuAddress);
    m->Handle=m->CpuAddress;m->Bytes=bytes;
    m->SystemPhysicalAddress.QuadPart=0x80000000LL+(LONGLONG)model.allocations*0x400000LL;
    ++model.allocations;++model.live_memory;return STATUS_SUCCESS;
}
/* The GPU may still be reading this memory unless it is clamped and in reset. */
static inline NTSTATUS TgGpuFreePrivateMemory(const DXGKRNL_INTERFACE *d,TG_GPU_PRIVATE_MEMORY *m)
{
    assert(d && m && !model_spin_depth);
    if(!m->Handle)return STATUS_SUCCESS;
    if(!model_isolated())++hw.free_unisolated;
    free(m->CpuAddress);memset(m,0,sizeof(*m));
    ++model.frees;--model.live_memory;return STATUS_SUCCESS;
}
static inline NTSTATUS TgGpuInitializeGraphicsTemplate(TG_GPU_CONTEXT_ENGINE *e,
    const struct tg_gpu_gr_work *work,const struct tg_gpu_gr_context_status *golden)
{
    (void)work;(void)golden;
    if(e->Graphics.Memory.Handle)return STATUS_INVALID_DEVICE_STATE;
    e->Graphics.ImageBytes=0x1000;if(!e->GraphicsGeneration)e->GraphicsGeneration=1;
    return TgGpuAllocatePrivateMemory(&e->Dxgk,0x1000,0,0,&e->Graphics.Memory);
}
static inline VOID TgGpuFreeCommandSnapshot(TG_GPU_COMMAND_SNAPSHOT *s){assert(!s);}
static inline VOID ExFreePoolWithTag(PVOID p,ULONG tag){assert(tag==TG_GPU_QUEUE_TAG);free(p);}
/* work_queue.c's own helper for an admitted, owned entry. */
static inline VOID free_entry(TG_GPU_WORK_QUEUE *q,TG_GPU_QUEUE_ENTRY *entry)
{(void)q;TgGpuFreeCommandSnapshot(entry->Snapshot);++model.entry_frees;free(entry);}
static inline NTSTATUS TgGpuRetireContextWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w,
    const struct tg_gpu_power_io *io,const struct tg_gpu_power *power)
{(void)e;(void)w;(void)io;(void)power;abort();} /* an expected, unattempted work is not arranged */
static inline NTSTATUS TgGpuInitializeWorkQueue(TG_GPU_WORK_QUEUE *q,TG_GPU_CONTEXT_ENGINE *e)
{
    if(!q || !e || !e->Commands.Handle || e->QueueOwner)return STATUS_INVALID_PARAMETER;
    memset(q,0,sizeof(*q));InitializeListHead(&q->Pending);InitializeListHead(&q->FreePreempt);
    q->Engine=e;q->Paused=TRUE;e->QueueOwner=q;return STATUS_SUCCESS;
}
static inline NTSTATUS TgGpuStartWorker(TG_GPU_WORKER *w,TG_GPU_WORK_QUEUE *q,TG_GPU_HARDWARE *h)
{
    if(!NT_SUCCESS(model.start_worker))return model.start_worker;
    w->Queue=q;w->Hardware=h;w->Thread=(HANDLE)w;return STATUS_SUCCESS;
}
static inline NTSTATUS TgGpuStopWorker(TG_GPU_WORKER *w){w->Thread=NULL;return STATUS_SUCCESS;}
static inline VOID TgGpuStopFaultWork(TG_GPU_CONTEXT_ENGINE *e){(void)e;}
static inline BOOLEAN TgGpuIsFaultLatched(const TG_GPU_FAULT_ISR *f){return f->latched;}
static inline LONG TgGpuCurrentFaultEpoch(const TG_GPU_FAULT_ISR *f){return f->epoch;}
static inline BOOLEAN TgGpuFaultEpochHealthy(const TG_GPU_FAULT_ISR *f,LONG epoch){return !f->latched && f->epoch==epoch;}
static inline NTSTATUS TgGpuArmFaultIsr(TG_GPU_FAULT_ISR *f,const DXGKRNL_INTERFACE *d,PVOID gpu,PVOID lic)
{
    assert(f && d && gpu && lic && model_reachable());
    if(NT_SUCCESS(model.arm)){f->armed=TRUE;++f->epoch;}
    return model.arm;
}
static inline NTSTATUS TgGpuDisarmFaultIsrEx(TG_GPU_FAULT_ISR *f,const DXGKRNL_INTERFACE *d,
    BOOLEAN powered,BOOLEAN *was_armed,BOOLEAN *had_fault)
{
    assert(f && d);
    /* The live disarm path writes GPU interrupt masks. */
    if(powered && !model_reachable())++hw.gpu_unreachable;
    if(was_armed)*was_armed=f->armed;
    if(had_fault)*had_fault=f->latched;
    f->armed=FALSE;return STATUS_SUCCESS;
}
static inline NTSTATUS TgGpuDisarmFaultIsr(TG_GPU_FAULT_ISR *f,const DXGKRNL_INTERFACE *d,BOOLEAN powered)
{return TgGpuDisarmFaultIsrEx(f,d,powered,NULL,NULL);}
static inline BOOLEAN TgGpuCaptureFaultDetails(TG_GPU_FAULT_ISR *f,const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power,TG_GPU_FAULT_ISR_EVENT *details)
{(void)f;(void)io;(void)power;(void)details;return FALSE;}
static inline VOID TgGpuTraceFaultIsr(const TG_GPU_FAULT_ISR_EVENT *details){(void)details;abort();}
static inline ULONG TgGpuGetCapturedMmuEntryCount(TG_GPU_FAULT_ISR *f,LONG epoch){(void)f;(void)epoch;abort();}
static inline BOOLEAN TgGpuGetCapturedMmuEntry(TG_GPU_FAULT_ISR *f,LONG epoch,ULONG i,TG_GPU_MMU_FAULT_ENTRY *m)
{(void)f;(void)epoch;(void)i;(void)m;abort();}
static inline VOID TgGpuTraceResetWork(TG_GPU_WORK_QUEUE *q,const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power){(void)q;(void)io;(void)power;}
static inline NTSTATUS TgGpuDockStop(TG_GPU_ADAPTER *a){(void)a;return STATUS_SUCCESS;}
static inline NTSTATUS TgGpuDockStart(TG_GPU_ADAPTER *a){(void)a;return STATUS_SUCCESS;}
static inline NTSTATUS TgNvdecAdapterStop(TG_GPU_ADAPTER *a){(void)a;return STATUS_SUCCESS;}
static inline NTSTATUS TgNvdecAdapterShutdown(TG_GPU_ADAPTER *a){(void)a;return STATUS_SUCCESS;}
static inline NTSTATUS TgGpuRequestEngineRecovery(TG_GPU_CONTEXT_ENGINE *e,NTSTATUS status)
{(void)e;(void)status;++model.recoveries;return STATUS_SUCCESS;}
static inline VOID TgGpuDvfsAttach(TG_GPU_HARDWARE *h,TG_GPU_PLATFORM *p,TG_GPU_WORK_QUEUE *q)
{(void)p;(void)q;assert(h->Ready);++model.attaches;}
static inline NTSTATUS TgGpuFirmwareLoad(TG_GPU_FIRMWARE *f){(void)f;return model.firmware;}
static inline VOID TgGpuFirmwareFree(TG_GPU_FIRMWARE *f){(void)f;}
/* Preflight ends with CLAIM_RAIL for the new hardware epoch. */
static inline NTSTATUS TgGpuPlatformPreflight(TG_GPU_PLATFORM *p,UCHAR *address)
{
    (void)p;
    if(!NT_SUCCESS(model.preflight))return model.preflight;
    ++hw.claims;if(hw.rail_claimed)++hw.claim_over_claim;
    hw.rail_claimed=true;*address=0x33;return STATUS_SUCCESS;
}
static inline struct tg_gpu_power_io TgGpuPlatformIo(TG_GPU_PLATFORM *p){(void)p;return model_io();}
/* Returns a claim that no power state owns any more. */
static inline NTSTATUS TgGpuPlatformAbandonRail(TG_GPU_PLATFORM *p,UCHAR address)
{
    (void)p;(void)address;++model.abandons;
    if(hw.rail_claimed && !model_isolated())++hw.release_unisolated;
    hw.rail_claimed=false;return STATUS_SUCCESS;
}
static inline VOID TgGpuHandOffUnresolvedRail(TG_GPU_PLATFORM *p,BOOLEAN isolated)
{(void)p;++model.handoffs;if(isolated && model_isolated())++model.handoffs_isolated;}

/* Core entry points that only the Windows backend reaches. They touch one GPU
 * register so that a call on an unreachable GPU is counted. */
enum tg_gpu_frontend_result tg_gpu_frontend_start(const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power,struct tg_gpu_frontend_status *status)
{(void)power;(void)status;(void)io->read32(io->context,MODEL_GPU_BASE);return TG_GPU_FE_OK;}
enum tg_gpu_execute_result tg_gpu_boot_graphics(const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power,void *cpu,uint64_t device_address,
    const struct tg_gpu_gr_payload *firmware,const struct tg_gpu_gr_work *work,
    struct tg_gpu_execution *state,struct tg_gpu_status *status)
{
    (void)power;(void)cpu;(void)device_address;(void)firmware;(void)work;(void)status;
    (void)io->read32(io->context,MODEL_GPU_BASE);
    state->owned=state->boot_ready=true;state->stage=7;return TG_GPU_EXEC_OK;
}
enum tg_gpu_execute_result tg_gpu_boot_map_userd(const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power,void *cpu,uint64_t arena_physical,uint64_t userd_physical,
    const struct tg_gpu_execution *state,struct tg_gpu_status *status)
{
    (void)power;(void)cpu;(void)arena_physical;(void)userd_physical;(void)state;(void)status;
    (void)io->read32(io->context,MODEL_GPU_BASE);return TG_GPU_EXEC_OK;
}
void tg_gpu_execute_stop(const struct tg_gpu_power_io *io,struct tg_gpu_execution *state)
{
    if(!state->owned)return;
    state->boot_ready=false;
    io->write32(io->context,MODEL_GPU_BASE+0x2630u,1);
    if(model_reachable())hw.channel_live=false;
}
void tg_gpu_channel_disable(const struct tg_gpu_power_io *io,const struct tg_gpu_power *power)
{
    if(!io || !power || !power->owned || !power->ready)return;
    io->write32(io->context,MODEL_GPU_BASE+0x2630u,1);
    if(model_reachable())hw.channel_live=false;
}
#endif
