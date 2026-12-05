/* SPDX-License-Identifier: MIT */
#include "adapter.h"
#include "allocation.h"
#include "diagnostic_events.h"
#include "panel_snapshot.h"
#include "../platform/t214_resources.h"

typedef struct _FLIP_ACTION {
    TG_GPU_ADAPTER *Adapter;
    TG_GPU_PANEL *Panel;
    TG_GPU_PANEL_FLIP Flip;
    NTSTATUS Status;
    TG_GPU_PANEL_FLIP Previous;
    BOOLEAN Restoring, Completed, SharedPrimaryTransition;
} FLIP_ACTION;

static bool matches(const TG_GPU_PANEL_FLIP *flip, const struct tg_t214_dc_scanout *active)
{
    return flip->Address == active->address &&
        flip->Rotation == active->rotation &&
        (flip->Visible != FALSE) == active->visible;
}

BOOLEAN TgGpuPanelReadLatched(TG_GPU_PANEL *panel, struct tg_t214_dc_scanout *active)
{
    if (!tg_t214_dc_latched_surface(&panel->Dc, active))
        return FALSE;
    if (panel->Pending.Address && matches(&panel->Pending, active)) {
        panel->Displayed = panel->Pending;
        if (panel->Pending.Submission > panel->CompletedSubmission)
            panel->CompletedSubmission = panel->Pending.Submission;
        panel->Pending = (TG_GPU_PANEL_FLIP){0};
    } else if (!matches(&panel->Displayed, active)) {
        /* Unknown/external state must not inherit a completed PresentId. */
        panel->Displayed = (TG_GPU_PANEL_FLIP){.Address = active->address,
            .Visible = active->visible, .Rotation = active->rotation};
    }
    return TRUE;
}

static BOOLEAN program_flip(PVOID context)
{
    FLIP_ACTION *action = context;
    TG_GPU_PANEL *panel = action->Panel;
    if (!panel->Dc.owned || panel->Stopping || action->Adapter->Dock.Selected) {
        action->Status = STATUS_DEVICE_NOT_READY;
        return TRUE;
    }
    struct tg_t214_dc_scanout active;
    const BOOLEAN latched = TgGpuPanelReadLatched(panel, &active);
    if (panel->Pending.Address) {
        action->Status = STATUS_DEVICE_BUSY;
        return TRUE;
    }
    TG_GPU_PANEL_FLIP flip = action->Flip;
    if (action->SharedPrimaryTransition &&
        (!latched || !flip.Address || !panel->Displayed.Submission ||
         flip.Rotation != active.rotation || flip.Format != panel->Displayed.Format)) {
        /* The rotation fixes the size/pitch of both validated allocations.
         * Compare with the latched binding before arming a DirectFlip. */
        action->Status = STATUS_INVALID_PARAMETER;
        return TRUE;
    }
    if (!flip.Address) {
        /* A disabled MPO plane supplies no allocation. Preserve its binding
         * so source visibility can re-enable the primary without another flip. */
        if (flip.Visible || !latched) {
            action->Status = STATUS_INVALID_PARAMETER;
            return TRUE;
        }
        flip.Address = active.address;
        flip.Rotation = active.rotation;
        flip.Storage = panel->Displayed.Storage;
        flip.Format = panel->Displayed.Format;
    }
    flip.Visible = flip.Visible && panel->SourceVisible && panel->TargetActive;
    if (flip.Immediate && latched && matches(&flip, &active) &&
        panel->Displayed.PresentId==flip.PresentId && panel->Displayed.Format==flip.Format) {
        action->Status=STATUS_SUCCESS;
        return TRUE;
    }
    const struct tg_t214_dc_scanout surface = {flip.Address, flip.Visible != FALSE, flip.Rotation};
    enum tg_t214_dc_result result = tg_t214_dc_queue_surface(&panel->Dc, &surface,
        flip.Immediate != FALSE);
    if (result == TG_T214_DC_OK) {
        action->Previous = panel->Displayed;
        flip.Submission = ++panel->NextSubmission;
        panel->Pending = flip;
        action->Flip = flip; /* Confirm the effective visibility after queuing. */
        action->Status = flip.Immediate ? STATUS_PENDING : STATUS_SUCCESS;
    } else {
        action->Status = result == TG_T214_DC_BUSY ? STATUS_DEVICE_BUSY : STATUS_INVALID_PARAMETER;
    }
    return TRUE;
}

static BOOLEAN confirm_flip(PVOID context)
{
    FLIP_ACTION *action=context;
    struct tg_t214_dc_scanout active;
    action->Status=STATUS_PENDING;
    (VOID)TgGpuPanelReadLatched(action->Panel, &active);
    if (action->Panel->CompletedSubmission >= action->Flip.Submission) {
        /* ReadLatched alone advances Pending. Never erase a newer request
         * or attach an older PresentId to a reused physical address. A newer
         * submission can start after a real receipt but before this waiter. */
        action->Status=STATUS_SUCCESS;
    }
    return TRUE;
}

static BOOLEAN restore_flip(PVOID context)
{
    FLIP_ACTION *action = context;
    TG_GPU_PANEL *panel = action->Panel;
    if(action->Adapter->Dock.Selected){action->Status=STATUS_DEVICE_NOT_READY;return TRUE;}
    struct tg_t214_dc_scanout active;
    const BOOLEAN latched = TgGpuPanelReadLatched(panel, &active);
    action->Status = STATUS_PENDING;
    if (action->Restoring) {
        if (latched && matches(&action->Previous, &active) && !panel->Pending.Address)
            action->Status = STATUS_SUCCESS;
        return TRUE;
    }
    /* Completion may have raced the deadline. It is a real receipt, so do
     * not undo it or overwrite a later binding from another request. */
    if (panel->CompletedSubmission >= action->Flip.Submission) {
        action->Completed = TRUE;
        action->Status = STATUS_SUCCESS;
        return TRUE;
    }
    if (!panel->Dc.owned || panel->Stopping ||
        panel->Pending.Submission != action->Flip.Submission || !action->Previous.Address) {
        action->Status = STATUS_DEVICE_NOT_READY;
        return TRUE;
    }
    action->Previous.Visible = action->Previous.Visible && panel->SourceVisible && panel->TargetActive;
    const struct tg_t214_dc_scanout previous = {action->Previous.Address,
        action->Previous.Visible != FALSE, action->Previous.Rotation};
    const enum tg_t214_dc_result result = tg_t214_dc_restore_surface(&panel->Dc, &previous);
    if (result != TG_T214_DC_OK) {
        action->Status = STATUS_DEVICE_CONFIGURATION_ERROR;
        return TRUE;
    }
    panel->Pending = action->Previous;
    action->Restoring = TRUE;
    return TRUE;
}

static NTSTATUS flip(TG_GPU_ADAPTER *adapter, TG_GPU_PANEL_FLIP scanout,
    BOOLEAN mode_change, BOOLEAN shared_primary_transition)
{
    if(adapter->Dock.Selected) {
        const struct tg_dp_mode *mode=tg_dp_mode(adapter->Dock.ActiveMode);
        if(scanout.Address && (!mode || scanout.Rotation!=TG_T214_DC_IDENTITY ||
           scanout.Storage.rotation!=D3DDDI_ROTATION_IDENTITY ||
           scanout.Storage.width!=mode->width || scanout.Storage.height!=mode->height ||
           scanout.Storage.pitch!=mode->width*4))return STATUS_DEVICE_NOT_READY;
        TG_DOCK_FLIP d={.Address=scanout.Address,.PresentId=scanout.PresentId,
            .Pitch=mode?mode->width*4:0,.Visible=scanout.Visible,.Format=scanout.Format,
            .SharedPrimaryTransition=shared_primary_transition};
        return TgGpuDockFlip(adapter,&d,mode_change||scanout.Immediate);
    }
    FLIP_ACTION action = {.Adapter=adapter, .Panel=&adapter->Panel, .Flip=scanout, .Status=STATUS_UNSUCCESSFUL,
        .SharedPrimaryTransition=shared_primary_transition};
    /* A modeset has no scheduled flip receipt to retire the previous primary.
     * Keep the PASSIVE-level call alive until its address and layout are active.
     * Ordinary MMIO flips retain their asynchronous VSync notification path. */
    if (mode_change && KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_PARAMETER;
    /* DxgKrnl calls the fast flip path in the interrupt synchronization
     * class. Legacy modeset and pre-present calls can arrive at lower IRQL.
     */
    if (KeGetCurrentIrql() > DISPATCH_LEVEL) {
        (VOID)program_flip(&action);
        return action.Status;
    }
    NTSTATUS status = TgGpuPanelSynchronize(adapter, program_flip, &action);
    if (!NT_SUCCESS(status))return status;
    if (!mode_change && (!scanout.Immediate || action.Status!=STATUS_PENDING))
        return action.Status;
    BOOLEAN queued = action.Status == STATUS_SUCCESS || action.Status == STATUS_PENDING;
    if (!queued && (!mode_change || action.Status != STATUS_DEVICE_BUSY))
        return action.Status;
    /* Immediate MPO requests are recalled at PASSIVE before queuing. Keep
     * their DDI lifetime until the active bank confirms completion. Address
     * changes usually take one scanline; layout/visibility changes require VBlank.
     * A modeset also drains a previously queued flip before replacing it. Its
     * Immediate bit remains clear, so even address-only modesets use VBlank. */
    const ULONGLONG deadline=KeQueryInterruptTime()+500000;
    LARGE_INTEGER interval={.QuadPart=-10000};
    for (UINT i=0;KeQueryInterruptTime()<deadline;++i) {
        if(i<100)KeStallExecutionProcessor(1);
        else (VOID)KeDelayExecutionThread(KernelMode,FALSE,&interval);
        status=TgGpuPanelSynchronize(adapter,queued ? confirm_flip : program_flip,&action);
        if(!NT_SUCCESS(status))return status;
        if (queued) {
            if(action.Status==STATUS_SUCCESS)return STATUS_SUCCESS;
        } else if (action.Status == STATUS_SUCCESS || action.Status == STATUS_PENDING) {
            queued = TRUE; /* Queuing is not a latch/completion receipt. */
        } else if (action.Status != STATUS_DEVICE_BUSY) {
            return action.Status;
        }
    }
    if (queued) {
        /* Cancel the timed-out armed primary while both bindings still have
         * the DDI's residency protection. A late latch must not select the
         * failed primary after return. Normal queues cannot bypass BUSY.
         * Recovery uses VBlank and retains Pending on a stuck controller;
         * neither timeout is a successful Present/retirement receipt. */
        const ULONGLONG recovery_deadline=KeQueryInterruptTime()+500000;
        do {
            status=TgGpuPanelSynchronize(adapter,restore_flip,&action);
            if(!NT_SUCCESS(status))return status;
            if(action.Status==STATUS_SUCCESS)
                return action.Completed ? STATUS_SUCCESS :
                    (mode_change ? STATUS_IO_TIMEOUT : STATUS_INVALID_PARAMETER);
            if(action.Status!=STATUS_PENDING)return action.Status;
            (VOID)KeDelayExecutionThread(KernelMode,FALSE,&interval);
        } while(KeQueryInterruptTime()<recovery_deadline);
    }
    return mode_change ? STATUS_IO_TIMEOUT : STATUS_INVALID_PARAMETER;
}

static bool allocation_rotation(UINT rotation, enum tg_t214_dc_rotation *physical)
{
    switch (rotation) {
    case D3DDDI_ROTATION_IDENTITY: *physical = TG_T214_DC_IDENTITY; return true;
    case D3DDDI_ROTATION_90: *physical = TG_T214_DC_CCW90; return true;
    case D3DDDI_ROTATION_180: *physical = TG_T214_DC_CCW180; return true;
    case D3DDDI_ROTATION_270: *physical = TG_T214_DC_CCW270; return true;
    default: return false;
    }
}

static bool storage_matches(const TG_GPU_ADAPTER *adapter, const TG_GPU_PRIMARY_ALLOCATION_REQUEST *allocation,
    enum tg_t214_dc_rotation rotation)
{
    if(adapter->Dock.Selected) {
        const struct tg_dp_mode *mode=tg_dp_mode(adapter->Dock.ActiveMode);
        return mode && rotation==TG_T214_DC_IDENTITY && allocation->Rotation==D3DDDI_ROTATION_IDENTITY &&
            allocation->Width==mode->width && allocation->Height==mode->height && allocation->Pitch==mode->width*4;
    }
    struct tg_t214_dc_layout layout;
    return tg_t214_dc_get_layout(rotation, &layout) &&
        allocation->Width == layout.width && allocation->Height == layout.height &&
        allocation->Pitch == layout.pitch;
}

static struct tg_gpu_panel_storage binding_storage(const TG_GPU_PRIMARY_ALLOCATION_REQUEST *allocation,
    UINT origin, UINT plane_rotation)
{
    return (struct tg_gpu_panel_storage){allocation->Width, allocation->Height, allocation->Pitch,
        allocation->Rotation, allocation->ModeRotation, plane_rotation, origin};
}

static NTSTATUS APIENTRY set_primary(HANDLE context, const DXGKARG_SETVIDPNSOURCEADDRESS *args)
{
    TG_GPU_ADAPTER *adapter = context;
    if (!adapter || !args || args->VidPnSourceId != 0)
        return STATUS_INVALID_PARAMETER;
    if (args->Flags.FlipImmediate || args->Flags.FlipStereo || args->ContextCount > 1)
        return STATUS_NOT_SUPPORTED;
    TG_GPU_PANEL_FLIP scanout = {.Address = T214_GPU_POST_FB_BASE, .Visible = TRUE,
        .Storage={.width=T214_DC_PANEL_WIDTH,.height=T214_DC_PANEL_HEIGHT,
            .pitch=T214_DC_PANEL_PITCH,.rotation=D3DDDI_ROTATION_IDENTITY,.origin=TG_GPU_PANEL_BINDING_POST}};
    if(adapter->Dock.Selected)scanout=(TG_GPU_PANEL_FLIP){0};
    if (args->hAllocation) {
        if (args->PrimarySegment != TG_GPU_SCANOUT_SEGMENT)
            return STATUS_NOT_SUPPORTED;
        TG_GPU_PRIMARY_ALLOCATION_REQUEST allocation;
        NTSTATUS status = TgGpuGetScanoutSurface(&adapter->Engine, args->hAllocation, &allocation);
        if (!NT_SUCCESS(status))
            return status;
        if (!allocation_rotation(allocation.Rotation, &scanout.Rotation) ||
            !storage_matches(adapter, &allocation, scanout.Rotation))
            return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        scanout.Storage = binding_storage(&allocation, TG_GPU_PANEL_BINDING_LEGACY, 0);
        scanout.Format = (D3DDDIFORMAT)allocation.Format;
        status = TgGpuResolveScanoutAddress(&adapter->Tables,
            (UINT64)args->PrimaryAddress.QuadPart, allocation.Buffer.bytes, &scanout.Address);
        if (!NT_SUCCESS(status))
            return status;
        scanout.Visible=TRUE;
    } else if (!args->Flags.ModeChange) {
        return STATUS_INVALID_PARAMETER;
    }
    return flip(adapter, scanout, args->Flags.ModeChange != 0, args->Flags.SharedPrimaryTransition != 0);
}

static bool full_surface(const RECT *rect, UINT width, UINT height)
{
    return rect->left == 0 && rect->top == 0 &&
        rect->right == (LONG)width && rect->bottom == (LONG)height;
}

static bool native_plane(const TG_GPU_ADAPTER *adapter, const DXGK_MULTIPLANE_OVERLAY_ATTRIBUTES3 *plane,
    const TG_GPU_PRIMARY_ALLOCATION_REQUEST *allocation, enum tg_t214_dc_rotation *rotation)
{
    /* MPO is an explicit clockwise source-to-monitor transform. It replaces,
     * rather than adds to, the legacy allocation and VidPN mode orientation. */
    switch (plane->Rotation) {
    case D3DDDI_ROTATION_IDENTITY: *rotation = TG_T214_DC_IDENTITY; break;
    case D3DDDI_ROTATION_90: *rotation = TG_T214_DC_CCW270; break;
    case D3DDDI_ROTATION_180: *rotation = TG_T214_DC_CCW180; break;
    case D3DDDI_ROTATION_270: *rotation = TG_T214_DC_CCW90; break;
    default: return false;
    }
    const struct tg_dp_mode *mode=adapter->Dock.Selected?tg_dp_mode(adapter->Dock.ActiveMode):NULL;
    const UINT width=mode?mode->width:T214_DC_PANEL_WIDTH, height=mode?mode->height:T214_DC_PANEL_HEIGHT;
    return storage_matches(adapter, allocation, *rotation) &&
        !plane->Flags.Value &&
        full_surface(&plane->SrcRect, allocation->Width, allocation->Height) &&
        full_surface(&plane->DstRect, width, height) &&
        (full_surface(&plane->ClipRect, width, height) ||
            (!plane->ClipRect.left && !plane->ClipRect.top &&
             !plane->ClipRect.right && !plane->ClipRect.bottom)) &&
        !plane->Blend.Value &&
        plane->ColorSpaceType == D3DDDI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
}

static NTSTATUS APIENTRY set_primary_mpo(HANDLE context,
    DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 *args)
{
    TG_GPU_ADAPTER *adapter = context;
    if (!adapter || !args || args->VidPnSourceId != 0 || args->PlaneCount > 1 ||
        (args->PlaneCount && (!args->ppPlanes || !args->ppPlanes[0])))
        return STATUS_INVALID_PARAMETER;
    args->OutputFlags.Value = 0;
    if (args->InputFlags.FlipStereo || args->pPostComposition || args->pHDRMetaData)
        return STATUS_NOT_SUPPORTED;
    if (!args->PlaneCount)
        return STATUS_SUCCESS; /* Omitted planes keep their existing state. */

    DXGK_MULTIPLANE_OVERLAY_PLANE3 *plane = args->ppPlanes[0];
    plane->OutputFlags.Value = 0;
    if (plane->LayerIndex != 0 || plane->InputFlags.FlipImmediateNoTearing)
        return STATUS_INVALID_PARAMETER;
    TG_GPU_PANEL_FLIP scanout = {
        .PresentId = plane->PresentId,
        .Visible = plane->InputFlags.Enabled != 0,
        .Immediate = plane->InputFlags.FlipImmediate != 0,
    };
    if (scanout.Immediate && KeGetCurrentIrql()!=PASSIVE_LEVEL) {
        args->OutputFlags.PrePresentNeeded=1;
        return STATUS_RETRY;
    }
    if (scanout.Visible) {
        if (plane->ContextCount != 1 ||
            !plane->ppContextData || !plane->ppContextData[0])
            return STATUS_INVALID_PARAMETER;
        const DXGK_PRIMARYCONTEXTDATA *primary = plane->ppContextData[0];
        if (!primary->hAllocation || primary->SegmentId != TG_GPU_SCANOUT_SEGMENT)
            return STATUS_NOT_SUPPORTED;
        TG_GPU_PRIMARY_ALLOCATION_REQUEST allocation;
        NTSTATUS status = TgGpuGetScanoutSurface(&adapter->Engine, primary->hAllocation, &allocation);
        if (!NT_SUCCESS(status))
            return status;
        if (!native_plane(adapter, &plane->PlaneAttributes, &allocation, &scanout.Rotation))
            return STATUS_INVALID_PARAMETER;
        scanout.Storage = binding_storage(&allocation, TG_GPU_PANEL_BINDING_MPO, plane->PlaneAttributes.Rotation);
        scanout.Format = (D3DDDIFORMAT)allocation.Format;
        status = TgGpuResolveScanoutAddress(&adapter->Tables,
            (UINT64)primary->SegmentAddress.QuadPart, allocation.Buffer.bytes, &scanout.Address);
        if (!NT_SUCCESS(status))
            return status;
    }
    NTSTATUS status=flip(adapter, scanout, FALSE, FALSE);
    return status==STATUS_DEVICE_BUSY?STATUS_RETRY:status;
}

static NTSTATUS APIENTRY get_mpo_caps(HANDLE context, DXGKARG_GETMULTIPLANEOVERLAYCAPS *args)
{
    PAGED_CODE();
    TG_GPU_ADAPTER *adapter = context;
    if (!adapter || !args)
        return STATUS_INVALID_PARAMETER;
    if (args->VidPnSourceId != 0)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    if (!adapter->Panel.Dc.owned)
        return STATUS_DEVICE_NOT_READY;
    /* Hardware overlays are disabled globally, including the WDDM 2.2
     * per-source query. Keep ordinary primary address/visibility DDIs and
     * their layout, ownership and completion checks unchanged. */
    *args = (DXGKARG_GETMULTIPLANEOVERLAYCAPS){
        .MaxStretchFactor = 1.0f, .MaxShrinkFactor = 1.0f};
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY check_mpo(HANDLE context, DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 *args)
{
    PAGED_CODE();
    if (!context || !args || (args->PlaneCount && !args->ppPlanes))
        return STATUS_INVALID_PARAMETER;
    args->ReturnInfo.Value = 0;
    args->Supported = FALSE;
    if (args->PostCompositionCount || args->PlaneCount > 1)
        return STATUS_SUCCESS;
    if (!args->PlaneCount) {
        args->Supported = TRUE;
        return STATUS_SUCCESS;
    }
    const DXGK_MULTIPLANE_OVERLAY_PLANE_WITH_SOURCE2 *plane = args->ppPlanes[0];
    if (plane && plane->hAllocation && !plane->LayerIndex && !plane->VidPnSourceId) {
        TG_GPU_ADAPTER *adapter = context;
        TG_GPU_PRIMARY_ALLOCATION_REQUEST allocation;
        enum tg_t214_dc_rotation rotation;
        if (NT_SUCCESS(TgGpuGetScanoutSurface(&adapter->Engine, plane->hAllocation, &allocation)))
            args->Supported = native_plane(adapter, &plane->PlaneAttributes, &allocation, &rotation);
    }
    return STATUS_SUCCESS;
}

typedef struct _VBLANK_ACTION {
    TG_GPU_ADAPTER *Adapter;
    ULONGLONG Delay;
    ULONG Rearmed, Target;
    BOOLEAN Timer;
} VBLANK_ACTION;

static BOOLEAN control_vblank(PVOID context)
{
    VBLANK_ACTION *action=context;
    TG_GPU_ADAPTER *a=action->Adapter;
    TG_GPU_PANEL *panel=&a->Panel;
    if (!panel->TimerReady || !panel->Dc.owned || panel->Stopping) return TRUE;
    const LONG requests=InterlockedCompareExchange(&a->VblankRequests,0,0);
    const BOOLEAN dock=a->Dock.Selected!=0;
    panel->NotifyVBlank=(requests & 1)!=0;
    panel->NotifyMpoVBlank=(requests & 2)!=0;
    const ULONGLONG now=KeQueryInterruptTime();
    TG_GPU_VBLANK_RATE *heads[]={&panel->PanelRate,&panel->DockRate};
    for (UINT i=0;i<RTL_NUMBER_OF(heads);++i) {
        TG_GPU_VBLANK_RATE *rate=heads[i];
        if (!rate->Masked) continue;
        if (action->Timer && now>=rate->RetryAfter) {
            *rate=(TG_GPU_VBLANK_RATE){0};
            if (requests && i==(UINT)dock) {
                action->Rearmed=TRUE;
                action->Target=dock ? a->Dock.Target : panel->Boot.TargetId;
            }
        } else {
            ULONGLONG delay=now<rate->RetryAfter ? rate->RetryAfter-now : 1;
            if (!action->Delay || delay<action->Delay) action->Delay=delay;
        }
    }
    if (!requests) {
        panel->PanelRate.LastVblankQpc=0;
        panel->DockRate.LastVblankQpc=0;
    }
    tg_t214_dc_set_vblank(&panel->Dc,requests && !dock && !panel->PanelRate.Masked);
    if (!NT_SUCCESS(TgGpuDockControlVblank(a))) {
        /* A partial register write must not become a successful rearm event. */
        TgGpuMaskVblank(panel,&panel->DockRate);
        action->Rearmed=FALSE;
        if (!action->Delay) action->Delay=TG_GPU_VBLANK_WINDOW_100NS;
    }
    if (action->Rearmed && (dock ? (!a->Dock.Published || a->Dock.Stopping || !a->Dock.Video.irq) :
                                     !panel->Dc.vblank))
        action->Rearmed=FALSE;
    if (!action->Timer && action->Delay) TgGpuQueueVblankDpc(panel);
    return TRUE;
}

static VOID vblank_dpc(PKDPC dpc, PVOID context, PVOID arg1, PVOID arg2)
{
    TG_GPU_ADAPTER *a=context;
    UNREFERENCED_PARAMETER(dpc);
    UNREFERENCED_PARAMETER(arg1);
    UNREFERENCED_PARAMETER(arg2);
    if (!InterlockedCompareExchange(&a->Panel.TimerReady,0,0)) return;
    VBLANK_ACTION action={.Adapter=a,.Timer=TRUE};
    if (!NT_SUCCESS(TgGpuPanelSynchronize(a,control_vblank,&action)) && !a->Panel.Stopping)
        action.Delay=TG_GPU_VBLANK_WINDOW_100NS;
    KIRQL irql;
    KeAcquireSpinLock(&a->Panel.TimerLock,&irql);
    if (action.Delay && a->Panel.TimerReady) {
        LARGE_INTEGER due={.QuadPart=-(LONGLONG)action.Delay};
        (VOID)KeSetTimer(&a->Panel.VblankTimer,due,&a->Panel.VblankDpc);
    }
    KeReleaseSpinLock(&a->Panel.TimerLock,irql);
    if (action.Rearmed) {
        TG_GPU_DISPLAY_EVENT event={.Version=1,.Operation=TgGpuDisplayVblankRearmed,
            .AdapterLuid=a->Engine.AdapterLuid,.PathId=action.Target,.Status=STATUS_SUCCESS};
        TgGpuTraceDisplay(&event);
    }
}

void TgGpuInitVblankTimer(TG_GPU_ADAPTER *a)
{
    KeInitializeSpinLock(&a->Panel.TimerLock);
    KeInitializeTimer(&a->Panel.VblankTimer);
    KeInitializeDpc(&a->Panel.VblankDpc,vblank_dpc,a);
    InterlockedExchange(&a->Panel.DpcInsertState,0);
    a->Panel.TimerInitialized=TRUE;
}

static NTSTATUS APIENTRY control_interrupt(HANDLE context, DXGK_INTERRUPT_TYPE type, BOOLEAN enable)
{
    TG_GPU_ADAPTER *a=context;
    PAGED_CODE();
    if (!a) return STATUS_INVALID_PARAMETER;
    if (type!=DXGK_INTERRUPT_CRTC_VSYNC && type!=DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2)
        return STATUS_NOT_IMPLEMENTED;
    const LONG bit=type==DXGK_INTERRUPT_CRTC_VSYNC ? 1 : 2;
    if (enable) InterlockedOr(&a->VblankRequests,bit);
    else InterlockedAnd(&a->VblankRequests,~bit);
    if (a->Panel.TimerReady && a->Engine.Dxgk.DxgkCbSynchronizeExecution) {
        VBLANK_ACTION action={.Adapter=a};
        if (!NT_SUCCESS(TgGpuPanelSynchronize(a,control_vblank,&action))) {
            KIRQL irql;
            KeAcquireSpinLock(&a->Panel.TimerLock,&irql);
            if (a->Panel.TimerReady) (VOID)KeInsertQueueDpc(&a->Panel.VblankDpc,NULL,NULL);
            KeReleaseSpinLock(&a->Panel.TimerLock,irql);
        }
    }
    return STATUS_SUCCESS;
}

static BOOLEAN service_panel_interrupt(TG_GPU_ADAPTER *adapter)
{
    TG_GPU_PANEL *panel = &adapter->Panel;

    /* Acknowledge Display A VBlank first so a hung GPU PRI read can never
     * starve or delay 60 Hz scanout interrupts. */
    const ULONG serviced = tg_t214_dc_ack_interrupt(&panel->Dc);
    const ULONG expected = panel->Dc.vblank ? T214_DC_VBLANK_INT : 0;
    if (serviced & ~expected)
        (VOID)InterlockedIncrement(&adapter->Engine.FaultIsr.PanelUnexpectedCount);
    if (serviced & expected) {
        if (TgGpuVblankStorm(&panel->PanelRate)) {
            TgGpuMaskVblank(panel,&panel->PanelRate);
            tg_t214_dc_set_vblank(&panel->Dc, false);
            (VOID)InterlockedIncrement(&adapter->Engine.FaultIsr.PanelStormCount);
            return TRUE;
        }
        panel->PanelRate.LastVblankQpc=KeQueryPerformanceCounter(NULL).QuadPart;
        struct tg_t214_dc_scanout active;
        (VOID)TgGpuPanelReadLatched(panel, &active);
        if(adapter->Dock.Selected)return TRUE;

        const DXGKRNL_INTERFACE *dxgk = &adapter->Engine.Dxgk;
        /* Windows arms the CRTC VBlank even for an MPO3 flip. Report the
         * last latched plane PresentId while that queue is in use. A pending
         * first plane still has no completion to report. The compact
         * scanout segment keeps its address-based, single-primary path. */
        const BOOLEAN mpo_vsync = panel->NotifyMpoVBlank ||
            (panel->NotifyVBlank && (panel->Pending.PresentId || panel->Displayed.PresentId) &&
             TgGpuScanoutSupportsDirectFlip(&adapter->Tables));
        if (mpo_vsync) {
            DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 plane = {.PresentId = panel->Displayed.PresentId};
            DXGKARGCB_NOTIFY_INTERRUPT_DATA data = {
                .InterruptType = DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2,
                .CrtcVsyncWithMultiPlaneOverlay2 = {
                    .VidPnTargetId = panel->Boot.TargetId,
                    .PhysicalAdapterMask = 1,
                    .MultiPlaneOverlayVsyncInfoCount = plane.PresentId ? 1 : 0,
                    .pMultiPlaneOverlayVsyncInfo = plane.PresentId ? &plane : NULL,
                },
                /* This is a real VBlank receipt, not an HSync-only completion.
                 * Mark the supplied physical-adapter mask as valid. */
                .Flags = {.ValidPhysicalAdapterMask = 1},
            };
            dxgk->DxgkCbNotifyInterrupt(dxgk->DeviceHandle, &data);
        } else if (panel->NotifyVBlank) {
            const UINT64 displayed = panel->Displayed.Address;
            DXGKARGCB_NOTIFY_INTERRUPT_DATA data = {
                .InterruptType = DXGK_INTERRUPT_CRTC_VSYNC,
                .CrtcVsync = {
                    .VidPnTargetId = panel->Boot.TargetId,
                    .PhysicalAddress = {.QuadPart = (LONGLONG)displayed},
                },
            };
            dxgk->DxgkCbNotifyInterrupt(dxgk->DeviceHandle, &data);
        }
        if (panel->NotifyMpoVBlank || panel->NotifyVBlank)
            (VOID)dxgk->DxgkCbQueueDpc(dxgk->DeviceHandle);
        /* Display A VBlank (GSI 105) and GM20B Stall (GSI 189) are independent
         * level-high GIC SPIs (B03). Return immediately after handling VBlank
         * so 60 Hz scanout never probes GPU PRI in DIRQL; if GSI 189 is also
         * asserted, GIC re-delivers immediately after EOI. */
        return TRUE;
    }

    if (serviced || TgGpuDockInterrupt(adapter))
        return TRUE;
    return TgGpuServiceFaultIsr(&adapter->Engine.FaultIsr, &adapter->Engine.Dxgk);
}

static BOOLEAN panel_interrupt(PVOID context, ULONG message)
{
    TG_GPU_ADAPTER *adapter = context;
    if (!adapter || message)
        return FALSE;
    (VOID)InterlockedIncrement(&adapter->Engine.FaultIsr.InterruptEnterCount);
    const BOOLEAN handled = service_panel_interrupt(adapter);
    (VOID)InterlockedIncrement(&adapter->Engine.FaultIsr.InterruptExitCount);
    return handled;
}

typedef struct _RASTER_SAMPLE {
    TG_GPU_ADAPTER *Adapter;
    UINT Target, Raw, ActiveStart, Height, Vtotal, Htotal;
    UINT64 PixelHz;
    LONGLONG VblankQpc, Now, Frequency;
    NTSTATUS Status;
} RASTER_SAMPLE;

static BOOLEAN sample_raster(PVOID context)
{
    RASTER_SAMPLE *s=context;
    TG_GPU_PANEL *panel=&s->Adapter->Panel;
    TG_GPU_DOCK *dock=&s->Adapter->Dock;
    const BOOLEAN external=TgGpuDockTarget(s->Adapter,s->Target);
    if (!external && s->Target!=panel->Boot.TargetId) {
        s->Status=STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
        return TRUE;
    }
    if (panel->Stopping || !panel->Dc.owned || external!=(dock->Selected!=0)) return TRUE;
    if (external) {
        const struct tg_dp_video *video=&dock->Video;
        const struct tg_dp_mode *mode=video->mode;
        if (!dock->Published || dock->Stopping || !video->owned || !video->ready || !mode) return TRUE;
        s->ActiveStart=mode->v_sync+mode->v_back;
        s->Height=mode->height;
        s->Vtotal=s->ActiveStart+s->Height+mode->v_front;
        s->Htotal=mode->width+mode->h_sync+mode->h_back+mode->h_front;
        s->PixelHz=(UINT64)mode->pixel_khz*1000;
        if (!video->io.read32(video->io.context,false,T214_DC_DISPLAY_DBG_TIMING,&s->Raw))
            s->Raw=MAXULONG;
        if (video->irq) s->VblankQpc=panel->DockRate.LastVblankQpc;
    } else {
        if (!panel->TargetActive) return TRUE;
        s->ActiveStart=(T214_DC_PANEL_SYNC>>16)+(T214_DC_PANEL_BACK>>16);
        s->Height=TgGpuPanelSignal.ActiveSize.cy;
        s->Vtotal=TgGpuPanelSignal.TotalSize.cy;
        s->Htotal=TgGpuPanelSignal.TotalSize.cx;
        s->PixelHz=TgGpuPanelSignal.PixelRate;
        s->Raw=tg_t214_dc_raster_word(&panel->Dc);
        if (panel->Dc.vblank) s->VblankQpc=panel->PanelRate.LastVblankQpc;
    }
    if (s->VblankQpc) {
        LARGE_INTEGER hz;
        s->Now=KeQueryPerformanceCounter(&hz).QuadPart; s->Frequency=hz.QuadPart;
    }
    s->Status=STATUS_SUCCESS;
    return TRUE;
}

static NTSTATUS APIENTRY get_scanline(HANDLE context, DXGKARG_GETSCANLINE *args)
{
    TG_GPU_ADAPTER *adapter=context;
    PAGED_CODE();
    if (!adapter || !args) return STATUS_INVALID_PARAMETER;
    if (!adapter->Engine.Dxgk.DxgkCbSynchronizeExecution) return STATUS_DEVICE_NOT_READY;
    RASTER_SAMPLE s={.Adapter=adapter,.Target=args->VidPnTargetId,.Status=STATUS_DEVICE_NOT_READY};
    NTSTATUS status=TgGpuPanelSynchronize(adapter,sample_raster,&s);
    if (!NT_SUCCESS(status)) return status;
    if (!NT_SUCCESS(s.Status)) return s.Status;
    UINT line=s.Raw & T214_DC_DBG_V_COUNT;
    BOOLEAN blank=(s.Raw & T214_DC_DBG_V_BLANK)!=0;
    /* The DC counts from sync. WDDM counts from the first visible line. */
    if (s.Raw!=MAXULONG && line<s.Vtotal &&
        blank==(line<s.ActiveStart || line>=s.ActiveStart+s.Height)) {
        args->InVerticalBlank=blank;
        args->ScanLine=blank ? 0 : line-s.ActiveStart;
        return STATUS_SUCCESS;
    }
    /* Only extrapolate a recent interrupt from this head and mode. The
     * observed VBlank begins at the end of the last active line. */
    if (!s.PixelHz || !s.Htotal || !s.Vtotal || s.Frequency<=0 || s.Frequency>MAXULONG ||
        s.VblankQpc<=0 || s.Now<s.VblankQpc) return STATUS_DEVICE_NOT_READY;
    UINT64 elapsed=(UINT64)(s.Now-s.VblankQpc);
    UINT64 line_ticks=(UINT64)s.Frequency*s.Htotal;
    UINT64 frame_ticks=(line_ticks*s.Vtotal+s.PixelHz-1)/s.PixelHz;
    if (elapsed>=2*frame_ticks) return STATUS_DEVICE_NOT_READY;
    line=(UINT)((elapsed*s.PixelHz/line_ticks)%s.Vtotal);
    UINT blank_lines=s.Vtotal-s.Height;
    args->InVerticalBlank=line<blank_lines;
    args->ScanLine=args->InVerticalBlank ? 0 : line-blank_lines;
    return STATUS_SUCCESS;
}

/* With zero hardware pointer caps, Windows composites the software cursor.
 * Keep the display DDI pair available for a hardware-pointer hide request.
 */
static NTSTATUS APIENTRY set_pointer_position(HANDLE context, const DXGKARG_SETPOINTERPOSITION *args)
{
    PAGED_CODE();
    if (!context || !args)
        return STATUS_INVALID_PARAMETER;
    if (args->VidPnSourceId != 0)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    return args->Flags.Visible ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
}

static NTSTATUS APIENTRY set_pointer_shape(HANDLE context, const DXGKARG_SETPOINTERSHAPE *args)
{
    PAGED_CODE();
    if (!context || !args)
        return STATUS_INVALID_PARAMETER;
    if (args->VidPnSourceId != 0)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    return STATUS_NOT_IMPLEMENTED;
}

typedef struct _SNAPSHOT_ACTION {
    TG_GPU_ADAPTER *Adapter;
    struct tg_gpu_panel_snapshot_v2 Data;
    NTSTATUS Status;
} SNAPSHOT_ACTION;

static struct tg_gpu_panel_binding_snapshot snapshot_binding(const TG_GPU_PANEL_FLIP *flip)
{
    return (struct tg_gpu_panel_binding_snapshot){.address=flip->Address,.present=flip->PresentId,
        .submission=flip->Submission,.storage=flip->Storage,
        .physical_rotation=flip->Rotation,.visible=flip->Visible};
}

static BOOLEAN snapshot_panel(PVOID context)
{
    SNAPSHOT_ACTION *action = context;
    TG_GPU_ADAPTER *adapter = action->Adapter;
    TG_GPU_PANEL *panel = &adapter->Panel;
    struct tg_gpu_panel_snapshot *s = &action->Data.base;
    if (!panel->Dc.owned || panel->Stopping) {
        action->Status = STATUS_DEVICE_NOT_READY;
        return TRUE;
    }
    const struct tg_t214_dc_io *io = &panel->Dc.io;
    s->luid_low = adapter->Engine.AdapterLuid.LowPart;
    s->luid_high = adapter->Engine.AdapterLuid.HighPart;
    s->path_rotation = panel->PathRotation;
    s->source_visible = panel->SourceVisible;
    s->target_active = panel->TargetActive;
    s->pending_address = panel->Pending.Address;
    s->pending_present = panel->Pending.PresentId;
    s->displayed_address = panel->Displayed.Address;
    s->displayed_present = panel->Displayed.PresentId;
    action->Data.pending = snapshot_binding(&panel->Pending);
    action->Data.displayed = snapshot_binding(&panel->Displayed);
    action->Data.next_submission = panel->NextSubmission;
    action->Data.completed_submission = panel->CompletedSubmission;
    s->state_control_before = io->read32(io->context, T214_DC_STATE_CONTROL);
    const UINT access = io->read32(io->context, T214_DC_STATE_ACCESS);
    io->write32(io->context, T214_DC_STATE_ACCESS, access | T214_DC_READ_ACTIVE);
    s->address = (UINT64)io->read32(io->context, T214_DC_WIN_A_ADDR) |
        (UINT64)io->read32(io->context, T214_DC_WIN_A_ADDR_HI) << 32;
    s->options = io->read32(io->context, T214_DC_WIN_A_OPTIONS);
    s->pitch = io->read32(io->context, T214_DC_WIN_A_STRIDE) & 0xffffu;
    s->h_offset = io->read32(io->context, T214_DC_WIN_A_H_OFFSET);
    s->v_offset = io->read32(io->context, T214_DC_WIN_A_V_OFFSET);
    s->surface_kind = io->read32(io->context, T214_DC_WIN_A_SURFACE_KIND);
    s->output_size = io->read32(io->context, T214_DC_WIN_A_SIZE);
    s->prescaled_size = io->read32(io->context, T214_DC_WIN_A_PRESCALED);
    s->dda = io->read32(io->context, T214_DC_WIN_A_DDA);
    s->panel_active = io->read32(io->context, T214_DC_ACTIVE_SIZE);
    const BOOLEAN geometry =
        io->read32(io->context, T214_DC_WIN_A_BYTE_SWAP) == 0 &&
        io->read32(io->context, T214_DC_WIN_A_BUFFER) == 0 &&
        io->read32(io->context, T214_DC_WIN_A_COLOR) == T214_DC_COLOR_BGRA8888 &&
        io->read32(io->context, T214_DC_WIN_A_POSITION) == 0 &&
        io->read32(io->context, T214_DC_WIN_A_H_INITIAL_DDA) == 0 &&
        io->read32(io->context, T214_DC_WIN_A_V_INITIAL_DDA) == 0;
    io->write32(io->context, T214_DC_STATE_ACCESS, access);
    (void)io->read32(io->context, T214_DC_STATE_ACCESS);
    s->interrupt_status = io->read32(io->context, T214_DC_INT_STATUS);
    s->underflow = io->read32(io->context, T214_DC_WIN_A_UNDERFLOW);
    /* Never acknowledge an interrupt, advance Pending or trigger an activation.
     * The display synchronization lock prevents other CPU writers; ACT_REQ
     * brackets catch an in-flight hardware bank transition. */
    s->state_control_after = io->read32(io->context, T214_DC_STATE_CONTROL);
    if (!((s->state_control_before | s->state_control_after) &
          (T214_DC_GENERAL_ACT_REQ | T214_DC_WIN_A_ACT_REQ)))
        s->flags |= TG_GPU_PANEL_SNAPSHOT_STABLE;
    if (geometry && !s->surface_kind && s->output_size == T214_DC_PANEL_ACTIVE &&
        s->prescaled_size == T214_DC_PANEL_PRESCALED && s->dda == T214_DC_DDA_IDENTITY) {
        for (unsigned r = TG_T214_DC_IDENTITY; r <= TG_T214_DC_CCW270; ++r) {
            struct tg_t214_dc_layout layout;
            (void)tg_t214_dc_get_layout((enum tg_t214_dc_rotation)r, &layout);
            if ((s->options & T214_DC_WIN_TRANSFORM_BITS) != layout.options ||
                s->pitch != layout.pitch || s->h_offset != layout.h_offset ||
                s->v_offset != layout.v_offset)
                continue;
            s->rotation = r;
            s->width = layout.width;
            s->height = layout.height;
            s->flags |= TG_GPU_PANEL_SNAPSHOT_LAYOUT;
            break;
        }
    }
    const TG_GPU_PRIVATE_MEMORY *memory = &adapter->Tables.Scanout;
    const UINT64 base = (UINT64)memory->SystemPhysicalAddress.QuadPart;
    if ((s->flags & (TG_GPU_PANEL_SNAPSHOT_STABLE | TG_GPU_PANEL_SNAPSHOT_LAYOUT)) ==
            (TG_GPU_PANEL_SNAPSHOT_STABLE | TG_GPU_PANEL_SNAPSHOT_LAYOUT) &&
        memory->Handle && memory->CpuAddress && memory->Bytes >= T214_GPU_POST_FB_SIZE &&
        s->address >= base && !(s->address & (PAGE_SIZE - 1)) &&
        s->address - base <= memory->Bytes - T214_GPU_POST_FB_SIZE) {
        const volatile UCHAR *pixels = (volatile UCHAR *)memory->CpuAddress + (s->address - base);
        for (UINT i = 0; i < 4; ++i) {
            s->pixels[i].x = s->width * ((i & 1) ? 3 : 1) / 4;
            s->pixels[i].y = s->height * ((i & 2) ? 3 : 1) / 4;
            s->pixels[i].bgra = *(const volatile UINT32 *)(pixels +
                s->pixels[i].y * s->pitch + s->pixels[i].x * 4);
        }
        s->flags |= TG_GPU_PANEL_SNAPSHOT_PIXELS;
    }
    action->Status = STATUS_SUCCESS;
    return TRUE;
}

static NTSTATUS APIENTRY panel_escape(HANDLE context, const DXGKARG_ESCAPE *args)
{
    PAGED_CODE();
    /* HardwareAccess requests WDDM's second-level adapter serialization.
     * Debug privilege is also required: the active desktop is not necessarily
     * owned by the caller's process or interactive session. */
    if (!context || !args || args->Flags.Value != 1 || args->hDevice || args->hContext ||
        !args->pPrivateDriverData ||
        (args->PrivateDriverDataSize != sizeof(struct tg_gpu_panel_snapshot) &&
         args->PrivateDriverDataSize != sizeof(struct tg_gpu_panel_snapshot_v2)))
        return STATUS_INVALID_PARAMETER;
    if (!SeSinglePrivilegeCheck(RtlConvertLongToLuid(SE_DEBUG_PRIVILEGE), ExGetPreviousMode()))
        return STATUS_PRIVILEGE_NOT_HELD;
    struct { UINT magic, version, size; } request;
    RtlCopyMemory(&request, args->pPrivateDriverData, sizeof(request));
    if (request.magic != TG_GPU_PANEL_SNAPSHOT_MAGIC || request.size != args->PrivateDriverDataSize ||
        !((request.version == TG_GPU_PANEL_SNAPSHOT_VERSION && request.size == sizeof(struct tg_gpu_panel_snapshot)) ||
          (request.version == TG_GPU_PANEL_SNAPSHOT_VERSION2 && request.size == sizeof(struct tg_gpu_panel_snapshot_v2))))
        return STATUS_GRAPHICS_DRIVER_MISMATCH;
    SNAPSHOT_ACTION action = {.Adapter = context, .Data.base = {
        .magic = TG_GPU_PANEL_SNAPSHOT_MAGIC, .version = request.version,
        .size = request.size}, .Status = STATUS_UNSUCCESSFUL};
    NTSTATUS status = TgGpuPanelSynchronize(context, snapshot_panel, &action);
    if (NT_SUCCESS(status)) status = action.Status;
    if (NT_SUCCESS(status)) RtlCopyMemory(args->pPrivateDriverData, &action.Data, request.size);
    return status;
}

static BOOLEAN dc_scanout_mode_valid(const TG_GPU_PANEL *panel)
{
    if (!panel->Dc.owned || panel->Stopping || !panel->TargetActive || !panel->PostCpuAddress)
        return FALSE;
    const struct tg_t214_dc_io *io = &panel->Dc.io;
    const ULONG cmd = io->read32(io->context, T214_DC_COMMAND);
    const ULONG out = io->read32(io->context, T214_DC_OUTPUT_OPTIONS);
    const ULONG active_sz = io->read32(io->context, T214_DC_ACTIVE_SIZE);
    const ULONG sync_w = io->read32(io->context, T214_DC_SYNC_WIDTH);
    const ULONG back_p = io->read32(io->context, T214_DC_BACK_PORCH);
    const ULONG front_p = io->read32(io->context, T214_DC_FRONT_PORCH);
    if (cmd == MAXULONG || (cmd & T214_DC_MODE_MASK) != T214_DC_MODE_CONTINUOUS ||
        out == MAXULONG || !(out & T214_DC_DSI_ENABLE) ||
        active_sz != T214_DC_PANEL_ACTIVE ||
        sync_w != T214_DC_PANEL_SYNC ||
        back_p != T214_DC_PANEL_BACK ||
        front_p != T214_DC_PANEL_FRONT)
        return FALSE;

    const ULONG access = io->read32(io->context, T214_DC_STATE_ACCESS);
    io->write32(io->context, T214_DC_STATE_ACCESS, access | T214_DC_READ_ACTIVE);
    const ULONG win_size = io->read32(io->context, T214_DC_WIN_A_SIZE);
    const ULONG win_presc = io->read32(io->context, T214_DC_WIN_A_PRESCALED);
    const ULONG win_color = io->read32(io->context, T214_DC_WIN_A_COLOR);
    const ULONG win_dda = io->read32(io->context, T214_DC_WIN_A_DDA);
    const ULONG win_pos = io->read32(io->context, T214_DC_WIN_A_POSITION);
    const ULONG win_kind = io->read32(io->context, T214_DC_WIN_A_SURFACE_KIND);
    io->write32(io->context, T214_DC_STATE_ACCESS, access);
    (void)io->read32(io->context, T214_DC_STATE_ACCESS);

    return win_size == T214_DC_PANEL_ACTIVE &&
        win_presc == T214_DC_PANEL_PRESCALED &&
        win_color == T214_DC_COLOR_BGRA8888 &&
        win_dda == T214_DC_DDA_IDENTITY &&
        win_pos == 0u &&
        win_kind == 0u;
}

/* Bounded HIGH_LEVEL-safe GPU cancellation/isolation via SoC MC/PMC/CAR (N2):
 * preserves Display A resources, never takes spinlocks or issues blind BAR0 PRI
 * reads on a wedged GPU, and fails if in-flight GPU work cannot be isolated. */
static NTSTATUS isolate_gpu_for_system_display(TG_GPU_ADAPTER *adapter)
{
    InterlockedExchange(&adapter->Engine.FaultIsr.Armed, 0);
    InterlockedExchange(&adapter->Engine.FaultIsr.ActiveEpoch, 0);
    adapter->Engine.Stopping = TRUE;
    if (adapter->QueueReady)
        adapter->Queue.Paused = TRUE;
    if (adapter->Resources.LicMapping &&
        adapter->Resources.Lic.u.Memory.Length >= T214_GPU_LIC_SIZE) {
        volatile PULONG lic = (volatile PULONG)adapter->Resources.LicMapping;
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)lic + 20u), T214_GPU_LIC_STALL);
        WRITE_REGISTER_ULONG((PULONG)((PUCHAR)lic + 8u), T214_GPU_LIC_STALL);
        TgGpuDataSyncBarrier();
    }

    const BOOLEAN queue_busy = adapter->QueueReady &&
        (adapter->Queue.Current.Engine != NULL ||
         (adapter->Queue.Pending.Flink != NULL && !IsListEmpty(&adapter->Queue.Pending)));
    const BOOLEAN work_in_flight = adapter->Engine.Active != NULL ||
        adapter->Engine.Notification != NULL ||
        adapter->Engine.Channel.referenced ||
        adapter->Engine.Channel.submitted ||
        queue_busy;
    const BOOLEAN gpu_live = (adapter->Hardware.Power.owned || adapter->Hardware.Power.ready) &&
        !adapter->Hardware.Isolated;
    if (!gpu_live && !work_in_flight)
        return STATUS_SUCCESS;

    volatile PULONG clamp_reg = (adapter->Resources.Mapping[TgGpuClamp] &&
        adapter->Resources.Memory[TgGpuClamp].u.Memory.Length >= 4u) ?
        (volatile PULONG)adapter->Resources.Mapping[TgGpuClamp] : NULL;
    volatile PUCHAR car_base = (adapter->Resources.Mapping[TgGpuCarX] &&
        adapter->Resources.Memory[TgGpuCarX].u.Memory.Length >= 0x18u) ?
        (volatile PUCHAR)adapter->Resources.Mapping[TgGpuCarX] : NULL;

    /* Already isolated prior to SystemDisplayEnable: verify hardware clamp/reset
     * if mapped, or accept software-isolated state when power is already down. */
    if (adapter->Hardware.Isolated && !adapter->Hardware.Power.ready) {
        if (clamp_reg && car_base) {
            const ULONG c = READ_REGISTER_ULONG((PULONG)clamp_reg);
            const ULONG r = READ_REGISTER_ULONG((PULONG)(car_base + 0x0cu));
            TgGpuDataSyncBarrier();
            if (c == MAXULONG || r == MAXULONG || !(c & 1u) || !(r & (1u << 24)))
                return STATUS_DEVICE_DATA_ERROR;
        } else if (adapter->Hardware.Power.owned) {
            return STATUS_DEVICE_NOT_READY;
        }
        return STATUS_SUCCESS;
    }

    volatile PULONG mc_flush = (adapter->Resources.Mapping[TgGpuMcFlush] &&
        adapter->Resources.Memory[TgGpuMcFlush].u.Memory.Length >= 8u) ?
        (volatile PULONG)adapter->Resources.Mapping[TgGpuMcFlush] : NULL;
    if (!clamp_reg || !car_base || !mc_flush)
        return STATUS_DEVICE_NOT_READY;

    /* Block and drain GPU DMA clients at Tegra MC without disturbing Display A.
     * Follow NVIDIA Tegra MC (tegra_mc_flush) and tg_gpu_power_drain: require
     * initial bit 2 sample plus 5 consecutive identical follow-up reads so a
     * transient 1->0 status pulse can never bypass isolation (N2). */
    {
        volatile PULONG mc_status = (volatile PULONG)((PUCHAR)mc_flush + 4u);
        const ULONG old_flush = READ_REGISTER_ULONG((PULONG)mc_flush);
        if (old_flush == MAXULONG)
            return STATUS_DEVICE_DATA_ERROR;
        WRITE_REGISTER_ULONG((PULONG)mc_flush, old_flush | (1u << 2));
        TgGpuDataSyncBarrier();
        const ULONG req_flush = READ_REGISTER_ULONG((PULONG)mc_flush);
        TgGpuDataSyncBarrier();
        if (req_flush == MAXULONG || !(req_flush & (1u << 2)))
            return STATUS_DEVICE_DATA_ERROR;
        BOOLEAN drained = FALSE;
        for (UINT i = 0; i < 5000u; ++i) {
            const ULONG st = READ_REGISTER_ULONG((PULONG)mc_status);
            TgGpuDataSyncBarrier();
            if (st == MAXULONG)
                return STATUS_DEVICE_DATA_ERROR;
            if (st & (1u << 2)) {
                UINT sample;
                for (sample = 0u; sample < 5u; ++sample) {
                    const ULONG check = READ_REGISTER_ULONG((PULONG)mc_status);
                    TgGpuDataSyncBarrier();
                    if (check == MAXULONG)
                        return STATUS_DEVICE_DATA_ERROR;
                    if (check != st)
                        break;
                }
                if (sample == 5u) {
                    drained = TRUE;
                    break;
                }
            }
            KeStallExecutionProcessor(1);
        }
        if (!drained)
            return STATUS_IO_TIMEOUT;
    }

    /* Assert PMC_GPU_CLAMP, CAR_RESET_SET (GPU_GATE), and CAR_CLOCK_CLR. */
    const ULONG old_clamp = READ_REGISTER_ULONG((PULONG)clamp_reg);
    if (old_clamp == MAXULONG)
        return STATUS_DEVICE_DATA_ERROR;
    WRITE_REGISTER_ULONG((PULONG)clamp_reg, old_clamp | 1u);
    TgGpuDataSyncBarrier();
    for (UINT i = 0; i < 10u; ++i)
        KeStallExecutionProcessor(1);
    const ULONG clamp_after = READ_REGISTER_ULONG((PULONG)clamp_reg);
    TgGpuDataSyncBarrier();
    if (clamp_after == MAXULONG || !(clamp_after & 1u))
        return STATUS_DEVICE_DATA_ERROR;

    WRITE_REGISTER_ULONG((PULONG)(car_base + 0x10u), 1u << 24);
    TgGpuDataSyncBarrier();
    for (UINT i = 0; i < 10u; ++i)
        KeStallExecutionProcessor(1);
    const ULONG reset_after = READ_REGISTER_ULONG((PULONG)(car_base + 0x0cu));
    TgGpuDataSyncBarrier();
    if (reset_after == MAXULONG || !(reset_after & (1u << 24)))
        return STATUS_DEVICE_DATA_ERROR;

    WRITE_REGISTER_ULONG((PULONG)(car_base + 0x08u), (1u << 24) | (1u << 29));
    TgGpuDataSyncBarrier();

    adapter->Hardware.Power.ready = false;
    adapter->Hardware.Isolated = TRUE;
    adapter->Platform.PreservedGpuIsolated = TRUE;
    InterlockedExchange(&adapter->Engine.FaultIsr.GpuUnreachable, 1);
    return STATUS_SUCCESS;
}

/* BugCheck / shutdown display takeover: runs at arbitrary IRQL (including
 * HIGH_LEVEL) with no locks, allocations, waits, or blind GPU BAR0 MMIO.
 * Cancels/isolates in-flight GPU work via SoC MC/PMC/CAR and switches Display A
 * Window A directly onto the pre-mapped linear POST framebuffer. */
static NTSTATUS APIENTRY system_display_enable(PVOID context, D3DDDI_VIDEO_PRESENT_TARGET_ID target,
    PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS flags, UINT *width, UINT *height, D3DDDIFORMAT *format)
{
    TG_GPU_ADAPTER *adapter = context;
    UNREFERENCED_PARAMETER(flags);
    if (!adapter || !width || !height || !format)
        return STATUS_INVALID_PARAMETER;
    TG_GPU_PANEL *panel = &adapter->Panel;
    if (!panel->Dc.owned || panel->Stopping || !panel->TargetActive || !panel->PostCpuAddress)
        return STATUS_DEVICE_NOT_READY;
    if (target != D3DDDI_ID_UNINITIALIZED && target != panel->Boot.TargetId)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    if (!dc_scanout_mode_valid(panel))
        return STATUS_DEVICE_NOT_READY;

    NTSTATUS iso_status = isolate_gpu_for_system_display(adapter);
    if (!NT_SUCCESS(iso_status))
        return iso_status;

    const struct tg_t214_dc_io *io = &panel->Dc.io;

    volatile ULONG *fb = (volatile ULONG *)panel->PostCpuAddress;
    const SIZE_T words = T214_GPU_POST_FB_SIZE / sizeof(ULONG);
    for (SIZE_T i = 0; i < words; ++i)
        fb[i] = 0u;
    TgGpuDataSyncBarrier();

    const ULONG options = io->read32(io->context, T214_DC_WIN_A_OPTIONS);
    const BOOLEAN same_layout = !(options & T214_DC_WIN_TRANSFORM_BITS) &&
        (io->read32(io->context, T214_DC_WIN_A_STRIDE) & 0xffffu) == T214_DC_PANEL_PITCH &&
        io->read32(io->context, T214_DC_WIN_A_H_OFFSET) == 0u &&
        io->read32(io->context, T214_DC_WIN_A_V_OFFSET) == 0u;
    /* Only an address-only switch on an already-visible native surface may use
     * HBlank (HCOUNTER); visibility or layout changes must latch at VBlank. */
    const BOOLEAN hcounter = same_layout && ((options & T214_DC_WIN_ENABLE) != 0u);
    const ULONG act = io->read32(io->context, T214_DC_REG_ACT_CONTROL);
    const ULONG next_act = (act & ~T214_DC_WIN_A_HCOUNTER) |
        (hcounter ? T214_DC_WIN_A_HCOUNTER : 0u);
    if (next_act != act)
        io->write32(io->context, T214_DC_REG_ACT_CONTROL, next_act);
    io->write32(io->context, T214_DC_WIN_A_OPTIONS,
                (options & ~T214_DC_WIN_TRANSFORM_BITS) | T214_DC_WIN_ENABLE);
    io->write32(io->context, T214_DC_WIN_A_STRIDE,
                (io->read32(io->context, T214_DC_WIN_A_STRIDE) & 0xffff0000u) | T214_DC_PANEL_PITCH);
    io->write32(io->context, T214_DC_WIN_A_H_OFFSET, 0u);
    io->write32(io->context, T214_DC_WIN_A_V_OFFSET, 0u);
    io->write32(io->context, T214_DC_WIN_A_ADDR, T214_GPU_POST_FB_BASE);
    const ULONG group = T214_DC_GENERAL_ACT_REQ | T214_DC_WIN_A_ACT_REQ;
    io->write32(io->context, T214_DC_STATE_CONTROL, group << 8);
    (void)io->read32(io->context, T214_DC_STATE_CONTROL);
    io->write32(io->context, T214_DC_STATE_CONTROL, group);
    (void)io->read32(io->context, T214_DC_STATE_CONTROL);
    for (UINT i = 0; i < 25000u; ++i) {
        if (!(io->read32(io->context, T214_DC_STATE_CONTROL) & group))
            break;
        KeStallExecutionProcessor(1);
    }

    /* Strictly verify that ACT_REQ cleared, the active bank latched the visible
     * POST framebuffer, AND Display A mode, timings, active geometry and target
     * state remain valid at completion (N2 / M3 / T3). */
    struct tg_t214_dc_scanout active = {0};
    if ((io->read32(io->context, T214_DC_STATE_CONTROL) & group) ||
        !tg_t214_dc_latched_surface(&panel->Dc, &active) ||
        active.address != T214_GPU_POST_FB_BASE || !active.visible ||
        active.rotation != TG_T214_DC_IDENTITY)
        return STATUS_IO_TIMEOUT;
    if (!dc_scanout_mode_valid(panel))
        return STATUS_DEVICE_NOT_READY;

    if (panel->PathRotation == D3DKMDT_VPPR_IDENTITY ||
        panel->PathRotation == D3DKMDT_VPPR_ROTATE180) {
        panel->SystemDisplayWidth = T214_DC_PANEL_WIDTH;
        panel->SystemDisplayHeight = T214_DC_PANEL_HEIGHT;
    } else {
        panel->SystemDisplayWidth = T214_DC_PANEL_HEIGHT;
        panel->SystemDisplayHeight = T214_DC_PANEL_WIDTH;
    }
    *width = panel->SystemDisplayWidth;
    *height = panel->SystemDisplayHeight;
    *format = D3DDDIFMT_A8R8G8B8;
    return STATUS_SUCCESS;
}

static VOID APIENTRY system_display_write(PVOID context, PVOID source, UINT width, UINT height,
    UINT stride, UINT pos_x, UINT pos_y)
{
    TG_GPU_ADAPTER *adapter = context;
    if (!adapter || !source || !width || !height)
        return;
    TG_GPU_PANEL *panel = &adapter->Panel;
    if (!panel->PostCpuAddress)
        return;
    const BOOLEAN portrait = (panel->PathRotation == D3DKMDT_VPPR_IDENTITY ||
                              panel->PathRotation == D3DKMDT_VPPR_ROTATE180);
    const UINT logical_w = panel->SystemDisplayWidth ? panel->SystemDisplayWidth :
        (portrait ? T214_DC_PANEL_WIDTH : T214_DC_PANEL_HEIGHT);
    const UINT logical_h = panel->SystemDisplayHeight ? panel->SystemDisplayHeight :
        (portrait ? T214_DC_PANEL_HEIGHT : T214_DC_PANEL_WIDTH);
    if (pos_x >= logical_w || pos_y >= logical_h)
        return;
    const UINT max_w = (width > logical_w - pos_x) ? (logical_w - pos_x) : width;
    const UINT max_h = (height > logical_h - pos_y) ? (logical_h - pos_y) : height;
    const D3DKMDT_VIDPN_PRESENT_PATH_ROTATION rot = panel->PathRotation;
    const UCHAR *src = (const UCHAR *)source;
    volatile ULONG *dst = (volatile ULONG *)panel->PostCpuAddress;

    for (UINT y = 0; y < max_h; ++y) {
        const ULONG *row = (const ULONG *)(src + (SIZE_T)y * stride);
        const UINT ly = pos_y + y;
        for (UINT x = 0; x < max_w; ++x) {
            const UINT lx = pos_x + x;
            UINT px, py;
            if (rot == D3DKMDT_VPPR_IDENTITY) {
                px = lx;
                py = ly;
            } else if (rot == D3DKMDT_VPPR_ROTATE180) {
                px = (T214_DC_PANEL_WIDTH - 1u) - lx;
                py = (T214_DC_PANEL_HEIGHT - 1u) - ly;
            } else if (rot == D3DKMDT_VPPR_ROTATE270) {
                px = ly;
                py = (T214_DC_PANEL_HEIGHT - 1u) - lx;
            } else {
                px = (T214_DC_PANEL_WIDTH - 1u) - ly;
                py = lx;
            }
            dst[(SIZE_T)py * T214_DC_PANEL_WIDTH + px] = row[x];
        }
    }
    TgGpuDataSyncBarrier();
}

void TgGpuRegisterPanelScanout(DRIVER_INITIALIZATION_DATA *ddis)
{
    ddis->DxgkDdiInterruptRoutine = panel_interrupt;
    ddis->DxgkDdiControlInterrupt = control_interrupt;
    ddis->DxgkDdiGetScanLine = get_scanline;
    ddis->DxgkDdiSetPointerPosition = set_pointer_position;
    ddis->DxgkDdiSetPointerShape = set_pointer_shape;
    ddis->DxgkDdiSetVidPnSourceAddress = set_primary;
    ddis->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 = set_primary_mpo;
    ddis->DxgkDdiCheckMultiPlaneOverlaySupport3 = check_mpo;
    ddis->DxgkDdiGetMultiPlaneOverlayCaps = get_mpo_caps;
    ddis->DxgkDdiEscape = panel_escape;
    ddis->DxgkDdiSystemDisplayEnable = system_display_enable;
    ddis->DxgkDdiSystemDisplayWrite = system_display_write;
}
