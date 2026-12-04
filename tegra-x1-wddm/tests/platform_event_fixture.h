/* SPDX-License-Identifier: MIT */
/* Controlled WDK imports for the reusable platform WAIT IRP. */
static VOID NTAPI ModelClearEvent(PRKEVENT event) { event->Header.SignalState=0; }
static VOID NTAPI ModelReuseIrp(PIRP irp,NTSTATUS status)
{
    USHORT size=irp->Size;
    CCHAR count=irp->StackCount;
    RtlZeroMemory(irp,size);
    irp->Size=size;
    irp->StackCount=count;
    irp->Type=IO_TYPE_IRP;
    irp->CurrentLocation=(CCHAR)(count+1);
    irp->Tail.Overlay.CurrentStackLocation=(PIO_STACK_LOCATION)(irp+1)+count;
    irp->IoStatus.Status=status;
}
__typeof__(&KeClearEvent) const __imp_KeClearEvent=ModelClearEvent;
__typeof__(&IoReuseIrp) const __imp_IoReuseIrp=ModelReuseIrp;
