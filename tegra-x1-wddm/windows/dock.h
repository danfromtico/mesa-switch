/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef TG_GPU_DOCK_H
#define TG_GPU_DOCK_H
#include <ntddk.h>
#include <dispmprt.h>
#include "dock_request.h"
#include "pmic.h"
#include "../platform/t210_dock_clock.h"
#include "../platform/t210_dpaux.h"
#include "../platform/t210_sor.h"
#include "../platform/t210_dp_video.h"

struct _TG_GPU_ADAPTER;
#define TG_DOCK_EDID_BYTES 1024u
/* SwitchBattery dock_ioctl.h v1, shared with WinX 11f0045824d0.
 * Configured means BM92 negotiated DP; it does not mean HPD/link/video. */
#define TG_DOCK_STATUS_IOCTL 0x00226064u
typedef struct _TG_DOCK_STATUS {
    ULONG Version,Flags,Board,Epoch,Phase,Lanes,CableSide;
    ULONG DpStatus,SampleAgeMs,LastStatus,ProtocolError,Reserved;
} TG_DOCK_STATUS;
_Static_assert(sizeof(TG_DOCK_STATUS)==48,"SwitchBattery dock ABI");
typedef struct _TG_DOCK_FLIP {
    UINT64 Address,PresentId,Submission;
    ULONG Pitch;
    D3DDDIFORMAT Format;
    BOOLEAN Visible,SharedPrimaryTransition;
} TG_DOCK_FLIP;
typedef struct _TG_GPU_DOCK {
    KMUTEX Gate,LifeGate;
    KSPIN_LOCK CacheLock;
    KEVENT Wake;
    HANDLE Thread;
    struct _TG_GPU_ADAPTER *Adapter;
    PFILE_OBJECT Provider,Battery;
    PDEVICE_OBJECT Owner;
    TG_DOCK_REQUEST *Request;
    struct tg_gpu_pmic_request RequestInput,Reply;
    TG_DOCK_STATUS BatteryReply;
    ULONG RequestIoctl,ExpectedToken,Sequence,Token,Epoch,Lanes,BlockedEpoch;
    NTSTATUS LastStatus;
    volatile LONG Stopping,Selected,Published,NotifyReady;
    BOOLEAN Initialized,Reported,Connected,Notified,ClaimUncertain,Retiring;
    BOOLEAN FailedEpoch,RecoverQuery,PowerSaved,DisconnectPending;
    UCHAR SinkPower;
    ULONG Target,ModeMask,EdidBytes,ActiveMode,DesiredMode;
    UCHAR Edid[TG_DOCK_EDID_BYTES];
    TG_DOCK_FLIP Pending,Displayed;
    UINT64 NextSubmission,CompletedSubmission;
    struct tg_dock_clock Clock;
    struct tg_dpaux Aux;
    struct tg_sor Sor;
    struct tg_dp_link Link;
    struct tg_dp_video Video;
} TG_GPU_DOCK;

VOID TgGpuDockInitialize(struct _TG_GPU_ADAPTER *);
NTSTATUS TgGpuDockStart(struct _TG_GPU_ADAPTER *);
NTSTATUS TgGpuDockStop(struct _TG_GPU_ADAPTER *);
BOOLEAN TgGpuDockTarget(const struct _TG_GPU_ADAPTER *,ULONG);
ULONG TgGpuDockModes(struct _TG_GPU_ADAPTER *);
BOOLEAN TgGpuDockConnected(struct _TG_GPU_ADAPTER *);
NTSTATUS TgGpuDockDescriptor(struct _TG_GPU_ADAPTER *,PDXGK_DEVICE_DESCRIPTOR);
BOOLEAN TgGpuDockSignal(ULONG,D3DKMDT_VIDEO_SIGNAL_INFO *);
ULONG TgGpuDockSignalMode(const D3DKMDT_VIDEO_SIGNAL_INFO *);
NTSTATUS TgGpuDockSetTarget(struct _TG_GPU_ADAPTER *,ULONG Target,ULONG Mode,BOOLEAN Active);
NTSTATUS TgGpuDockSetVisibility(struct _TG_GPU_ADAPTER *,BOOLEAN);
NTSTATUS TgGpuDockFlip(struct _TG_GPU_ADAPTER *,const TG_DOCK_FLIP *,BOOLEAN Wait);
/* These two run in the existing display interrupt synchronization class. */
NTSTATUS TgGpuDockControlVblank(struct _TG_GPU_ADAPTER *);
BOOLEAN TgGpuDockInterrupt(struct _TG_GPU_ADAPTER *);
#endif
