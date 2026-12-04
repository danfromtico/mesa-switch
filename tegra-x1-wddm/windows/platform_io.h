/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_PLATFORM_IO_H
#define TG_GPU_PLATFORM_IO_H
#include "resources.h"
#include "pmic.h"
#include "../platform/t214_power.h"
struct tg_platform_wait;
typedef struct _TG_GPU_PLATFORM {
    const TG_GPU_RESOURCES *Resources; /* borrowed through hardware retirement */
    KSPIN_LOCK HandleLock, SignalLock;
    HANDLE Bridge;
    PVOID FileObject;
    PVOID OwnerDevice;
    PVOID PnpNotify;
    PVOID RailState; /* Refcounted nonpaged state shared safely with async IRP completions. */
    struct tg_platform_wait *EventWait;
    PRKEVENT EventSignal; /* PnP wake, protected by HandleLock until worker join */
    BOOLEAN HandshakeExpired; /* binding-scoped, reset on detach */
    BOOLEAN EvtStopping, EventRejected; /* negative capability for ProviderGeneration */
    ULONG BridgeEpoch;
    ULONG ProviderGeneration; /* retires the vote namespace on completed removal */
    ULONG ClaimEpoch;
    NTSTATUS IoStatus;
    NTSTATUS LastAbandonStatus;
    ULONG AbandonFailureCount;
    UCHAR LastPmicAddress;
    BOOLEAN EmcRailOwner,RailClaimed,RailOwnershipUncertain,PreservedGpuIsolated;
    BOOLEAN QueryRemove,NeedReclaim,Initialized,Opening,Closing;
} TG_GPU_PLATFORM;

/* Open/Close and requests have a serialized adapter lifetime. PnP callbacks
 * can run concurrently; HandleLock and BridgeEpoch protect publication.
 * DriverObject registration enables TargetDeviceChange PnP unbind and
 * IoSetCompletionRoutineEx unload-safe IRP completions on the adapter FDO. */
VOID TgGpuSetPlatformDriverObject(PVOID DriverObject);
NTSTATUS TgGpuOpenPlatform(TG_GPU_PLATFORM *,const TG_GPU_RESOURCES *);
NTSTATUS TgGpuClosePlatform(TG_GPU_PLATFORM *);
NTSTATUS TgGpuPlatformRequest(TG_GPU_PLATFORM *,struct tg_gpu_pmic_request *);
/* Optional capability/telemetry request: never latches IoStatus on failure. */
NTSTATUS TgGpuPlatformTryRequest(TG_GPU_PLATFORM *,struct tg_gpu_pmic_request *);
/* QUERY_EMC_VOTE returns the provider generation. ACK and FAILURE must use
 * the generation returned with the vote they are reporting. */
NTSTATUS TgGpuPlatformTryVoteRequest(TG_GPU_PLATFORM *,struct tg_gpu_pmic_request *,ULONG *Generation);
/* Authoritative event pull/report. Refuse to cross a PnP detach or reopen. */
NTSTATUS TgGpuPlatformTryEventRequest(TG_GPU_PLATFORM *,struct tg_gpu_pmic_request *,
    ULONG BridgeEpoch,ULONG *VoteGeneration);
/* Optional long-lived kernel request. Returns referenced real objects; the
 * caller releases both references. Failure does not poison display IoStatus. */
NTSTATUS TgGpuReferencePlatformBridge(TG_GPU_PLATFORM *,PFILE_OBJECT *,PDEVICE_OBJECT *);
/* Single PASSIVE worker. Bind snapshots the PnP identity before Arm. Take
 * clears the notification before inspecting the completion under the locks. */
BOOLEAN TgGpuPlatformEventBind(TG_GPU_PLATFORM *,PRKEVENT,volatile LONG *Configured,ULONG *BridgeEpoch,ULONG *Generation,BOOLEAN *Ready);
NTSTATUS TgGpuPlatformEventArm(TG_GPU_PLATFORM *,const struct tg_gpu_platform_event *,
    PRKEVENT,ULONG BridgeEpoch,ULONG Generation,BOOLEAN AllowReopen);
NTSTATUS TgGpuPlatformEventTake(TG_GPU_PLATFORM *,PRKEVENT,struct tg_gpu_platform_event *);
enum tg_event_retire { TgEventRewindow, TgEventReject, TgEventHandshakeTimeout };
BOOLEAN TgGpuPlatformEventRetire(TG_GPU_PLATFORM *,ULONG Epoch,ULONG Generation,enum tg_event_retire);
static inline BOOLEAN TgGpuEventProtocolRejected(NTSTATUS status)
{
    return status==STATUS_INVALID_DEVICE_REQUEST || status==STATUS_NOT_SUPPORTED ||
           status==STATUS_INVALID_PARAMETER || status==STATUS_REVISION_MISMATCH ||
           status==STATUS_ACCESS_DENIED || status==STATUS_DEVICE_BUSY || status==STATUS_DEVICE_PROTOCOL_ERROR;
}
VOID TgGpuPlatformEventCancel(TG_GPU_PLATFORM *);
NTSTATUS TgGpuPlatformPreflight(TG_GPU_PLATFORM *,UCHAR *PmicAddress);
NTSTATUS TgGpuPlatformAbandonRail(TG_GPU_PLATFORM *,UCHAR PmicAddress);
VOID TgGpuPlatformRefreshIsolation(TG_GPU_PLATFORM *,const TG_GPU_RESOURCES *);
VOID TgGpuHandOffUnresolvedRail(TG_GPU_PLATFORM *,BOOLEAN GpuIsolated);
NTSTATUS TgGpuRetryUnresolvedRailRelease(VOID);
BOOLEAN TgGpuQueryUnresolvedRail(BOOLEAN *GpuIsolated,UCHAR *PmicAddress,
                                 ULONG *RetryCount,NTSTATUS *LastStatus);
struct tg_gpu_power_io TgGpuPlatformIo(TG_GPU_PLATFORM *);
#endif
