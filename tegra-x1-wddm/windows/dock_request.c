/* SPDX-License-Identifier: MIT */
#include "dock_request.h"
#define DOCK_REQUEST_TAG 0x72444754u
struct _TG_DOCK_REQUEST {
    PIRP Irp;
    PFILE_OBJECT File;
    PDEVICE_OBJECT Owner,Target;
    PIO_WORKITEM Work;
    KEVENT Done;
    volatile LONG References,Completed,Submitted,Cancel,DispatchReturned;
    ULONGLONG Deadline;
    NTSTATUS Status;
    ULONG_PTR Information;
    ULONG OutputBytes;
    UCHAR Buffer[64];
};
static VOID release(TG_DOCK_REQUEST *r)
{
    if(InterlockedDecrement(&r->References))return;
    IoFreeIrp(r->Irp);ObfDereferenceObject(r->File);ObfDereferenceObject(r->Owner);
    ExFreePoolWithTag(r,DOCK_REQUEST_TAG);
}
static VOID complete(TG_DOCK_REQUEST *r,NTSTATUS status,ULONG_PTR information)
{
    r->Status=status;r->Information=information;
    InterlockedExchange(&r->Completed,1);
    KeSetEvent(&r->Done,IO_NO_INCREMENT,FALSE);
}
static NTSTATUS NTAPI request_complete(PDEVICE_OBJECT device,PIRP irp,PVOID context)
{
    TG_DOCK_REQUEST *r=context;UNREFERENCED_PARAMETER(device);
    complete(r,irp->IoStatus.Status,irp->IoStatus.Information);
    release(r);return STATUS_MORE_PROCESSING_REQUIRED;
}
VOID TgDockRequestCancel(TG_DOCK_REQUEST *r)
{
    if(!r)return;
    InterlockedExchange(&r->Cancel,1);
    /* IoCallDriver itself may not have returned. Its worker performs the
     * cancel once dispatch returns; the receipt pins the IRP in either case. */
    if(InterlockedCompareExchange(&r->DispatchReturned,0,0)&&
       !InterlockedCompareExchange(&r->Completed,0,0))IoCancelIrp(r->Irp);
}
static VOID NTAPI request_work(PDEVICE_OBJECT owner,PVOID context)
{
    TG_DOCK_REQUEST *r=context;UNREFERENCED_PARAMETER(owner);
    NTSTATUS status=STATUS_CANCELLED;
    if(!InterlockedCompareExchange(&r->Cancel,0,0)&&KeQueryInterruptTime()<r->Deadline)
        status=IoSetCompletionRoutineEx(r->Owner,r->Irp,request_complete,r,TRUE,TRUE,TRUE);
    if(status==STATUS_SUCCESS){
        InterlockedExchange(&r->Submitted,1);
        (VOID)IoCallDriver(r->Target,r->Irp);
        InterlockedExchange(&r->DispatchReturned,1);
        if(InterlockedCompareExchange(&r->Cancel,0,0))TgDockRequestCancel(r);
    }else{
        complete(r,status,0);
        release(r); /* reserved completion reference was never submitted */
    }
    IoFreeWorkItem(r->Work);r->Work=NULL;release(r);
}
NTSTATUS TgDockRequestBegin(PFILE_OBJECT file,PDEVICE_OBJECT owner,ULONG ioctl,
    const VOID *input,ULONG input_bytes,ULONG output_bytes,TG_DOCK_REQUEST **out)
{
    PAGED_CODE();
    if(!file||!owner||!out||*out||(ioctl&3)||input_bytes>64||output_bytes>64||
       !output_bytes||(input_bytes&&!input))return STATUS_INVALID_PARAMETER;
    PDEVICE_OBJECT target=IoGetRelatedDeviceObject(file);
    if(!target)return STATUS_DEVICE_NOT_READY;
    TG_DOCK_REQUEST *r=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*r),DOCK_REQUEST_TAG);
    if(!r)return STATUS_NO_MEMORY;
    r->Irp=IoAllocateIrp(target->StackSize,FALSE);r->Work=IoAllocateWorkItem(owner);
    if(!r->Irp||!r->Work){
        if(r->Irp)IoFreeIrp(r->Irp);if(r->Work)IoFreeWorkItem(r->Work);
        ExFreePoolWithTag(r,DOCK_REQUEST_TAG);return STATUS_NO_MEMORY;
    }
    r->File=file;r->Owner=owner;r->Target=target;r->References=3;
    ObfReferenceObject(file);ObfReferenceObject(owner);
    r->OutputBytes=output_bytes;r->Status=STATUS_UNSUCCESSFUL;
    r->Deadline=KeQueryInterruptTime()+10000000; /* one second to dispatch */
    KeInitializeEvent(&r->Done,NotificationEvent,FALSE);
    if(input_bytes)RtlCopyMemory(r->Buffer,input,input_bytes);
    r->Irp->RequestorMode=KernelMode;r->Irp->AssociatedIrp.SystemBuffer=r->Buffer;
    r->Irp->IoStatus.Status=STATUS_NOT_SUPPORTED;
    PIO_STACK_LOCATION stack=IoGetNextIrpStackLocation(r->Irp);
    stack->MajorFunction=IRP_MJ_DEVICE_CONTROL;stack->FileObject=file;
    stack->Parameters.DeviceIoControl.IoControlCode=ioctl;
    stack->Parameters.DeviceIoControl.InputBufferLength=input_bytes;
    stack->Parameters.DeviceIoControl.OutputBufferLength=output_bytes;
    *out=r;IoQueueWorkItem(r->Work,request_work,DelayedWorkQueue,r);return STATUS_SUCCESS;
}
BOOLEAN TgDockRequestCompleted(TG_DOCK_REQUEST *r)
{return r&&InterlockedCompareExchange(&r->Completed,0,0)!=0;}
BOOLEAN TgDockRequestSubmitted(TG_DOCK_REQUEST *r)
{return r&&InterlockedCompareExchange(&r->Submitted,0,0)!=0;}
NTSTATUS TgDockRequestWait(TG_DOCK_REQUEST *r,ULONG milliseconds,VOID *out,ULONG bytes)
{
    PAGED_CODE();
    if(!r||!out||bytes!=r->OutputBytes||milliseconds>1000)return STATUS_INVALID_PARAMETER;
    LARGE_INTEGER timeout={.QuadPart=-(LONGLONG)milliseconds*10000};
    NTSTATUS wait=KeWaitForSingleObject(&r->Done,Executive,KernelMode,FALSE,&timeout);
    if(wait!=STATUS_SUCCESS||!TgDockRequestCompleted(r)){
        if(milliseconds)TgDockRequestCancel(r);
        return wait==STATUS_TIMEOUT?STATUS_IO_TIMEOUT:wait==STATUS_SUCCESS?STATUS_DEVICE_PROTOCOL_ERROR:wait;
    }
    if(r->Status!=STATUS_SUCCESS)return NT_SUCCESS(r->Status)?STATUS_DEVICE_PROTOCOL_ERROR:r->Status;
    if(r->Information!=bytes)return STATUS_DEVICE_PROTOCOL_ERROR;
    RtlCopyMemory(out,r->Buffer,bytes);return STATUS_SUCCESS;
}
NTSTATUS TgDockRequestRelease(TG_DOCK_REQUEST **ptr)
{
    if(!ptr||!*ptr)return STATUS_SUCCESS;
    TG_DOCK_REQUEST *r=*ptr;if(!TgDockRequestCompleted(r))return STATUS_DEVICE_BUSY;
    *ptr=NULL;release(r);return STATUS_SUCCESS;
}
