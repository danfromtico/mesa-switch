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
#define TAG 0x44674754u

/* Symbol for offline kernel dumps. Add/Remove own the pointer's lifetime. */
TG_GPU_ADAPTER *volatile g_TgGpuAdapterForDump;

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
    status=TgGpuCreateTableSegment(&a->Engine.Dxgk,TG_GPU_EXPLICIT_TABLE_SEGMENT,
                                   TG_GPU_ADAPTER_TABLE_BYTES,&a->Tables);
    if(!NT_SUCCESS(status))goto fail;
    status=TgGpuInitializeContextEngine(&a->Engine,dxgk,&a->Tables);
    if(!NT_SUCCESS(status))goto fail;
    a->EngineReady=TRUE;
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
