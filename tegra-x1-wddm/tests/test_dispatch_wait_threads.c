/* SPDX-License-Identifier: MIT
 * Real pthread contention around the production dispatcher-wait helper and
 * worker lifecycle. The NT dispatcher and thread APIs are host substitutes;
 * no Windows kernel, GPU, firmware or device is used. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>

typedef int32_t NTSTATUS,LONG;typedef uint32_t ULONG,UINT,UINT32;typedef uint64_t UINT64,ULONGLONG;
typedef int64_t LONGLONG;typedef int BOOLEAN,BOOL,KIRQL,KWAIT_REASON,KPROCESSOR_MODE,WAIT_TYPE,EVENT_TYPE,KPRIORITY;
typedef void VOID,*PVOID,*HANDLE;typedef HANDLE *PHANDLE;typedef size_t SIZE_T;
typedef struct { uintptr_t Count; } EX_RUNDOWN_REF; /* Queue layout only in this wait fixture. */
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER,*PLARGE_INTEGER;
typedef struct { int kind,signaled,manual,depth;pthread_t owner; } OBJECT,KMUTEX,KEVENT,*PKMUTEX,*PKEVENT;
typedef int KSPIN_LOCK;typedef struct { unsigned Attributes; } OBJECT_ATTRIBUTES,*POBJECT_ATTRIBUTES;
typedef void (*PKSTART_ROUTINE)(void *);typedef void *PCLIENT_ID,*PEX_TIMER,*PEXT_CALLBACK,*PEXT_SET_PARAMETERS,*PEXT_CANCEL_PARAMETERS;
typedef void *PEXT_DELETE_PARAMETERS,*PKWAIT_BLOCK;
#define TRUE 1
#define FALSE 0
#define NTAPI
#define APIENTRY
#define _IRQL_requires_max_(x)
#define _IRQL_requires_(x)
#define PASSIVE_LEVEL 0
#define DISPATCH_LEVEL 2
#define Executive 0
#define KernelMode 0
#define WaitAny 0
#define NotificationEvent 0
#define SynchronizationEvent 1
#define IO_NO_INCREMENT 0
#define SYNCHRONIZE 1
#define OBJ_KERNEL_HANDLE 2
#define EX_TIMER_HIGH_RESOLUTION 1
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_WAIT_0 ((NTSTATUS)0)
#define STATUS_ABANDONED_WAIT_0 ((NTSTATUS)0x80)
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_NO_MEMORY ((NTSTATUS)0xc0000017)
#define NT_SUCCESS(x) ((NTSTATUS)(x)>=0)
#define PAGED_CODE() ((void)0)
#define InitializeObjectAttributes(a,b,c,d,e) ((a)->Attributes=(c))

static pthread_mutex_t dispatcher=PTHREAD_MUTEX_INITIALIZER,metadata=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static unsigned waits,services,recoveries;static int stall_service,release_service;
static _Thread_local NTSTATUS thread_exit;
static struct timespec deadline(LONGLONG relative) {
    struct timespec t;assert(relative<=0);clock_gettime(CLOCK_REALTIME,&t);
    t.tv_sec+=(-relative)/10000000;t.tv_nsec+=((-relative)%10000000)*100;
    if(t.tv_nsec>=1000000000){++t.tv_sec;t.tv_nsec-=1000000000;}return t;
}
static int take(OBJECT *o) {
    if(o->kind==1){if(!o->signaled)return 0;if(!o->manual)o->signaled=0;return 1;}
    assert(o->kind==2);
    if(o->depth && !pthread_equal(o->owner,pthread_self()))return 0;
    o->owner=pthread_self();++o->depth;return 1;
}
static NTSTATUS KeWaitForMultipleObjects(ULONG n,PVOID *objects,WAIT_TYPE type,KWAIT_REASON reason,
    KPROCESSOR_MODE mode,BOOLEAN alertable,PLARGE_INTEGER timeout,PKWAIT_BLOCK blocks) {
    (void)reason;(void)mode;assert(n>=1&&n<=3&&type==WaitAny&&!alertable&&!blocks);
    struct timespec end=timeout?deadline(timeout->QuadPart):(struct timespec){0};
    pthread_mutex_lock(&dispatcher);++waits;pthread_cond_broadcast(&changed);
    for(;;){
        for(ULONG i=0;i<n;++i)if(take(objects[i])){pthread_mutex_unlock(&dispatcher);return STATUS_WAIT_0+i;}
        int rc=timeout?pthread_cond_timedwait(&changed,&dispatcher,&end):pthread_cond_wait(&changed,&dispatcher);
        if(rc==ETIMEDOUT){pthread_mutex_unlock(&dispatcher);return STATUS_TIMEOUT;}assert(!rc);
    }
}
static NTSTATUS KeWaitForSingleObject(PVOID object,KWAIT_REASON reason,KPROCESSOR_MODE mode,
    BOOLEAN alertable,PLARGE_INTEGER timeout) {
    return KeWaitForMultipleObjects(1,&object,WaitAny,reason,mode,alertable,timeout,NULL);
}
static LONG KeReleaseMutex(PKMUTEX m,BOOLEAN wait) {
    assert(!wait);pthread_mutex_lock(&dispatcher);assert(m->depth&&pthread_equal(m->owner,pthread_self()));
    --m->depth;pthread_cond_broadcast(&changed);pthread_mutex_unlock(&dispatcher);return 0;
}
static void KeInitializeEvent(PKEVENT e,EVENT_TYPE type,BOOLEAN state) {
    *e=(OBJECT){.kind=1,.manual=type==NotificationEvent,.signaled=state};
}
static LONG KeSetEvent(PKEVENT e,KPRIORITY priority,BOOLEAN wait) {
    assert(!priority&&!wait);pthread_mutex_lock(&dispatcher);e->signaled=1;pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&dispatcher);return 0;
}
static void KeClearEvent(PKEVENT e) {
    pthread_mutex_lock(&dispatcher);e->signaled=0;pthread_mutex_unlock(&dispatcher);
}
static LONG KeReadStateEvent(PKEVENT e) {
    pthread_mutex_lock(&dispatcher);int v=e->signaled;pthread_mutex_unlock(&dispatcher);return v;
}
static KIRQL lock_meta(KSPIN_LOCK *lock) {pthread_mutex_lock(&metadata);assert(!*lock);*lock=1;return 0;}
#define KeAcquireSpinLock(lock,irql) (*(irql)=lock_meta(lock))
static void KeReleaseSpinLock(KSPIN_LOCK *lock,KIRQL old) {
    assert(!old&&*lock);*lock=0;pthread_mutex_unlock(&metadata);
}
static LONG InterlockedExchange(volatile LONG *p,LONG value) {
    return __atomic_exchange_n(p,value,__ATOMIC_SEQ_CST);
}
static LONG InterlockedCompareExchange(volatile LONG *p,LONG exchange,LONG compare) {
    __atomic_compare_exchange_n(p,&compare,exchange,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return compare;
}

/* Only worker-visible hardware state is substituted. Actual queue/worker
 * declarations and all wait/pause/stop/start/run code are compiled below. */
#define TEGRA_GPU_CONTEXT_H
#define TEGRA_GPU_PAGING_BUFFER_H
#define TG_GPU_COMMAND_SNAPSHOT_H
#define TG_GPU_PLATFORM_IO_H
#define TG_GPU_WINDOWS_HARDWARE_H
typedef struct { BOOLEAN UserdBar1Ready; } TG_GPU_CONTEXT_ENGINE;
typedef struct { int unused; } TG_GPU_CONTEXT_WORK;
typedef struct TG_GPU_COMMAND_SNAPSHOT TG_GPU_COMMAND_SNAPSHOT;
typedef struct { PVOID Flink,Blink; } LIST_ENTRY;
typedef struct { int unused; } DXGKARG_SUBMITCOMMANDVIRTUAL,DXGKARG_PREEMPTCOMMAND;
struct tg_gpu_power_io { int unused; };struct tg_gpu_power { BOOLEAN owned,ready; };
struct tg_gpu_clock { int unused; };struct tg_gpu_command_info;
enum tg_gpu_execution_source { TestExecution };enum { TgGpuRecoveryWorker };
typedef struct { volatile LONG Configured; PVOID Platform; } TG_GPU_DVFS;
typedef struct { TG_GPU_CONTEXT_ENGINE *Engine;struct tg_gpu_power_io Io;struct tg_gpu_power Power;
    TG_GPU_DVFS Dvfs;BOOLEAN Ready; } TG_GPU_HARDWARE;
#include "../windows/worker.h"

typedef struct { pthread_t thread;PKSTART_ROUTINE routine;PVOID argument;int done,joined;NTSTATUS result; } THREAD;
static void *thread_main(void *arg) {
    THREAD *t=arg;thread_exit=STATUS_SUCCESS;t->routine(t->argument);
    pthread_mutex_lock(&dispatcher);t->result=thread_exit;t->done=1;pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&dispatcher);return NULL;
}
static NTSTATUS PsCreateSystemThread(PHANDLE out,ULONG access,POBJECT_ATTRIBUTES attr,HANDLE process,
    PCLIENT_ID client,PKSTART_ROUTINE routine,PVOID argument) {
    assert(access==SYNCHRONIZE&&attr->Attributes==OBJ_KERNEL_HANDLE&&!process&&!client);
    THREAD *t=calloc(1,sizeof(*t));assert(t);t->routine=routine;t->argument=argument;
    assert(!pthread_create(&t->thread,NULL,thread_main,t));*out=t;return STATUS_SUCCESS;
}
static NTSTATUS PsTerminateSystemThread(NTSTATUS status){thread_exit=status;return STATUS_SUCCESS;}
static NTSTATUS ZwWaitForSingleObject(HANDLE handle,BOOLEAN alertable,PLARGE_INTEGER timeout) {
    THREAD *t=handle;assert(!alertable&&timeout&&timeout->QuadPart==TG_GPU_WAIT_100NS);
    struct timespec end=deadline(timeout->QuadPart);pthread_mutex_lock(&dispatcher);
    while(!t->done){int rc=pthread_cond_timedwait(&changed,&dispatcher,&end);
        if(rc==ETIMEDOUT){pthread_mutex_unlock(&dispatcher);return STATUS_TIMEOUT;}assert(!rc);}
    pthread_mutex_unlock(&dispatcher);if(!t->joined){assert(!pthread_join(t->thread,NULL));t->joined=1;}
    return STATUS_SUCCESS;
}
static NTSTATUS ZwClose(HANDLE handle){THREAD *t=handle;assert(t->joined&&t->done);free(t);return STATUS_SUCCESS;}
static PEX_TIMER ExAllocateTimer(PEXT_CALLBACK a,PVOID b,ULONG c){(void)a;(void)b;(void)c;return NULL;}
static BOOLEAN ExSetTimer(PEX_TIMER a,LONGLONG b,LONGLONG c,PEXT_SET_PARAMETERS d)
{(void)a;(void)b;(void)c;(void)d;abort();}
static BOOLEAN ExCancelTimer(PEX_TIMER a,PEXT_CANCEL_PARAMETERS b){(void)a;(void)b;abort();}
static BOOLEAN ExDeleteTimer(PEX_TIMER a,BOOLEAN b,BOOLEAN c,PEXT_DELETE_PARAMETERS d)
{(void)a;(void)b;(void)c;(void)d;abort();}
static void TgGpuDvfsArmPlatformEvent(TG_GPU_DVFS *d,PKEVENT signal,BOOLEAN busy){(void)d;(void)signal;(void)busy;}
static void TgGpuPlatformEventCancel(PVOID p){(void)p;}
static PLARGE_INTEGER TgGpuDvfsWaitTimeout(const TG_GPU_DVFS *d,LARGE_INTEGER *s){(void)d;s->QuadPart=-10000;return s;}
static NTSTATUS TgGpuDvfsStep(TG_GPU_HARDWARE *h,TG_GPU_WORK_QUEUE *q,BOOLEAN woke)
{(void)h;(void)q;(void)woke;return STATUS_SUCCESS;}
static void TgGpuDvfsNoteServiceBegin(TG_GPU_DVFS *d){(void)d;}
static void TgGpuDvfsNoteServiceComplete(TG_GPU_DVFS *d){(void)d;}
NTSTATUS TgGpuServiceWorkQueue(TG_GPU_WORK_QUEUE *q,const struct tg_gpu_power_io *io,const struct tg_gpu_power *power) {
    (void)io;(void)power;NTSTATUS s=TgGpuWaitForGate(&q->DispatchGate,&q->Stop);if(s!=STATUS_SUCCESS)return s;
    pthread_mutex_lock(&dispatcher);++services;pthread_cond_broadcast(&changed);
    while(stall_service&&!release_service)pthread_cond_wait(&changed,&dispatcher);
    pthread_mutex_unlock(&dispatcher);KeReleaseMutex(&q->DispatchGate,FALSE);return STATUS_PENDING;
}
static NTSTATUS TgGpuRequestEngineRecoveryAt(TG_GPU_CONTEXT_ENGINE *e,NTSTATUS status,int source,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *a){(void)e;(void)status;assert(source==TgGpuRecoveryWorker&&!a);++recoveries;return STATUS_SUCCESS;}
static void TgGpuStartFaultWork(TG_GPU_CONTEXT_ENGINE *e){assert(e);}
#include "../windows/worker.c"

static TG_GPU_CONTEXT_ENGINE engine={TRUE};static TG_GPU_HARDWARE hardware;
static TG_GPU_WORK_QUEUE queue;static TG_GPU_WORKER worker;
static void setup(void) {
    assert(!worker.Thread);memset(&queue,0,sizeof(queue));memset(&worker,0,sizeof(worker));memset(&hardware,0,sizeof(hardware));
    queue.Engine=&engine;queue.DispatchGate.kind=2;KeInitializeEvent(&queue.Stop,NotificationEvent,FALSE);
    KeInitializeEvent(&queue.Wake,SynchronizationEvent,FALSE);hardware.Engine=&engine;hardware.Ready=TRUE;
    hardware.Power.owned=hardware.Power.ready=TRUE;waits=services=recoveries=0;stall_service=release_service=0;
}
static void await_counter(unsigned *counter,unsigned n) {
    struct timespec end=deadline(-30000000LL);pthread_mutex_lock(&dispatcher);
    while(*counter<n)assert(pthread_cond_timedwait(&changed,&dispatcher,&end)==0);
    pthread_mutex_unlock(&dispatcher);
}
typedef struct { KMUTEX *gate;KEVENT *stop;NTSTATUS result;int release; } WAITER;
static void *wait_gate(void *arg) {
    WAITER *w=arg;w->result=TgGpuWaitForGate(w->gate,w->stop);
    if(w->result==STATUS_SUCCESS&&w->release)KeReleaseMutex(w->gate,FALSE);return NULL;
}
int main(void) {
    setup();assert(TgGpuWaitForGate(&queue.DispatchGate,&queue.Stop)==STATUS_SUCCESS);
    assert(TgGpuWaitForGate(&queue.DispatchGate,&queue.Stop)==STATUS_SUCCESS);assert(queue.DispatchGate.depth==2);
    KeReleaseMutex(&queue.DispatchGate,FALSE);KeReleaseMutex(&queue.DispatchGate,FALSE);
    KeSetEvent(&queue.Stop,0,FALSE);assert(TgGpuWaitForGate(&queue.DispatchGate,&queue.Stop)==STATUS_CANCELLED&&!queue.DispatchGate.depth);
    for(unsigned which=0;which<4;++which){
        setup();assert(TgGpuWaitForGate(&queue.DispatchGate,NULL)==STATUS_SUCCESS);unsigned before=waits;
        WAITER w={&queue.DispatchGate,which==3?NULL:&queue.Stop,0,1};pthread_t t;
        assert(!pthread_create(&t,NULL,wait_gate,&w));await_counter(&waits,before+1);
        if(which==0)KeSetEvent(&queue.Stop,0,FALSE);
        if(which==1)KeReleaseMutex(&queue.DispatchGate,FALSE);
        assert(!pthread_join(t,NULL));assert(w.result==(which==0?STATUS_CANCELLED:which==1?STATUS_SUCCESS:STATUS_IO_TIMEOUT));
        if(which!=1){assert(queue.DispatchGate.depth==1&&pthread_equal(queue.DispatchGate.owner,pthread_self()));KeReleaseMutex(&queue.DispatchGate,FALSE);}
    }
    /* Worker actually blocks behind another pthread's mutex. Stop cancels that
     * wait, joins the real thread and never releases the foreign mutex. */
    setup();assert(TgGpuWaitForGate(&queue.DispatchGate,NULL)==STATUS_SUCCESS);
    assert(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);KeSetEvent(&queue.Wake,0,FALSE);
    await_counter(&waits,3);assert(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    assert(!worker.Thread&&!worker.Queue&&!worker.Hardware&&queue.Paused&&!recoveries&&queue.DispatchGate.depth==1);
    KeReleaseMutex(&queue.DispatchGate,FALSE);
    /* A protected operation need not be forcibly cancellable. The join has a
     * deadline, retains every owner on timeout, and permits a later safe join. */
    setup();stall_service=1;assert(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
    KeSetEvent(&queue.Wake,0,FALSE);await_counter(&services,1);HANDLE original=worker.Thread;
    assert(TgGpuStopWorker(&worker)==STATUS_DEVICE_BUSY);
    assert(worker.Thread==original&&worker.Queue==&queue&&worker.Hardware==&hardware&&queue.DispatchGate.depth==1);
    pthread_mutex_lock(&dispatcher);release_service=1;pthread_cond_broadcast(&changed);pthread_mutex_unlock(&dispatcher);
    assert(TgGpuStopWorker(&worker)==STATUS_SUCCESS&&!worker.Thread&&!recoveries&&!queue.DispatchGate.depth);
    puts("PASS: real-thread gate contention, stop priority/cancellation, timeout ownership, recursive acquisition, bounded worker join and retained-owner retry; no GPU");
    return 0;
}
