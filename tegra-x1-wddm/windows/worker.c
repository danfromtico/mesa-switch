/* SPDX-License-Identifier: MIT */
#include <ntifs.h>
#include "worker.h"
#include "platform_io.h"

static VOID run(PVOID context)
{
    TG_GPU_WORKER *w=context;
    PEX_TIMER poll_timer=ExAllocateTimer(NULL,NULL,EX_TIMER_HIGH_RESOLUTION);
    PVOID idle[3]={&w->Stop,&w->Queue->Wake,&w->PlatformSignal};
    PVOID busy[3]={&w->Stop,&w->Queue->Wake,poll_timer};
    LARGE_INTEGER timeout,dvfs_timeout;NTSTATUS status=STATUS_SUCCESS;BOOLEAN pending=FALSE;
    LONGLONG precise_due=-10000;
    timeout.QuadPart=-10000; /* dispatcher fallback and subsequent pending waits */
    for(;;) {
        BOOLEAN dvfs=InterlockedCompareExchange(&w->Hardware->Dvfs.Configured,0,0)!=0;
        BOOLEAN ready=dvfs && w->Hardware->Ready && w->Queue->Engine;
        if (ready)
            TgGpuDvfsArmPlatformEvent(&w->Hardware->Dvfs,&w->PlatformSignal,pending);
        PLARGE_INTEGER wait_timeout=pending?&timeout:
            (ready?TgGpuDvfsWaitTimeout(&w->Hardware->Dvfs,&dvfs_timeout):NULL);
        /* A relative dispatcher timeout can defer a completed fence to the
         * next system tick. Arm a one-shot only while work is outstanding. */
        BOOLEAN precise=pending && poll_timer!=NULL;
        if(precise)(VOID)ExSetTimer(poll_timer,precise_due,0,NULL);
        NTSTATUS wait=KeWaitForMultipleObjects(!pending || precise?3:2,pending?busy:idle,WaitAny,Executive,KernelMode,
            FALSE,precise?NULL:wait_timeout,NULL);
        if(precise) {
            if(wait==STATUS_WAIT_0+2)wait=STATUS_TIMEOUT;
            else (VOID)ExCancelTimer(poll_timer,NULL);
        }
        if(wait==STATUS_WAIT_0)break;
        if(wait!=STATUS_WAIT_0+1 && !(!pending && wait==STATUS_WAIT_0+2) && !(wait_timeout && wait==STATUS_TIMEOUT)) {
            status=NT_SUCCESS(wait)?STATUS_UNSUCCESSFUL:wait;break;
        }
        if (!pending && !dvfs && wait==STATUS_WAIT_0+2) KeClearEvent(&w->PlatformSignal);
        if(!pending && dvfs) {
            status=TgGpuDvfsStep(w->Hardware,w->Queue,wait==STATUS_WAIT_0+1);
            if(status==STATUS_CANCELLED && KeReadStateEvent(&w->Queue->Stop)) {
                status=STATUS_SUCCESS;break;
            }
            if(!NT_SUCCESS(status))break;
        }
        if(pending || wait==STATUS_WAIT_0+1) {
            if(!pending && dvfs)TgGpuDvfsNoteServiceBegin(&w->Hardware->Dvfs);
            status=TgGpuServiceWorkQueue(w->Queue,&w->Hardware->Io,&w->Hardware->Power);
            if(status==STATUS_CANCELLED && KeReadStateEvent(&w->Queue->Stop)) {
                status=STATUS_SUCCESS;break;
            }
            if(!NT_SUCCESS(status))break;
            /* Try one early observation on entering a pending interval. A long
             * packet retains the one-millisecond cadence after this wake. */
            precise_due=pending?-10000:-2500;
            pending=status==STATUS_PENDING;
            if(!pending && dvfs)TgGpuDvfsNoteServiceComplete(&w->Hardware->Dvfs);
        }
    }
    if(poll_timer)(VOID)ExDeleteTimer(poll_timer,TRUE,TRUE,NULL);
    if(!NT_SUCCESS(status)) {
        KIRQL irql;
        KeAcquireSpinLock(&w->Queue->Lock,&irql);
        w->Queue->Paused=TRUE;w->Queue->Failure=status;
        KeReleaseSpinLock(&w->Queue->Lock,irql);w->Failure=status;
        (VOID)TgGpuRequestEngineRecoveryAt(w->Queue->Engine,status,TgGpuRecoveryWorker,NULL);
    }
    (VOID)PsTerminateSystemThread(NT_SUCCESS(status)?STATUS_SUCCESS:status);
}
NTSTATUS TgGpuStartWorker(TG_GPU_WORKER *w,TG_GPU_WORK_QUEUE *q,TG_GPU_HARDWARE *h)
{
    OBJECT_ATTRIBUTES attributes;NTSTATUS status;KIRQL irql;
    PAGED_CODE();
    if(!w || !q || !h || w->Thread || w->Queue || w->Hardware ||
       !q->Engine || h->Engine!=q->Engine || !h->Ready || !h->Power.owned || !h->Power.ready ||
       !h->Engine->UserdBar1Ready)return STATUS_INVALID_DEVICE_STATE;
    KeAcquireSpinLock(&q->Lock,&irql);
    status=q->Paused || !NT_SUCCESS(q->Failure) || q->Servicing?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
    KeReleaseSpinLock(&q->Lock,irql);
    if(!NT_SUCCESS(status))return status;
    w->Queue=q;w->Hardware=h;w->Failure=STATUS_SUCCESS;
    KeInitializeEvent(&w->Stop,NotificationEvent,FALSE);
    KeInitializeEvent(&w->PlatformSignal,NotificationEvent,FALSE);
    InitializeObjectAttributes(&attributes,NULL,OBJ_KERNEL_HANDLE,NULL,NULL);
    status=PsCreateSystemThread(&w->Thread,SYNCHRONIZE,&attributes,NULL,NULL,run,w);
    if(!NT_SUCCESS(status)){w->Thread=NULL;w->Queue=NULL;w->Hardware=NULL;}
    else TgGpuStartFaultWork(q->Engine);
    return status;
}
NTSTATUS TgGpuStopWorkerEx(TG_GPU_WORKER *w,PLARGE_INTEGER timeout)
{
    NTSTATUS status;
    LARGE_INTEGER bounded={.QuadPart=TG_GPU_WAIT_100NS};
    PAGED_CODE();
    if(!w)return STATUS_INVALID_PARAMETER;
    if(!w->Thread)return STATUS_SUCCESS;
    InterlockedExchange(&w->Hardware->Dvfs.Configured,0);
    TgGpuPauseWorkQueue(w->Queue);
    (VOID)KeSetEvent(&w->Stop,IO_NO_INCREMENT,FALSE);
    status=ZwWaitForSingleObject(w->Thread,FALSE,timeout?timeout:&bounded);
    if(status!=STATUS_SUCCESS)return NT_SUCCESS(status)?STATUS_DEVICE_BUSY:status;
    TgGpuPlatformEventCancel(w->Hardware->Dvfs.Platform);
    status=ZwClose(w->Thread);
    if(NT_SUCCESS(status)){w->Thread=NULL;w->Queue=NULL;w->Hardware=NULL;}
    return status;
}
NTSTATUS TgGpuStopWorker(TG_GPU_WORKER *w)
{
    return TgGpuStopWorkerEx(w,NULL);
}
