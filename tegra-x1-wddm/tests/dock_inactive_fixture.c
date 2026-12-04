/* SPDX-License-Identifier: MIT
 * Existing internal-only fixtures have no dock resource/provider. Active
 * coordinator ownership and external routing are covered separately. */
#include "../windows/adapter.h"
__declspec(dllimport) void __stdcall ExitProcess(ULONG);
#define CHECK(x) do{if(!(x))ExitProcess(__LINE__);}while(0)
NTSTATUS TgDockFixtureStopStatus;
static VOID inactive(const TG_GPU_ADAPTER *a)
{CHECK(!a->Resources.DockAvailable&&!a->Dock.Thread&&!a->Dock.Token&&!a->Dock.Request&&!a->Dock.Selected);}
VOID TgGpuDockInitialize(TG_GPU_ADAPTER *a){inactive(a);a->Dock.Initialized=TRUE;}
NTSTATUS TgGpuDockStart(TG_GPU_ADAPTER *a){inactive(a);return STATUS_NOT_SUPPORTED;}
NTSTATUS TgGpuDockStop(TG_GPU_ADAPTER *a){inactive(a);return TgDockFixtureStopStatus;}
BOOLEAN TgGpuDockTarget(const TG_GPU_ADAPTER *a,ULONG id){return a->Dock.Reported && id==a->Dock.Target;}
ULONG TgGpuDockModes(TG_GPU_ADAPTER *a){inactive(a);return 0;}
BOOLEAN TgGpuDockConnected(TG_GPU_ADAPTER *a){inactive(a);return FALSE;}
NTSTATUS TgGpuDockDescriptor(TG_GPU_ADAPTER *a,PDXGK_DEVICE_DESCRIPTOR descriptor)
{(VOID)descriptor;inactive(a);CHECK(FALSE);return STATUS_NOT_SUPPORTED;}
NTSTATUS TgGpuDockSetTarget(TG_GPU_ADAPTER *a,ULONG target,ULONG mode,BOOLEAN active)
{(VOID)target;(VOID)mode;(VOID)active;inactive(a);CHECK(FALSE);return STATUS_NOT_SUPPORTED;}
NTSTATUS TgGpuDockSetVisibility(TG_GPU_ADAPTER *a,BOOLEAN visible)
{(VOID)visible;inactive(a);CHECK(FALSE);return STATUS_NOT_SUPPORTED;}
NTSTATUS TgGpuDockFlip(TG_GPU_ADAPTER *a,const TG_DOCK_FLIP *flip,BOOLEAN wait)
{(VOID)flip;(VOID)wait;inactive(a);CHECK(FALSE);return STATUS_NOT_SUPPORTED;}
NTSTATUS TgGpuDockControlVblank(TG_GPU_ADAPTER *a){inactive(a);return STATUS_SUCCESS;}
BOOLEAN TgGpuDockInterrupt(TG_GPU_ADAPTER *a){inactive(a);return FALSE;}
