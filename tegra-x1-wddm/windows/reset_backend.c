/* SPDX-License-Identifier: MIT */
#include "reset_backend.h"
#include "../platform/t214_resources.h"

/* tg_gpu_power_down proves PMC clamp and CAR reset before releasing the rail.
 * If only that final release failed (at terminal shutdown because its provider
 * is already in D3; during a TDR for any provider or bus error), a second
 * local readback can finish the isolation without claiming that the rail was
 * released. Power.owned and Status.restore_result remain as the
 * unresolved-rail record; every other failure retains the original status. */
static BOOLEAN isolation_readback(TG_GPU_HARDWARE *h)
{
    if(!h->GpuOwned || !h->Io.read32)return FALSE;
    const UINT32 clamp=h->Io.read32(h->Io.context,0x7000e6d4u);
    const UINT32 reset=h->Io.read32(h->Io.context,0x6000628cu);
    return clamp!=UINT32_MAX && reset!=UINT32_MAX && (clamp&1u) && (reset&0x01000000u);
}
static NTSTATUS shutdown_hardware(TG_GPU_HARDWARE *h)
{
    NTSTATUS status=TgGpuIsolateHardware(h);
    TG_GPU_CONTEXT_ENGINE *e;KIRQL irql;BOOLEAN advance;
    if(status!=STATUS_DEVICE_DATA_ERROR || !h)return status;
    const UINT32 clock=h->Status.restore_result>>16;
    if((h->Status.restore_result&0xffffu)!=TG_GPU_POWER_PMIC_ERROR ||
       (clock && clock!=TG_GPU_CLOCK_READBACK_ERROR) ||
       !h->Power.owned || h->Power.ready || !h->Power.release_pending || !h->Engine ||
       !isolation_readback(h))return status;
    e=h->Engine;
    advance=!h->Isolated;
    h->Ready=FALSE;h->Isolated=TRUE;
    h->Clock.owned=h->Clock.running=false;h->Execution.owned=false;
    if(advance) {
        KeAcquireSpinLock(&e->Lock,&irql);
        e->UserdBar1Ready=FALSE;
        if(!++e->GraphicsGeneration)++e->GraphicsGeneration;
        KeReleaseSpinLock(&e->Lock,irql);
    }
    return STATUS_SUCCESS;
}

/* ResetFromTimeout answers one question: has the GPU stopped touching memory?
 * Any other status is fatal. Once clamp and reset have been read back, what
 * can still be wrong is something the GPU borrowed and did not give back:
 *   - its rail: isolated exactly as above, and still claimed;
 *   - its saved clock-register image: those registers are inside the reset.
 * Neither changes the answer, so neither fails the reset. Both stay recorded
 * in Status.restore_result, which refuses restart until
 * TgGpuResolveIsolatedHardware has returned the rail and seen the GPU still
 * in reset. *deferred names which one; a missing proof is still a failure. */
static NTSTATUS reset_hardware(TG_GPU_HARDWARE *h,enum tg_gpu_reset_site *deferred)
{
    /* IsolateHardware skips the hardware when a previous reset already
     * isolated it. Do not accept that cached proof after a lost readback.
     * The pending rail path performs this check in shutdown_hardware. */
    const BOOLEAN recheck=h->Isolated && h->GpuOwned && !h->Power.owned;
    NTSTATUS status=shutdown_hardware(h);
    if(recheck && (status==STATUS_SUCCESS || status==STATUS_DEVICE_DATA_ERROR) &&
       !isolation_readback(h))return STATUS_DEVICE_DATA_ERROR;
    if(NT_SUCCESS(status)) {
        if(h->Isolated && h->Power.owned && deferred)*deferred=TgGpuResetSiteDeferredRail;
        return status;
    }
    if(status!=STATUS_DEVICE_DATA_ERROR || !h->Isolated || !h->GpuOwned || h->Power.owned ||
       h->Status.restore_result!=((UINT32)TG_GPU_CLOCK_READBACK_ERROR<<16))return status;
    if(deferred)*deferred=TgGpuResetSiteDeferredClock;
    return STATUS_SUCCESS;
}

/* Name the step behind a returned status; the status itself is unchanged. */
static NTSTATUS backend_failed(enum tg_gpu_reset_site *failed,enum tg_gpu_reset_site site,NTSTATUS status)
{
    if(failed)*failed=site;
    return status;
}
static NTSTATUS isolate_backend(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_WORK_QUEUE *q,
    TG_GPU_HARDWARE *h,TG_GPU_WORKER *w,BOOLEAN reset,BOOLEAN shutdown,
    enum tg_gpu_reset_site *failed)
{
    KIRQL irql,engine_irql;NTSTATUS status;LIST_ENTRY *link;
    PAGED_CODE();
    if(!e || !q || !h || !w || !e->Commands.Handle ||
       (h->Engine && h->Engine!=e) || (q->Engine && q->Engine!=e) ||
       (w->Thread && (w->Queue!=q || w->Hardware!=h)))
        return backend_failed(failed,TgGpuResetSiteBackendArgs,STATUS_INVALID_PARAMETER);
    KeAcquireSpinLock(&q->Lock,&irql);
    if(!reset && !shutdown && q->Engine && (q->Current.Engine || !IsListEmpty(&q->Pending))) {
        KeReleaseSpinLock(&q->Lock,irql);
        return backend_failed(failed,TgGpuResetSiteWorkQueue,STATUS_DEVICE_BUSY);
    }
    q->Paused=TRUE;
    KeAcquireSpinLock(&e->Lock,&engine_irql);e->Resetting=TRUE;
    if(shutdown)e->ShutdownFinal=TRUE;
    if(reset && !e->RecoveryPending){e->RecoveryPending=TRUE;e->RecoveryStatus=STATUS_IO_TIMEOUT;}
    KeReleaseSpinLock(&e->Lock,engine_irql);KeReleaseSpinLock(&q->Lock,irql);
    /* Close DVFS admission before joining its sole worker. A failed join
     * retains hardware ownership and leaves DVFS closed for the next reset. */
    InterlockedExchange(&h->Dvfs.Configured,0);
    TgGpuStopFaultWork(e);
    if(q->Engine)(VOID)KeSetEvent(&q->Stop,IO_NO_INCREMENT,FALSE);
    /* Never join while holding DispatchGate: a waking worker may be waiting
     * for it. Resetting also suppresses a late worker recovery notification.
     * Stop/TDR and terminal teardown all retain ownership on wait failure. */
    status=TgGpuStopWorker(w);
    if(!NT_SUCCESS(status))return backend_failed(failed,TgGpuResetSiteStopWorker,status);
    if(q->Engine) {
        /* Cleanup bypasses the cancellation event it just signaled, but still
         * has a deadline. It cannot reset/free a live mutex owner's objects. */
        status=TgGpuWaitForGate(&q->DispatchGate,NULL);
        if(status!=STATUS_SUCCESS)
            return backend_failed(failed,TgGpuResetSiteDispatchGate,
                status==STATUS_IO_TIMEOUT?STATUS_DEVICE_BUSY:status);
        if(reset && TgGpuIsFaultLatched(&e->FaultIsr)) {
            TG_GPU_FAULT_ISR_EVENT details={0};
            if(TgGpuCaptureFaultDetails(&e->FaultIsr,&h->Io,&h->Power,&details)) {
                KeAcquireSpinLock(&e->Lock,&engine_irql);
                details.AdapterLuid=e->AdapterLuid;
                e->Channel.fifo_interrupt=details.FifoIntr;
                e->Channel.mmu_fault=details.MmuFaultMask;
                e->Channel.pbdma_interrupt=details.Pbdma0;
                e->Channel.pbdma_interrupt_1=details.Pbdma1;
                KeReleaseSpinLock(&e->Lock,engine_irql);
                TgGpuTraceFaultIsr(&details);
                /* Emit Event 10 v2 for every additional set MMU fault ID (B08). */
                const ULONG mmu_count=TgGpuGetCapturedMmuEntryCount(&e->FaultIsr,(LONG)details.Epoch);
                for(ULONG i=1;i<mmu_count;++i) {
                    TG_GPU_MMU_FAULT_ENTRY mmu={0};
                    if(TgGpuGetCapturedMmuEntry(&e->FaultIsr,(LONG)details.Epoch,i,&mmu)) {
                        TG_GPU_FAULT_ISR_EVENT extra=details;
                        extra.FaultId=mmu.Id;
                        extra.FaultInst=mmu.Inst;
                        extra.FaultAddrLo=mmu.AddrLo;
                        extra.FaultAddrHi=mmu.AddrHi;
                        extra.FaultInfo=mmu.Info;
                        TgGpuTraceFaultIsr(&extra);
                    }
                }
            }
        }
        if(reset)TgGpuTraceResetWork(q,&h->Io,&h->Power);
        enum tg_gpu_reset_site site=TgGpuResetSiteWorkQueue;
        status=TgGpuResetWorkQueue(q,&h->Io,&h->Power,&h->Clock);
        if(NT_SUCCESS(status)) {
            site=TgGpuResetSiteStopQueue;
            status=TgGpuStopWorkQueue(q);
        }
        (VOID)KeReleaseMutex(&q->DispatchGate,FALSE);
        if(!NT_SUCCESS(status))return backend_failed(failed,site,status);
    }
    if(!h->Engine)
        return h->Isolated?STATUS_SUCCESS:
            backend_failed(failed,TgGpuResetSiteIsolate,STATUS_DEVICE_NOT_READY);
    status=shutdown?shutdown_hardware(h):reset?reset_hardware(h,failed):TgGpuIsolateHardware(h);
    if(!NT_SUCCESS(status))return backend_failed(failed,TgGpuResetSiteIsolate,status);
    KeAcquireSpinLock(&e->Lock,&irql);
    for(link=e->Contexts.Flink;link!=&e->Contexts;link=link->Flink) {
        TG_GPU_CONTEXT *c=CONTAINING_RECORD(link,TG_GPU_CONTEXT,Link);
        const BOOLEAN system_paging=c->Flags.SystemContext && c->Flags.VirtualAddressing &&
            !c->Flags.GdiContext && !c->Closing && !c->References &&
            c->Device && !c->Device->Closing && c->Device->Process &&
            !c->Device->Process->Closing && c->Device->Process->Flags.SystemProcess;
        if(shutdown || (reset && !system_paging)) {
            /* TDR may evict roots; terminal shutdown retires every root. */
            c->Root.Valid=FALSE;c->RootStatus=STATUS_DEVICE_NOT_READY;
        } else {
            /* The system paging device survives adapter recovery. Its root
             * is the authoritative OS binding, updated by SetRootPageTable
             * when moved/resized; never revive a failed binding from a saved
             * descriptor. Resetting/RecoveryPending still block execution
             * through OS cleanup and cold startup. Only its private image
             * must be rebuilt from the new hardware generation's template.
             * Suspend retains its existing paging-only behavior. */
            c->GraphicsGeneration=0;
        }
    }
    KeReleaseSpinLock(&e->Lock,irql);return STATUS_SUCCESS;
}

NTSTATUS TgGpuResetBackendEx(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_WORK_QUEUE *q,
    TG_GPU_HARDWARE *h,TG_GPU_WORKER *w,enum tg_gpu_reset_site *failed)
{
    if(failed)*failed=TgGpuResetSiteNone;
    TgGpuTraceExecutionState(e,TgGpuExecutionResetBegin,STATUS_PENDING,0,NULL);
    NTSTATUS status=isolate_backend(e,q,h,w,TRUE,FALSE,failed);
    TgGpuTraceExecutionState(e,TgGpuExecutionResetEnd,status,0,NULL);
    return status;
}
NTSTATUS TgGpuResetBackend(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_WORK_QUEUE *q,
    TG_GPU_HARDWARE *h,TG_GPU_WORKER *w)
{
    return TgGpuResetBackendEx(e,q,h,w,NULL);
}

NTSTATUS TgGpuSuspendBackend(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_WORK_QUEUE *q,
    TG_GPU_HARDWARE *h,TG_GPU_WORKER *w)
{
    if (!e || !e->PagingOnly) return STATUS_NOT_SUPPORTED;
    return isolate_backend(e,q,h,w,FALSE,FALSE,NULL);
}

NTSTATUS TgGpuShutdownBackend(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_WORK_QUEUE *q,
    TG_GPU_HARDWARE *h,TG_GPU_WORKER *w)
{
    return isolate_backend(e,q,h,w,FALSE,TRUE,NULL);
}
NTSTATUS TgGpuRestartBackendEx(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_WORK_QUEUE *q,
    TG_GPU_HARDWARE *h,TG_GPU_WORKER *w,const struct tg_gpu_power_io *io,
    UCHAR address,const struct tg_gpu_gr_payload *firmware,
    const NTSTATUS *io_status,PVOID gpu_regs,PVOID lic_regs,BOOLEAN preserve_roots)
{
    struct tg_gpu_power_io next_io;KIRQL irql,engine_irql;NTSTATUS status,cleanup;
    BOOLEAN arm_attempted=FALSE,armed=FALSE;LONG armed_epoch=0;
    PAGED_CODE();
    if(!e)return STATUS_INVALID_DEVICE_STATE;
    TgGpuBeginRestart(e);
    if(!q || !h || !w || !io || !firmware || !e->Resetting || e->ShutdownFinal ||
       !h->Isolated || h->Power.owned || w->Thread || q->Engine ||
       (h->Engine && h->Engine!=e))
        return TgGpuRecordRestartFailure(e,TgGpuRestartGuard,STATUS_INVALID_DEVICE_STATE);
    if(h->Status.restore_result)
        return TgGpuRecordRestartFailure(e,TgGpuRestartRestoreResult,STATUS_DEVICE_DATA_ERROR);
    next_io=*io; /* io may point into h, which cold StartHardware clears. */
    status=TgGpuStopHardware(h);
    if(!NT_SUCCESS(status))return TgGpuRecordRestartFailure(e,TgGpuRestartStopHw,status);
    status=TgGpuFreePrivateMemory(&e->Dxgk,&e->Graphics.Memory);
    if(!NT_SUCCESS(status))return TgGpuRecordRestartFailure(e,TgGpuRestartFreeMem,status);
    e->Graphics.ImageBytes=0;
    /* Isolation and detached queue/worker are prerequisites for reusing the
     * private command backing. This never initializes an expected fence. */
    RtlZeroMemory(e->Commands.CpuAddress,e->Commands.Bytes);KeMemoryBarrier();
    RtlZeroMemory(&e->Channel,sizeof(e->Channel));
    enum tg_gpu_restart_site site=TgGpuRestartStartHw;
    status=TgGpuStartHardware(h,e,&next_io,address,firmware);
    if(!NT_SUCCESS(status))goto fail;
    if(io_status && !NT_SUCCESS(*io_status)) {
        site=TgGpuRestartIoStatus;
        status=*io_status;
        goto fail;
    }
    site=TgGpuRestartInitQueue;
    status=TgGpuInitializeWorkQueue(q,e);if(!NT_SUCCESS(status))goto fail;
    site=TgGpuRestartGate;
    status=TgGpuWaitForGate(&q->DispatchGate,NULL);
    if(status!=STATUS_SUCCESS)goto fail;
    /* Validate IoStatus and arm the stall ISR BEFORE starting the worker or
     * releasing RecoveryPending/Resetting, so no submit can race an unarmed
     * or failed restart epoch. */
    if(gpu_regs && lic_regs) {
        site=TgGpuRestartArm;
        /* Powered cold-start snapshot, before the arm callback clears benign
         * RUNLIST/ENGINE_EVENT sources. Real stall sources stay with the ISR. */
        ULONG pmc=h->Io.read32(h->Io.context,T214_GPU_REG_BASE+TG_GPU_PMC_INTR_0);
        InterlockedExchange(&e->DiagRestartPmcIntr,(LONG)pmc);
        InterlockedExchange(&e->DiagRestartPmcSampled,TRUE);
        if(io_status && !NT_SUCCESS(*io_status)) {
            site=TgGpuRestartIoStatus;
            status=*io_status;
        } else if(pmc==MAXULONG)status=STATUS_DEVICE_DATA_ERROR;
        else {
            arm_attempted=TRUE;
            status=TgGpuArmFaultIsr(&e->FaultIsr,&e->Dxgk,gpu_regs,lic_regs);
        }
        if(NT_SUCCESS(status)) {
            armed=TRUE;
            armed_epoch=TgGpuCurrentFaultEpoch(&e->FaultIsr);
        }
    }
    if(NT_SUCCESS(status)) {
        site=TgGpuRestartStartWorker;
        status=TgGpuStartWorker(w,q,h);
    }
    if(NT_SUCCESS(status)) {
        KeAcquireSpinLock(&q->Lock,&irql);KeAcquireSpinLock(&e->Lock,&engine_irql);
        if(armed && !TgGpuFaultEpochHealthy(&e->FaultIsr,armed_epoch)) {
            /* A new stall fault latched between ArmFaultIsr and releasing
             * Resetting (AB06). Keep Resetting/RecoveryPending asserted and
             * fail this restart so the fault cannot be swallowed. */
            site=TgGpuRestartEpochUnhealthy;
            status=STATUS_DEVICE_DATA_ERROR;
        } else {
            e->RecoveryPending=e->RecoveryNotified=e->RecoverySending=e->Resetting=FALSE;
            e->RecoveryActiveToken=0;
            e->RecoveryStatus=STATUS_SUCCESS;
        }
        KeReleaseSpinLock(&e->Lock,engine_irql);KeReleaseSpinLock(&q->Lock,irql);
    }
    (VOID)KeReleaseMutex(&q->DispatchGate,FALSE);
    if(NT_SUCCESS(status))return status;
fail:
    TgGpuRecordRestartFailure(e,site,status);
    if(arm_attempted) {
        /* A failed arm can still own partially restored delivery masks. */
        NTSTATUS disarm=TgGpuDisarmFaultIsr(&e->FaultIsr,&e->Dxgk,
            h->Power.owned && h->Power.ready);
        if(!NT_SUCCESS(disarm)) {
            InterlockedExchange(&e->DiagRestartCleanup,disarm);
            return status; /* Still armed. Retain the queue, memory and rail. */
        }
    }
    cleanup=(preserve_roots && e->PagingOnly)?
        TgGpuSuspendBackend(e,q,h,w):
        TgGpuResetBackend(e,q,h,w);
    if(cleanup==STATUS_DEVICE_BUSY)
        cleanup=TgGpuResetBackend(e,q,h,w);
    /* A cleanup reset that isolated the GPU but left a return for the next
     * restart keeps reporting that error here, as it did when it failed. */
    if(cleanup==STATUS_SUCCESS && h->Status.restore_result)cleanup=STATUS_DEVICE_DATA_ERROR;
    InterlockedExchange(&e->DiagRestartCleanup,cleanup);
    return status;
}
NTSTATUS TgGpuRestartBackend(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_WORK_QUEUE *q,
    TG_GPU_HARDWARE *h,TG_GPU_WORKER *w,const struct tg_gpu_power_io *io,
    UCHAR address,const struct tg_gpu_gr_payload *firmware)
{
    return TgGpuRestartBackendEx(e,q,h,w,io,address,firmware,NULL,NULL,NULL,FALSE);
}
