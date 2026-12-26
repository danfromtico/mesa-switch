/* SPDX-License-Identifier: MIT
 * Host substitutes for the production ResetFromTimeout control flow.
 * test_reset_attribution.py slices the actual adapter_reset.c,
 * reset_backend.c and nvdec_adapter.c fragments and includes them after this
 * file. Only the NT dispatcher, spin locks and the callees outside those
 * fragments are replaced: every substitute returns a scripted status and
 * appends to one ordered call log. This is not a Windows kernel, scheduler,
 * timing, GPU, firmware or device test. */
#ifndef TG_RESET_ATTRIBUTION_MODEL_H
#define TG_RESET_ATTRIBUTION_MODEL_H
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void VOID,*PVOID,*HANDLE;
typedef uint8_t UCHAR;typedef uint16_t USHORT;typedef int BOOLEAN,KIRQL;
typedef int32_t LONG,NTSTATUS;typedef uint32_t ULONG,UINT,UINT32;
typedef int64_t LONGLONG;typedef uint64_t ULONGLONG,UINT64;typedef uintptr_t ULONG_PTR;
typedef int KSPIN_LOCK;
typedef struct {ULONG LowPart;LONG HighPart;} LUID;
typedef struct {LONGLONG QuadPart;} LARGE_INTEGER,*PLARGE_INTEGER;
typedef struct _LIST_ENTRY {struct _LIST_ENTRY *Flink,*Blink;} LIST_ENTRY;
typedef struct {int acquire_log,release_log;unsigned depth,acquisitions,fail_at;} KMUTEX,*PKMUTEX;
typedef struct {int signaled;} KEVENT,*PKEVENT;
#define TRUE 1
#define FALSE 0
#define APIENTRY
#define PAGED_CODE() ((void)0)
#define C_ASSERT(x) _Static_assert(x,#x)
#define FIELD_OFFSET(t,m) offsetof(t,m)
#define CONTAINING_RECORD(a,t,f) ((t *)((char *)(a)-offsetof(t,f)))
#define Executive 0
#define KernelMode 0
#define WaitAny 0
#define IO_NO_INCREMENT 0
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
#define TG_GPU_POWER_PMIC_ERROR 3u
#define TG_GPU_CLOCK_READBACK_ERROR 4u

/* Ordered call log; one entry per substitute call or TDR event. */
enum model_call {
    CallDockStop=1,CallDisarm,CallVideoGate,CallVideoGateRelease,CallDispatchGate,
    CallDispatchGateRelease,CallDestroy,CallClockRelease,CallDereference,CallExecBegin,
    CallStopFaultWork,CallSignalStop,CallStopWorker,CallTraceResetWork,CallResetQueue,
    CallStopQueue,CallIsolate,CallExecEnd,CallTdrEntry,CallTdrReturn
};
static const char *const model_call_names[]={"?","DockStop","Disarm","VideoGate",
    "VideoGateRelease","DispatchGate","DispatchGateRelease","Destroy","ClockRelease",
    "Dereference","ExecBegin","StopFaultWork","SignalStop","StopWorker","TraceResetWork",
    "ResetQueue","StopQueue","Isolate","ExecEnd","TdrEntry","TdrReturn"};
static int model_log[64];static unsigned model_log_count;
static inline void model_call(int call)
{assert(model_log_count<sizeof(model_log)/sizeof(model_log[0]));model_log[model_log_count++]=call;}

static unsigned model_spin_depth;
static inline VOID KeAcquireSpinLock(KSPIN_LOCK *l,KIRQL *irql){assert(!*l);*l=1;++model_spin_depth;*irql=0;}
static inline VOID KeReleaseSpinLock(KSPIN_LOCK *l,KIRQL irql){assert(*l&&!irql&&model_spin_depth);*l=0;--model_spin_depth;}
static inline LONG InterlockedExchange(volatile LONG *p,LONG v){LONG old=*p;*p=v;return old;}
static inline BOOLEAN IsListEmpty(const LIST_ENTRY *h){return h->Flink==h;}
static inline VOID InitializeListHead(LIST_ENTRY *h){h->Flink=h->Blink=h;}

/* Bounded dispatcher wait: the production helper passes its one-second
 * budget; fail_at turns that acquisition ordinal into STATUS_TIMEOUT. */
static inline NTSTATUS KeWaitForSingleObject(PVOID object,int reason,int mode,BOOLEAN alertable,PLARGE_INTEGER timeout)
{
    KMUTEX *m=object;
    assert(!reason&&!mode&&!alertable&&timeout&&timeout->QuadPart==-10000000LL&&!model_spin_depth);
    model_call(m->acquire_log);
    if(++m->acquisitions==m->fail_at)return STATUS_TIMEOUT;
    assert(!m->depth); /* no recursive acquisition on these paths */
    ++m->depth;return STATUS_SUCCESS;
}
static inline NTSTATUS KeWaitForMultipleObjects(ULONG n,PVOID *objects,int type,int reason,int mode,
    BOOLEAN alertable,PLARGE_INTEGER timeout,PVOID blocks)
{(void)n;(void)objects;(void)type;(void)reason;(void)mode;(void)alertable;(void)timeout;(void)blocks;abort();}
static inline LONG KeReleaseMutex(PKMUTEX m,BOOLEAN wait)
{assert(!wait&&m->depth);--m->depth;model_call(m->release_log);return 0;}
static inline LONG KeSetEvent(PKEVENT e,LONG increment,BOOLEAN wait)
{assert(!increment&&!wait);e->signaled=1;model_call(CallSignalStop);return 0;}

struct tg_model_io {UINT32 (*read32)(void *,UINT32);void *context;};
struct tg_model_power {bool owned,ready,release_pending;};
struct tg_model_clock {bool owned,running;};
typedef struct {int latched;} TG_GPU_FAULT_ISR;
typedef struct {int unused;} TG_GPU_DXGK_INTERFACE;
typedef struct {
    ULONG Epoch,FifoIntr,MmuFaultMask,Pbdma0,Pbdma1;
    ULONG FaultId,FaultInst,FaultAddrLo,FaultAddrHi,FaultInfo;
    LUID AdapterLuid;
} TG_GPU_FAULT_ISR_EVENT;
typedef struct {ULONG Id,Inst,AddrLo,AddrHi,Info;} TG_GPU_MMU_FAULT_ENTRY;
typedef struct _TG_GPU_CONTEXT_ENGINE {
    KSPIN_LOCK Lock;
    struct {HANDLE Handle;} Commands;
    BOOLEAN Resetting,ShutdownFinal,RecoveryPending,PagingOnly,UserdBar1Ready;
    BOOLEAN SubmittedFenceValid,AdapterIdentityReady;
    NTSTATUS RecoveryStatus;
    ULONG GraphicsGeneration;
    TG_GPU_FAULT_ISR FaultIsr;
    TG_GPU_DXGK_INTERFACE Dxgk;
    LUID AdapterLuid;
    struct {ULONG fifo_interrupt,mmu_fault,pbdma_interrupt,pbdma_interrupt_1;} Channel;
    LIST_ENTRY Contexts;
    ULONG LastSubmittedFence,LastCompletedFence,EngineQueryFence;
    volatile LONG DiagResetSite,DiagResetStatus;
} TG_GPU_CONTEXT_ENGINE;
typedef struct {BOOLEAN Closing;struct {unsigned SystemProcess:1;} Flags;} TG_GPU_PROCESS;
typedef struct _TG_GPU_DEVICE {BOOLEAN Closing;TG_GPU_PROCESS *Process;} TG_GPU_DEVICE;
typedef struct {
    LIST_ENTRY Link;
    struct {unsigned SystemContext:1,VirtualAddressing:1,GdiContext:1;} Flags;
    BOOLEAN Closing;LONG References;TG_GPU_DEVICE *Device;
    struct {BOOLEAN Valid;} Root;NTSTATUS RootStatus;ULONG GraphicsGeneration;
} TG_GPU_CONTEXT;
typedef struct {
    TG_GPU_CONTEXT_ENGINE *Engine;BOOLEAN Isolated,Ready,GpuOwned;
    struct tg_model_io Io;struct tg_model_power Power;struct tg_model_clock Clock;
    struct {bool owned;} Execution;
    struct {ULONG restore_result;} Status;
    struct {volatile LONG Configured;} Dvfs;
} TG_GPU_HARDWARE;
typedef struct {
    KSPIN_LOCK Lock;TG_GPU_CONTEXT_ENGINE *Engine;
    struct {TG_GPU_CONTEXT_ENGINE *Engine;} Current;
    LIST_ENTRY Pending;BOOLEAN Paused;KEVENT Stop;KMUTEX DispatchGate;
} TG_GPU_WORK_QUEUE;
typedef struct {HANDLE Thread;TG_GPU_WORK_QUEUE *Queue;TG_GPU_HARDWARE *Hardware;} TG_GPU_WORKER;
struct tg_nvdec_win;
typedef struct tg_model_lease TG_HOST1X_CLOCK_LEASE;
typedef struct {
    KMUTEX Gate;struct tg_nvdec_win *Backend;TG_HOST1X_CLOCK_LEASE *Clock;TG_GPU_DEVICE *Device;
    UINT64 Session;volatile LONG Closing;BOOLEAN Initialized,DispatchGateHeld;
} TG_NVDEC_ADAPTER;
enum {TgGpuAdapterStopped,TgGpuAdapterReady,TgGpuAdapterResetting,TgGpuAdapterSuspended};
typedef struct _TG_GPU_ADAPTER {
    BOOLEAN ShutdownFinal,EngineReady,QueueReady;int State;
    TG_GPU_CONTEXT_ENGINE Engine;TG_GPU_WORK_QUEUE Queue;TG_GPU_HARDWARE Hardware;
    TG_GPU_WORKER Worker;TG_NVDEC_ADAPTER Video;
} TG_GPU_ADAPTER;
enum {TgGpuExecutionResetBegin=1,TgGpuExecutionResetEnd};
typedef struct {UINT NodeOrdinal,EngineOrdinal;ULONGLONG DependentNodeOrdinalMask;} DXGKARG_QUERYDEPENDENTENGINEGROUP;

/* Scripted results for the callees outside the sliced fragments. */
static struct {
    NTSTATUS dock,disarm,destroy,clock_release,stop_worker,reset_queue,stop_queue,isolate;
    /* What a failing TgGpuIsolateHardware leaves in the hardware record. */
    void (*isolate_leaves)(TG_GPU_HARDWARE *);
    UINT32 clamp,reset; /* PMC 0x7000e6d4 and CAR 0x6000628c readback */
    BOOLEAN trace;
    LONG dvfs_at_dock; /* Dvfs.Configured+1 seen by DockStop; 0: not called */
} model;
static unsigned model_dereferences;
static inline NTSTATUS TgGpuDockStop(TG_GPU_ADAPTER *a)
{assert(a);model.dvfs_at_dock=a->Hardware.Dvfs.Configured+1;model_call(CallDockStop);return model.dock;}
static inline NTSTATUS TgGpuDisarmFaultIsr(TG_GPU_FAULT_ISR *f,TG_GPU_DXGK_INTERFACE *d,BOOLEAN powered)
{assert(f&&d);(void)powered;model_call(CallDisarm);return model.disarm;}
static inline NTSTATUS TgNvdecDestroy(struct tg_nvdec_win *backend)
{(void)backend;model_call(CallDestroy);return model.destroy;}
static inline NTSTATUS TgHost1xClockRelease(TG_HOST1X_CLOCK_LEASE **lease)
{
    assert(lease);model_call(CallClockRelease);
    if(model.clock_release==STATUS_SUCCESS)*lease=NULL;
    return model.clock_release;
}
static inline VOID TgGpuDereferenceVideoDevice(TG_GPU_DEVICE *d){assert(d);model_call(CallDereference);++model_dereferences;}
static inline VOID TgGpuStopFaultWork(TG_GPU_CONTEXT_ENGINE *e){assert(e);model_call(CallStopFaultWork);}
static inline NTSTATUS TgGpuStopWorker(TG_GPU_WORKER *w){assert(w);model_call(CallStopWorker);return model.stop_worker;}
static inline BOOLEAN TgGpuIsFaultLatched(TG_GPU_FAULT_ISR *f){return f->latched;}
static inline BOOLEAN TgGpuCaptureFaultDetails(TG_GPU_FAULT_ISR *f,struct tg_model_io *io,
    struct tg_model_power *power,TG_GPU_FAULT_ISR_EVENT *details)
{(void)f;(void)io;(void)power;(void)details;return FALSE;}
static inline VOID TgGpuTraceFaultIsr(const TG_GPU_FAULT_ISR_EVENT *details){(void)details;abort();}
static inline ULONG TgGpuGetCapturedMmuEntryCount(TG_GPU_FAULT_ISR *f,LONG epoch){(void)f;(void)epoch;abort();}
static inline BOOLEAN TgGpuGetCapturedMmuEntry(TG_GPU_FAULT_ISR *f,LONG epoch,ULONG i,TG_GPU_MMU_FAULT_ENTRY *m)
{(void)f;(void)epoch;(void)i;(void)m;abort();}
static inline VOID TgGpuTraceResetWork(TG_GPU_WORK_QUEUE *q,struct tg_model_io *io,struct tg_model_power *power)
{assert(q&&io&&power);model_call(CallTraceResetWork);}
static inline NTSTATUS TgGpuResetWorkQueue(TG_GPU_WORK_QUEUE *q,struct tg_model_io *io,
    struct tg_model_power *power,struct tg_model_clock *clock)
{assert(q&&io&&power&&clock&&q->DispatchGate.depth);model_call(CallResetQueue);return model.reset_queue;}
static inline NTSTATUS TgGpuStopWorkQueue(TG_GPU_WORK_QUEUE *q)
{assert(q&&q->DispatchGate.depth);model_call(CallStopQueue);return model.stop_queue;}
static inline NTSTATUS TgGpuIsolateHardware(TG_GPU_HARDWARE *h)
{
    assert(h);model_call(CallIsolate);
    if(model.isolate==STATUS_SUCCESS){h->Isolated=TRUE;h->Ready=FALSE;h->Power.owned=h->Power.ready=false;}
    else if(model.isolate_leaves)model.isolate_leaves(h);
    return model.isolate;
}
static inline UINT32 model_read32(void *context,UINT32 address)
{
    (void)context;
    return address==0x7000e6d4u?model.clamp:address==0x6000628cu?model.reset:UINT32_MAX;
}
static inline VOID TgGpuTraceExecutionState(TG_GPU_CONTEXT_ENGINE *e,int state,NTSTATUS status,ULONG value,const void *p)
{
    assert(e&&!value&&!p);
    assert(state==TgGpuExecutionResetBegin?status==STATUS_PENDING:state==TgGpuExecutionResetEnd);
    model_call(state==TgGpuExecutionResetBegin?CallExecBegin:CallExecEnd);
}
static inline BOOLEAN TgGpuTraceTdrEnabled(VOID){return model.trace;}

/* Actual Event 8 layout and flag values from diagnostic_events.h. */
#include TG_TDR_EVENT_FRAGMENT
static TG_GPU_TDR_EVENT model_tdr[8];static unsigned model_tdr_count;
static inline VOID TgGpuTraceTdr(const TG_GPU_TDR_EVENT *record)
{
    /* Publication always follows lock release. */
    assert(record&&record->Version==1&&!model_spin_depth&&model_tdr_count<8);
    model_call(record->Phase?CallTdrReturn:CallTdrEntry);
    model_tdr[model_tdr_count++]=*record;
}
static inline void model_print_log(FILE *f)
{
    for(unsigned i=0;i<model_log_count;++i)
        fprintf(f,"%s%s",i?",":"",model_call_names[model_log[i]]);
}
#endif
