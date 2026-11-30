/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_DXGK_INTERFACE_H
#define TG_GPU_DXGK_INTERFACE_H
#include <ntddk.h>
#include <dispmprt.h>

/* FreeContiguousMemory is the last callback required by this miniport.
 * In the WDK layout it follows both handle callbacks and AllocateContiguousMemory. */
static inline ULONG TgGpuDxgkInterfaceBytes(const DXGKRNL_INTERFACE *dxgk)
{
    ULONG limit;
    if(!dxgk || dxgk->Size<RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE,DxgkCbFreeContiguousMemory) ||
       dxgk->Version<DXGKDDI_INTERFACE_VERSION_WDDM2_4 || !dxgk->DeviceHandle ||
       !dxgk->DxgkCbAllocateContiguousMemory || !dxgk->DxgkCbFreeContiguousMemory ||
       !dxgk->DxgkCbSynchronizeExecution || !dxgk->DxgkCbNotifyInterrupt ||
       !dxgk->DxgkCbQueueDpc || !dxgk->DxgkCbNotifyDpc || !dxgk->DxgkCbReserveGpuVirtualAddressRange)
        return 0;
    if(dxgk->Version<DXGKDDI_INTERFACE_VERSION_WDDM2_5)
        limit=RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE,DxgkCbReportDiagnostic);
    else if(dxgk->Version<DXGKDDI_INTERFACE_VERSION_WDDM2_6)
        limit=RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE,DxgkCbSignalEvent);
    else
        limit=RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE,DxgkCbSaveMemoryForHotUpdate);
    /* The tail is an array of pointer-sized fields. Never retain part of one. */
    return (ULONG)ALIGN_DOWN_BY(min(dxgk->Size,limit),sizeof(PVOID));
}

static inline VOID TgGpuCopyDxgkInterface(DXGKRNL_INTERFACE *out,
    const DXGKRNL_INTERFACE *in,ULONG bytes)
{
    RtlCopyMemory(out,in,bytes);
    RtlZeroMemory((UCHAR *)out+bytes,sizeof(*out)-bytes);
    out->Size=bytes;
}
#endif
