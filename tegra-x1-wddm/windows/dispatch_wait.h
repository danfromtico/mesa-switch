/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_DISPATCH_WAIT_H
#define TG_GPU_DISPATCH_WAIT_H
#include <ntifs.h>

/* Reuse the established one-second teardown budget. This bounds the wait,
 * not the operation protected by the mutex. A failure never owns the mutex
 * and must not release another thread's lock or destroy its live objects. */
#define TG_GPU_WAIT_100NS (-10000000LL)

static __inline NTSTATUS TgGpuWaitForGate(PKMUTEX gate, PKEVENT stop)
{
    LARGE_INTEGER timeout={.QuadPart=TG_GPU_WAIT_100NS};
    NTSTATUS status;
    if(stop) {
        /* Stop first: when both objects are signaled, no new work is admitted.
         * A successful gate result still needs the caller's locked state check
         * because Stop can be signaled immediately after this wait returns. */
        PVOID objects[2]={stop,gate};
        status=KeWaitForMultipleObjects(2,objects,WaitAny,Executive,KernelMode,
            FALSE,&timeout,NULL);
        if(status==STATUS_WAIT_0)return STATUS_CANCELLED;
        if(status==STATUS_WAIT_0+1)return STATUS_SUCCESS;
        if(status==STATUS_ABANDONED_WAIT_0+1) {
            (VOID)KeReleaseMutex(gate,FALSE);return STATUS_UNSUCCESSFUL;
        }
    } else {
        status=KeWaitForSingleObject(gate,Executive,KernelMode,FALSE,&timeout);
        if(status==STATUS_SUCCESS)return STATUS_SUCCESS;
        if(status==STATUS_ABANDONED_WAIT_0) {
            (VOID)KeReleaseMutex(gate,FALSE);return STATUS_UNSUCCESSFUL;
        }
    }
    /* STATUS_TIMEOUT satisfies NT_SUCCESS, but did not acquire the mutex. */
    return status==STATUS_TIMEOUT?STATUS_IO_TIMEOUT:
        (NT_SUCCESS(status)?STATUS_UNSUCCESSFUL:status);
}
#endif
