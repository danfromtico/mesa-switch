/* SPDX-License-Identifier: MIT
 * WDDM lifecycle follows Microsoft's render/compute-only samples and WDK.
 * Retain the POST display/power policy. Resource-only StartDevice performs no
 * GPU MMIO; the explicit hardware hookup delegates GPU ownership to hardware.c.
 */
#include "adapter.h"
#include "dxgk_interface.h"
#include "allocation.h"
#include "query.h"
#include "submit_ddi.h"
#include "memory_policy.h"
#define TAG 0x44674754u
C_ASSERT(TG_GPU_ADAPTER_TABLE_BYTES==TG_GPU_BASE_TABLE_COUNT*TG_GPU_TABLE_BYTES);

/* Symbol for offline kernel dumps. Add/Remove own the pointer's lifetime. */
TG_GPU_ADAPTER *volatile g_TgGpuAdapterForDump;

/* RAM known to the memory manager (ntddk.h), or 0 when it is unavailable. */
static UINT64 physical_memory(VOID)
{
    PPHYSICAL_MEMORY_RANGE ranges;UINT64 total=0;
    PAGED_CODE();
    ranges=MmGetPhysicalMemoryRanges();
    if(!ranges)return 0;
    for(const PHYSICAL_MEMORY_RANGE *r=ranges;r->BaseAddress.QuadPart || r->NumberOfBytes.QuadPart;++r) {
        const UINT64 bytes=(UINT64)r->NumberOfBytes.QuadPart;
        total=bytes>~(UINT64)0-total?~(UINT64)0:total+bytes;
    }
    ExFreePool(ranges);
    return total;
}
/* The memory manager's \KernelObjects\LowMemoryCondition standard event,
 * referenced; NULL when it cannot be opened. No handle is retained. */
static PKEVENT open_low_memory(VOID)
{
    UNICODE_STRING name;HANDLE handle=NULL;PKEVENT event;
    PAGED_CODE();
    RtlInitUnicodeString(&name,L"\\KernelObjects\\LowMemoryCondition");
    event=IoCreateNotificationEvent(&name,&handle);
    if(!event)return NULL;
    ObfReferenceObject(event);
    (VOID)ZwClose(handle);
    return event;
}
/* Size the ordinary working set from RAM and reserve its page tables. Growth
 * needs the OS low-memory signal and the larger contiguous pool; without
 * either, the legacy 512 MiB working set and 128 tables remain. On success
 * *low is referenced exactly when the working set exceeds 512 MiB; on failure
 * nothing is retained. */
static NTSTATUS reserve_tables(TG_GPU_ADAPTER *a,UINT64 physical,UINT64 *working_set,PKEVENT *low)
{
    NTSTATUS status;PKEVENT event=NULL;
    UINT64 w=tg_gpu_working_set_bytes(physical);
    PAGED_CODE();
    if(w>TG_GPU_MEMORY_BUDGET_BYTES && !(event=open_low_memory()))
        w=TG_GPU_MEMORY_BUDGET_BYTES;
    status=TgGpuCreateTableSegment(&a->Engine.Dxgk,TG_GPU_EXPLICIT_TABLE_SEGMENT,
                                   (SIZE_T)tg_gpu_table_pool_bytes(w),&a->Tables);
    if(w>TG_GPU_MEMORY_BUDGET_BYTES && !a->Tables.Memory.Handle &&
       (status==STATUS_NO_MEMORY || status==STATUS_INSUFFICIENT_RESOURCES)) {
        w=TG_GPU_MEMORY_BUDGET_BYTES;
        status=TgGpuCreateTableSegment(&a->Engine.Dxgk,TG_GPU_EXPLICIT_TABLE_SEGMENT,
                                       TG_GPU_ADAPTER_TABLE_BYTES,&a->Tables);
    }
    if(event && (!NT_SUCCESS(status) || w<=TG_GPU_MEMORY_BUDGET_BYTES)) {
        ObfDereferenceObject(event);event=NULL;
    }
    *working_set=NT_SUCCESS(status)?w:0;*low=event;
    return status;
}
/* TgGpuInitializeContextEngine zeroed these; publish before any allocation DDI. */
static VOID publish_memory_policy(TG_GPU_CONTEXT_ENGINE *e,UINT64 physical,UINT64 working_set,PKEVENT low)
{
    KIRQL irql;
    KeAcquireSpinLock(&e->Lock,&irql);
    e->PhysicalMemoryBytes=physical;e->WorkingSetBytes=working_set;e->LowMemory=low;
    KeReleaseSpinLock(&e->Lock,irql);
}
/* After the context engine stopped: no allocation can be admitted. */
static VOID close_memory_policy(TG_GPU_CONTEXT_ENGINE *e)
{
    KIRQL irql;PKEVENT event;
    KeAcquireSpinLock(&e->Lock,&irql);
    event=e->LowMemory;e->LowMemory=NULL;e->WorkingSetBytes=0;
    KeReleaseSpinLock(&e->Lock,irql);
    if(event)ObfDereferenceObject(event);
}

static BOOLEAN mapped(const TG_GPU_ADAPTER *a)
{
    if(a->Resources.LicMapping || a->Resources.DisplayRegisters || a->Resources.SpeedoRevisionMapping ||
       a->Resources.DsiRegisters || a->Resources.BoardIdentity)return TRUE;
    for(UINT i=0;i<TgGpuApertureCount;++i)if(a->Resources.Mapping[i])return TRUE;
    for(UINT i=0;i<TgNvdecApertureCount;++i)if(a->Resources.NvdecMapping[i])return TRUE;
    for(UINT i=0;i<TgDockApertureCount;++i)if(a->Resources.DockMapping[i])return TRUE;
    return FALSE;
}
NTSTATUS APIENTRY TgGpuDdiAddDevice(PDEVICE_OBJECT physical,PVOID *out)
{
    TG_GPU_ADAPTER *a;
    PAGED_CODE();
    if(!physical || !out)return STATUS_INVALID_PARAMETER;
    *out=NULL;
    a=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*a),TAG);
    if(!a)return STATUS_NO_MEMORY;
    a->PhysicalDevice=physical;
    TgGpuInitializeContextLifetime(&a->Engine);
    NTSTATUS status=TgGpuCreateFaultWork(&a->Engine,physical);
    if(!NT_SUCCESS(status)){ExFreePoolWithTag(a,TAG);return status;}
    TgGpuDockInitialize(a);
    KeInitializeMutex(&a->Brightness.Gate,0);
    a->Brightness.Stopping=TRUE;
    TgGpuRecordStartup(a,TgGpuStartupAdded,STATUS_SUCCESS);
    InterlockedExchangePointer((PVOID volatile *)&g_TgGpuAdapterForDump,a);
    *out=a;
    return STATUS_SUCCESS;
}
NTSTATUS APIENTRY TgGpuDdiStopDevice(PVOID context)
{
    TG_GPU_ADAPTER *a=context;NTSTATUS status;
    PAGED_CODE();
    if(!a)return STATUS_INVALID_PARAMETER;
    status=TgGpuDockStop(a);
    if(status!=STATUS_SUCCESS)return status;
    status=TgGpuBrightnessStop(a);
    if(!NT_SUCCESS(status))return status;
    if(a->State==TgGpuAdapterAdded)return STATUS_SUCCESS;
    a->State=TgGpuAdapterStopping;
    status=TgGpuDisarmFaultIsr(&a->Engine.FaultIsr,&a->Engine.Dxgk,
        a->Hardware.Power.owned && a->Hardware.Power.ready);
    if(!NT_SUCCESS(status))return status;
    if(a->EngineReady) {
        KIRQL irql;
        KeAcquireSpinLock(&a->Engine.Lock,&irql);
        a->Engine.Stopping=TRUE;a->Engine.AdapterIdentityReady=FALSE;
        KeReleaseSpinLock(&a->Engine.Lock,irql);
    }
    TgGpuStopFaultWork(&a->Engine);
    if(a->QueueReady)TgGpuPauseWorkQueue(&a->Queue);
    status=TgNvdecAdapterStop(a);
    if(status!=STATUS_SUCCESS)return status;
    status=TgGpuStopWorker(&a->Worker);
    if(!NT_SUCCESS(status))return status;
    if(a->QueueReady) {
        /* Like TDR, drain the PASSIVE dispatch gate before a queue reset
         * can isolate the rail. Calibration holds it only across three PRI reads. */
        status=TgGpuWaitForGate(&a->Queue.DispatchGate,NULL);
        if(status!=STATUS_SUCCESS)return status;
        status=TgGpuResetWorkQueue(&a->Queue,&a->Hardware.Io,&a->Hardware.Power,&a->Hardware.Clock);
        if(NT_SUCCESS(status)) status=TgGpuStopWorkQueue(&a->Queue);
        (VOID)KeReleaseMutex(&a->Queue.DispatchGate,FALSE);
        if(!NT_SUCCESS(status))return status;
        a->QueueReady=FALSE;
    }
    if(a->Hardware.Engine) {
        status=TgGpuStopHardware(&a->Hardware);
        if(!NT_SUCCESS(status))return status;
    }
    status=TgGpuClosePlatform(&a->Platform);
    if(!NT_SUCCESS(status))return status;
    if(a->EngineReady) {
        status=TgGpuStopContextEngine(&a->Engine);
        if(!NT_SUCCESS(status))return status;
        a->EngineReady=FALSE;
    }
    close_memory_policy(&a->Engine);
    if(a->Tables.Memory.Handle) {
        status=TgGpuDestroyTableSegment(&a->Engine.Dxgk,&a->Tables);
        if(!NT_SUCCESS(status))return status;
    }
    /* Capture real hardware clamp/reset proof while apertures are still mapped
     * so RemoveDevice never fabricates isolation when reset=0 or clamp=0 (A05). */
    TgGpuPlatformRefreshIsolation(&a->Platform,&a->Resources);
    status=TgGpuReleaseResources(&a->Engine.Dxgk,&a->Resources);
    if(!NT_SUCCESS(status))return status;
    a->Panel.ChildReported=FALSE;
    a->Dock.Reported=FALSE;a->Dock.Notified=FALSE;
    InterlockedExchange(&a->Dock.NotifyReady,FALSE);
    a->State=TgGpuAdapterAdded;
    return STATUS_SUCCESS;
}
NTSTATUS APIENTRY TgGpuDdiStartDevice(PVOID context,DXGK_START_INFO *start,
    DXGKRNL_INTERFACE *dxgk,ULONG *sources,ULONG *children)
{
    TG_GPU_ADAPTER *a=context;NTSTATUS status,cleanup;
    UINT64 physical,working_set;PKEVENT low=NULL;
    PAGED_CODE();
    ULONG bytes=TgGpuDxgkInterfaceBytes(dxgk);
    if(!a || !start || !sources || !children || !bytes ||
       !dxgk->DxgkCbGetDeviceInformation || !dxgk->DxgkCbMapMemory || !dxgk->DxgkCbUnmapMemory ||
       !dxgk->DxgkCbAcquireHandleData || !dxgk->DxgkCbReleaseHandleData)
        return STATUS_INVALID_PARAMETER;
    if(a->State!=TgGpuAdapterAdded || a->EngineReady || a->QueueReady || a->Hardware.Engine ||
       a->Worker.Thread || a->Dock.Thread || a->Platform.Bridge || a->Platform.Resources ||
       a->Tables.Memory.Handle || mapped(a))return STATUS_INVALID_DEVICE_STATE;
    *sources=*children=0; /* Render only; retain the existing POST display. */
    a->State=TgGpuAdapterStarting;
    TgGpuCopyDxgkInterface(&a->Engine.Dxgk,dxgk,bytes);
    status=TgGpuAcquireResources(&a->Engine.Dxgk,&a->Resources);
    if(!NT_SUCCESS(status))goto fail;
    if(!a->Resources.LicMapping) {status=STATUS_DEVICE_CONFIGURATION_ERROR;goto fail;}
    physical=physical_memory();
    status=reserve_tables(a,physical,&working_set,&low);
    if(!NT_SUCCESS(status))goto fail;
    status=TgGpuInitializeContextEngine(&a->Engine,dxgk,&a->Tables);
    if(!NT_SUCCESS(status))goto fail;
    a->EngineReady=TRUE;
    publish_memory_policy(&a->Engine,physical,working_set,low);low=NULL;
    a->Engine.DockScanout=a->Resources.DockAvailable;
    a->Engine.NvdecInfo=a->Resources.NvdecInfo;
    a->Engine.NvdecClients=a->Resources.NvdecClients;
    status=TgGpuInitializeWorkQueue(&a->Queue,&a->Engine);
    if(!NT_SUCCESS(status))goto fail;
    a->QueueReady=TRUE;
    /* This publishes OS identity only. It must not claim a native submission
     * path until the hardware worker, paging and recovery DDIs are connected.
     */
    a->Engine.AdapterLuid=start->AdapterLuid;a->Engine.AdapterIdentityReady=TRUE;
    a->State=TgGpuAdapterReady;
    return STATUS_SUCCESS;
fail:
    if(low)ObfDereferenceObject(low);
    cleanup=TgGpuDdiStopDevice(a);
    return NT_SUCCESS(cleanup)?status:cleanup;
}
NTSTATUS APIENTRY TgGpuDdiRemoveDevice(PVOID context)
{
    TG_GPU_ADAPTER *a=context;
    PAGED_CODE();
    if(!a)return STATUS_INVALID_PARAMETER;
    if(a->State!=TgGpuAdapterAdded || a->EngineReady || a->QueueReady ||
       a->Worker.Thread || a->Dock.Thread || a->Platform.Bridge || a->Platform.Resources ||
       a->Hardware.Engine || a->Tables.Memory.Handle || mapped(a) || a->Brightness.References)
        return STATUS_DEVICE_BUSY;
    /* Hand off any unresolved PMIC rail claim using only real hardware-verified
     * clamp/reset isolation proof captured prior to resource unmap (A05 / T7). */
    TgGpuHandOffUnresolvedRail(&a->Platform,a->Platform.PreservedGpuIsolated);
    (VOID)TgGpuRetryUnresolvedRailRelease();
    InterlockedCompareExchangePointer((PVOID volatile *)&g_TgGpuAdapterForDump,NULL,a);
    TgGpuDestroyFaultWork(&a->Engine);
    ExFreePoolWithTag(a,TAG);return STATUS_SUCCESS;
}
NTSTATUS TgGpuStartAdapterHardware(TG_GPU_ADAPTER *a,const struct tg_gpu_power_io *io,
    UCHAR address,const struct tg_gpu_gr_payload *firmware)
{
    NTSTATUS status,cleanup;
    PAGED_CODE();
    if(!a || a->State!=TgGpuAdapterReady || !a->EngineReady || !a->QueueReady ||
       a->Hardware.Engine || a->Engine.HardwareOwner)
        return STATUS_INVALID_DEVICE_STATE;
    status=TgGpuStartHardware(&a->Hardware,&a->Engine,io,address,firmware);
    if(NT_SUCCESS(status) || !a->Hardware.Engine)return status;
    cleanup=TgGpuDdiStopDevice(a);
    return NT_SUCCESS(cleanup)?status:cleanup;
}
void TgGpuRegisterAdapterDdis(DRIVER_INITIALIZATION_DATA *d)
{
    d->DxgkDdiAddDevice=TgGpuDdiAddDevice;d->DxgkDdiStartDevice=TgGpuDdiStartDevice;
    d->DxgkDdiStopDevice=TgGpuDdiStopDevice;d->DxgkDdiRemoveDevice=TgGpuDdiRemoveDevice;
    TgGpuRegisterContextDdis(d);TgGpuRegisterAllocationDdis(d);TgGpuRegisterQueryDdi(d);
    TgGpuRegisterSubmissionDdi(d);
    TgGpuRegisterResetDdis(d);
}
