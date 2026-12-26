/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_RESET_BACKEND_H
#define TG_GPU_RESET_BACKEND_H
#include "worker.h"
/* Wire values in TGDB v3. Restart runs at serialized PASSIVE, while dump
 * collection can interrupt it at any IRQL. Publish the site after its status. */
enum tg_gpu_restart_site {
    TgGpuRestartNone, TgGpuRestartGuard, TgGpuRestartRestoreResult,
    TgGpuRestartStopHw, TgGpuRestartFreeMem, TgGpuRestartStartHw,
    TgGpuRestartIoStatus, TgGpuRestartInitQueue, TgGpuRestartGate,
    TgGpuRestartArm, TgGpuRestartStartWorker, TgGpuRestartEpochUnhealthy,
    TgGpuRestartPreflight, TgGpuRestartFirmware
};
static inline NTSTATUS TgGpuRecordRestartFailure(TG_GPU_CONTEXT_ENGINE *e,
    enum tg_gpu_restart_site site,NTSTATUS status)
{
    InterlockedExchange(&e->DiagRestartStatus,status);
    InterlockedExchange(&e->DiagRestartSite,site);
    return status;
}
static inline VOID TgGpuBeginRestart(TG_GPU_CONTEXT_ENGINE *e)
{
    InterlockedExchange(&e->DiagRestartSite,TgGpuRestartNone);
    InterlockedExchange(&e->DiagRestartStatus,STATUS_SUCCESS);
    InterlockedExchange(&e->DiagRestartCleanup,STATUS_SUCCESS);
    InterlockedExchange(&e->DiagRestartPmcSampled,FALSE);
    InterlockedExchange(&e->DiagRestartPmcIntr,0);
}
/* Wire values in TGDB v4 and in TdrContract reset_adapter returns. Any status
 * ResetFromTimeout returns other than success is fatal (VIDEO_TDR_FAILURE),
 * and several of its steps report the same STATUS_DEVICE_BUSY. Record the
 * failing step beside the unchanged status; this never alters the result.
 * The two Deferred values are not failures of the reset: clamp and reset were
 * read back, the DDI returns success, and the site names what the GPU still
 * holds for RestartFromTimeout to resolve. They accompany a successful
 * return only, with the resident status STATUS_DEVICE_DATA_ERROR. */
enum tg_gpu_reset_site {
    TgGpuResetSiteNone, TgGpuResetSiteGuard, TgGpuResetSiteDockStop,
    TgGpuResetSiteDisarmIsr, TgGpuResetSiteVideoGate, TgGpuResetSiteVideoDispatch,
    TgGpuResetSiteVideoClose, TgGpuResetSiteBackend, TgGpuResetSiteBackendArgs,
    TgGpuResetSiteStopWorker, TgGpuResetSiteDispatchGate, TgGpuResetSiteWorkQueue,
    TgGpuResetSiteStopQueue, TgGpuResetSiteIsolate, TgGpuResetSiteDeferredRail,
    TgGpuResetSiteDeferredClock
};
static inline VOID TgGpuBeginReset(TG_GPU_CONTEXT_ENGINE *e)
{
    InterlockedExchange(&e->DiagResetSite,TgGpuResetSiteNone);
    InterlockedExchange(&e->DiagResetStatus,STATUS_SUCCESS);
}
static inline NTSTATUS TgGpuRecordResetFailure(TG_GPU_CONTEXT_ENGINE *e,
    enum tg_gpu_reset_site site,NTSTATUS status)
{
    InterlockedExchange(&e->DiagResetStatus,status);
    InterlockedExchange(&e->DiagResetSite,site);
    return status;
}
static inline BOOLEAN TgGpuResetSiteIsDeferral(enum tg_gpu_reset_site site)
{
    return site==TgGpuResetSiteDeferredRail || site==TgGpuResetSiteDeferredClock;
}
/* A successful reset that left a return for restart: same resident words,
 * holding the error the isolation step reported instead of the DDI status. */
static inline VOID TgGpuRecordResetDeferral(TG_GPU_CONTEXT_ENGINE *e,enum tg_gpu_reset_site site)
{
    InterlockedExchange(&e->DiagResetStatus,STATUS_DEVICE_DATA_ERROR);
    InterlockedExchange(&e->DiagResetSite,site);
}
/* Serialized PASSIVE lifetime, shared by the future adapter's global TDR DDIs
 * and the probe. Reset joins/detaches execution and proves isolation without
 * freeing its private backing. No GPU access is allowed during OS cleanup.
 * Restart owns cold initialization, preserves the graphics epoch and opens
 * admission only after the worker starts. Old contexts/roots stay lost.
 */
NTSTATUS TgGpuResetBackend(TG_GPU_CONTEXT_ENGINE *,TG_GPU_WORK_QUEUE *,TG_GPU_HARDWARE *,TG_GPU_WORKER *);
/* Same reset; on failure *Site names the backend step that returned it. On
 * success it is None, or a Deferred value when isolation was observed but the
 * rail or the saved clock image could not be returned. That record stays in
 * Hardware.Status.restore_result and refuses RestartBackend until
 * TgGpuResolveIsolatedHardware has resolved it. */
NTSTATUS TgGpuResetBackendEx(TG_GPU_CONTEXT_ENGINE *,TG_GPU_WORK_QUEUE *,TG_GPU_HARDWARE *,TG_GPU_WORKER *,
    enum tg_gpu_reset_site *Site);
/* With the OS scheduler idle, retain its root tables across a power cycle. */
NTSTATUS TgGpuSuspendBackend(TG_GPU_CONTEXT_ENGINE *,TG_GPU_WORK_QUEUE *,TG_GPU_HARDWARE *,TG_GPU_WORKER *);
/* One-way terminal teardown: bounded waits, no recovery handoff and no D0 wake. */
NTSTATUS TgGpuShutdownBackend(TG_GPU_CONTEXT_ENGINE *,TG_GPU_WORK_QUEUE *,TG_GPU_HARDWARE *,TG_GPU_WORKER *);
NTSTATUS TgGpuRestartBackend(TG_GPU_CONTEXT_ENGINE *,TG_GPU_WORK_QUEUE *,TG_GPU_HARDWARE *,TG_GPU_WORKER *,
    const struct tg_gpu_power_io *,UCHAR,const struct tg_gpu_gr_payload *);
/* Atomic restart variant: validates platform IoStatus and arms the stall fault
 * ISR while holding DispatchGate BEFORE starting the worker or opening admission.
 * When PreserveRoots is TRUE (suspended PagingOnly D0 wake), rollback uses
 * TgGpuSuspendBackend first so non-system roots survive a failed wake. */
NTSTATUS TgGpuRestartBackendEx(TG_GPU_CONTEXT_ENGINE *,TG_GPU_WORK_QUEUE *,TG_GPU_HARDWARE *,TG_GPU_WORKER *,
    const struct tg_gpu_power_io *,UCHAR,const struct tg_gpu_gr_payload *,
    const NTSTATUS *IoStatus,PVOID GpuRegisters,PVOID LicRegisters,BOOLEAN PreserveRoots);
#endif
