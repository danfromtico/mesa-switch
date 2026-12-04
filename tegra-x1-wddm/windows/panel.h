/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_PANEL_H
#define TG_GPU_PANEL_H

#include <ntddk.h>
#include <dispmprt.h>
#include "../platform/t214_dc.h"
#include "panel_brightness.h"
#include "panel_snapshot.h"

typedef struct _TG_GPU_PANEL_FLIP {
    UINT64 Address;
    ULONGLONG PresentId;
    BOOLEAN Visible, Immediate;
    enum tg_t214_dc_rotation Rotation;
    UINT64 Submission;
    struct tg_gpu_panel_storage Storage;
    D3DDDIFORMAT Format;
} TG_GPU_PANEL_FLIP;

/* Both display heads run at 60 Hz (about six VBlanks per 100 ms).
 * The 33rd receipt in one window closes only that head's route. All access
 * is serialized by display interrupt synchronization. */
#define TG_GPU_VBLANK_WINDOW_100NS 1000000ull
#define TG_GPU_VBLANK_LIMIT 32u
typedef struct _TG_GPU_VBLANK_RATE {
    ULONGLONG WindowStart;
    ULONGLONG RetryAfter;
    LONGLONG LastVblankQpc;
    ULONG Count;
    BOOLEAN Masked;
} TG_GPU_VBLANK_RATE;

static inline BOOLEAN TgGpuVblankStorm(TG_GPU_VBLANK_RATE *rate)
{
    const ULONGLONG now = KeQueryInterruptTime();
    if (!rate->Count || now - rate->WindowStart >= TG_GPU_VBLANK_WINDOW_100NS) {
        rate->WindowStart = now;
        rate->Count = 0;
    }
    return ++rate->Count > TG_GPU_VBLANK_LIMIT;
}

typedef struct _TG_GPU_PANEL {
    struct tg_t214_dc Dc;
    TG_GPU_VBLANK_RATE PanelRate, DockRate;
    KSPIN_LOCK TimerLock; /* Serializes timer arming and DDI retries with teardown. */
    KTIMER VblankTimer;
    KDPC VblankDpc;
    volatile LONG TimerReady, DpcInsertState;
    BOOLEAN TimerInitialized;
    DXGK_DISPLAY_INFORMATION Boot;
    TG_GPU_PANEL_FLIP Pending, Displayed;
    UINT64 NextSubmission, CompletedSubmission;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION PathRotation;
    volatile PVOID PostCpuAddress;
    UINT SystemDisplayWidth, SystemDisplayHeight;
    BOOLEAN Stopping, NotifyVBlank, NotifyMpoVBlank, SourceVisible, TargetActive;
    /* Valid from the one-child StartDevice result until successful StopDevice. */
    BOOLEAN ChildReported;
} TG_GPU_PANEL;

struct _TG_GPU_ADAPTER;
void TgGpuInitVblankTimer(struct _TG_GPU_ADAPTER *adapter);
/* All DIRQL producers use display interrupt synchronization and the same
 * KDPC. Close admission atomically, preserving an insertion already in flight. */
#define TG_VBLANK_DPC_INSERTING 1
#define TG_VBLANK_DPC_CLOSED 2
static inline void TgGpuQueueVblankDpc(TG_GPU_PANEL *panel)
{
    if (InterlockedCompareExchange(&panel->DpcInsertState,TG_VBLANK_DPC_INSERTING,0)!=0) return;
    if (panel->TimerReady && !panel->Stopping)
        (VOID)KeInsertQueueDpc(&panel->VblankDpc,NULL,NULL);
    InterlockedAnd(&panel->DpcInsertState,~TG_VBLANK_DPC_INSERTING);
}

/* At display DIRQL: timers cannot be armed here. Queue one DPC per storm. */
static inline void TgGpuMaskVblank(TG_GPU_PANEL *panel, TG_GPU_VBLANK_RATE *rate)
{
    if (rate->Masked) return;
    rate->Masked=TRUE;
    rate->LastVblankQpc=0;
    rate->RetryAfter=KeQueryInterruptTime()+TG_GPU_VBLANK_WINDOW_100NS;
    TgGpuQueueVblankDpc(panel);
}
extern const D3DKMDT_VIDEO_SIGNAL_INFO TgGpuPanelSignal;
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS TgGpuPanelStart(struct _TG_GPU_ADAPTER *adapter);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS TgGpuPanelStop(struct _TG_GPU_ADAPTER *adapter);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS TgGpuPanelSetVisibility(struct _TG_GPU_ADAPTER *adapter, BOOLEAN visible);
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS TgGpuPanelSetTargetActive(struct _TG_GPU_ADAPTER *adapter, BOOLEAN active);
/* Replace the internal fetch with hidden reserved POST before another output
 * takes source 0. A modeset must not leave the previous VidMm primary live. */
NTSTATUS TgGpuPanelPark(struct _TG_GPU_ADAPTER *adapter);
_IRQL_requires_max_(DISPATCH_LEVEL)
NTSTATUS TgGpuPanelSynchronize(struct _TG_GPU_ADAPTER *adapter, PKSYNCHRONIZE_ROUTINE routine,
    PVOID context);
/* Caller holds display interrupt synchronization. A completed flip must match
 * the full active fetch layout, not just its physical address. */
BOOLEAN TgGpuPanelReadLatched(TG_GPU_PANEL *, struct tg_t214_dc_scanout *);
void TgGpuRegisterPanelLifecycle(DRIVER_INITIALIZATION_DATA *ddis);
void TgGpuRegisterPanelVidPn(DRIVER_INITIALIZATION_DATA *ddis);
void TgGpuRegisterPanelScanout(DRIVER_INITIALIZATION_DATA *ddis);

#endif
