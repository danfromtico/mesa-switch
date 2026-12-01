/* SPDX-License-Identifier: MIT
 * Existing LCD scanout controls have no DSI resource/brightness owner.
 * Active OLED interface/transport is exercised by test-brightness.exe.
 */
#include "../windows/adapter.h"
__declspec(dllimport) void __stdcall ExitProcess(ULONG);
NTSTATUS TgGpuBrightnessStop(TG_GPU_ADAPTER *a)
{
    if(a->Resources.AulaBrightness||a->Brightness.Dsi.valid||a->Brightness.Dsi.dirty)ExitProcess(__LINE__);
    return STATUS_SUCCESS;
}
NTSTATUS TgGpuBrightnessPower(TG_GPU_ADAPTER *a,BOOLEAN active)
{
    UNREFERENCED_PARAMETER(active);
    return TgGpuBrightnessStop(a);
}
