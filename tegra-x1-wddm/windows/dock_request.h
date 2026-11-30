/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_DOCK_REQUEST_H
#define TG_GPU_DOCK_REQUEST_H
#include <ntddk.h>
typedef struct _TG_DOCK_REQUEST TG_DOCK_REQUEST;
/* One outstanding dock request per adapter. Caller retains this receipt
 * across timeout/cancellation, consumes its terminal result (including a
 * late rail token), and only then releases it or issues the next operation.
 * Referenced platform File/Owner objects come from ReferencePlatformBridge;
 * Battery queries use its real File with the same miniport Owner.
 */
NTSTATUS TgDockRequestBegin(PFILE_OBJECT File,PDEVICE_OBJECT Owner,ULONG Ioctl,
    const VOID *Input,ULONG InputBytes,ULONG OutputBytes,TG_DOCK_REQUEST **Out);
NTSTATUS TgDockRequestWait(TG_DOCK_REQUEST *,ULONG Milliseconds,VOID *Output,ULONG Bytes);
BOOLEAN TgDockRequestCompleted(TG_DOCK_REQUEST *);
BOOLEAN TgDockRequestSubmitted(TG_DOCK_REQUEST *);
VOID TgDockRequestCancel(TG_DOCK_REQUEST *);
NTSTATUS TgDockRequestRelease(TG_DOCK_REQUEST **);
#endif
