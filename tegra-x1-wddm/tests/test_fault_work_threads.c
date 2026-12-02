/* SPDX-License-Identifier: MIT
 * Actual production fault-work lifecycle, with pthread-backed rundown and
 * work-item substitutes. Not a Windows scheduler, DPC, or hardware test. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef void VOID,*PVOID,*PDEVICE_OBJECT;
typedef int BOOLEAN,NTSTATUS;
typedef int32_t LONG;
typedef int64_t LONG64;
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
enum tg_gpu_recovery_source {
    TgGpuRecoveryUnspecified,TgGpuRecoverySubmitGate,TgGpuRecoverySubmit,
    TgGpuRecoveryRejectDrain,TgGpuRecoveryPreempt,TgGpuRecoveryWorker,
    TgGpuRecoveryLegacySubmit,TgGpuRecoveryIsr
};
typedef struct {pthread_mutex_t lock;pthread_cond_t idle;unsigned refs;int closed;} EX_RUNDOWN_REF,*PEX_RUNDOWN_REF;
typedef VOID (*PIO_WORKITEM_ROUTINE)(PDEVICE_OBJECT,PVOID);
typedef struct {pthread_mutex_t lock;PDEVICE_OBJECT device;int queued;} IO_WORKITEM,*PIO_WORKITEM;
typedef struct {
    PIO_WORKITEM FaultWorkItem;
    EX_RUNDOWN_REF FaultWorkRundown;
    volatile LONG FaultWorkQueued;
    BOOLEAN FaultWorkClosed;
    volatile LONG64 DeferredRecovery;
    struct {volatile LONG DpcPending;} FaultIsr;
    struct {PVOID DeviceHandle;VOID (*DxgkCbNotifyDpc)(PVOID);} Dxgk;
} TG_GPU_CONTEXT_ENGINE;
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_INVALID_PARAMETER -1
#define STATUS_INSUFFICIENT_RESOURCES -2
#define STATUS_DEVICE_NOT_READY -3
#define STATUS_PENDING 0x103
#define NT_SUCCESS(x) ((NTSTATUS)(x)>=0)
#define DelayedWorkQueue 1
#define UNREFERENCED_PARAMETER(x) ((void)(x))
static _Thread_local unsigned irql;
#define PAGED_CODE() assert(irql==0)
static pthread_mutex_t control=PTHREAD_MUTEX_INITIALIZER,jobs_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t release_service=PTHREAD_COND_INITIALIZER;
static pthread_t jobs[16];
static unsigned jobs_count,jobs_joined;
static atomic_int pause_service,resume_service,service_entered,services,inject_pending;
static atomic_int stop_entered,stop_done,queued,notifications,allocations,frees;
static atomic_int software_services;
static _Atomic uint64_t last_recovery;
static int fail_allocation;

static LONG InterlockedCompareExchange(volatile LONG *p,LONG exchange,LONG compare)
{__atomic_compare_exchange_n(p,&compare,exchange,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return compare;}
static LONG InterlockedExchange(volatile LONG *p,LONG value)
{return __atomic_exchange_n(p,value,__ATOMIC_SEQ_CST);}
static LONG64 InterlockedCompareExchange64(volatile LONG64 *p,LONG64 exchange,LONG64 compare)
{__atomic_compare_exchange_n(p,&compare,exchange,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return compare;}
static LONG64 InterlockedExchange64(volatile LONG64 *p,LONG64 value)
{return __atomic_exchange_n(p,value,__ATOMIC_SEQ_CST);}
static VOID ExInitializeRundownProtection(PEX_RUNDOWN_REF r)
{assert(!pthread_mutex_init(&r->lock,NULL));assert(!pthread_cond_init(&r->idle,NULL));r->refs=0;r->closed=0;}
static BOOLEAN ExAcquireRundownProtection(PEX_RUNDOWN_REF r)
{
    assert(irql<=2);pthread_mutex_lock(&r->lock);int ok=!r->closed;
    if(ok)++r->refs;pthread_mutex_unlock(&r->lock);return ok;
}
static VOID ExReleaseRundownProtection(PEX_RUNDOWN_REF r)
{
    assert(irql<=2);pthread_mutex_lock(&r->lock);assert(r->refs);--r->refs;
    if(!r->refs)pthread_cond_broadcast(&r->idle);pthread_mutex_unlock(&r->lock);
}
static VOID ExWaitForRundownProtectionRelease(PEX_RUNDOWN_REF r)
{
    assert(!irql);pthread_mutex_lock(&r->lock);r->closed=1;atomic_store(&stop_entered,1);
    while(r->refs)pthread_cond_wait(&r->idle,&r->lock);
    pthread_mutex_unlock(&r->lock);
}
static VOID ExReInitializeRundownProtection(PEX_RUNDOWN_REF r)
{assert(!irql);pthread_mutex_lock(&r->lock);assert(r->closed&&!r->refs);r->closed=0;pthread_mutex_unlock(&r->lock);}
static PIO_WORKITEM IoAllocateWorkItem(PDEVICE_OBJECT device)
{
    assert(!irql&&device);if(fail_allocation)return NULL;
    IO_WORKITEM *w=calloc(1,sizeof(*w));assert(w);pthread_mutex_init(&w->lock,NULL);
    w->device=device;atomic_fetch_add(&allocations,1);return w;
}
static VOID IoFreeWorkItem(PIO_WORKITEM w)
{assert(!irql&&w&&!w->queued);pthread_mutex_destroy(&w->lock);free(w);atomic_fetch_add(&frees,1);}
struct job {PIO_WORKITEM item;PIO_WORKITEM_ROUTINE routine;PVOID context;};
static void *execute(void *raw)
{
    struct job j=*(struct job *)raw;free(raw);
    pthread_mutex_lock(&j.item->lock);assert(j.item->queued);j.item->queued=0;
    PDEVICE_OBJECT device=j.item->device;pthread_mutex_unlock(&j.item->lock);
    /* Windows permits freeing/requeueing the item from the callback. */
    j.routine(device,j.context);return NULL;
}
static VOID IoQueueWorkItem(PIO_WORKITEM item,PIO_WORKITEM_ROUTINE routine,int type,PVOID context)
{
    assert(irql<=2&&type==DelayedWorkQueue);
    pthread_mutex_lock(&item->lock);assert(!item->queued);item->queued=1;pthread_mutex_unlock(&item->lock);
    struct job *j=malloc(sizeof(*j));assert(j);*j=(struct job){item,routine,context};
    pthread_mutex_lock(&jobs_lock);assert(jobs_count<16);
    assert(!pthread_create(&jobs[jobs_count++],NULL,execute,j));pthread_mutex_unlock(&jobs_lock);
    atomic_fetch_add(&queued,1);
}
static VOID notify(PVOID e)
{assert(e&&irql==2);atomic_fetch_add(&notifications,1);}
/* Real epoch consumption/recovery is exercised in the WDK context fixture;
 * this substitute pauses that work to force actual lifecycle interleavings. */
static BOOLEAN TgGpuServiceDeferredFault(TG_GPU_CONTEXT_ENGINE *e)
{
    assert(!irql);
    LONG64 request=InterlockedExchange64(&e->DeferredRecovery,0);
    LONG irq=InterlockedExchange(&e->FaultIsr.DpcPending,0);
    if(!irq&&!request)return FALSE;
    if(request){atomic_store(&last_recovery,(uint64_t)request);atomic_fetch_add(&software_services,1);}
    atomic_fetch_add(&services,1);atomic_store(&service_entered,1);
    pthread_mutex_lock(&control);
    while(atomic_load(&pause_service)&&!atomic_load(&resume_service))
        pthread_cond_wait(&release_service,&control);
    pthread_mutex_unlock(&control);
    if(atomic_exchange(&inject_pending,0))InterlockedExchange(&e->FaultIsr.DpcPending,1);
    return TRUE;
}

#include FAULT_WORK_PRODUCTION_INCLUDE

static void await(atomic_int *value)
{
    for(unsigned i=0;i<5000;++i){if(atomic_load(value))return;struct timespec t={0,1000000};nanosleep(&t,NULL);}
    assert(!"test synchronization timed out");
}
static void join_jobs(void)
{
    for(;;){pthread_mutex_lock(&jobs_lock);unsigned count=jobs_count;pthread_mutex_unlock(&jobs_lock);
        if(jobs_joined==count)return;assert(!pthread_join(jobs[jobs_joined++],NULL));}
}
static void *stop(void *raw)
{TgGpuStopFaultWork(raw);atomic_store(&stop_done,1);return NULL;}
static void *flood(void *raw)
{irql=2;for(unsigned i=0;i<256;++i)TgGpuDdiDpcRoutine(raw);irql=0;return NULL;}
static void flood_threads(TG_GPU_CONTEXT_ENGINE *e)
{
    pthread_t t[4];for(unsigned i=0;i<4;++i)assert(!pthread_create(&t[i],NULL,flood,e));
    for(unsigned i=0;i<4;++i)assert(!pthread_join(t[i],NULL));
}
static void destroy(TG_GPU_CONTEXT_ENGINE *e)
{
    TgGpuDestroyFaultWork(e);assert(!e->FaultWorkItem);
    pthread_cond_destroy(&e->FaultWorkRundown.idle);pthread_mutex_destroy(&e->FaultWorkRundown.lock);
}
int main(void)
{
    TG_GPU_CONTEXT_ENGINE e={0};e.Dxgk.DeviceHandle=&e;e.Dxgk.DxgkCbNotifyDpc=notify;
    fail_allocation=1;assert(TgGpuCreateFaultWork(&e,&e)==STATUS_INSUFFICIENT_RESOURCES&&!e.FaultWorkItem);
    fail_allocation=0;assert(TgGpuCreateFaultWork(&e,&e)==STATUS_SUCCESS);
    atomic_store(&pause_service,1);InterlockedExchange(&e.FaultIsr.DpcPending,1);
    irql=2;TgGpuDdiDpcRoutine(&e);irql=0;await(&service_entered);
    flood_threads(&e);assert(atomic_load(&queued)==1);
    pthread_t stopping;assert(!pthread_create(&stopping,NULL,stop,&e));await(&stop_entered);
    flood_threads(&e);assert(!atomic_load(&stop_done)&&e.FaultWorkItem&&atomic_load(&queued)==1);
    pthread_mutex_lock(&control);atomic_store(&resume_service,1);pthread_cond_broadcast(&release_service);pthread_mutex_unlock(&control);
    assert(!pthread_join(stopping,NULL));join_jobs();assert(e.FaultWorkClosed&&!e.FaultWorkQueued&&atomic_load(&services)==1);
    InterlockedExchange(&e.FaultIsr.DpcPending,1);irql=2;TgGpuDdiDpcRoutine(&e);irql=0;
    assert(atomic_load(&queued)==1);TgGpuStartFaultWork(&e);join_jobs();
    assert(!e.FaultWorkClosed&&!e.FaultWorkQueued&&atomic_load(&services)==2);destroy(&e);

    TG_GPU_CONTEXT_ENGINE fresh={0};fresh.Dxgk.DeviceHandle=&fresh;fresh.Dxgk.DxgkCbNotifyDpc=notify;
    assert(TgGpuCreateFaultWork(&fresh,&fresh)==STATUS_SUCCESS);
    atomic_store(&pause_service,0);atomic_store(&inject_pending,1);
    InterlockedExchange(&fresh.FaultIsr.DpcPending,1);irql=2;TgGpuDdiDpcRoutine(&fresh);irql=0;join_jobs();
    assert(atomic_load(&queued)==4&&atomic_load(&services)==4&&!fresh.FaultWorkQueued);
    destroy(&fresh);assert(atomic_load(&allocations)==2&&atomic_load(&frees)==2);

    TG_GPU_CONTEXT_ENGINE software={0};
    software.Dxgk.DeviceHandle=&software;software.Dxgk.DxgkCbNotifyDpc=notify;
    assert(TgGpuCreateFaultWork(&software,&software)==STATUS_SUCCESS);
    atomic_store(&pause_service,1);atomic_store(&resume_service,0);atomic_store(&service_entered,0);
    irql=2;
    assert(TgGpuDeferEngineRecovery(&software,STATUS_INSUFFICIENT_RESOURCES,TgGpuRecoveryPreempt)==STATUS_PENDING);
    irql=0;await(&service_entered);
    assert(atomic_load(&last_recovery)==((uint64_t)(uint32_t)STATUS_INSUFFICIENT_RESOURCES<<32|TgGpuRecoveryPreempt));
    irql=2;
    assert(TgGpuDeferEngineRecovery(&software,STATUS_INVALID_PARAMETER,TgGpuRecoveryLegacySubmit)==STATUS_PENDING);
    assert(TgGpuDeferEngineRecovery(&software,STATUS_INSUFFICIENT_RESOURCES,TgGpuRecoveryPreempt)==STATUS_PENDING);
    irql=0;
    assert(atomic_load(&queued)==5&&atomic_load(&allocations)==3);
    pthread_mutex_lock(&control);atomic_store(&resume_service,1);pthread_cond_broadcast(&release_service);pthread_mutex_unlock(&control);
    join_jobs();assert(atomic_load(&queued)==6&&atomic_load(&software_services)==2);
    assert(atomic_load(&last_recovery)==((uint64_t)(uint32_t)STATUS_INVALID_PARAMETER<<32|TgGpuRecoveryLegacySubmit));
    TgGpuStopFaultWork(&software);
    irql=2;assert(TgGpuDeferEngineRecovery(&software,STATUS_INVALID_PARAMETER,TgGpuRecoveryPreempt)==STATUS_DEVICE_NOT_READY);irql=0;
    assert(!software.DeferredRecovery);destroy(&software);
    assert(atomic_load(&allocations)==3&&atomic_load(&frees)==3);
    puts("PASS: real-thread DPC coalescing, in-flight rundown wait, closed/reopened admission and callback-tail requeue (host substitutes)");
    return 0;
}
