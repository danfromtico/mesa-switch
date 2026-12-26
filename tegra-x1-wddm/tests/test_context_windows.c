/* SPDX-License-Identifier: MIT */
#include "../windows/context.h"
#include "../windows/work_queue.h"
#include "../windows/allocation.h"
#include "../windows/query.h"
#include "display_abi.h"
#include "../windows/adapter.h"
#include "../windows/paging_dispatch.h"
#include "../windows/submit_ddi.h"
#include "../windows/reset_backend.h"
#include "../windows/present.h"
#include "../core/present_blit.h"
#include "../platform/t214_resources.h"
#include "../core/nvk_mme_programs.h"
#include "nouveau/headers/nvidia/classes/clb197.h"
#include "nouveau/vulkan/nvk_mme_slots.h"
#include <ntimage.h>
#include "platform_unicode_fixture.h"
#include "platform_event_fixture.h"
static NTSTATUS SubmitModel(TG_GPU_CONTEXT_ENGINE *,const DXGKARG_SUBMITCOMMANDVIRTUAL *);
static void TestGraphicsTemplate(TG_GPU_CONTEXT_ENGINE *);

static ULONG_PTR image_cookie=0x00002b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={
    .Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&image_cookie
};
extern BOOLEAN TgTestDropNextFirClear;
static ULONG restart_gpu_regs[T214_GPU_REG_SIZE/4];
void TgTestFaultLic(PULONG registers, BOOLEAN ignore_set, BOOLEAN ignore_clear);

__declspec(dllimport) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
__declspec(dllimport) PVOID __stdcall VirtualAlloc(PVOID,SIZE_T,ULONG,ULONG);
__declspec(dllimport) BOOL __stdcall VirtualFree(PVOID,SIZE_T,ULONG);
#define CHECK(x) do { if (!(x)) ExitProcess(__LINE__); } while (0)
void *memset(void *p,int value,size_t n)
{ UCHAR *d=p; while(n--) *d++=(UCHAR)value; return p; }
void *memcpy(void *p,const void *source,size_t n)
{ UCHAR *d=p;const UCHAR *s=source;while(n--) *d++=*s++;return p; }

/* The platform bridge now imports unload-safe IRP/PnP functions. Context
 * controls never open that bridge; fail if any of these substitutes is called.
 * Bridge execution/lifetime is covered separately by test-platform/test-dvfs. */
int memcmp(const void *a,const void *b,size_t n)
{const UCHAR *x=a,*y=b;for(;n--;++x,++y)if(*x!=*y)return (int)*x-(int)*y;return 0;}
static KIRQL level;
static TG_GPU_CONTEXT_ENGINE *prepare_probe_engine;
static TG_GPU_CONTEXT_WORK *prepare_probe_work;
static UINT prepare_probe_calls;
/* Only the context fixture redirects this call. Execute the real control
 * buffer encoder after checking its IRQL and retained ownership. */
bool TestPrepareIndirect(void *commands,size_t bytes,uint64_t physical,uint64_t va,
    void *instance,size_t instance_bytes,uint64_t instance_physical,
    uint64_t app_va,uint32_t app_bytes,uint64_t indirect_va,uint32_t indirect_bytes,
    uint32_t suffix_offset,uint32_t fence_value,uint32_t *gp_put)
{
    CHECK(level==PASSIVE_LEVEL);
    if(prepare_probe_engine) {
        TG_GPU_CONTEXT_ENGINE *e=prepare_probe_engine;
        TG_GPU_CONTEXT_WORK *w=prepare_probe_work;
        CHECK(w && !e->Lock && e->Active==w && w->HardwareBusy && w->Context && w->Context->References);
        CHECK(TgGpuDdiDestroyContext(w->Context)==STATUS_DEVICE_BUSY);
        CHECK(TgGpuSignalContextWork(e,w,NULL)==STATUS_DEVICE_BUSY);
        CHECK(TgGpuContextWorkFinished(e,w)==STATUS_DEVICE_BUSY);
        TG_GPU_ROOT_TABLE canonical=w->Context->Root;
        NTSTATUS root_status=w->Context->RootStatus;
        DXGKARG_SETROOTPAGETABLE request={.hContext=w->Context,
            .Address=canonical.Address,.NumEntries=canonical.Entries};
        TgGpuDdiSetRootPageTable(e,&request);
        CHECK(w->Context->RootStatus==STATUS_GRAPHICS_ALLOCATION_BUSY &&
              !w->Context->Root.Valid && w->Root.Valid &&
              w->Root.DeviceAddress==canonical.DeviceAddress);
        /* Restore only fixture input for subsequent independent controls. */
        w->Context->Root=canonical;w->Context->RootStatus=root_status;
        ++prepare_probe_calls;
    }
    return tg_gpu_prepare_indirect_submission(commands,bytes,physical,va,instance,instance_bytes,
        instance_physical,app_va,app_bytes,indirect_va,indirect_bytes,suffix_offset,fence_value,gp_put);
}
static POBJECT_TYPE context_file_type=(POBJECT_TYPE)(ULONG_PTR)0x46494c45u;
POBJECT_TYPE *IoFileObjectType=&context_file_type;
static DRIVER_OBJECT restart_driver;
static DEVICE_OBJECT restart_owner_device={.DriverObject=&restart_driver,.StackSize=1};
static DEVICE_OBJECT restart_target_device={.StackSize=1};
static FILE_OBJECT restart_file={.DeviceObject=&restart_target_device};
static struct {
    UCHAR irp_storage[512];
    PIO_COMPLETION_ROUTINE cb;
    PVOID ctx;
    BOOLEAN used;
} restart_irps[4];
static _Alignas(PAGE_SIZE) UCHAR restart_boot_mem[TG_GPU_ARENA_BYTES];
static _Alignas(PAGE_SIZE) UCHAR restart_work_mem[TG_GPU_GR_CHANNEL_WORK_BYTES];
static struct {
    BOOLEAN active,boot_used,work_used;
    BOOLEAN poison_unmapped_write,fail_isolate_drain;
    BOOLEAN irq_at_worker_start,fail_restart_disarm;
    NTSTATUS preflight_status,fw_status,thread_status,pmic_read_status,release_status;
    ULONG opens,closes,claims,releases,requests,pnp_regs,pnp_unregs;
    ULONG fw_loads,fw_frees,threads_started,threads_joined,threads_closed;
    LONG file_refs,owner_refs,live_irps;
    UCHAR enable,voltage;
    TG_GPU_WORKER *active_worker;
} restart_fixture;
static NTSTATUS NTAPI ContextRefHandle(HANDLE h,ACCESS_MASK a,POBJECT_TYPE t,KPROCESSOR_MODE m,
    PVOID *o,POBJECT_HANDLE_INFORMATION i)
{
    CHECK(restart_fixture.active && level==PASSIVE_LEVEL && h==(HANDLE)0x551 &&
        a==(FILE_READ_DATA|FILE_WRITE_DATA) && t==context_file_type && m==KernelMode && !i);
    ++restart_fixture.file_refs;*o=&restart_file;return STATUS_SUCCESS;
}
static LONG_PTR FASTCALL ContextRefObject(PVOID p)
{
    CHECK(restart_fixture.active);
    if(p==&restart_file)return ++restart_fixture.file_refs;
    if(p==&restart_owner_device)return ++restart_fixture.owner_refs;
    CHECK(FALSE);return 0;
}
static LONG_PTR FASTCALL ContextDerefObject(PVOID p)
{
    CHECK(restart_fixture.active);
    if(p==&restart_file){CHECK(restart_fixture.file_refs>0);return --restart_fixture.file_refs;}
    if(p==&restart_owner_device){CHECK(restart_fixture.owner_refs>0);return --restart_fixture.owner_refs;}
    CHECK(FALSE);return 0;
}
LONG_PTR (FASTCALL *const __imp_ObfReferenceObject)(PVOID)=ContextRefObject;
LONG_PTR (FASTCALL *const __imp_ObfDereferenceObject)(PVOID)=ContextDerefObject;
static PDEVICE_OBJECT NTAPI ContextRelatedDevice(PFILE_OBJECT f)
{CHECK(restart_fixture.active && f==&restart_file);return &restart_target_device;}
static PIRP NTAPI ContextAllocateIrp(CCHAR s,BOOLEAN q)
{
    CHECK(restart_fixture.active && s==1 && !q);
    for(UINT i=0;i<4;++i)if(!restart_irps[i].used) {
        PIRP irp=(PIRP)restart_irps[i].irp_storage;
        memset(&restart_irps[i],0,sizeof(restart_irps[i]));
        restart_irps[i].used=TRUE;++restart_fixture.live_irps;
        irp->Type=IO_TYPE_IRP;irp->Size=(USHORT)sizeof(restart_irps[i].irp_storage);
        irp->StackCount=s;irp->CurrentLocation=(CCHAR)(s+1);
        irp->Tail.Overlay.CurrentStackLocation=(PIO_STACK_LOCATION)(irp+1)+s;
        return irp;
    }
    return NULL;
}
static VOID NTAPI ContextFreeIrp(PIRP p)
{
    CHECK(restart_fixture.active);
    for(UINT i=0;i<4;++i)if((PVOID)p==restart_irps[i].irp_storage && restart_irps[i].used) {
        restart_irps[i].used=FALSE;--restart_fixture.live_irps;return;
    }
    CHECK(FALSE);
}
static NTSTATUS NTAPI ContextCompletion(PDEVICE_OBJECT d,PIRP p,PIO_COMPLETION_ROUTINE r,
    PVOID c,BOOLEAN s,BOOLEAN e,BOOLEAN x)
{
    CHECK(restart_fixture.active && d==&restart_owner_device && r && s && e && x);
    for(UINT i=0;i<4;++i)if((PVOID)p==restart_irps[i].irp_storage && restart_irps[i].used) {
        ++restart_fixture.owner_refs;restart_irps[i].cb=r;restart_irps[i].ctx=c;
        return STATUS_SUCCESS;
    }
    CHECK(FALSE);return STATUS_NOT_SUPPORTED;
}
static BOOLEAN NTAPI ContextCancelIrp(PIRP p){(void)p;CHECK(FALSE);return FALSE;}
static NTSTATUS FASTCALL ContextCallDriver(PDEVICE_OBJECT d,PIRP p)
{
    PIO_STACK_LOCATION sp;struct tg_gpu_pmic_request *op;NTSTATUS st=STATUS_SUCCESS;UINT slot=4;
    CHECK(restart_fixture.active && level==PASSIVE_LEVEL && d==&restart_target_device && p);
    for(UINT i=0;i<4;++i)if((PVOID)p==restart_irps[i].irp_storage && restart_irps[i].used){slot=i;break;}
    CHECK(slot<4 && restart_irps[slot].cb && restart_fixture.owner_refs>0);
    sp=IoGetNextIrpStackLocation(p);op=p->AssociatedIrp.SystemBuffer;
    CHECK(sp->MajorFunction==IRP_MJ_DEVICE_CONTROL && sp->Parameters.DeviceIoControl.IoControlCode==TG_GPU_IOCTL_PMIC);
    ++restart_fixture.requests;
    if(op->reg==TG_GPU_PMIC_QUERY_ADDRESS)op->value=0x33;
    else if(op->reg==TG_GPU_PMIC_QUERY_TEMP){st=restart_fixture.preflight_status;op->value=42;}
    else if(op->reg==TG_GPU_PMIC_CLAIM_RAIL){CHECK(op->write==1 && op->value==TG_GPU_EMC_VOTE_ABI);++restart_fixture.claims;}
    else if(op->reg==TG_GPU_PMIC_RELEASE_RAIL){
        CHECK(op->write==1 && op->address==0x33);
        ++restart_fixture.releases;
        st=restart_fixture.release_status;
    }
    else if(op->reg==TG_GPU_PMIC_QUERY_DVFS_POLICY)op->value=TG_GPU_DVFS_POLICY_PACK(0,460800u,460800u,0);
    else if(op->reg==TG_GPU_PMIC_QUERY_EMC_KHZ)op->value=1600000u;
    else if(op->reg==TG_GPU_PMIC_QUERY_EMC_VOTE)op->value=0;
    else if(op->reg==TG_GPU_PMIC_REPORT_ABI || op->reg==TG_GPU_PMIC_REPORT_EMC_ABI ||
            op->reg==TG_GPU_PMIC_REPORT_GPU_KHZ || op->reg==TG_GPU_PMIC_REPORT_GPU_UV ||
            op->reg==TG_GPU_PMIC_REPORT_GPU_STATUS){CHECK(op->write==1);}
    else {
        CHECK(op->address==0x33 && (op->reg==0x06 || op->reg==0x23));
        if(!op->write && !NT_SUCCESS(restart_fixture.pmic_read_status))st=restart_fixture.pmic_read_status;
        else if(op->write){if(op->reg==0x06)restart_fixture.enable=(UCHAR)op->value;else restart_fixture.voltage=(UCHAR)op->value;}
        else op->value=(op->reg==0x06)?restart_fixture.enable:restart_fixture.voltage;
    }
    p->IoStatus.Status=st;p->IoStatus.Information=NT_SUCCESS(st)?sizeof(*op):0;
    CHECK(restart_irps[slot].cb(&restart_target_device,p,restart_irps[slot].ctx)==STATUS_MORE_PROCESSING_REQUIRED);
    --restart_fixture.owner_refs;
    return st;
}
static NTSTATUS NTAPI ContextRegisterPnp(IO_NOTIFICATION_EVENT_CATEGORY c,ULONG f,PVOID d,
    PDRIVER_OBJECT o,PDRIVER_NOTIFICATION_CALLBACK_ROUTINE r,PVOID x,PVOID *n)
{
    (void)x;
    CHECK(restart_fixture.active && level==PASSIVE_LEVEL && c==EventCategoryTargetDeviceChange &&
        !f && d==&restart_file && o==&restart_driver && r && n);
    ++restart_fixture.pnp_regs;*n=(PVOID)0x888;return STATUS_SUCCESS;
}
static NTSTATUS NTAPI ContextUnregisterPnp(PVOID p)
{CHECK(restart_fixture.active && level==PASSIVE_LEVEL && p==(PVOID)0x888);++restart_fixture.pnp_unregs;return STATUS_SUCCESS;}
NTSTATUS (NTAPI *const __imp_ObReferenceObjectByHandle)(HANDLE,ACCESS_MASK,POBJECT_TYPE,KPROCESSOR_MODE,PVOID *,POBJECT_HANDLE_INFORMATION)=ContextRefHandle;
PDEVICE_OBJECT (NTAPI *const __imp_IoGetRelatedDeviceObject)(PFILE_OBJECT)=ContextRelatedDevice;
static UCHAR restart_workitem_buf[4][64];
static BOOLEAN restart_workitem_used[4];
static struct {
    BOOLEAN used;
    PDEVICE_OBJECT device;
    PIO_WORKITEM_ROUTINE routine;
    PVOID context;
} fault_workitems[8];
static BOOLEAN fault_workitem_fail;
static VOID RunFaultWorkItem(TG_GPU_CONTEXT_ENGINE *e)
{
    CHECK(level==PASSIVE_LEVEL);
    for(UINT i=0;i<RTL_NUMBER_OF(fault_workitems);++i)if((PVOID)e->FaultWorkItem==&fault_workitems[i]) {
        PIO_WORKITEM_ROUTINE routine=fault_workitems[i].routine;
        CHECK(fault_workitems[i].used && routine && fault_workitems[i].context==e);
        fault_workitems[i].routine=NULL;
        routine(fault_workitems[i].device,e);return;
    }
    CHECK(FALSE);
}
static VOID NTAPI RundownInitialize(PEX_RUNDOWN_REF r){r->Count=0;}
static BOOLEAN NTAPI RundownAcquire(PEX_RUNDOWN_REF r)
{CHECK(level<=DISPATCH_LEVEL);if(r->Count&1)return FALSE;r->Count+=2;return TRUE;}
static VOID NTAPI RundownRelease(PEX_RUNDOWN_REF r)
{CHECK(level<=DISPATCH_LEVEL && r->Count>=2);r->Count-=2;}
static void (*rundown_wait_hook)(PEX_RUNDOWN_REF);
static VOID NTAPI RundownWait(PEX_RUNDOWN_REF r)
{
    CHECK(level==PASSIVE_LEVEL);r->Count|=1;
    if (rundown_wait_hook) rundown_wait_hook(r);
    for(UINT i=0;i<RTL_NUMBER_OF(fault_workitems);++i)if(fault_workitems[i].routine) {
        TG_GPU_CONTEXT_ENGINE *e=fault_workitems[i].context;
        if(&e->FaultWorkRundown==r)RunFaultWorkItem(e);
    }
    CHECK(r->Count==1);
}
static VOID NTAPI RundownReinitialize(PEX_RUNDOWN_REF r)
{CHECK(level==PASSIVE_LEVEL && r->Count==1);r->Count=0;}
__typeof__(&ExInitializeRundownProtection) const __imp_ExInitializeRundownProtection=RundownInitialize;
__typeof__(&ExAcquireRundownProtection) const __imp_ExAcquireRundownProtection=RundownAcquire;
__typeof__(&ExReleaseRundownProtection) const __imp_ExReleaseRundownProtection=RundownRelease;
__typeof__(&ExWaitForRundownProtectionRelease) const __imp_ExWaitForRundownProtectionRelease=RundownWait;
__typeof__(&ExReInitializeRundownProtection) const __imp_ExReInitializeRundownProtection=RundownReinitialize;
static PIO_WORKITEM NTAPI ContextAllocWorkItem(PDEVICE_OBJECT d)
{
    if(d!=&restart_owner_device) {
        CHECK(d && level==PASSIVE_LEVEL);
        if(fault_workitem_fail)return NULL;
        for(UINT i=0;i<RTL_NUMBER_OF(fault_workitems);++i)if(!fault_workitems[i].used) {
            fault_workitems[i].used=TRUE;fault_workitems[i].device=d;
            return (PIO_WORKITEM)&fault_workitems[i];
        }
        return NULL;
    }
    CHECK(restart_fixture.active && level==PASSIVE_LEVEL && d==&restart_owner_device);
    for(UINT i=0;i<4;++i)if(!restart_workitem_used[i]){
        restart_workitem_used[i]=TRUE;++restart_fixture.owner_refs;
        return (PIO_WORKITEM)restart_workitem_buf[i];
    }
    return NULL;
}
static VOID NTAPI ContextFreeWorkItem(PIO_WORKITEM w)
{
    for(UINT i=0;i<RTL_NUMBER_OF(fault_workitems);++i)if((PVOID)w==&fault_workitems[i]) {
        CHECK(level==PASSIVE_LEVEL && fault_workitems[i].used && !fault_workitems[i].routine);
        memset(&fault_workitems[i],0,sizeof(fault_workitems[i]));return;
    }
    CHECK(restart_fixture.active);
    for(UINT i=0;i<4;++i)if((PVOID)w==restart_workitem_buf[i] && restart_workitem_used[i]){
        restart_workitem_used[i]=FALSE;
        CHECK(restart_fixture.owner_refs>0);--restart_fixture.owner_refs;
        return;
    }
    CHECK(FALSE);
}
static VOID NTAPI ContextQueueWorkItem(PIO_WORKITEM w,PIO_WORKITEM_ROUTINE r,WORK_QUEUE_TYPE q,PVOID ctx)
{
    for(UINT i=0;i<RTL_NUMBER_OF(fault_workitems);++i)if((PVOID)w==&fault_workitems[i]) {
        CHECK(level<=DISPATCH_LEVEL && fault_workitems[i].used && r &&
              q==DelayedWorkQueue && !fault_workitems[i].routine);
        fault_workitems[i].routine=r;fault_workitems[i].context=ctx;return;
    }
    CHECK(restart_fixture.active && w && r && q==DelayedWorkQueue);
    r(&restart_owner_device,ctx);
}
PIRP (NTAPI *const __imp_IoAllocateIrp)(CCHAR,BOOLEAN)=ContextAllocateIrp;
VOID (NTAPI *const __imp_IoFreeIrp)(PIRP)=ContextFreeIrp;
PIO_WORKITEM (NTAPI *const __imp_IoAllocateWorkItem)(PDEVICE_OBJECT)=ContextAllocWorkItem;
VOID (NTAPI *const __imp_IoFreeWorkItem)(PIO_WORKITEM)=ContextFreeWorkItem;
VOID (NTAPI *const __imp_IoQueueWorkItem)(PIO_WORKITEM,PIO_WORKITEM_ROUTINE,WORK_QUEUE_TYPE,PVOID)=ContextQueueWorkItem;
NTSTATUS (NTAPI *const __imp_IoSetCompletionRoutineEx)(PDEVICE_OBJECT,PIRP,PIO_COMPLETION_ROUTINE,PVOID,BOOLEAN,BOOLEAN,BOOLEAN)=ContextCompletion;
BOOLEAN (NTAPI *const __imp_IoCancelIrp)(PIRP)=ContextCancelIrp;
NTSTATUS (FASTCALL *const __imp_IofCallDriver)(PDEVICE_OBJECT,PIRP)=ContextCallDriver;
NTSTATUS (NTAPI *const __imp_IoRegisterPlugPlayNotification)(IO_NOTIFICATION_EVENT_CATEGORY,ULONG,PVOID,PDRIVER_OBJECT,PDRIVER_NOTIFICATION_CALLBACK_ROUTINE,PVOID,PVOID *)=ContextRegisterPnp;
NTSTATUS (NTAPI *const __imp_IoUnregisterPlugPlayNotificationEx)(PVOID)=ContextUnregisterPnp;

/* Real WDK types and backend code, with explicit OS/GPU substitutes. Nothing
 * here allocates through live Dxgkrnl or proves physical GPU completion.
 */
static _Alignas(PAGE_SIZE) UCHAR pools[64][TG_GPU_SUBMIT_MAX_BYTES+PAGE_SIZE], memory[64][TG_GPU_TABLE_BYTES];
static _Alignas(PAGE_SIZE) UCHAR graphics_memory[4][TG_GPU_CONTEXT_PRIVATE_BYTES];
static BOOLEAN graphics_used[4];
static BOOLEAN pool_used[64], memory_used[64], fail_pool, fail_allocate, fail_free;
static HANDLE fail_memory_handle;
static UINT pool_fail_after=UINT32_MAX,memory_fail_after=UINT32_MAX;
static _Alignas(PAGE_SIZE) UCHAR adapter_table[TG_GPU_ADAPTER_TABLE_BYTES];
static _Alignas(PAGE_SIZE) UCHAR paging_tables[2*TG_GPU_TABLE_BYTES];
static BOOLEAN adapter_table_used,adapter_table_fail_free;
static BOOLEAN fail_sync, in_sync;
static BOOLEAN fail_reserve;
static UINT interrupts, dpcs, queues, frees, expected_fence,recovery_interrupts;
static UINT expected_driver_fence;
static UINT preemption_interrupts,expected_preemption,expected_preempt_completed;
static TG_GPU_CONTEXT_ENGINE *notify_engine;
static TG_GPU_QUEUE_ENTRY *reuse_private;
static TG_GPU_CONTEXT *notify_context;
static UINT notify_references;
static UINT recovery_records,recovery_interrupts_at_trace;
static TG_GPU_CONTEXT_ENGINE *wait_test_engine;
static UINT wait_test_fence;
static KIRQL recovery_trace_level;
static TG_GPU_RECOVERY_EVENT recovery_record;
static TG_GPU_CONTEXT_ENGINE *trace_engine;
static TG_GPU_EXECUTION_EVENT execution_record;
static UINT execution_records;
static KIRQL execution_trace_level;
static BOOLEAN execution_gate_held;
static BOOLEAN packet_trace_enabled=TRUE;
static UINT packet_trace_chunks,packet_trace_bytes;
static UCHAR packet_trace_data[TG_GPU_COMMAND_CAPTURE_BYTES];
static TG_GPU_RESET_PACKET_EVENT packet_trace_record;
static BOOLEAN tdr_trace_enabled;
static TG_GPU_TDR_EVENT tdr_record,tdr_previous;
static UINT tdr_records;
static BOOLEAN context_trace_enabled;
static TG_GPU_CONTEXT_EVENT context_record;
static UINT context_records;
static const TG_GPU_CONTEXT_WORK *context_trace_work;
static UINT context_trace_cursor;
static VOID WriteContextModelWire(const TG_GPU_CONTEXT_EVENT *record)
{
    static const char prefix[]="MODEL_CONTEXT9_HEX ";
    static const char digits[]="0123456789abcdef";
    char line[sizeof(prefix)-1+2*sizeof(*record)+2];ULONG written;
    memcpy(line,prefix,sizeof(prefix)-1);
    const UCHAR *bytes=(const UCHAR *)record;
    for(UINT i=0;i<sizeof(*record);++i) {
        line[sizeof(prefix)-1+2*i]=digits[bytes[i]>>4];
        line[sizeof(prefix)+2*i]=digits[bytes[i]&15];
    }
    line[sizeof(line)-2]='\r';line[sizeof(line)-1]='\n';
    CHECK(WriteFile(GetStdHandle((ULONG)-11),line,sizeof(line),&written,NULL) && written==sizeof(line));
}
BOOLEAN TgGpuTraceContextEnabled(VOID){return context_trace_enabled;}
VOID TgGpuTraceContext(const TG_GPU_CONTEXT_EVENT *record)
{
    CHECK(record && record->Version==1 && record->Operation>=TgGpuContextCreate &&
        record->Operation<=TgGpuContextCaptureFailure && !record->Reserved && level<=DISPATCH_LEVEL);
    TG_GPU_CONTEXT_ENGINE *e=(TG_GPU_CONTEXT_ENGINE *)(ULONG_PTR)record->Engine;
    CHECK(e && !e->Lock && (!e->QueueOwner || !((TG_GPU_WORK_QUEUE *)e->QueueOwner)->Lock));
    if(record->Operation==TgGpuContextPagingDmaComplete && context_trace_work) {
        const TG_GPU_CONTEXT_WORK *w=context_trace_work;
        CHECK(w->Expected && record->Expected==w->Expected && record->Observed==w->Expected &&
            w->PagingCursor==context_trace_cursor && w->PagingDmaBytes && w->Context &&
            w->Context->References==1 && !w->CompletionReady && !w->Notified);
    }
    context_record=*record;++context_records;
}
BOOLEAN TgGpuTraceTdrEnabled(VOID){return tdr_trace_enabled;}
VOID TgGpuTraceTdr(const TG_GPU_TDR_EVENT *record)
{
    CHECK(record && record->Version==1 && record->Operation>=1 && record->Operation<=5 &&
        record->Phase<=1 && level<=DISPATCH_LEVEL);
    if(trace_engine && record->Operation!=TgGpuTdrQueryFence) {
        TG_GPU_WORK_QUEUE *q=trace_engine->QueueOwner;
        CHECK(!trace_engine->Lock && (!q || !q->Lock));
    }
    tdr_previous=tdr_record;tdr_record=*record;++tdr_records;
}
BOOLEAN TgGpuTraceResetPacketEnabled(VOID){return packet_trace_enabled;}
VOID TgGpuTraceDisplay(const TG_GPU_DISPLAY_EVENT *record){(VOID)record;}
static UINT display_caps_bytes;
VOID TgGpuTraceDisplayCaps(const TG_GPU_DISPLAY_CAPS_EVENT *record){display_caps_bytes=record->OutputBytes;}
VOID TgGpuTraceStartupDiagnostic(const TG_GPU_STARTUP_DIAGNOSTIC_EVENT *record){(VOID)record;}
VOID TgGpuTraceResetPacket(const TG_GPU_RESET_PACKET_EVENT *record,const VOID *commands)
{
    TG_GPU_WORK_QUEUE *q=trace_engine?trace_engine->QueueOwner:NULL;
    CHECK(record && record->Version==1 && level==PASSIVE_LEVEL && q && !q->Lock &&
        !trace_engine->Lock && q->Paused && !q->Servicing && q->DispatchGate.Header.SignalState<=0);
    CHECK(record->ChunkBytes<=1024 && record->Offset==packet_trace_bytes &&
        record->Offset+record->ChunkBytes<=sizeof(packet_trace_data));
    if(record->ChunkBytes){CHECK(commands);memcpy(packet_trace_data+record->Offset,commands,record->ChunkBytes);}
    packet_trace_record=*record;packet_trace_bytes+=record->ChunkBytes;++packet_trace_chunks;
}
/* Production queue/submit timing is opt-in; the device-free fixture runs
 * with the provider disabled. Any clock call in this mode fails the test. */
TG_GPU_SUBMISSION_TIMING *TgGpuBeginTiming(TG_GPU_SUBMISSION_TIMING *sample,enum tg_gpu_timing_kind kind)
{(void)sample;(void)kind;return NULL;}
ULONGLONG TgGpuTimingClock(VOID){CHECK(FALSE);return 0;}
VOID TgGpuEndTiming(TG_GPU_SUBMISSION_TIMING *sample,NTSTATUS status){CHECK(!sample);(void)status;}
VOID TgGpuTraceExecution(const TG_GPU_EXECUTION_EVENT *record)
{
    CHECK(record && record->Version==1 && level<=DISPATCH_LEVEL && !in_sync);
    execution_gate_held=FALSE;
    if(trace_engine){
        TG_GPU_WORK_QUEUE *q=trace_engine->QueueOwner;
        CHECK(!trace_engine->Lock && (!q || !q->Lock));
        execution_gate_held=q && q->DispatchGate.Header.SignalState<=0;
    }
    execution_record=*record;execution_trace_level=level;++execution_records;
}
/* Capture the real recovery record without importing kernel ETW into this
 * user-mode fixture. Native ETW delivery is verified separately. */
VOID TgGpuTraceRecovery(const TG_GPU_RECOVERY_EVENT *record)
{
    CHECK(record && record->Version==1 && level<=DISPATCH_LEVEL && !in_sync);
    if(trace_engine){
        TG_GPU_WORK_QUEUE *q=trace_engine->QueueOwner;
        CHECK(!trace_engine->Lock && (!q || !q->Lock));
    }
    recovery_record=*record;recovery_trace_level=level;
    recovery_interrupts_at_trace=recovery_interrupts;++recovery_records;
}
static TG_GPU_FAULT_ISR_EVENT fault_isr_record;
static UINT fault_isr_records;
VOID TgGpuTraceFaultIsr(const TG_GPU_FAULT_ISR_EVENT *record)
{
    CHECK(record && record->Version==2 && level==PASSIVE_LEVEL && !in_sync);
    fault_isr_record=*record;++fault_isr_records;
}
static PKSPIN_LOCK published_context_lock;
static VOID NTAPI InitializeLock(PKSPIN_LOCK lock)
{
    CHECK(lock!=published_context_lock);
    *lock=0;
}
VOID (NTAPI * const __imp_KeInitializeSpinLock)(PKSPIN_LOCK)=InitializeLock;
static VOID NTAPI InitializeEvent(PRKEVENT event,EVENT_TYPE type,BOOLEAN state)
{ CHECK(event && (type==SynchronizationEvent || type==NotificationEvent));event->Header.SignalState=state; }
static LONG NTAPI SetEvent(PRKEVENT event,KPRIORITY priority,BOOLEAN wait)
{ CHECK(event && !priority && !wait);event->Header.SignalState=1;return 0; }
VOID (NTAPI * const __imp_KeInitializeEvent)(PRKEVENT,EVENT_TYPE,BOOLEAN)=InitializeEvent;
LONG (NTAPI * const __imp_KeSetEvent)(PRKEVENT,KPRIORITY,BOOLEAN)=SetEvent;
static VOID NTAPI InitializeMutex(PRKMUTEX m,ULONG rank)
{CHECK(m && !rank);m->Header.SignalState=1;m->Header.Type=0xfe;}
KUSER_SHARED_DATA ki_user_shared_data;
static UINT zero_timeout_gate_probes,null_timeout_on_owned_gate;
static PKMUTEX bounded_shutdown_gate;
static UINT bounded_shutdown_gate_waits,bounded_shutdown_gate_timeouts;
static NTSTATUS dispatch_wait_status;
static void (*dispatch_wait_hook)(void);
static NTSTATUS NTAPI WaitSingle(PVOID object,KWAIT_REASON reason,KPROCESSOR_MODE mode,BOOLEAN alertable,PLARGE_INTEGER timeout)
{
    PKMUTEX m=object;
    if(timeout && timeout->QuadPart==0) {
        CHECK(m && reason==Executive && mode==KernelMode && !alertable && level==PASSIVE_LEVEL);
        ++zero_timeout_gate_probes;
        if(m->Header.SignalState<=0)return STATUS_TIMEOUT;
        --m->Header.SignalState;return STATUS_SUCCESS;
    }
    if(restart_fixture.active && timeout && m==bounded_shutdown_gate) {
        CHECK(reason==Executive && mode==KernelMode && !alertable &&
            timeout->QuadPart==-10000000LL && level==PASSIVE_LEVEL);
        ++bounded_shutdown_gate_waits;
        if(m->Header.SignalState<=0){++bounded_shutdown_gate_timeouts;return STATUS_TIMEOUT;}
        --m->Header.SignalState;return STATUS_SUCCESS;
    }
    if(restart_fixture.active && timeout && m->Header.Type!=0xfe) {
        CHECK(object && reason==Executive && mode==KernelMode && !alertable &&
            timeout->QuadPart<0 && timeout->QuadPart>=-10000000LL &&
            level==PASSIVE_LEVEL && ((PRKEVENT)object)->Header.SignalState==1);
        return STATUS_SUCCESS;
    }
    CHECK(m && reason==Executive && mode==KernelMode && !alertable && timeout && timeout->QuadPart==-10000000LL && level==PASSIVE_LEVEL);
    if(!timeout && m->Header.SignalState<=0)++null_timeout_on_owned_gate;
    CHECK(m->Header.SignalState<=1);--m->Header.SignalState;return STATUS_SUCCESS;
}
static NTSTATUS NTAPI WaitDispatch(ULONG count,PVOID objects[],WAIT_TYPE type,KWAIT_REASON reason,
    KPROCESSOR_MODE mode,BOOLEAN alertable,PLARGE_INTEGER timeout,PKWAIT_BLOCK blocks)
{
    CHECK(count==2 && type==WaitAny && !blocks && timeout && timeout->QuadPart==-10000000LL);
    if(dispatch_wait_hook){void (*hook)(void)=dispatch_wait_hook;dispatch_wait_hook=NULL;hook();}
    if(((PKEVENT)objects[0])->Header.SignalState)return STATUS_WAIT_0;
    if(dispatch_wait_status!=STATUS_SUCCESS)return dispatch_wait_status;
    NTSTATUS status=WaitSingle(objects[1],reason,mode,alertable,timeout);
    return status==STATUS_SUCCESS?STATUS_WAIT_0+1:status;
}
static LONG NTAPI ReadEvent(PRKEVENT e){CHECK(e);return e->Header.SignalState;}
LONG (NTAPI *const __imp_KeReadStateEvent)(PRKEVENT)=ReadEvent;
static LONG NTAPI ReleaseMutex(PRKMUTEX m,BOOLEAN wait)
{LONG old=m->Header.SignalState;CHECK(!wait && old<=0 && level==PASSIVE_LEVEL);++m->Header.SignalState;return old;}
VOID (NTAPI * const __imp_KeInitializeMutex)(PRKMUTEX,ULONG)=InitializeMutex;
NTSTATUS (NTAPI * const __imp_KeWaitForSingleObject)(PVOID,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER)=WaitSingle;
LONG (NTAPI * const __imp_KeReleaseMutex)(PRKMUTEX,BOOLEAN)=ReleaseMutex;
/* Resource-only adapter tests must never open a bridge or start a thread. */
static ULONG wow_opened, wow_closed, policy_vsync, policy_independent=1, policy_max_flip=1, policy_packet=1;
static enum {WowAbsent,WowDll,WowWrongType,WowShort,WowEmpty} wow_registration;
static NTSTATUS NTAPI open_driver_key(PDEVICE_OBJECT device, ULONG flags, ACCESS_MASK access, PHANDLE key)
{
    CHECK(level==PASSIVE_LEVEL && device && flags==PLUGPLAY_REGKEY_DRIVER && access==KEY_QUERY_VALUE);
    *key=(HANDLE)&wow_opened; ++wow_opened;
    return STATUS_SUCCESS;
}
static NTSTATUS NTAPI registry_values(ULONG relative, PCWSTR path, PRTL_QUERY_REGISTRY_TABLE table,
                                      PVOID context, PVOID env)
{
    CHECK(!env && path && level==PASSIVE_LEVEL);
    if (relative==RTL_REGISTRY_SERVICES) {
        CHECK(table[0].Flags==(RTL_QUERY_REGISTRY_DIRECT|RTL_QUERY_REGISTRY_TYPECHECK));
        *(ULONG *)table[0].EntryContext=policy_vsync;
        if (table[1].EntryContext) {
            CHECK(table[1].Flags==table[0].Flags && *(ULONG *)table[1].DefaultData==1);
            *(ULONG *)table[1].EntryContext=policy_independent;
            CHECK(table[2].Flags==table[0].Flags && *(ULONG *)table[2].DefaultData==1);
            CHECK(table[3].Flags==table[0].Flags && *(ULONG *)table[3].DefaultData==1);
            const WCHAR flip[]=L"MaxQueuedFlipOnVSync", packet[]=L"HwQueuePacketCap";
            CHECK(!memcmp(table[2].Name,flip,sizeof(flip)) && !memcmp(table[3].Name,packet,sizeof(packet)));
            *(ULONG *)table[2].EntryContext=policy_max_flip;
            *(ULONG *)table[3].EntryContext=policy_packet;
        }
        return STATUS_SUCCESS;
    }
    CHECK(relative==RTL_REGISTRY_HANDLE && path==(PCWSTR)&wow_opened && table[0].QueryRoutine);
    WCHAR slot[]=L"private-x86.dll";
    if (wow_registration==WowAbsent) return STATUS_SUCCESS;
    if (wow_registration==WowEmpty) slot[0]=0;
    return table[0].QueryRoutine(table[0].Name,wow_registration==WowWrongType ? REG_DWORD : REG_SZ,
        slot,wow_registration==WowShort ? 1 : sizeof(slot),context,NULL);
}
static VOID NTAPI registry_name(PUNICODE_STRING name, PCWSTR text)
{
    USHORT n=0; while (text[n]) ++n;
    name->Buffer=(PWSTR)text; name->Length=n*sizeof(WCHAR); name->MaximumLength=name->Length+sizeof(WCHAR);
}
__typeof__(&RtlInitUnicodeString) const __imp_RtlInitUnicodeString=registry_name;
static PVOID NTAPI registry_routine(PUNICODE_STRING name)
{
    CHECK(name && name->Buffer);
    return (PVOID)registry_values;
}
__typeof__(&IoOpenDeviceRegistryKey) const __imp_IoOpenDeviceRegistryKey=open_driver_key;
__typeof__(&MmGetSystemRoutineAddress) const __imp_MmGetSystemRoutineAddress=registry_routine;
NTSTATUS (NTAPI *const __imp_RtlQueryRegistryValues)(ULONG,PCWSTR,PRTL_QUERY_REGISTRY_TABLE,PVOID,PVOID)=registry_values;
static NTSTATUS NTAPI UnexpectedClose(HANDLE h)
{
    if (h==(HANDLE)&wow_opened) { ++wow_closed; return STATUS_SUCCESS; }
    CHECK(restart_fixture.active && level==PASSIVE_LEVEL);
    if(h==(HANDLE)0x551){++restart_fixture.closes;return STATUS_SUCCESS;}
    if(h==(HANDLE)0x777){
        CHECK(restart_fixture.threads_joined==restart_fixture.threads_started);
        ++restart_fixture.threads_closed;restart_fixture.active_worker=NULL;
        return STATUS_SUCCESS;
    }
    CHECK(FALSE);return STATUS_UNSUCCESSFUL;
}
static NTSTATUS NTAPI UnexpectedJoin(HANDLE h,BOOLEAN a,PLARGE_INTEGER t)
{
    CHECK(restart_fixture.active && level==PASSIVE_LEVEL && h==(HANDLE)0x777 && !a &&
        (!t || t->QuadPart==-10000000LL) && restart_fixture.active_worker &&
        restart_fixture.active_worker->Stop.Header.SignalState);
    ++restart_fixture.threads_joined;
    return STATUS_SUCCESS;
}
NTSTATUS (NTAPI * const __imp_ZwClose)(HANDLE)=UnexpectedClose;
NTSTATUS (NTAPI * const __imp_ZwWaitForSingleObject)(HANDLE,BOOLEAN,PLARGE_INTEGER)=UnexpectedJoin;
/* StartDevice sizes the ordinary working set from RAM. This fixture reports
 * none, so every start keeps the legacy 512 MiB working set and 128-table
 * pool and never opens the low-memory event. The larger working set, its
 * event and the pool fallback run in tests/test_memory_admission.py. */
static UINT physical_range_queries;
static PPHYSICAL_MEMORY_RANGE NTAPI NoPhysicalRanges(VOID)
{
    CHECK(level==PASSIVE_LEVEL);++physical_range_queries;return NULL;
}
__typeof__(&MmGetPhysicalMemoryRanges) const __imp_MmGetPhysicalMemoryRanges=NoPhysicalRanges;
static PKEVENT NTAPI UnexpectedNotificationEvent(PUNICODE_STRING name,PHANDLE handle)
{
    (VOID)name;(VOID)handle;CHECK(FALSE);return NULL;
}
__typeof__(&IoCreateNotificationEvent) const __imp_IoCreateNotificationEvent=UnexpectedNotificationEvent;
#ifndef ExFreePool
static VOID NTAPI UnexpectedFreeRanges(PVOID p) { (VOID)p;CHECK(FALSE); }
__typeof__(&ExFreePool) const __imp_ExFreePool=UnexpectedFreeRanges;
#endif
static KIRQL NTAPI clock_irql(void) { return level; }
__typeof__(&KeGetCurrentIrql) const __imp_KeGetCurrentIrql=clock_irql;
static BOOLEAN sampling_clock;
static volatile LONG *fault_on_clock_qpc;
static UINT clock_qpcs;
static LONGLONG clock_base;
#include "unexpected_platform.h"
static PVOID NTAPI Pool(POOL_FLAGS flags,SIZE_T bytes,ULONG tag)
{
    UINT i;
    CHECK(flags==POOL_FLAG_NON_PAGED && bytes<=sizeof(pools[0]) && tag!=0 &&
        level==PASSIVE_LEVEL);
    if(fail_pool) return NULL;
    if(pool_fail_after!=UINT32_MAX) {
        if(!pool_fail_after) return NULL;
        --pool_fail_after;
    }
    for(i=0;i<64;++i) if(!pool_used[i]) {
        pool_used[i]=TRUE; memset(pools[i],0,sizeof(pools[i])); return pools[i];
    }
    return NULL;
}
static VOID NTAPI FreePool(PVOID p,ULONG tag)
{
    UINT i; CHECK(tag!=0 && level==PASSIVE_LEVEL);
    for(i=0;i<64;++i) if(p==pools[i]) { CHECK(pool_used[i]);pool_used[i]=FALSE;return; }
    CHECK(FALSE);
}
PVOID (NTAPI * const __imp_ExAllocatePool2)(POOL_FLAGS,SIZE_T,ULONG)=Pool;
VOID (NTAPI * const __imp_ExFreePoolWithTag)(PVOID,ULONG)=FreePool;
static KIRQL NTAPI Lock(PKSPIN_LOCK lock)
{
    KIRQL previous=level;CHECK(!*lock && !in_sync);*lock=1;level=DISPATCH_LEVEL;return previous;
}
static VOID NTAPI Unlock(PKSPIN_LOCK lock,KIRQL previous)
{ CHECK(*lock==1 && level==DISPATCH_LEVEL);*lock=0;level=previous; }
KIRQL (NTAPI * const __imp_KeAcquireSpinLockRaiseToDpc)(PKSPIN_LOCK)=Lock;
VOID (NTAPI * const __imp_KeReleaseSpinLock)(PKSPIN_LOCK,KIRQL)=Unlock;
static struct {
    PVOID address;
    NTSTATUS large_status;
    UINT requests;
} scanout_fixture;

static PHYSICAL_ADDRESS NTAPI Physical(PVOID address)
{
    ULONG_PTR offset=(ULONG_PTR)address-(ULONG_PTR)memory;
    PHYSICAL_ADDRESS p;
    ULONG_PTR table_offset=(ULONG_PTR)address-(ULONG_PTR)adapter_table;
    ULONG_PTR graphics_offset=(ULONG_PTR)address-(ULONG_PTR)graphics_memory;
    ULONG_PTR paging_offset=(ULONG_PTR)address-(ULONG_PTR)paging_tables;
    if(scanout_fixture.address && address==scanout_fixture.address) {
        p.QuadPart=0x98000000;
        return p;
    }
    if(restart_fixture.active) {
        ULONG_PTR boot_off=(ULONG_PTR)address-(ULONG_PTR)restart_boot_mem;
        ULONG_PTR work_off=(ULONG_PTR)address-(ULONG_PTR)restart_work_mem;
        if(boot_off<sizeof(restart_boot_mem)){p.QuadPart=0x95000000+boot_off;return p;}
        if(work_off<sizeof(restart_work_mem)){p.QuadPart=0x96000000+work_off;return p;}
    }
    if(paging_offset<sizeof(paging_tables)){p.QuadPart=0x94000000+paging_offset;return p;}
    if(table_offset<sizeof(adapter_table)){p.QuadPart=0x92000000+table_offset;return p;}
    if(graphics_offset<sizeof(graphics_memory)) {
        p.QuadPart=0x93000000+(graphics_offset/TG_GPU_CONTEXT_PRIVATE_BYTES)*0x100000+
            graphics_offset%TG_GPU_CONTEXT_PRIVATE_BYTES;return p;
    }
    CHECK(offset<sizeof(memory));p.QuadPart=0x91000000+offset;return p;
}
PHYSICAL_ADDRESS (NTAPI * const __imp_MmGetPhysicalAddress)(PVOID)=Physical;
static NTSTATUS NTAPI Allocate(HANDLE device,DXGKARGCB_ALLOCATECONTIGUOUSMEMORY *a)
{
    UINT i;CHECK(device==(HANDLE)1 && level==PASSIVE_LEVEL);
    CHECK((a->NumberOfBytes==PAGE_SIZE || a->NumberOfBytes==TG_GPU_COMMAND_BYTES ||
           a->NumberOfBytes==TG_GPU_TABLE_BYTES || a->NumberOfBytes==TG_GPU_ADAPTER_TABLE_BYTES ||
           a->NumberOfBytes==TG_GPU_CONTEXT_PRIVATE_BYTES ||
           (restart_fixture.active && (a->NumberOfBytes==TG_GPU_ARENA_BYTES ||
            a->NumberOfBytes==TG_GPU_GR_CHANNEL_WORK_BYTES))) && a->CacheType==DXGK_MEMORY_CACHING_TYPE_NON_CACHED);
    CHECK(a->LowestAcceptableAddress.QuadPart==0x80000000 && a->HighestAcceptableAddress.QuadPart==0xffffffff);
    if(fail_allocate) return STATUS_INSUFFICIENT_RESOURCES;
    if(memory_fail_after!=UINT32_MAX){if(!memory_fail_after)return STATUS_INSUFFICIENT_RESOURCES;--memory_fail_after;}
    if(restart_fixture.active) {
        if(a->NumberOfBytes==TG_GPU_ARENA_BYTES){
            CHECK(!restart_fixture.boot_used);restart_fixture.boot_used=TRUE;
            a->hMemoryHandle=(HANDLE)768;a->pMemory=restart_boot_mem;return STATUS_SUCCESS;
        }
        if(a->NumberOfBytes==TG_GPU_GR_CHANNEL_WORK_BYTES){
            CHECK(!restart_fixture.work_used);restart_fixture.work_used=TRUE;
            a->hMemoryHandle=(HANDLE)769;a->pMemory=restart_work_mem;return STATUS_SUCCESS;
        }
    }
    if(a->NumberOfBytes==TG_GPU_CONTEXT_PRIVATE_BYTES) {
        for(i=0;i<4;++i)if(!graphics_used[i]) {
            graphics_used[i]=TRUE;a->hMemoryHandle=(HANDLE)(ULONG_PTR)(512+i);
            a->pMemory=graphics_memory[i];return STATUS_SUCCESS;
        }
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if(a->NumberOfBytes==TG_GPU_ADAPTER_TABLE_BYTES){
        CHECK(!adapter_table_used);adapter_table_used=TRUE;
        a->hMemoryHandle=(HANDLE)256;a->pMemory=adapter_table;return STATUS_SUCCESS;
    }
    for(i=0;i<64;++i) if(!memory_used[i]) {
        memory_used[i]=TRUE;a->hMemoryHandle=(HANDLE)(ULONG_PTR)(i+1);a->pMemory=memory[i];return STATUS_SUCCESS;
    }
    return STATUS_INSUFFICIENT_RESOURCES;
}
static NTSTATUS NTAPI Free(HANDLE device,const DXGKARGCB_FREECONTIGUOUSMEMORY *a)
{
    UINT i=(UINT)(ULONG_PTR)a->hMemoryHandle-1;
    if(a->hMemoryHandle==(HANDLE)768){
        CHECK(restart_fixture.active && device==(HANDLE)1 && level==PASSIVE_LEVEL && restart_fixture.boot_used);
        if(fail_free)return STATUS_UNSUCCESSFUL;
        restart_fixture.boot_used=FALSE;++frees;return STATUS_SUCCESS;
    }
    if(a->hMemoryHandle==(HANDLE)769){
        CHECK(restart_fixture.active && device==(HANDLE)1 && level==PASSIVE_LEVEL && restart_fixture.work_used);
        if(fail_free)return STATUS_UNSUCCESSFUL;
        restart_fixture.work_used=FALSE;++frees;return STATUS_SUCCESS;
    }
    if((ULONG_PTR)a->hMemoryHandle>=512 && (ULONG_PTR)a->hMemoryHandle<516) {
        i=(UINT)(ULONG_PTR)a->hMemoryHandle-512;
        CHECK(device==(HANDLE)1 && level==PASSIVE_LEVEL && graphics_used[i]);
        if(fail_free)return STATUS_UNSUCCESSFUL;
        graphics_used[i]=FALSE;++frees;return STATUS_SUCCESS;
    }
    if(a->hMemoryHandle==(HANDLE)256){
        CHECK(device==(HANDLE)1 && level==PASSIVE_LEVEL && adapter_table_used);
        if(fail_free || adapter_table_fail_free)return STATUS_UNSUCCESSFUL;
        adapter_table_used=FALSE;++frees;return STATUS_SUCCESS;
    }
    CHECK(device==(HANDLE)1 && level==PASSIVE_LEVEL && i<64 && memory_used[i]);
    if(fail_free || a->hMemoryHandle==fail_memory_handle) return STATUS_UNSUCCESSFUL;
    memory_used[i]=FALSE;++frees;return STATUS_SUCCESS;
}
static NTSTATUS NTAPI Synchronize(HANDLE device,PKSYNCHRONIZE_ROUTINE routine,
                                  PVOID context,ULONG message,PBOOLEAN result)
{
    CHECK(device==(HANDLE)1 && !message && level<=DISPATCH_LEVEL);
    if(fail_sync) return STATUS_UNSUCCESSFUL;
    in_sync=TRUE;*result=routine(context);in_sync=FALSE;return STATUS_SUCCESS;
}
static VOID NTAPI Interrupt(HANDLE device,DXGKARGCB_NOTIFY_INTERRUPT_DATA *data)
{
    CHECK(device==(HANDLE)1 && in_sync);
    if(data->InterruptType==DXGK_INTERRUPT_GPU_ENGINE_TIMEOUT) {
        CHECK(!data->GpuEngineTimeout.NodeOrdinal && !data->GpuEngineTimeout.EngineOrdinal);
        if(wait_test_engine)CHECK(wait_test_engine->SubmittedFenceValid &&
            wait_test_engine->LastSubmittedFence==wait_test_fence && wait_test_engine->Creating);
        ++recovery_interrupts;return;
    }
    if(data->InterruptType==DXGK_INTERRUPT_DMA_PREEMPTED) {
        CHECK(data->DmaPreempted.PreemptionFenceId==expected_preemption);
        CHECK(data->DmaPreempted.LastCompletedFenceId==expected_preempt_completed);
        CHECK(!data->DmaPreempted.NodeOrdinal && !data->DmaPreempted.EngineOrdinal);
        CHECK(notify_engine && notify_engine->LastCompletedFence==expected_preempt_completed);
        CHECK(!notify_engine->Active && !notify_engine->Channel.referenced);
        if(notify_context)CHECK(notify_context->References==notify_references);
        ++preemption_interrupts;return;
    }
    CHECK(data->InterruptType==DXGK_INTERRUPT_DMA_COMPLETED);
    CHECK(data->DmaCompleted.NodeOrdinal==0 && data->DmaCompleted.EngineOrdinal==0);
    CHECK(data->DmaCompleted.SubmissionFenceId==expected_fence);++interrupts;
    if(notify_engine)CHECK(notify_engine->LastCompletedFence==expected_driver_fence);
    if(notify_context) CHECK(notify_context->References==notify_references);
    if(reuse_private) {
        /* Model immediate OS reuse after fence notification. The worker must
         * not retain or dereference anything inside this buffer afterward.
         */
        memset(reuse_private,0xa5,sizeof(*reuse_private));reuse_private=NULL;
    }
}
static BOOLEAN NTAPI Queue(HANDLE device)
{ CHECK(device==(HANDLE)1 && in_sync);++queues;return FALSE; /* DPC already queued */ }
static VOID NTAPI Dpc(HANDLE device)
{ CHECK(device==(HANDLE)1 && level==DISPATCH_LEVEL && !in_sync);++dpcs; }
static NTSTATUS NTAPI Reserve(HANDLE device,DXGKARGCB_RESERVEGPUVIRTUALADDRESSRANGE *a)
{
    CHECK(device==(HANDLE)1 && level==PASSIVE_LEVEL && a->hDxgkProcess==(HANDLE)100);
    CHECK(a->SizeInBytes==TG_GPU_INTERNAL_COVERAGE && a->Alignment==TG_GPU_INTERNAL_COVERAGE);
    CHECK(!a->Flags && !a->BaseAddress);
    if(fail_reserve) return STATUS_INSUFFICIENT_RESOURCES;
    a->StartVirtualAddress=TG_GPU_INTERNAL_COVERAGE;return STATUS_SUCCESS;
}

/* Model a Dxgkrnl handle lookup and track references across the open DDI. */
static HANDLE os_allocation[8];
static UINT os_references[8],handle_acquires,handle_releases;
static VOID *APIENTRY AcquireHandle(const DXGKARGCB_GETHANDLEDATA *a,DXGKARG_RELEASE_HANDLE *release)
{
    CHECK(a && release && level==PASSIVE_LEVEL && a->Type==DXGK_HANDLE_ALLOCATION && !a->Flags.Value);
    *release=NULL;
    if(!a->hObject || a->hObject>=8 || !os_allocation[a->hObject]) return NULL;
    ++os_references[a->hObject];++handle_acquires;
    *release=(HANDLE)(ULONG_PTR)a->hObject;return os_allocation[a->hObject];
}
static VOID APIENTRY ReleaseHandle(const DXGKARGCB_RELEASEHANDLEDATA a)
{
    UINT id=(UINT)(ULONG_PTR)a.ReleaseHandle;
    CHECK(level==PASSIVE_LEVEL && a.Type==DXGK_HANDLE_ALLOCATION && id>0 && id<8 && os_references[id]);
    --os_references[id];++handle_releases;
}
static UINT PoolsInUse(void)
{ UINT i,count=0;for(i=0;i<64;++i) count+=pool_used[i]!=FALSE;return count; }

__declspec(noinline) static void TestMmioPresent(TG_GPU_DEVICE *device)
{
    TG_GPU_CONTEXT context={.Device=device,.Flags={.VirtualAddressing=1}};
    DXGKARG_PRESENT a={.Flags={.Flip=1,.FlipWithNoWait=1},.FlipInterval=D3DDDI_FLIPINTERVAL_ONE};
    /* The native DWM trace requests a no-DMA MMIO flip with NoWait set.
     * Admission must leave the actual flip to the scheduled panel callback. */
    CHECK(TgGpuDdiPresent(&context,&a)==STATUS_SUCCESS);
    CHECK(a.Flags.Value==12 && a.FlipInterval==D3DDDI_FLIPINTERVAL_ONE &&
          !a.pDmaBuffer && !a.pDmaBufferPrivateData && !a.MultipassOffset);
    a.Flags.FlipWithNoWait=0;
    CHECK(TgGpuDdiPresent(&context,&a)==STATUS_SUCCESS);
    CHECK(TgGpuDdiPresent(NULL,&a)==STATUS_SUCCESS);
    a.Flags.FlipWithMultiPlaneOverlay=1;a.Flags.FlipWithNoWait=1;
    const DXGKARG_PRESENT mpo=a;
    CHECK(TgGpuDdiPresent(NULL,&a)==STATUS_SUCCESS);
    CHECK(memcmp(&a,&mpo,sizeof(a))==0); /* no DMA, MMIO or synthetic completion */
    a.Flags.Rotate=1;
    CHECK(TgGpuDdiPresent(NULL,&a)==STATUS_INVALID_PARAMETER);
    a.Flags.Rotate=0;a.Flags.FlipWithMultiPlaneOverlay=0;
    CHECK(TgGpuDdiPresent(NULL,NULL)==STATUS_INVALID_PARAMETER);
    a.Flags.FlipWithNoWait=1;a.Flags.Rotate=1;
    CHECK(TgGpuDdiPresent(&context,&a)==STATUS_NOT_SUPPORTED);
    a.Flags.Rotate=0;a.Flags.Flip=0;
    CHECK(TgGpuDdiPresent(&context,&a)==STATUS_NOT_SUPPORTED);
    a.Flags.Flip=1;a.MultipassOffset=1;
    CHECK(TgGpuDdiPresent(&context,&a)==STATUS_NOT_SUPPORTED);
    a.MultipassOffset=0;
    UINT command=0x12345678;a.pDmaBuffer=&command;
    CHECK(TgGpuDdiPresent(&context,&a)==STATUS_NOT_SUPPORTED && command==0x12345678);
}

__declspec(noinline) static void TestGdiPresent(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_DEVICE *device,BOOLEAN opaque,BOOLEAN source_landscape,BOOLEAN destination_landscape,UINT rotation)
{
    UINT before=PoolsInUse();
    const UINT sw=source_landscape?1280:720,sh=source_landscape?720:1280;
    const UINT dw=destination_landscape?1280:720,dh=destination_landscape?720:1280;
    const LONG width=(LONG)(sw<dw?sw:dw),height=(LONG)(sh<dh?sh:dh);
    TG_GPU_PRIMARY_ALLOCATION_REQUEST desc[2]={
        {{TG_GPU_ALLOCATION_ABI,TG_GPU_ALLOCATION_CPU_VISIBLE,T214_GPU_POST_FB_SIZE},D3DDDIFMT_A8R8G8B8,{0},D3DDDI_ROTATION_IDENTITY,sw,sh,sw*4,0},
        {{TG_GPU_ALLOCATION_ABI,TG_GPU_ALLOCATION_CPU_VISIBLE|TG_GPU_ALLOCATION_DISPLAY_PRIMARY,T214_GPU_POST_FB_SIZE},D3DDDIFMT_A8R8G8B8,{60,1},destination_landscape?D3DDDI_ROTATION_90:D3DDDI_ROTATION_IDENTITY,dw,dh,dw*4,0}
    };
    if(opaque)desc[0].Format=D3DDDIFMT_X8R8G8B8;
    const UINT shift=opaque?4:0,packet_words=rotation==180?TG_GPU_PRESENT_HALFTURN_WORDS:13+shift,packet_bytes=packet_words*4;
    DXGK_ALLOCATIONINFO info[2]={{.pPrivateDriverData=&desc[0],.PrivateDriverDataSize=sizeof(desc[0])},
        {.pPrivateDriverData=&desc[1],.PrivateDriverDataSize=sizeof(desc[1])}};
    DXGKARG_CREATEALLOCATION create={.NumAllocations=2,.pAllocationInfo=info};
    e->Tables->Scanout=(TG_GPU_PRIVATE_MEMORY){(HANDLE)8,e->Tables->Memory.CpuAddress,
        {.QuadPart=0x98000000},TG_GPU_SCANOUT_SEGMENT_BYTES};
    CHECK(TgGpuDdiCreateAllocation(e,&create)==STATUS_SUCCESS);
    os_allocation[1]=info[0].hAllocation;os_allocation[2]=info[1].hAllocation;
    DXGK_OPENALLOCATIONINFO oi[2]={{.hAllocation=1},{.hAllocation=2}};
    DXGKARG_OPENALLOCATION open={.NumAllocations=2,.pOpenAllocation=oi};
    CHECK(TgGpuDdiOpenAllocation(device,&open)==STATUS_SUCCESS);
    DXGKARG_CREATECONTEXT cc={.hContext=(HANDLE)99,.EngineAffinity=1,.Flags={.GdiContext=1,.VirtualAddressing=1}};
    CHECK(TgGpuDdiCreateContext(device,&cc)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *c=cc.hContext;
    CHECK(TgGpuIsGdiContext(e,c));
    DXGKARG_SETROOTPAGETABLE root={.hContext=c,.Address={1,0,0},.NumEntries=2};
    TgGpuDdiSetRootPageTable(e,&root);CHECK(c->Root.Valid && NT_SUCCESS(c->RootStatus));
    DXGK_PRESENTALLOCATIONINFO allocations[3]={0};
    allocations[1].hDeviceSpecificAllocation=oi[0].hDeviceSpecificAllocation;allocations[1].AllocationVirtualAddress=0x100000;
    allocations[2].hDeviceSpecificAllocation=oi[1].hDeviceSpecificAllocation;allocations[2].AllocationVirtualAddress=0x500000;
    static UINT words[TG_GPU_PRESENT_HALFTURN_WORDS];TG_GPU_QUEUE_ENTRY private_data={0};
    RECT rects[2]={{10,20,100,40},{0,100,width,120}};
    DXGKARG_PRESENT a={.pDmaBuffer=words,.DmaSize=packet_bytes,.pDmaBufferPrivateData=&private_data,
        .DmaBufferPrivateDataSize=sizeof(private_data),.pAllocationInfo=allocations,
        .SrcRect={0,0,width,height},.DstRect={0,0,width,height},.SubRectCnt=2,.pDstSubRects=rects,
        .Flags={.Blt=1},.DmaBufferGpuVirtualAddress=0x10000};
    DXGKARG_PRESENT original=a;
    if(rotation) {
        CHECK(!destination_landscape && (rotation==180 ? !source_landscape : source_landscape));
        ((TG_GPU_ADAPTER *)e)->Panel.PathRotation=rotation==90?D3DKMDT_VPPR_ROTATE90:rotation==180?D3DKMDT_VPPR_ROTATE180:D3DKMDT_VPPR_ROTATE270;
        a.Flags.Rotate=1;a.SrcRect=a.DstRect=(RECT){0,0,(LONG)sw,(LONG)sh};
        rects[1].right=(LONG)sw;original=a;
        const UINT total=rotation==90?90+1280:rotation==180?2:20+20;
        for(UINT pass=0;pass<total;++pass) {
            a=original;a.MultipassOffset=pass;
            CHECK(TgGpuDdiPresent(c,&a)==(pass+1==total?STATUS_SUCCESS:STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER));
            CHECK(a.MultipassOffset==pass+1 && a.pDmaBuffer==words+packet_words &&
                a.pDmaBufferPrivateData==&private_data+1 && a.DmaSize==packet_bytes);
            if(!pass && rotation==180) {
                struct tg_gpu_present_halfturn half;uint64_t from,to;
                CHECK(tg_gpu_decode_present_halfturn(words,packet_words,&from,&to,&half));
                CHECK(from==0x100000 && to==0x500000 && half.source_x==99 && half.source_y==39 &&
                    half.destination_x==620 && half.destination_y==1240 && half.width==90 && half.height==20);
                CHECK(words[12]==(opaque?0xe6u:0xcfu));
            } else if(!pass) {
                CHECK(words[4+shift]==0x100000+20*5120+40);
                CHECK(words[6+shift]==0x500000+(rotation==90?1269*2880+80:10*2880+699*4));
                CHECK(words[7+shift]==(rotation==90?5120u:4u) &&
                    words[8+shift]==(rotation==90?4u:2880u) && words[9+shift]==(opaque?1u:4u) &&
                    words[10+shift]==(rotation==90?20u:90u));
            }
            if(!pass || pass+1==total) {
                DXGKARG_SUBMITCOMMANDVIRTUAL submit_copy={.hContext=c,.DmaBufferSize=packet_bytes,
                    .DmaBufferVirtualAddress=0x10000,.pDmaBufferPrivateData=&private_data,
                    .DmaBufferPrivateDataSize=sizeof(private_data),.DmaBufferUmdPrivateDataSize=sizeof(private_data)};
                TG_GPU_COMMAND_SNAPSHOT *copy_snapshot=NULL;
                CHECK(TgGpuCapturePresentSnapshot(e,&submit_copy,&copy_snapshot)==STATUS_SUCCESS && copy_snapshot && !c->References);
                TgGpuFreeCommandSnapshot(copy_snapshot);
            }
        }
        a=original;a.DmaSize=packet_bytes-4;
        CHECK(TgGpuDdiPresent(c,&a)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER && !a.MultipassOffset && a.pDmaBuffer==words);
        a=original;a.SubRectCnt=0;a.pDstSubRects=NULL;
        CHECK(TgGpuDdiPresent(c,&a)==(rotation==180?STATUS_SUCCESS:STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER) && a.MultipassOffset==1);
        a=original;a.MultipassOffset=total;
        CHECK(TgGpuDdiPresent(c,&a)==STATUS_INVALID_PARAMETER);
        goto cleanup;
    }
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER && a.MultipassOffset==1);
    CHECK(a.pDmaBuffer==words+13+shift && a.DmaSize==original.DmaSize &&
          a.pDmaBufferPrivateData==&private_data+1 &&
          a.DmaBufferPrivateDataSize==original.DmaBufferPrivateDataSize);
    CHECK(words[1]==0xb0b5 && words[4+shift]==0x100000+20*sw*4+40 && words[6+shift]==0x500000+20*dw*4+40);
    CHECK(words[7+shift]==sw*4 && words[8+shift]==dw*4 && words[9+shift]==(opaque?90u:360u) && words[10+shift]==20);
    if(opaque)CHECK(words[3]==255 && words[5]==0x03304210 && (words[16]&(1u<<10)));
    DXGKARG_SUBMITCOMMANDVIRTUAL submit={.hContext=c,.DmaBufferSize=packet_bytes,.DmaBufferVirtualAddress=0x10000,
        .pDmaBufferPrivateData=&private_data,.DmaBufferPrivateDataSize=sizeof(private_data),
        .DmaBufferUmdPrivateDataSize=sizeof(private_data)};
    TG_GPU_COMMAND_SNAPSHOT *snapshot=NULL;
    UINT saved_destination=words[6+shift];
    words[6+shift]=(UINT)c->Root.VaLimit-4;
    CHECK(TgGpuCapturePresentSnapshot(e,&submit,&snapshot)==STATUS_INVALID_PARAMETER &&
          !snapshot && !c->References);
    words[6+shift]=saved_destination;
    CHECK(TgGpuCapturePresentSnapshot(e,&submit,&snapshot)==STATUS_SUCCESS && snapshot && !c->References);
    CHECK(snapshot->Info.va_end==0x500000+39*dw*4+100*4 &&
          snapshot->Info.reserved_base==device->Process->Internal.Base &&
          !snapshot->Info.requires_mme && !snapshot->Info.requires_cb0);
    words[4+shift]=0;CHECK(snapshot->Words[4+shift]==0x100000+20*sw*4+40);
    TG_GPU_WORK_QUEUE q={0};BOOLEAN used=FALSE;
    CHECK(TgGpuInitializeWorkQueue(&q,e)==STATUS_SUCCESS);
    TG_GPU_QUEUE_ENTRY *entry=ExAllocatePool2(POOL_FLAG_NON_PAGED,sizeof(*entry),TG_GPU_QUEUE_TAG);
    CHECK(entry);submit.Flags.Present=1;
    CHECK(TgGpuQueueSubmitOrReject(&q,&submit,entry,snapshot,&used)==STATUS_SUCCESS && used && c->References==1);
    CHECK(TgGpuResetWorkQueue(&q,NULL,NULL,NULL)==STATUS_SUCCESS && !c->References);
    snapshot=NULL;
    /* The public DDI must admit the context-owned GDI copy while ordinary
     * application submissions remain gated by the installed profile. */
    TG_GPU_HARDWARE owner={.Engine=e,.Ready=TRUE,.Power={.owned=true,.ready=true}};
    const BOOLEAN saved_paging_only=e->PagingOnly,saved_bar1=e->UserdBar1Ready;
    CHECK(!e->HardwareOwner);
    e->HardwareOwner=&owner;e->PagingOnly=TRUE;e->UserdBar1Ready=TRUE;
    a=original;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER);
    CHECK(TgGpuResumeWorkQueue(&q,&owner.Power)==STATUS_SUCCESS);
    CHECK(TgGpuDdiSubmitCommandVirtual(e,&submit)==STATUS_SUCCESS && c->References==1 &&
          !e->RecoveryPending && !IsListEmpty(&q.Pending));
    const TG_GPU_QUEUE_ENTRY *queued=CONTAINING_RECORD(q.Pending.Flink,TG_GPU_QUEUE_ENTRY,Link);
    CHECK(queued->Snapshot && queued->Snapshot->Info.va_end==0x500000+39*dw*4+100*4 &&
          queued->Work.DmaAddress==queued->Work.InternalVa+TG_GPU_COMMAND_CAPTURE);
    CHECK(TgGpuResetWorkQueue(&q,NULL,NULL,NULL)==STATUS_SUCCESS && !c->References);
    e->HardwareOwner=NULL;e->PagingOnly=saved_paging_only;e->UserdBar1Ready=saved_bar1;
    CHECK(TgGpuStopWorkQueue(&q)==STATUS_SUCCESS);submit.Flags.Value=0;
    c->Flags.GdiContext=0;
    CHECK(TgGpuCapturePresentSnapshot(e,&submit,&snapshot)==STATUS_INVALID_PARAMETER && !snapshot && !c->References);
    CHECK(!TgGpuIsGdiContext(e,c));
    c->Flags.GdiContext=1;submit.DmaBufferUmdPrivateDataSize=sizeof(private_data)+1;
    CHECK(TgGpuCapturePresentSnapshot(e,&submit,&snapshot)==STATUS_INVALID_PARAMETER);submit.DmaBufferUmdPrivateDataSize=0;
    a=original;a.MultipassOffset=1;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_SUCCESS && a.MultipassOffset==2 && words[9+shift]==(UINT)width*(opaque?1u:4u) && words[10+shift]==20);
    a=original;a.DmaSize=packet_bytes-4;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER && a.pDmaBuffer==words && !a.MultipassOffset);
    a=original;a.DmaBufferPrivateDataSize=0;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER && a.pDmaBuffer==words);
    a=original;rects[0].right=(LONG)dw+1;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_INVALID_PARAMETER);rects[0].right=100;
    a=original;a.DstRect.right=width-20;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_INVALID_PARAMETER);
    a=original;allocations[2].AllocationVirtualAddress=allocations[1].AllocationVirtualAddress;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_NOT_SUPPORTED);
    allocations[2].AllocationVirtualAddress=device->Process->Internal.Base;
    CHECK(TgGpuDdiPresent(c,&a)==STATUS_INVALID_PARAMETER);
cleanup:
    CHECK(TgGpuDdiDestroyContext(c)==STATUS_SUCCESS);
    HANDLE opened[2]={oi[0].hDeviceSpecificAllocation,oi[1].hDeviceSpecificAllocation};
    DXGKARG_CLOSEALLOCATION close={.NumAllocations=2,.pOpenHandleList=opened};
    CHECK(TgGpuDdiCloseAllocation(device,&close)==STATUS_SUCCESS);
    DXGKARG_DESTROYALLOCATION destroy={.NumAllocations=2,.pAllocationList=&os_allocation[1]};
    CHECK(TgGpuDdiDestroyAllocation(e,&destroy)==STATUS_SUCCESS);
    os_allocation[1]=os_allocation[2]=NULL;RtlZeroMemory(&e->Tables->Scanout,sizeof(e->Tables->Scanout));
    CHECK(!e->AllocationBytes && PoolsInUse()==before && !device->OpenAllocations);
}

#define TG_EXPECT_WINDOW_COPY 1
/* Standard GDI allocations have their own pitch and size. Exercise a legal
 * 640x360 -> padded 641x361 window copy through the regular virtual GDI DDI. */
__declspec(noinline) static void TestWindowSizedPresent(TG_GPU_ADAPTER *adapter, TG_GPU_DEVICE *device, BOOLEAN ordinary, BOOLEAN rgba)
{
    TG_GPU_CONTEXT_ENGINE *engine = &adapter->Engine;
    const UINT before = PoolsInUse();
    const UINT shift=rgba?4:0, packet_words=13+shift, packet_bytes=packet_words*sizeof(UINT);
    D3DKMDT_GDISURFACEDATA gdi[2] = {
        {.Width=640, .Height=360, .Format=D3DDDIFMT_A8R8G8B8, .Type=D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER},
        {.Width=641, .Height=361, .Format=D3DDDIFMT_A8R8G8B8, .Type=D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER}
    };
    if(rgba)gdi[0].Format=D3DDDIFMT_A8B8G8R8;
    TG_GPU_LINEAR_ALLOCATION_REQUEST desc[2] = {0};
    DXGK_ALLOCATIONINFO info[2] = {0};
    D3DKMDT_STAGINGSURFACEDATA staging = {.Width=640,.Height=360};
    for (UINT i=0; i<2; ++i) {
        DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA standard = {
            .StandardAllocationType=D3DKMDT_STANDARDALLOCATION_GDISURFACE,
            .pCreateGdiSurfaceData=&gdi[i]};
        if (ordinary && i==1) {
            standard.StandardAllocationType=D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE;
            standard.pCreateStagingSurfaceData=&staging;
        }
        CHECK(TgGpuDdiGetStandardAllocationDriverData(adapter,&standard)==STATUS_SUCCESS);
        CHECK(standard.AllocationPrivateDriverDataSize==sizeof(desc[i]));
        standard.pAllocationPrivateDriverData=&desc[i];
        CHECK(TgGpuDdiGetStandardAllocationDriverData(adapter,&standard)==STATUS_SUCCESS);
        info[i].pPrivateDriverData=&desc[i];info[i].PrivateDriverDataSize=sizeof(desc[i]);
    }
    CHECK(desc[0].Pitch==2560 && desc[1].Pitch==(ordinary?2560u:2688u) && desc[0].Buffer.bytes==921600);
    DXGKARG_CREATEALLOCATION create={.NumAllocations=2,.pAllocationInfo=info};
    CHECK(TgGpuDdiCreateAllocation(engine,&create)==STATUS_SUCCESS);
    os_allocation[1]=info[0].hAllocation;os_allocation[2]=info[1].hAllocation;
    DXGK_OPENALLOCATIONINFO oi[2]={{.hAllocation=1},{.hAllocation=2}};
    DXGKARG_OPENALLOCATION open={.NumAllocations=2,.pOpenAllocation=oi};
    CHECK(TgGpuDdiOpenAllocation(device,&open)==STATUS_SUCCESS);
    DXGKARG_CREATECONTEXT cc={.hContext=(HANDLE)99,.EngineAffinity=1,.Flags={.GdiContext=!ordinary,.VirtualAddressing=1}};
    CHECK(TgGpuDdiCreateContext(device,&cc)==STATUS_SUCCESS);
    DXGKARG_SETROOTPAGETABLE root={.hContext=cc.hContext,.Address={1,0,0},.NumEntries=2};
    TgGpuDdiSetRootPageTable(engine,&root);
    DXGK_PRESENTALLOCATIONINFO slots[3]={0};
    slots[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation=oi[0].hDeviceSpecificAllocation;
    slots[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation=oi[1].hDeviceSpecificAllocation;
    slots[DXGK_PRESENT_SOURCE_INDEX].AllocationVirtualAddress=0x100000;
    slots[DXGK_PRESENT_DESTINATION_INDEX].AllocationVirtualAddress=0x100000+desc[0].Buffer.bytes;
    TG_GPU_QUEUE_ENTRY private_data={0};
    UINT words[TG_GPU_PRESENT_COPY_MAX_WORDS]={0};
    DXGKARG_PRESENT present={.pDmaBuffer=words,.DmaSize=packet_bytes,.pDmaBufferPrivateData=&private_data,
        .DmaBufferPrivateDataSize=sizeof(private_data),.pAllocationInfo=slots,.SrcRect={0,0,640,360},
        .DstRect={1,1,641,361},.Flags={.Blt=1},.DmaBufferGpuVirtualAddress=0x10000};
    if (ordinary) {
        present.DstRect=present.SrcRect;
        present.SubRectCnt=1;
        present.pDstSubRects=&present.DstRect;
    }
    const DXGKARG_PRESENT request=present;
    if(rgba && ordinary) {
        present.DmaSize=13*sizeof(UINT);
        CHECK(TgGpuDdiPresent(cc.hContext,&present)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER &&
            present.pDmaBuffer==words && !present.MultipassOffset && !words[0]);
        present=request;
    }
    NTSTATUS hr=TgGpuDdiPresent(cc.hContext,&present);
    if(rgba && !ordinary) {
        CHECK(hr==STATUS_NOT_SUPPORTED && present.pDmaBuffer==words && !present.MultipassOffset && !words[0]);
        goto close_present;
    }
#ifdef TG_EXPECT_WINDOW_COPY
    CHECK(hr==STATUS_SUCCESS && present.MultipassOffset==1 && present.pDmaBuffer==words+packet_words);
    CHECK(words[7+shift]==desc[0].Pitch && words[8+shift]==desc[1].Pitch &&
        words[9+shift]==(rgba?640u:640u*4) && words[10+shift]==360);
    CHECK(words[4+shift]==slots[DXGK_PRESENT_SOURCE_INDEX].AllocationVirtualAddress);
    const UINT destination=(UINT)slots[DXGK_PRESENT_DESTINATION_INDEX].AllocationVirtualAddress+
        (ordinary?0:desc[1].Pitch+4);
    CHECK(words[6+shift]==destination);
    if(rgba)CHECK(words[5]==0x03303012u);
    if (ordinary) {
        CHECK((words[12+shift]&7)==6); /* Non-pipelined, flushed CE write for subsequent CPU lock. */
        UINT used=(UINT)((UCHAR *)present.pDmaBufferPrivateData-(UCHAR *)&private_data);
        CHECK(cc.ContextInfo.DmaBufferPrivateDataSize>=used);
        RtlZeroMemory(words,sizeof(words)); /* The encoding DDI has returned. */
        DXGKARG_SUBMITCOMMANDVIRTUAL submit={.hContext=cc.hContext,.Flags.Present=1,.SubmissionFenceId=23,
            .DmaBufferSize=packet_bytes,.DmaBufferVirtualAddress=request.DmaBufferGpuVirtualAddress,
            .pDmaBufferPrivateData=&private_data,.DmaBufferPrivateDataSize=used-1};
        TG_GPU_COMMAND_SNAPSHOT *snapshot=NULL;
        CHECK(TgGpuCapturePresentSnapshot(engine,&submit,&snapshot)==STATUS_INVALID_PARAMETER && !snapshot);
        submit.DmaBufferPrivateDataSize=submit.DmaBufferUmdPrivateDataSize=used;
        TG_GPU_WORK_QUEUE queue={0};
        TG_GPU_HARDWARE hardware={.Engine=engine,.Ready=TRUE,.Power={.owned=true,.ready=true}};
        const BOOLEAN saved_bar1=engine->UserdBar1Ready;
        engine->HardwareOwner=&hardware;
        engine->UserdBar1Ready=TRUE;
        CHECK(TgGpuInitializeWorkQueue(&queue,engine)==STATUS_SUCCESS);
        CHECK(TgGpuResumeWorkQueue(&queue,&hardware.Power)==STATUS_SUCCESS);
        CHECK(TgGpuDdiSubmitCommandVirtual(engine,&submit)==STATUS_SUCCESS && !IsListEmpty(&queue.Pending));
        RtlZeroMemory(&private_data,sizeof(private_data)); /* Only the owned snapshot stays queued. */
        TG_GPU_QUEUE_ENTRY *entry=CONTAINING_RECORD(queue.Pending.Flink,TG_GPU_QUEUE_ENTRY,Link);
        CHECK(entry->Owned && entry->Snapshot && !entry->Snapshot->HasIndirect && entry->Snapshot->Bytes==packet_bytes && entry->Snapshot->Words[6+shift]==destination);
        CHECK(entry->Work.SubmissionFence==23 && !entry->Work.CompletionReady && entry->Work.Context==cc.hContext);
        CHECK(TgGpuDdiDestroyContext(cc.hContext)==STATUS_DEVICE_BUSY);
        /* Both scheduler no-ops must queue behind the real copy and must not
         * retain or overwrite OS private data on this application context. */
        for (UINT i=0;i<2;++i) {
            submit.Flags.NullRendering=!i;
            submit.DmaBufferSize=i?0:packet_bytes;
            submit.SubmissionFenceId=24+i;
            CHECK(TgGpuDdiSubmitCommandVirtual(engine,&submit)==STATUS_SUCCESS);
            TG_GPU_QUEUE_ENTRY *marker=CONTAINING_RECORD(queue.Pending.Blink,TG_GPU_QUEUE_ENTRY,Link);
            CHECK(marker!=entry && marker->Owned && marker->Work.Software && !marker->Work.Rejected &&
                  marker->Work.SubmissionFence==24+i && !marker->Work.CompletionReady && !marker->Snapshot);
            CHECK(((UCHAR *)&private_data)[0]==0 && queue.Pending.Flink==&entry->Link);
        }
        CHECK(TgGpuResetWorkQueue(&queue,NULL,NULL,NULL)==STATUS_SUCCESS && TgGpuStopWorkQueue(&queue)==STATUS_SUCCESS);
        engine->UserdBar1Ready=saved_bar1;
        engine->HardwareOwner=NULL;
        present=request;
        present.DmaBufferPrivateDataSize=used-1;
        CHECK(TgGpuDdiPresent(cc.hContext,&present)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER && present.pDmaBuffer==words);
        present=request;
        slots[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation=oi[0].hDeviceSpecificAllocation;
        CHECK(TgGpuDdiPresent(cc.hContext,&present)==STATUS_NOT_SUPPORTED);
    }
    static const char receipt[]="WINDOW_COPY 640x360 to 641x361 passed, 2560/2688 pitches, one complete DDI packet\r\n";
#else
    CHECK(hr==STATUS_INVALID_BUFFER_SIZE && present.pDmaBuffer==words && !present.MultipassOffset);
    static const char receipt[]="WINDOW_COPY 640x360 to 641x361 rejected with STATUS_INVALID_BUFFER_SIZE before encoding\r\n";
#endif
    ULONG written=0;
    if (!ordinary)
        CHECK(WriteFile(GetStdHandle((ULONG)-11),receipt,sizeof(receipt)-1,&written,NULL) && written==sizeof(receipt)-1);
close_present:
    CHECK(TgGpuDdiDestroyContext(cc.hContext)==STATUS_SUCCESS);
    HANDLE handles[2]={oi[0].hDeviceSpecificAllocation,oi[1].hDeviceSpecificAllocation};
    DXGKARG_CLOSEALLOCATION close={.NumAllocations=2,.pOpenHandleList=handles};
    CHECK(TgGpuDdiCloseAllocation(device,&close)==STATUS_SUCCESS);
    DXGKARG_DESTROYALLOCATION destroy={.NumAllocations=2,.pAllocationList=&os_allocation[1]};
    CHECK(TgGpuDdiDestroyAllocation(engine,&destroy)==STATUS_SUCCESS);
    os_allocation[1]=os_allocation[2]=NULL;
    CHECK(!engine->AllocationBytes && !device->OpenAllocations && PoolsInUse()==before);
}

static void TestRotatedGdiPresent(const DXGKRNL_INTERFACE *dxgk)
{
    /* Use a full adapter because Rotate consumes the committed VidPN angle. */
    static TG_GPU_ADAPTER adapter;
    static _Alignas(PAGE_SIZE) UCHAR mapping[TG_GPU_TABLE_BYTES];
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)99,mapping,{.QuadPart=0x94000000},sizeof(mapping)},.SegmentId=1};
    TG_GPU_CONTEXT_ENGINE *e=&adapter.Engine;
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100};
    DXGKARG_CREATEDEVICE device={.hDevice=(HANDLE)101};
    const UINT before=PoolsInUse();
    TgGpuInitializeContextLifetime(e);
    CHECK(TgGpuInitializeContextEngine(e,dxgk,&tables)==STATUS_SUCCESS);TestGraphicsTemplate(e);
    CHECK(TgGpuDdiCreateProcess(e,&process)==STATUS_SUCCESS);device.hKmdProcess=process.hKmdProcess;
    CHECK(TgGpuDdiCreateDevice(e,&device)==STATUS_SUCCESS);
    TestWindowSizedPresent(&adapter,device.hDevice,FALSE,FALSE);
    TestWindowSizedPresent(&adapter,device.hDevice,TRUE,FALSE);
    TestWindowSizedPresent(&adapter,device.hDevice,TRUE,TRUE);
    TestWindowSizedPresent(&adapter,device.hDevice,FALSE,TRUE);
    TestGdiPresent(e,device.hDevice,FALSE,TRUE,FALSE,90);
    TestGdiPresent(e,device.hDevice,TRUE,TRUE,FALSE,90);
    TestGdiPresent(e,device.hDevice,FALSE,FALSE,FALSE,180);
    TestGdiPresent(e,device.hDevice,TRUE,FALSE,FALSE,180);
    TestGdiPresent(e,device.hDevice,FALSE,TRUE,FALSE,270);
    TestGdiPresent(e,device.hDevice,TRUE,TRUE,FALSE,270);
    CHECK(TgGpuDdiDestroyDevice(device.hDevice)==STATUS_SUCCESS);
    CHECK(TgGpuDdiDestroyProcess(e,process.hKmdProcess)==STATUS_SUCCESS && TgGpuStopContextEngine(e)==STATUS_SUCCESS);
    CHECK(PoolsInUse()==before);
}

static void TestStandardStagingSurface(TG_GPU_ADAPTER *adapter, TG_GPU_CONTEXT_ENGINE *engine,
                                       DRIVER_INITIALIZATION_DATA *ddi)
{
    const struct { UINT width, height, pitch, bytes; } cases[] = {
        {640, 360, 2560, 921600}, {641, 361, 2688, 978944}
    };
    const UINT before = PoolsInUse();
    for (UINT i = 0; i < RTL_NUMBER_OF(cases); ++i) {
        D3DKMDT_STAGINGSURFACEDATA surface = {.Width = cases[i].width, .Height = cases[i].height};
        DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA standard = {
            .StandardAllocationType = D3DKMDT_STANDARDALLOCATION_STAGINGSURFACE,
            .pCreateStagingSurfaceData = &surface,
        };
        CHECK(TgGpuDdiGetStandardAllocationDriverData(adapter, &standard) == STATUS_SUCCESS);
        CHECK(standard.AllocationPrivateDriverDataSize == sizeof(TG_GPU_LINEAR_ALLOCATION_REQUEST) &&
              !standard.ResourcePrivateDriverDataSize && !surface.Pitch);
        TG_GPU_LINEAR_ALLOCATION_REQUEST desc = {0};
        standard.pAllocationPrivateDriverData = &desc;
        CHECK(TgGpuDdiGetStandardAllocationDriverData(adapter, &standard) == STATUS_SUCCESS);
        CHECK(surface.Pitch == cases[i].pitch && desc.Pitch == surface.Pitch &&
              desc.Buffer.bytes == cases[i].bytes && desc.Format == D3DDDIFMT_X8R8G8B8);
        DXGK_ALLOCATIONINFO info = {.pPrivateDriverData = &desc, .PrivateDriverDataSize = sizeof(desc)};
        DXGKARG_CREATEALLOCATION create = {.NumAllocations = 1, .pAllocationInfo = &info};
        CHECK(ddi->DxgkDdiCreateAllocation(engine, &create) == STATUS_SUCCESS);
        CHECK(info.Size == cases[i].bytes && info.FlagsWddm2.CpuVisible &&
              !info.FlagsWddm2.AccessedPhysically && info.PreferredSegment.SegmentId0 == TG_GPU_PAGING_APERTURE_SEGMENT);
        DXGKARG_DESCRIBEALLOCATION describe = {.hAllocation = info.hAllocation};
        CHECK(ddi->DxgkDdiDescribeAllocation(engine, &describe) == STATUS_SUCCESS &&
              describe.Width == surface.Width && describe.Height == surface.Height &&
              describe.Format == D3DDDIFMT_X8R8G8B8);
        DXGKARG_DESTROYALLOCATION destroy = {.NumAllocations = 1, .pAllocationList = &info.hAllocation};
        CHECK(ddi->DxgkDdiDestroyAllocation(engine, &destroy) == STATUS_SUCCESS);
        surface.Height = 0;
        CHECK(TgGpuDdiGetStandardAllocationDriverData(adapter, &standard) == STATUS_INVALID_PARAMETER);
    }
    CHECK(PoolsInUse() == before && !engine->AllocationBytes);
}

__declspec(noinline) static void TestLinearAllocations(TG_GPU_CONTEXT_ENGINE *e,
                                                      DRIVER_INITIALIZATION_DATA *ddi)
{
    static TG_GPU_ADAPTER adapter;
    D3DKMDT_GDISURFACEDATA gdi={.Width=16384,.Height=1,.Format=D3DDDIFMT_UNKNOWN,
        .Type=D3DKMDT_GDISURFACE_TEXTURE_CROSSADAPTER};
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA standard={
        .StandardAllocationType=D3DKMDT_STANDARDALLOCATION_GDISURFACE,.pCreateGdiSurfaceData=&gdi};
    TG_GPU_LINEAR_ALLOCATION_REQUEST desc;
    const UINT before=PoolsInUse();
    CHECK(!adapter.Panel.Dc.owned);
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_SUCCESS);
    CHECK(standard.AllocationPrivateDriverDataSize==sizeof(desc.Buffer) &&
          !standard.ResourcePrivateDriverDataSize && gdi.Pitch==16384);
    standard.pAllocationPrivateDriverData=&desc;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_SUCCESS);
    CHECK(desc.Buffer.version==TG_GPU_ALLOCATION_ABI &&
          desc.Buffer.flags==TG_GPU_ALLOCATION_CPU_VISIBLE && desc.Buffer.bytes==16384);
    DXGK_ALLOCATIONINFO info={.pPrivateDriverData=&desc,.PrivateDriverDataSize=sizeof(desc.Buffer)};
    DXGKARG_CREATEALLOCATION create={.NumAllocations=1,.pAllocationInfo=&info};
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_SUCCESS && info.Size==16384);
    CHECK(info.FlagsWddm2.CpuVisible && !info.FlagsWddm2.AccessedPhysically &&
          info.PreferredSegment.SegmentId0==TG_GPU_PAGING_APERTURE_SEGMENT);
    DXGKARG_DESCRIBEALLOCATION describe={.hAllocation=info.hAllocation};
    CHECK(ddi->DxgkDdiDescribeAllocation(e,&describe)==STATUS_SUCCESS &&
          describe.Width==16384 && describe.Height==1 && describe.Format==D3DDDIFMT_UNKNOWN &&
          describe.MultisampleMethod.NumSamples==1);
    describe.Flags.CheckDisplayMode=1;
    CHECK(ddi->DxgkDdiDescribeAllocation(e,&describe)==STATUS_NOT_SUPPORTED);
    DXGKARG_DESTROYALLOCATION destroy={.NumAllocations=1,.pAllocationList=&info.hAllocation};
    CHECK(ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_SUCCESS);

    gdi=(D3DKMDT_GDISURFACEDATA){.Width=17,.Height=5,.Format=D3DDDIFMT_A8R8G8B8,
        .Type=D3DKMDT_GDISURFACE_TEXTURE_CPUVISIBLE_CROSSADAPTER};
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_SUCCESS);
    CHECK(standard.AllocationPrivateDriverDataSize==sizeof(desc) && gdi.Pitch==128 &&
          desc.Width==17 && desc.Height==5 && desc.Buffer.bytes==PAGE_SIZE);
    info.PrivateDriverDataSize=sizeof(desc);
    desc.Pitch=64;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    desc.Pitch=128;desc.Buffer.flags|=TG_GPU_ALLOCATION_DISPLAY_PRIMARY;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    desc.Buffer.flags&=~TG_GPU_ALLOCATION_DISPLAY_PRIMARY;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_SUCCESS);
    describe=(DXGKARG_DESCRIBEALLOCATION){.hAllocation=info.hAllocation};
    CHECK(ddi->DxgkDdiDescribeAllocation(e,&describe)==STATUS_SUCCESS &&
          describe.Width==17 && describe.Height==5 && describe.Format==D3DDDIFMT_A8R8G8B8 &&
          !describe.RefreshRate.Numerator && !describe.RefreshRate.Denominator);
    CHECK(ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_SUCCESS);
    gdi.Format=D3DDDIFMT_A16B16G16R16F;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_SUCCESS &&
          gdi.Pitch==256 && desc.Buffer.bytes==PAGE_SIZE);
    gdi.Width=gdi.Height=UINT32_MAX;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    gdi.Width=16384;gdi.Height=2;gdi.Format=D3DDDIFMT_UNKNOWN;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_INVALID_PARAMETER);
    gdi.Height=1;gdi.Flags.Value=1;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_INVALID_PARAMETER);
    gdi.Flags.Value=0;gdi.Type=D3DKMDT_GDISURFACE_TEXTURE;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&adapter,&standard)==STATUS_NOT_SUPPORTED);
    CHECK(!e->AllocationBytes && PoolsInUse()==before);
}

__declspec(noinline) static void TestResourceMetadata(TG_GPU_CONTEXT_ENGINE *e,
                                                     DRIVER_INITIALIZATION_DATA *ddi,
                                                     TG_GPU_DEVICE *device,TG_GPU_DEVICE *peer)
{
    struct {
        struct tg_gpu_resource_request Header;
        UINT LayoutVersion,Width,Height,Format;
    } metadata={
        {TG_GPU_RESOURCE_ABI,sizeof(struct tg_gpu_resource_request),2,4*sizeof(UINT),8192+65536,{0,0}},
        1,64,64,D3DDDIFMT_A8R8G8B8
    };
    struct tg_gpu_allocation_request requests[2]={
        {TG_GPU_ALLOCATION_ABI,TG_GPU_ALLOCATION_CPU_VISIBLE,4097},
        {TG_GPU_ALLOCATION_ABI,0,65536}
    };
    DXGK_ALLOCATIONINFO info[2]={
        {.pPrivateDriverData=&requests[0],.PrivateDriverDataSize=sizeof(requests[0])},
        {.pPrivateDriverData=&requests[1],.PrivateDriverDataSize=sizeof(requests[1])}
    };
    DXGKARG_CREATEALLOCATION create={.NumAllocations=2,.pAllocationInfo=info,
        .Flags.Resource=1,.pPrivateDriverData=&metadata,.PrivateDriverDataSize=sizeof(metadata)};
    const UINT before=PoolsInUse();
    const UINT64 charged=e->AllocationBytes;
    metadata.Header.version++;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_GRAPHICS_DRIVER_MISMATCH);
    metadata.Header.version=TG_GPU_RESOURCE_ABI;
    create.pPrivateDriverData=NULL;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    create.pPrivateDriverData=&metadata;create.PrivateDriverDataSize=sizeof(metadata.Header)-1;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    create.PrivateDriverDataSize=sizeof(metadata);create.Flags.Resource=0;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    create.Flags.Resource=1;metadata.Header.allocation_count=1;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    metadata.Header.allocation_count=2;metadata.Header.header_bytes--;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    metadata.Header.header_bytes=sizeof(metadata.Header);metadata.Header.driver_data_bytes=UINT32_MAX;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    metadata.Header.driver_data_bytes=sizeof(metadata)-sizeof(metadata.Header);
    metadata.Header.reserved[1]=1;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    metadata.Header.reserved[1]=0;
    /* Validate the page-rounded total, including both short and long claims. */
    metadata.Header.allocation_bytes=4097+65536;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    metadata.Header.allocation_bytes=8192+65536+PAGE_SIZE;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    metadata.Header.allocation_bytes=UINT64_MAX;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    metadata.Header.allocation_bytes=8192+65536;
    CHECK(!create.hResource && !info[0].hAllocation && !info[1].hAllocation &&
          e->AllocationBytes==charged && PoolsInUse()==before);
    for(UINT i=0;i<3;i++) {
        pool_fail_after=i;
        CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_NO_MEMORY);
        CHECK(!create.hResource && !info[0].hAllocation && !info[1].hAllocation &&
              e->AllocationBytes==charged && !e->Creating && PoolsInUse()==before);
    }
    pool_fail_after=UINT32_MAX;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_SUCCESS);
    HANDLE handles[2]={info[0].hAllocation,info[1].hAllocation};
    CHECK(create.hResource && handles[0] && handles[1] &&
          e->AllocationBytes==charged+8192+65536 && PoolsInUse()==before+3);
    CHECK(create.pPrivateDriverData==&metadata && create.PrivateDriverDataSize==sizeof(metadata) &&
          metadata.LayoutVersion==1 && metadata.Width==64 && metadata.Height==64 &&
          metadata.Format==D3DDDIFMT_A8R8G8B8);
    os_allocation[1]=handles[0];os_allocation[2]=handles[1];
    DXGK_OPENALLOCATIONINFO oi[2]={{.hAllocation=1},{.hAllocation=2}};
    DXGKARG_OPENALLOCATION open={.NumAllocations=2,.pOpenAllocation=oi,
        .pPrivateDriverData=&metadata,.PrivateDriverSize=sizeof(metadata)};
    metadata.Header.allocation_bytes+=PAGE_SIZE;
    CHECK(ddi->DxgkDdiOpenAllocation(device,&open)==STATUS_INVALID_PARAMETER);
    metadata.Header.allocation_bytes-=PAGE_SIZE;
    open.PrivateDriverSize=0;
    CHECK(ddi->DxgkDdiOpenAllocation(device,&open)==STATUS_INVALID_PARAMETER);
    open.PrivateDriverSize=sizeof(metadata);
    pool_fail_after=1;
    CHECK(ddi->DxgkDdiOpenAllocation(device,&open)==STATUS_NO_MEMORY);
    CHECK(!oi[0].hDeviceSpecificAllocation && !oi[1].hDeviceSpecificAllocation &&
          !device->OpenAllocations && !os_references[1] && !os_references[2] && PoolsInUse()==before+3);
    pool_fail_after=UINT32_MAX;
    CHECK(ddi->DxgkDdiOpenAllocation(device,&open)==STATUS_SUCCESS);
    HANDLE opened[2]={oi[0].hDeviceSpecificAllocation,oi[1].hDeviceSpecificAllocation};
    CHECK(device->OpenAllocations==2 && PoolsInUse()==before+5);
    CHECK(TgGpuValidateOpenAllocationRange(device,opened[0],0,8192,TRUE)==STATUS_SUCCESS);
    CHECK(TgGpuValidateOpenAllocationRange(device,opened[1],0,65536,TRUE)==STATUS_SUCCESS);
    DXGK_OPENALLOCATIONINFO peer_info={.hAllocation=1};
    DXGKARG_OPENALLOCATION peer_open={.NumAllocations=1,.pOpenAllocation=&peer_info,
        .pPrivateDriverData=&metadata,.PrivateDriverSize=sizeof(metadata),.Flags.ReadOnly=1};
    CHECK(ddi->DxgkDdiOpenAllocation(peer,&peer_open)==STATUS_SUCCESS && peer->OpenAllocations==1);
    CHECK(TgGpuValidateOpenAllocationRange(peer,peer_info.hDeviceSpecificAllocation,0,8192,FALSE)==STATUS_SUCCESS);
    CHECK(TgGpuValidateOpenAllocationRange(peer,peer_info.hDeviceSpecificAllocation,0,8192,TRUE)==STATUS_ACCESS_DENIED);
    DXGKARG_CLOSEALLOCATION close={.NumAllocations=2,.pOpenHandleList=opened};
    CHECK(ddi->DxgkDdiCloseAllocation(device,&close)==STATUS_SUCCESS && !device->OpenAllocations);
    CHECK(TgGpuValidateOpenAllocationRange(peer,peer_info.hDeviceSpecificAllocation,0,8192,FALSE)==STATUS_SUCCESS);
    DXGKARG_CLOSEALLOCATION peer_close={.NumAllocations=1,.pOpenHandleList=&peer_info.hDeviceSpecificAllocation};
    CHECK(ddi->DxgkDdiCloseAllocation(peer,&peer_close)==STATUS_SUCCESS && !peer->OpenAllocations);
    CHECK(!os_references[1] && !os_references[2] && PoolsInUse()==before+3);
    /* A second allocation batch cannot silently invalidate retained metadata,
     * even if it omits the resource-private header. */
    create.PrivateDriverDataSize=0;create.pPrivateDriverData=NULL;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    CHECK(e->AllocationBytes==charged+8192+65536 && PoolsInUse()==before+3);
    DXGKARG_DESTROYALLOCATION destroy={.NumAllocations=2,.pAllocationList=handles,
        .hResource=create.hResource,.Flags.DestroyResource=1};
    CHECK(ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_SUCCESS);
    CHECK(e->AllocationBytes==charged && PoolsInUse()==before);
}

__declspec(noinline) static void TestAllocations(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_ENGINE *other,
                            DRIVER_INITIALIZATION_DATA *ddi,TG_GPU_DEVICE *device)
{
    struct tg_gpu_allocation_request desc[2]={
        {TG_GPU_ALLOCATION_ABI,TG_GPU_ALLOCATION_CPU_VISIBLE,4097},
        {TG_GPU_ALLOCATION_ABI,0,65536}
    };
    DXGK_ALLOCATIONINFO info[2]={
        {.pPrivateDriverData=&desc[0],.PrivateDriverDataSize=sizeof(desc[0])},
        {.pPrivateDriverData=&desc[1],.PrivateDriverDataSize=sizeof(desc[1])}
    };
    DXGKARG_CREATEALLOCATION create={.NumAllocations=2,.pAllocationInfo=info,.Flags.Resource=1};
    DXGKARG_DESTROYALLOCATION destroy={0};
    DXGK_OPENALLOCATIONINFO oi[2]={{.hAllocation=1},{.hAllocation=2}},oi2={.hAllocation=1};
    DXGKARG_OPENALLOCATION open={.NumAllocations=2,.pOpenAllocation=oi,.Flags.Create=1,
        .SubresourceIndex=UINT32_MAX}; /* unused for opaque GPU buffers */
    DXGKARG_OPENALLOCATION open2={.NumAllocations=1,.pOpenAllocation=&oi2,.Flags.ReadOnly=1};
    DXGKARG_CLOSEALLOCATION close={0};
    DXGKARG_CREATEDEVICE second={.hDevice=(HANDLE)202,.hKmdProcess=device->Process};
    HANDLE resource,handles[2],opened[2],readonly;UINT before=PoolsInUse(),i;
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateDevice(e,&second)));
    ++before;
    desc[1].version=99;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_GRAPHICS_DRIVER_MISMATCH);
    CHECK(!info[0].hAllocation && !info[1].hAllocation && !create.hResource && PoolsInUse()==before);
    desc[1].version=TG_GPU_ALLOCATION_ABI;
    desc[1].bytes=UINT64_MAX;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    desc[1].bytes=65536;info[0].FlagsWddm2.CreateInVpr=1;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    info[0].FlagsWddm2.Value=0x80000800;
    for(i=0;i<3;++i) {
        pool_fail_after=i;
        CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_NO_MEMORY);
        CHECK(!info[0].hAllocation && !info[1].hAllocation && !create.hResource);
        CHECK(!e->AllocationCount && !e->AllocationBytes && !e->ResourceCount &&
              !e->Creating && PoolsInUse()==before);
    }
    pool_fail_after=UINT32_MAX;
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    resource=create.hResource;handles[0]=info[0].hAllocation;handles[1]=info[1].hAllocation;
    CHECK(resource && handles[0] && handles[1] && e->AllocationCount==2 && e->ResourceCount==1);
    CHECK(info[0].Size==8192 && info[1].Size==65536 && info[0].Alignment==PAGE_SIZE);
    CHECK(e->AllocationBytes==8192+65536);
    CHECK(TgGpuValidatePagingAllocation(e,handles[0],PAGE_SIZE,PAGE_SIZE)==STATUS_SUCCESS);
    CHECK(TgGpuValidatePagingAllocation(e,handles[0],8192,1)==STATUS_INVALID_BUFFER_SIZE);
    CHECK(TgGpuValidatePagingAllocation(e,handles[0],UINT64_MAX,1)==STATUS_INVALID_BUFFER_SIZE);
    CHECK(TgGpuValidatePagingAllocation(other,handles[0],0,1)==STATUS_INVALID_PARAMETER);
    CHECK(info[0].PreferredSegment.SegmentId0==2 && info[0].SupportedWriteSegmentSet==2);
    CHECK(info[0].FlagsWddm2.Value==0x80000881 && info[1].FlagsWddm2.Value==0x80);
    CHECK(!info[0].FlagsWddm2.AccessedPhysically && !info[0].FlagsWddm2.Cached &&
          !info[0].FlagsWddm2.ExplicitResidencyNotification && info[0].AllocationPriority==D3DDDI_ALLOCATIONPRIORITY_NORMAL);
    /* Appending failure must not free or alter the existing resource. */
    pool_fail_after=1;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_NO_MEMORY);
    CHECK(create.hResource==resource && e->AllocationCount==2 && e->ResourceCount==1 && PoolsInUse()==before+3);
    CHECK(e->AllocationBytes==8192+65536);
    pool_fail_after=UINT32_MAX;
    os_allocation[1]=handles[0];os_allocation[2]=handles[1];
    /* Each failure unwinds acquired OS references and all device-open objects. */
    pool_fail_after=1;
    CHECK(ddi->DxgkDdiOpenAllocation(device,&open)==STATUS_NO_MEMORY);
    CHECK(!oi[0].hDeviceSpecificAllocation && !oi[1].hDeviceSpecificAllocation);
    CHECK(!os_references[1] && !os_references[2] && !device->OpenAllocations);
    pool_fail_after=UINT32_MAX;oi[1].hAllocation=7;
    CHECK(ddi->DxgkDdiOpenAllocation(device,&open)==STATUS_INVALID_PARAMETER);
    CHECK(!os_references[1] && !device->OpenAllocations && PoolsInUse()==before+3);
    oi[1].hAllocation=2;
    CHECK(NT_SUCCESS(ddi->DxgkDdiOpenAllocation(device,&open)));
    opened[0]=oi[0].hDeviceSpecificAllocation;opened[1]=oi[1].hDeviceSpecificAllocation;
    CHECK(!os_references[1] && !os_references[2] && device->OpenAllocations==2);
    CHECK(NT_SUCCESS(ddi->DxgkDdiOpenAllocation(second.hDevice,&open2)));readonly=oi2.hDeviceSpecificAllocation;
    CHECK(!os_references[1] && handle_acquires==handle_releases);
    CHECK(TgGpuValidateOpenAllocationRange(device,opened[0],8191,1,TRUE)==STATUS_SUCCESS);
    CHECK(TgGpuValidateOpenAllocationRange(device,opened[0],8192,1,FALSE)==STATUS_INVALID_BUFFER_SIZE);
    CHECK(TgGpuValidateOpenAllocationRange(device,opened[0],UINT64_MAX,2,FALSE)==STATUS_INVALID_BUFFER_SIZE);
    CHECK(TgGpuValidateOpenAllocationRange(second.hDevice,readonly,0,4,TRUE)==STATUS_ACCESS_DENIED);
    CHECK(TgGpuValidateOpenAllocationRange(device,readonly,0,4,FALSE)==STATUS_INVALID_PARAMETER);
    CHECK(ddi->DxgkDdiDestroyDevice(device)==STATUS_DEVICE_BUSY);
    destroy.NumAllocations=2;destroy.pAllocationList=handles;destroy.hResource=resource;destroy.Flags.DestroyResource=1;
    CHECK(ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_DEVICE_BUSY);
    CHECK(ddi->DxgkDdiDestroyAllocation(other,&destroy)==STATUS_INVALID_PARAMETER);
    close.NumAllocations=2;close.pOpenHandleList=opened;
    CHECK(ddi->DxgkDdiCloseAllocation(second.hDevice,&close)==STATUS_INVALID_PARAMETER);
    opened[1]=opened[0];
    CHECK(ddi->DxgkDdiCloseAllocation(device,&close)==STATUS_INVALID_PARAMETER && device->OpenAllocations==2);
    opened[1]=oi[1].hDeviceSpecificAllocation;
    CHECK(NT_SUCCESS(ddi->DxgkDdiCloseAllocation(device,&close)));
    CHECK(!device->OpenAllocations && !os_references[1] && !os_references[2]);
    close.NumAllocations=1;close.pOpenHandleList=&readonly;
    CHECK(NT_SUCCESS(ddi->DxgkDdiCloseAllocation(second.hDevice,&close)) && !os_references[1]);
    /* A failed bulk destroy has no partial side effects. */
    handles[1]=handles[0];
    CHECK(ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_INVALID_PARAMETER && e->AllocationCount==2);
    handles[1]=os_allocation[2];destroy.NumAllocations=1;
    CHECK(ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_DEVICE_BUSY && e->AllocationCount==2);
    destroy.NumAllocations=2;
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)));
    CHECK(!e->AllocationCount && !e->AllocationBytes && !e->ResourceCount && PoolsInUse()==before);
    os_allocation[1]=os_allocation[2]=NULL;
    /* Model the close-before-destroy ordering for a device-owned allocation. */
    create.NumAllocations=1;create.hResource=NULL;create.Flags.Value=0;
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    os_allocation[3]=info[0].hAllocation;oi2.hAllocation=3;
    CHECK(NT_SUCCESS(ddi->DxgkDdiOpenAllocation(second.hDevice,&open2)));
    readonly=oi2.hDeviceSpecificAllocation;
    destroy=(DXGKARG_DESTROYALLOCATION){.NumAllocations=1,.pAllocationList=&os_allocation[3]};
    CHECK(!os_references[3] && ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_DEVICE_BUSY);
    CHECK(NT_SUCCESS(ddi->DxgkDdiCloseAllocation(second.hDevice,&close)));
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)));
    os_allocation[3]=NULL;
    CHECK(!e->AllocationCount && !e->AllocationBytes && !e->Creating);
    /* The adapter charges rounded bytes across separate allocation calls. */
    desc[0].bytes=TG_GPU_MEMORY_BUDGET_BYTES-PAGE_SIZE+1;
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    handles[0]=info[0].hAllocation;
    CHECK(e->AllocationBytes==TG_GPU_MEMORY_BUDGET_BYTES);
    desc[0].bytes=PAGE_SIZE;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    CHECK(!info[0].hAllocation && e->AllocationCount==1 && e->AllocationBytes==TG_GPU_MEMORY_BUDGET_BYTES);
    destroy.pAllocationList=handles;
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)));
    CHECK(!e->AllocationBytes && NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    destroy.pAllocationList=&info[0].hAllocation;
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)) && !e->AllocationBytes);

    /* VidMm can place a native primary only in the dedicated segment.
     * Its backing is already reserved against the opaque allocation budget.
     */
    desc[0].flags=TG_GPU_ALLOCATION_CPU_VISIBLE|TG_GPU_ALLOCATION_DISPLAY_PRIMARY;
    desc[0].bytes=T214_GPU_POST_FB_SIZE;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    e->Tables->Scanout=(TG_GPU_PRIVATE_MEMORY){(HANDLE)8,e->Tables->Memory.CpuAddress,
        {.QuadPart=0x98000000},TG_GPU_SCANOUT_SEGMENT_BYTES};
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    CHECK(info[0].Size==T214_GPU_POST_FB_SIZE && info[0].FlagsWddm2.AccessedPhysically &&
          info[0].FlagsWddm2.CpuVisible && info[0].PreferredSegment.SegmentId0==TG_GPU_SCANOUT_SEGMENT);
    CHECK(info[0].SupportedReadSegmentSet==(1u<<(TG_GPU_SCANOUT_SEGMENT-1)) &&
          info[0].SupportedWriteSegmentSet==info[0].SupportedReadSegmentSet && !e->AllocationBytes);
    DXGKARG_DESCRIBEALLOCATION describe={.hAllocation=info[0].hAllocation};
    CHECK(ddi->DxgkDdiDescribeAllocation(e,&describe)==STATUS_NOT_SUPPORTED);
    TG_GPU_PRIMARY_ALLOCATION_REQUEST scanout;
    CHECK(TgGpuGetScanoutSurface(e,info[0].hAllocation,&scanout)==STATUS_NOT_SUPPORTED);
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)) && !e->AllocationBytes);

    TG_GPU_PRIMARY_ALLOCATION_REQUEST primary={
        .Buffer=desc[0],.Format=D3DDDIFMT_A8R8G8B8,.RefreshRate={60000,1001},
        .Rotation=D3DDDI_ROTATION_IDENTITY,.Width=720,.Height=1280,.Pitch=2880,
    };
    info[0].pPrivateDriverData=&primary;
    info[0].PrivateDriverDataSize=sizeof(primary);
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    describe.hAllocation=info[0].hAllocation;
    describe.Flags.CheckDisplayMode=1;
    /* DxgKrnl seeds Rotation with -1 before checking a display primary. */
    describe.Rotation=(D3DDDI_ROTATION)UINT32_MAX;
    CHECK(ddi->DxgkDdiDescribeAllocation(other,&describe)==STATUS_INVALID_PARAMETER);
    CHECK(NT_SUCCESS(ddi->DxgkDdiDescribeAllocation(e,&describe)));
    CHECK(describe.hAllocation==info[0].hAllocation &&
          describe.Width==T214_DC_PANEL_WIDTH && describe.Height==T214_DC_PANEL_HEIGHT &&
          describe.Format==D3DDDIFMT_A8R8G8B8 && describe.MultisampleMethod.NumSamples==1 &&
          describe.RefreshRate.Numerator==60000 && describe.RefreshRate.Denominator==1001 &&
          describe.Flags.CheckDisplayMode && describe.Rotation==D3DDDI_ROTATION_IDENTITY);
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)) && !e->AllocationBytes);
    /* The old 32-byte description is normalized to the same portrait layout. */
    info[0].PrivateDriverDataSize=TG_GPU_PRIMARY_LEGACY_BYTES;
    primary.Rotation=0;
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    describe.hAllocation=info[0].hAllocation;
    CHECK(NT_SUCCESS(ddi->DxgkDdiDescribeAllocation(e,&describe)) &&
          describe.Width==720 && describe.Height==1280 && describe.Rotation==D3DDDI_ROTATION_IDENTITY);
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)));
    primary.Rotation=D3DDDI_ROTATION_IDENTITY;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    info[0].PrivateDriverDataSize=sizeof(primary);
    for(UINT rotation=1;rotation<=4;++rotation) {
        const BOOLEAN quarter=rotation==2 || rotation==4;
        primary.Rotation=rotation;
        primary.Width=quarter?1280:720;primary.Height=quarter?720:1280;
        primary.Pitch=primary.Width*4;
        CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
        describe=(DXGKARG_DESCRIBEALLOCATION){.hAllocation=info[0].hAllocation};
        CHECK(NT_SUCCESS(ddi->DxgkDdiDescribeAllocation(e,&describe)) &&
              describe.Width==primary.Width && describe.Height==primary.Height &&
              (UINT)describe.Rotation==rotation && info[0].Size==T214_GPU_POST_FB_SIZE);
        describe.Flags.CheckDisplayMode=1;
        CHECK(NT_SUCCESS(ddi->DxgkDdiDescribeAllocation(e,&describe)) &&
              describe.Width==720 && describe.Height==1280 &&
              (UINT)describe.Rotation==rotation && describe.Flags.CheckDisplayMode);
        CHECK(TgGpuGetScanoutSurface(other,info[0].hAllocation,&scanout)==STATUS_INVALID_PARAMETER);
        CHECK(TgGpuGetScanoutSurface(e,info[0].hAllocation,&scanout)==STATUS_SUCCESS &&
              scanout.Rotation==rotation && scanout.Width==primary.Width &&
              scanout.Height==primary.Height && scanout.Pitch==primary.Pitch);
        CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)) && !e->AllocationBytes);
        primary.Pitch+=4;
        CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER && !e->AllocationBytes);
        primary.Pitch-=4;
    }
    primary.Rotation=0;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    primary.Rotation=D3DDDI_ROTATION_90;primary.Width=720;primary.Height=1280;primary.Pitch=2880;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    /* A rotated DISPLAY MODE must not reinterpret the physical primary.
     * Changing the producer descriptor after creation cannot alter an old
     * allocation's mode, geometry, or scanout binding. */
    primary.Rotation=D3DDDI_ROTATION_IDENTITY;
    for(UINT rotation=D3DDDI_ROTATION_IDENTITY;rotation<=D3DDDI_ROTATION_270;++rotation) {
        primary.ModeRotation=rotation;
        CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
        primary.ModeRotation=rotation==D3DDDI_ROTATION_270?1:rotation+1;
        describe=(DXGKARG_DESCRIBEALLOCATION){.hAllocation=info[0].hAllocation,
            .Flags.CheckDisplayMode=1,.Rotation=(D3DDDI_ROTATION)UINT32_MAX};
        CHECK(NT_SUCCESS(ddi->DxgkDdiDescribeAllocation(e,&describe)) &&
              (UINT)describe.Rotation==rotation && describe.Width==720 && describe.Height==1280);
        CHECK(TgGpuGetScanoutSurface(e,info[0].hAllocation,&scanout)==STATUS_SUCCESS &&
              scanout.Rotation==D3DDDI_ROTATION_IDENTITY && scanout.ModeRotation==rotation &&
              scanout.Width==720 && scanout.Height==1280 && scanout.Pitch==2880);
        CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)) && !e->AllocationBytes);
    }
    primary.ModeRotation=D3DDDI_ROTATION_270+1;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
    primary.ModeRotation=0;
    static TG_GPU_ADAPTER surface_adapter;
    surface_adapter.Panel.Dc.owned=true;
    D3DKMDT_SHADOWSURFACEDATA shadow={.Width=T214_DC_PANEL_WIDTH,
        .Height=T214_DC_PANEL_HEIGHT,.Format=D3DDDIFMT_A8R8G8B8};
    DXGKARG_GETSTANDARDALLOCATIONDRIVERDATA standard={
        .StandardAllocationType=D3DKMDT_STANDARDALLOCATION_SHADOWSURFACE,
        .pCreateShadowSurfaceData=&shadow};
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&surface_adapter,&standard)==STATUS_SUCCESS);
    CHECK(standard.AllocationPrivateDriverDataSize==sizeof(primary) && shadow.Pitch==T214_DC_PANEL_WIDTH*4);
    standard.pAllocationPrivateDriverData=&primary;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&surface_adapter,&standard)==STATUS_SUCCESS);
    CHECK(primary.Buffer.flags==TG_GPU_ALLOCATION_CPU_VISIBLE &&
          primary.Buffer.bytes==T214_GPU_POST_FB_SIZE && !primary.ModeRotation);
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    CHECK(info[0].FlagsWddm2.CpuVisible && !info[0].FlagsWddm2.AccessedPhysically &&
          e->AllocationBytes==T214_GPU_POST_FB_SIZE);
    CHECK(TgGpuGetScanoutSurface(e,info[0].hAllocation,&scanout)==STATUS_NOT_SUPPORTED);
    DXGKARG_BUILDPAGINGBUFFER discard={.Operation=DXGK_OPERATION_DISCARD_CONTENT};
    discard.DiscardContent.hAllocation=info[0].hAllocation;
    CHECK(TgGpuDdiBuildPagingBuffer(e,&discard)==STATUS_SUCCESS);
    CHECK(TgGpuDdiBuildPagingBuffer(other,&discard)==STATUS_INVALID_PARAMETER);
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)) && !e->AllocationBytes);
    shadow.Width=1280;shadow.Height=720;
    CHECK(TgGpuDdiGetStandardAllocationDriverData(&surface_adapter,&standard)==STATUS_SUCCESS);
    CHECK(shadow.Pitch==5120 && primary.Width==1280 && primary.Height==720 &&
          primary.Pitch==5120 && primary.Rotation==D3DDDI_ROTATION_IDENTITY);
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateAllocation(e,&create)));
    CHECK(!info[0].FlagsWddm2.AccessedPhysically && e->AllocationBytes==T214_GPU_POST_FB_SIZE);
    CHECK(TgGpuGetScanoutSurface(e,info[0].hAllocation,&scanout)==STATUS_NOT_SUPPORTED);
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyAllocation(e,&destroy)) && !e->AllocationBytes);
    D3DKMDT_SHAREDPRIMARYSURFACEDATA shared={.Width=720,.Height=1280,
        .Format=D3DDDIFMT_A8R8G8B8,.RefreshRate={60,1}};
    standard.StandardAllocationType=D3DKMDT_STANDARDALLOCATION_SHAREDPRIMARYSURFACE;
    standard.pCreateSharedPrimarySurfaceData=&shared;
    for(UINT rotation=1;rotation<=4;++rotation) {
        surface_adapter.Panel.PathRotation=rotation;
        CHECK(TgGpuDdiGetStandardAllocationDriverData(&surface_adapter,&standard)==STATUS_SUCCESS);
        CHECK(primary.ModeRotation==rotation && primary.Rotation==D3DDDI_ROTATION_IDENTITY &&
              primary.Width==720 && primary.Height==1280 && primary.Pitch==2880);
    }
    /* Complete dock resources admit the two RGB8 external extents without
     * changing the private ABI or the 16 MiB VidMm scanout reservation. */
    for(UINT external=0;external<2;++external) {
        shared.Width=external?1920:1280;shared.Height=external?1080:720;
        CHECK(TgGpuDdiGetStandardAllocationDriverData(&surface_adapter,&standard)==STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE);
        surface_adapter.Engine.DockScanout=TRUE;
        CHECK(TgGpuDdiGetStandardAllocationDriverData(&surface_adapter,&standard)==STATUS_SUCCESS);
        CHECK(primary.Width==shared.Width&&primary.Height==shared.Height&&primary.Pitch==shared.Width*4&&
            primary.Buffer.bytes==(UINT64)shared.Width*shared.Height*4&&primary.ModeRotation==D3DDDI_ROTATION_IDENTITY);
        CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
        e->DockScanout=TRUE;
        CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_SUCCESS&&info[0].Size==primary.Buffer.bytes&&!e->AllocationBytes);
        CHECK(TgGpuGetScanoutSurface(e,info[0].hAllocation,&scanout)==STATUS_SUCCESS&&scanout.Pitch==primary.Pitch);
        CHECK(ddi->DxgkDdiDestroyAllocation(e,&destroy)==STATUS_SUCCESS);
        primary.ModeRotation=D3DDDI_ROTATION_90;
        CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
        primary.ModeRotation=D3DDDI_ROTATION_IDENTITY;primary.Buffer.bytes+=4;
        CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_INVALID_PARAMETER);
        e->DockScanout=surface_adapter.Engine.DockScanout=FALSE;
    }
    info[0].pPrivateDriverData=&desc[0];
    info[0].PrivateDriverDataSize=sizeof(desc[0]);
    desc[0].flags=0;desc[0].bytes=TG_GPU_MEMORY_BUDGET_BYTES-TG_GPU_SCANOUT_SEGMENT_BYTES+1;
    CHECK(ddi->DxgkDdiCreateAllocation(e,&create)==STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    RtlZeroMemory(&e->Tables->Scanout,sizeof(e->Tables->Scanout));
    TestStandardStagingSurface(&surface_adapter, e, ddi);
    TestLinearAllocations(e,ddi);
    TestResourceMetadata(e,ddi,device,second.hDevice);
    CHECK(handle_acquires==handle_releases);
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyDevice(second.hDevice)));
    CHECK(PoolsInUse()==before-1);
}

/* Register-state substitute for the hot channel path, not a GPU emulator.
 * It never invents GPU completion. Cache flush copies only an explicit model
 * GPU store into the CPU alias. It checks submission/teardown order
 * and can withhold preemption or reset acknowledgement to exercise lifetime.
 */
static struct {
    UINT32 mc,pb,map,sched,inst,ctrl,preempt,pbdma,runlist,runbase,root,expected_root;
    UINT32 clamp,reset,clocks,out5,mc_flush;
    UINT tlbs,flushes,reads,writes;
    UINT32 fifo_fault,pbdma_intr;
    UINT32 userd_put;
    UINT32 gpu_fence,*cpu_fence;
    UINT doorbells,reads_after_fault,writes_after_fault;
    UCHAR enable,voltage;
    BOOLEAN fail_preempt,fail_reset,fail_tlb,delay_reference,hold_cpu_reference;
    TG_GPU_CONTEXT_ENGINE *fault_after_doorbell_engine;
    TG_GPU_CONTEXT_ENGINE *fault_after_tlb_engine;
    TG_GPU_CONTEXT_ENGINE *fault_on_fb_flush_read_engine;
    TG_GPU_CONTEXT_ENGINE *fault_on_pfifo_poll_engine;
    TG_GPU_CONTEXT_ENGINE *fault_before_engine_w1c_engine;
} hw={.mc=0x100,.pb=1,.map=1,.sched=1,.enable=0x41,.voltage=110,.expected_root=0x900000};
static void trigger_test_fault_isr(TG_GPU_CONTEXT_ENGINE *fe)
{
    volatile PULONG gr=fe->FaultIsr.GpuRegs;
    if(gr)gr[0x100/4]=TG_GPU_MC_STALL_PFIFO;
    KIRQL old=level;level=3;in_sync=TRUE;
    CHECK(TgGpuServiceFaultIsr(&fe->FaultIsr,&fe->Dxgk));
    in_sync=FALSE;level=old;
}
static TG_GPU_CONTEXT_ENGINE *active_fault_watch_engine(void)
{
    if(hw.fault_after_doorbell_engine)return hw.fault_after_doorbell_engine;
    if(hw.fault_after_tlb_engine)return hw.fault_after_tlb_engine;
    if(hw.fault_on_fb_flush_read_engine)return hw.fault_on_fb_flush_read_engine;
    if(hw.fault_on_pfifo_poll_engine)return hw.fault_on_pfifo_poll_engine;
    if(hw.fault_before_engine_w1c_engine)return hw.fault_before_engine_w1c_engine;
    return NULL;
}
static UINT32 Read(void *context,UINT32 address)
{
    /* V5-01 invariant: ZERO device MMIO reads may ever run inside DIRQL sync! */
    CHECK(context==&hw && level==PASSIVE_LEVEL && !in_sync);++hw.reads;
    TG_GPU_CONTEXT_ENGINE *watch=active_fault_watch_engine();
    if(watch && TgGpuIsFaultLatched(&watch->FaultIsr))
        ++hw.reads_after_fault;
    switch(address) {
    case 0x57000200:return hw.mc;
    case 0x57000204:return hw.pb;
    case 0x57002390:return hw.map;
    case 0x57001704:return 0x80090000;
    case 0x57002254:return 0x10000013;
    case 0x5801308c:return hw.userd_put;
    case 0x58013048:return hw.gpu_fence;
    case 0x57002630:return hw.sched;
    case 0x57800000:return hw.inst;
    case 0x57800004:return hw.ctrl;
    case 0x57002270:return hw.runbase;
    case 0x57002274:return hw.runlist;
    case 0x57002284:return 0;
    case 0x57002634:return hw.preempt;
    case 0x57003080:return hw.pbdma;
    case 0x57100c80:return hw.fail_tlb ? 0x10000 : 0x18000;
    case 0x57070000:
        if(hw.fault_on_fb_flush_read_engine && !TgGpuIsFaultLatched(&hw.fault_on_fb_flush_read_engine->FaultIsr))
            trigger_test_fault_isr(hw.fault_on_fb_flush_read_engine);
        return 0;
    case 0x57070010:case 0x57070004:return 0;
    case 0x57002100:
        if(hw.fault_on_pfifo_poll_engine && !TgGpuIsFaultLatched(&hw.fault_on_pfifo_poll_engine->FaultIsr))
            trigger_test_fault_isr(hw.fault_on_pfifo_poll_engine);
        return hw.fifo_fault;
    case 0x57040108:return hw.pbdma_intr;
    case 0x57040148:
        if(hw.fault_before_engine_w1c_engine && !TgGpuIsFaultLatched(&hw.fault_before_engine_w1c_engine->FaultIsr))
            trigger_test_fault_isr(hw.fault_before_engine_w1c_engine);
        return 0;
    case 0x5700259c:
    case 0x57002640:case 0x57002648:
    case 0x57001100:case 0x57120058:case 0x5712005c:return 0;
    case 0x7000e6d4:return hw.clamp;
    case 0x6000628c:return hw.reset;
    case 0x60006280:return hw.clocks;
    case 0x6000667c:return hw.out5;
    case 0x70019970:return hw.mc_flush;
    case 0x70019974:return hw.mc_flush&4;
    default:CHECK(FALSE);return UINT32_MAX;
    }
}
static void Write(void *context,UINT32 address,UINT32 value)
{
    /* V5-01 invariant: ZERO device MMIO writes may ever run inside DIRQL sync! */
    CHECK(context==&hw && level==PASSIVE_LEVEL && !in_sync);++hw.writes;
    TG_GPU_CONTEXT_ENGINE *watch=active_fault_watch_engine();
    if(watch && TgGpuIsFaultLatched(&watch->FaultIsr))
        ++hw.writes_after_fault;
    switch(address) {
    case 0x57040108:CHECK(value==0x01000000u);hw.pbdma_intr&=~value;break;
    case 0x57002100:CHECK(value==0x20000000u);hw.fifo_fault&=~value;break;
    case 0x5801308c:
        CHECK(hw.inst && hw.ctrl && hw.runlist==2 && !hw.sched && value>=2 && value<=4);
        hw.userd_put=value;++hw.doorbells;
        if(hw.fault_after_doorbell_engine) {
            TG_GPU_CONTEXT_ENGINE *fe=hw.fault_after_doorbell_engine;
            volatile PULONG gr=fe->FaultIsr.GpuRegs;
            if(gr)gr[0x100/4]=TG_GPU_MC_STALL_PFIFO;
            KIRQL old=level;level=3;in_sync=TRUE;
            CHECK(TgGpuServiceFaultIsr(&fe->FaultIsr,&fe->Dxgk));
            in_sync=FALSE;level=old;
        }
        break;
    case 0x57000200:hw.mc=value;break;
    case 0x57000204:hw.pb=value;break;
    case 0x57002630:hw.sched=value;break;
    case 0x57800000:
        CHECK(hw.sched&1);
        if(value) {CHECK(hw.tlbs && hw.root==hw.expected_root);hw.gpu_fence=*hw.cpu_fence;}
        else CHECK(!hw.runlist && !hw.pbdma && !hw.preempt);
        hw.inst=value;break;
    case 0x57800004:
        if(value&0x400) { CHECK(hw.inst&0x80000000);hw.ctrl=1; }
        if(value&0x800) hw.ctrl=0;
        break;
    case 0x57002270:hw.runbase=value;break;
    case 0x57002274:
        CHECK(hw.sched&1);
        if(value) {
            CHECK(value==2 && hw.ctrl && hw.inst && hw.runbase==0x00091003);
            hw.pbdma=0x3000; /* valid TSG zero */
        } else CHECK(!hw.ctrl && !hw.preempt);
        hw.runlist=value;break;
    case 0x57002634:
        CHECK(value==0x01000000 && !hw.ctrl && (hw.sched&1));
        hw.preempt=hw.fail_preempt ? 0x100000 : 0;
        if(!hw.preempt) hw.pbdma=0;
        break;
    case 0x57100cb8:hw.root=value;break;
    case 0x57100cbc:
        CHECK(value==0x80000001);++hw.tlbs;
        if(hw.fault_after_tlb_engine) {
            TG_GPU_CONTEXT_ENGINE *fe=hw.fault_after_tlb_engine;
            volatile PULONG gr=fe->FaultIsr.GpuRegs;
            if(gr)gr[0x100/4]=TG_GPU_MC_STALL_PFIFO;
            KIRQL old=level;level=3;in_sync=TRUE;
            CHECK(TgGpuServiceFaultIsr(&fe->FaultIsr,&fe->Dxgk));
            in_sync=FALSE;level=old;
        }
        break;
    case 0x57070000:CHECK(value==1);++hw.flushes;break;
    case 0x57070010:
        CHECK(value==1 && hw.cpu_fence);
        if(!hw.hold_cpu_reference && (!hw.delay_reference || !hw.inst))*hw.cpu_fence=hw.gpu_fence;
        break;
    case 0x57070004:CHECK(value==1);break;
    case 0x7000e6d4:hw.clamp=value;break;
    case 0x60006290:if(!hw.fail_reset) hw.reset|=value;break;
    case 0x60006288:hw.clocks&=~value;break;
    case 0x60006284:hw.clocks|=value;break;
    case 0x6000667c:hw.out5=value;break;
    case 0x70019970:hw.mc_flush=value;break;
    default:CHECK(FALSE);
    }
}
static void Delay(void *context,UINT32 us)
{ CHECK(context==&hw && level==PASSIVE_LEVEL && us); }
static bool ReadPmic(void *context,UINT8 address,UINT8 reg,UINT8 *value)
{
    CHECK(context==&hw && level==PASSIVE_LEVEL && address==0x33 && (reg==6 || reg==0x23));
    *value=reg==6 ? hw.enable : hw.voltage;return true;
}
static bool WritePmic(void *context,UINT8 address,UINT8 reg,UINT8 value)
{
    CHECK(context==&hw && level==PASSIVE_LEVEL && address==0x33 && (reg==6 || reg==0x23));
    if(reg==6) hw.enable=value;else hw.voltage=value;return true;
}

#include "resource_fixture.h"

static __declspec(noinline) void TestT210Resource(const DXGKRNL_INTERFACE *callbacks)
{
    DXGKRNL_INTERFACE d=*callbacks;
    d.DeviceHandle=(HANDLE)1;d.DxgkCbGetDeviceInformation=ResourceInfo;
    d.DxgkCbMapMemory=ResourceMap;d.DxgkCbUnmapMemory=ResourceUnmap;
    for (UINT fault=0;fault<4;++fault) {
        TG_GPU_RESOURCES r={0};
        CM_PARTIAL_RESOURCE_LIST *list=ResourceList(TRUE);
        CM_PARTIAL_RESOURCE_DESCRIPTOR *spare=&list->PartialDescriptors[list->Count++];
        spare->Type=CmResourceTypeMemory;spare->ShareDisposition=CmResourceShareDeviceExclusive;
        spare->Flags=fault==1?CM_RESOURCE_MEMORY_READ_WRITE:CM_RESOURCE_MEMORY_READ_ONLY;
        spare->u.Memory.Start.QuadPart=T210_GPU_SPEEDO_REV_BASE;
        spare->u.Memory.Length=T210_GPU_SPEEDO_REV_SIZE;
        if (fault==2) resource_fail_map=T214_GPU_RESOURCE_COUNT+1;
        NTSTATUS status=TgGpuAcquireResources(&d,&r);
        if (fault==1 || fault==2) {
            CHECK(status==(fault==1?STATUS_DEVICE_CONFIGURATION_ERROR:STATUS_INSUFFICIENT_RESOURCES));
            CHECK(!resource_live && !r.SpeedoRevisionMapping);continue;
        }
        CHECK(status==STATUS_SUCCESS && r.SpeedoRevisionMapping);
        if (fault==3) {
            resource_fail_unmap=T214_GPU_RESOURCE_COUNT+1;
            CHECK(TgGpuReleaseResources(&d,&r)==STATUS_UNSUCCESSFUL && r.SpeedoRevisionMapping);
            CHECK(TgGpuAcquireResources(&d,&r)==STATUS_INVALID_DEVICE_STATE);
            resource_fail_unmap=0;
        }
        CHECK(TgGpuReleaseResources(&d,&r)==STATUS_SUCCESS && !r.SpeedoRevisionMapping && !resource_live);
    }
}

static NTSTATUS NTAPI ReserveScanout(HANDLE device, DXGKARGCB_ALLOCATECONTIGUOUSMEMORY *args)
{
    CHECK(device==(HANDLE)1 && level==PASSIVE_LEVEL && !scanout_fixture.address);
    const SIZE_T expected=args->NumberOfBytes;
    CHECK(expected==TG_GPU_DIRECT_FLIP_SEGMENT_BYTES ||
          (expected==TG_GPU_SCANOUT_SEGMENT_BYTES && scanout_fixture.requests==4));
    ++scanout_fixture.requests;
    CHECK(args->NumberOfBytes==expected && args->CacheType==DXGK_MEMORY_CACHING_TYPE_NON_CACHED);
    CHECK(args->LowestAcceptableAddress.QuadPart==0x80000000 &&
          args->HighestAcceptableAddress.QuadPart==0xffffffff);
    if(expected==TG_GPU_DIRECT_FLIP_SEGMENT_BYTES && !NT_SUCCESS(scanout_fixture.large_status))
        return scanout_fixture.large_status;
    scanout_fixture.address=VirtualAlloc(NULL,expected,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE);
    CHECK(scanout_fixture.address);
    args->hMemoryHandle=(HANDLE)8;
    args->pMemory=scanout_fixture.address;
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI ReleaseScanout(HANDLE device, const DXGKARGCB_FREECONTIGUOUSMEMORY *args)
{
    CHECK(device==(HANDLE)1 && args->hMemoryHandle==(HANDLE)8 &&
          scanout_fixture.address && VirtualFree(scanout_fixture.address,0,MEM_RELEASE));
    scanout_fixture.address=NULL;
    return STATUS_SUCCESS;
}

static __declspec(noinline) void TestScanoutReservation(TG_GPU_CONTEXT_ENGINE *engine)
{
    DXGKRNL_INTERFACE dxgk=engine->Dxgk;
    dxgk.DxgkCbAllocateContiguousMemory=ReserveScanout;
    dxgk.DxgkCbFreeContiguousMemory=ReleaseScanout;
    TG_GPU_TABLE_SEGMENT *tables=engine->Tables;
    const NTSTATUS large_statuses[]={STATUS_SUCCESS,STATUS_INSUFFICIENT_RESOURCES,
        STATUS_NO_MEMORY,STATUS_INVALID_PARAMETER};

    for(UINT i=0;i<ARRAYSIZE(large_statuses);++i) {
        scanout_fixture.large_status=large_statuses[i];
        scanout_fixture.requests=0;
        NTSTATUS status=TgGpuCreateScanoutSegment(&dxgk,tables);
        if(large_statuses[i]==STATUS_INVALID_PARAMETER) {
            CHECK(status==STATUS_INVALID_PARAMETER && scanout_fixture.requests==1 &&
                  !tables->Scanout.Handle && !TgGpuScanoutSupportsDirectFlip(tables));
            continue;
        }
        CHECK(status==STATUS_SUCCESS);
        const BOOLEAN direct=NT_SUCCESS(large_statuses[i]);
        const SIZE_T bytes=direct ? TG_GPU_DIRECT_FLIP_SEGMENT_BYTES : TG_GPU_SCANOUT_SEGMENT_BYTES;
        CHECK(scanout_fixture.requests==(direct ? 1u : 5u) && tables->Scanout.Bytes==bytes);
        CHECK(TgGpuScanoutSupportsDirectFlip(tables)==direct);
        DXGK_SEGMENTDESCRIPTOR4 desc;
        CHECK(TgGpuDescribeScanoutSegment(tables,&desc)==STATUS_SUCCESS);
        CHECK(desc.Size==bytes && desc.CommitLimit==bytes && desc.Flags.DirectFlip==direct);
        CHECK(TgGpuCreateScanoutSegment(&dxgk,tables)==STATUS_INVALID_DEVICE_STATE);
        CHECK(scanout_fixture.requests==(direct ? 1u : 5u));
        CHECK(TgGpuFreePrivateMemory(&dxgk,&tables->Scanout)==STATUS_SUCCESS);
        CHECK(!scanout_fixture.address && !TgGpuScanoutSupportsDirectFlip(tables));
    }
}

static UINT clock_reads, fault_on_clock_read;
static UINT32 clock_words[12];
static UINT32 clock_read(void *context,UINT32 address)
{
    TG_GPU_WORK_QUEUE *q=context;
    CHECK(level<=DISPATCH_LEVEL && q->ClockSampling==1 &&
          q->ClockReaders.Count==2 && !q->Engine->Creating && clock_reads<RTL_NUMBER_OF(clock_words));
    CHECK(address==(clock_reads%3==1 ? 0x57009400u : 0x57009410u));
    UINT32 word=clock_words[clock_reads++];
    if (fault_on_clock_read==clock_reads) InterlockedExchange(&q->Engine->FaultIsr.Faulted,1);
    return word;
}
static NTSTATUS ClockSample(DRIVER_INITIALIZATION_DATA *d,TG_GPU_CONTEXT_ENGINE *e,
    LONGLONG cpu,UINT64 gpu,DXGKARG_CALIBRATEGPUCLOCK *out)
{
    clock_reads=clock_qpcs=0;clock_base=cpu-5;
    clock_words[0]=clock_words[2]=(UINT32)(gpu>>32);
    clock_words[1]=(UINT32)gpu;
    return d->DxgkDdiCalibrateGpuClock(e,0,0,out);
}
static DXGKDDI_CALIBRATEGPUCLOCK *calibrate_during_stop;
static void DrainClockReader(PEX_RUNDOWN_REF readers)
{
    TG_GPU_WORK_QUEUE *q=CONTAINING_RECORD(readers,TG_GPU_WORK_QUEUE,ClockReaders);
    const UINT reads=clock_reads;
    DXGKARG_CALIBRATEGPUCLOCK untouched={.GpuFrequency=17};
    CHECK(q->Engine && !q->Engine->Creating && readers->Count==3 && q->DispatchGate.Header.SignalState==0);
    CHECK(calibrate_during_stop(q->Engine,0,0,&untouched)==STATUS_DEVICE_NOT_READY &&
          untouched.GpuFrequency==17 && clock_reads==reads);
    ExReleaseRundownProtection(readers); /* the earlier clock sample has finished its last read */
    rundown_wait_hook=NULL;
}
static void TestGpuClock(DRIVER_INITIALIZATION_DATA *d)
{
    static TG_GPU_CONTEXT_ENGINE clock_engine;
    static TG_GPU_WORK_QUEUE queue;
    static TG_GPU_HARDWARE hardware;
    TG_GPU_CONTEXT_ENGINE *e=&clock_engine;
    memset(e,0,sizeof(*e));memset(&queue,0,sizeof(queue));memset(&hardware,0,sizeof(hardware));
    clock_reads=clock_qpcs=0;sampling_clock=TRUE;
    KeInitializeSpinLock(&e->Lock);KeInitializeMutex(&queue.DispatchGate,0);
    ExInitializeRundownProtection(&queue.ClockReaders);
    e->HardwareOwner=&hardware;e->QueueOwner=&queue;queue.Engine=e;
    hardware.Io.read32=clock_read;hardware.Io.context=&queue;hardware.Ready=TRUE;
    DXGKARG_CALIBRATEGPUCLOCK clock={.GpuFrequency=17};
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);
    hardware.Power.ready=true;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);
    hardware.Power.owned=true;hardware.Power.ready=false;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);
    hardware.Power.ready=true;e->Resetting=TRUE;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);e->Resetting=FALSE;
    e->RecoveryPending=TRUE;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);e->RecoveryPending=FALSE;
    e->FaultIsr.Faulted=1;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);e->FaultIsr.Faulted=0;
    e->FaultIsr.GpuUnreachable=1;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);e->FaultIsr.GpuUnreachable=0;
    e->Stopping=TRUE;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);
    e->Stopping=FALSE;level=HIGH_LEVEL;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_INVALID_DEVICE_STATE);level=PASSIVE_LEVEL;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,1,0,&clock)==STATUS_INVALID_PARAMETER);
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,1,&clock)==STATUS_INVALID_PARAMETER);
    queue.ClockSampling=1;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_BUSY && !e->Creating);
    queue.ClockSampling=0;queue.Stop.Header.SignalState=1;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY);
    CHECK(!clock_reads && !clock_qpcs && clock.GpuFrequency==17);
    queue.Stop.Header.SignalState=0;
    const UINT64 base=0x1fffffffffffffe0ull;
    CHECK(ClockSample(d,e,100,base,&clock)==STATUS_NOT_SUPPORTED && clock_reads==3 &&
          hardware.Ptimer.sampled && !hardware.Ptimer.verified && clock.GpuFrequency==17);
    CHECK(ClockSample(d,e,10099,6143328,&clock)==STATUS_NOT_SUPPORTED && !hardware.Ptimer.verified);
    /* A timer DPC may interrupt the thread that owns the dispatch mutex. */
    level=DISPATCH_LEVEL;queue.DispatchGate.Header.SignalState=0;
    CHECK(ClockSample(d,e,10100,6143968,&clock)==STATUS_SUCCESS && clock_reads==3 &&
          hardware.Ptimer.verified && clock.CpuClockCounter==10100 && clock.GpuClockCounter==6143968 &&
          clock.GpuFrequency==614400000 && !clock.Flags.Value);
    level=PASSIVE_LEVEL;queue.DispatchGate.Header.SignalState=1;
    e->FaultIsr.Epoch=e->FaultIsr.ActiveEpoch=2;
    CHECK(ClockSample(d,e,20100,12287968,&clock)==STATUS_NOT_SUPPORTED && !hardware.Ptimer.verified);
    CHECK(ClockSample(d,e,30100,12300000,&clock)==STATUS_NOT_SUPPORTED && !hardware.Ptimer.verified);
    CHECK(ClockSample(d,e,40100,18444000,&clock)==STATUS_SUCCESS && hardware.Ptimer.verified);
    /* High-low-high rollover needs another bracket. Ignore unimplemented upper bits. */
    e->FaultIsr.Epoch=e->FaultIsr.ActiveEpoch=3;
    CHECK(ClockSample(d,e,50025,0x400000020ull-6144000,&clock)==STATUS_NOT_SUPPORTED);
    clock_reads=clock_qpcs=0;clock_base=60000;
    clock_words[0]=3;clock_words[1]=0xffffffe0u;clock_words[2]=4;
    clock_words[3]=0x20000004;clock_words[4]=0x20;clock_words[5]=4;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_SUCCESS && clock_reads==6 &&
          clock.GpuClockCounter==0x400000020ull && clock.CpuClockCounter==60025);
    const UINT64 last_good=clock.GpuClockCounter;
    CHECK(ClockSample(d,e,60100,0,&clock)==STATUS_DEVICE_DATA_ERROR && !hardware.Ptimer.sampled);
    clock_reads=0;clock_words[0]=MAXULONG;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_DATA_ERROR && clock_reads==1);
    clock_reads=0;clock_words[0]=clock_words[2]=4;clock_words[1]=MAXULONG;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_DATA_ERROR && clock_reads==2);
    clock_reads=0;for (UINT i=0;i<RTL_NUMBER_OF(clock_words);++i) clock_words[i]=i;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_DATA_ERROR && clock_reads==12 &&
          clock.GpuClockCounter==last_good && queue.DispatchGate.Header.SignalState==1);
    for (fault_on_clock_read=1;fault_on_clock_read<=3;++fault_on_clock_read) {
        clock_reads=0;clock_words[0]=clock_words[2]=4;
        CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY &&
              clock_reads==fault_on_clock_read && clock.GpuClockCounter==last_good);
        e->FaultIsr.Faulted=0;
    }
    fault_on_clock_read=0;clock_reads=0;
    fault_on_clock_qpc=&e->FaultIsr.GpuUnreachable;
    CHECK(d->DxgkDdiCalibrateGpuClock(e,0,0,&clock)==STATUS_DEVICE_NOT_READY &&
          clock_reads==1 && !fault_on_clock_qpc && clock.GpuClockCounter==last_good);
    e->FaultIsr.GpuUnreachable=0;sampling_clock=FALSE;
    /* Exercise the production release path with an admission paused before its gate poll. */
    e->QueueOwner=NULL;e->Commands.Handle=(HANDLE)1;
    CHECK(TgGpuInitializeWorkQueue(&queue,e)==STATUS_SUCCESS);
    e->Creating=1;
    CHECK(TgGpuStopWorkQueue(&queue)==STATUS_DEVICE_BUSY && !queue.ClockReaders.Count);
    e->Creating=0;
    CHECK(ExAcquireRundownProtection(&queue.ClockReaders));
    LARGE_INTEGER poll={0};CHECK(KeWaitForSingleObject(&queue.DispatchGate,Executive,KernelMode,FALSE,&poll)==STATUS_SUCCESS);
    calibrate_during_stop=d->DxgkDdiCalibrateGpuClock;rundown_wait_hook=DrainClockReader;
    CHECK(TgGpuResetWorkQueue(&queue,&hardware.Io,&hardware.Power,&hardware.Clock)==STATUS_SUCCESS &&
          !rundown_wait_hook && !queue.ClockReaders.Count);
    CHECK(ExAcquireRundownProtection(&queue.ClockReaders));rundown_wait_hook=DrainClockReader;
    CHECK(TgGpuStopWorkQueue(&queue)==STATUS_SUCCESS && !rundown_wait_hook &&
          !queue.Engine && !e->QueueOwner && !e->Creating && queue.ClockReaders.Count==1);
    (VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
}

static __declspec(noinline) void TestAdapterQueries(TG_GPU_CONTEXT_ENGINE *e,DRIVER_INITIALIZATION_DATA *d)
{
    e->GpuChipset=0x12e; /* This fixture models a running B01 engine. */
    DXGKARG_QUERYADAPTERINFO a={0};
    DXGK_QUERYSEGMENTIN4 input={0};
    DXGK_QUERYSEGMENTOUT4 segment,before;
    struct { DXGK_SEGMENTDESCRIPTOR4 desc;UCHAR extension[32]; } output[3];
    DXGK_GPUMMUCAPS mmu;
    DXGK_QUERYPAGETABLELEVELDESCIN level={0};
    DXGK_PAGE_TABLE_LEVEL_DESC desc;
    DXGK_PHYSICALADAPTERCAPS physical;
    UINT i;UINT64 address;
    CHECK(d->DxgkDdiQueryAdapterInfo==TgGpuDdiQueryAdapterInfo);
    TestGpuClock(d);
    DXGKARG_HISTORYBUFFERPRECISION precision={0}; UINT physical_index=0;
    DXGKARG_QUERYADAPTERINFO history={.Type=DXGKQAITYPE_HISTORYBUFFERPRECISION,.pOutputData=&precision,
        .OutputDataSize=sizeof(precision),.pInputData=&physical_index,.InputDataSize=sizeof(physical_index)};
    BOOLEAN paging_only=e->PagingOnly;e->PagingOnly=FALSE;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&history)==STATUS_SUCCESS && precision.PrecisionBits==61);
    e->PagingOnly=TRUE;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&history)==STATUS_SUCCESS && !precision.PrecisionBits);
    physical_index=1; CHECK(d->DxgkDdiQueryAdapterInfo(e,&history)==STATUS_INVALID_PARAMETER);
    history.OutputDataSize--;CHECK(d->DxgkDdiQueryAdapterInfo(e,&history)==STATUS_BUFFER_TOO_SMALL);
    e->PagingOnly=paging_only;
    a.Type=DXGKQAITYPE_QUERYSEGMENT4;a.pInputData=&input;a.InputDataSize=sizeof(input);
    a.pOutputData=&segment;a.OutputDataSize=sizeof(segment);
    memset(&segment,0xa5,sizeof(segment));segment.NbSegment=0;
    before=segment;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)) && segment.NbSegment==2);
    /* Count query must not consume its poison descriptor pointer/stride or
     * write any other member (including padding).
     */
    for(i=sizeof(UINT);i<sizeof(segment);++i)
        CHECK(((UCHAR *)&segment)[i]==((UCHAR *)&before)[i]);
    memset(&output,0xa5,sizeof(output));segment.pSegmentDescriptor=(BYTE *)&output;
    segment.SegmentDescriptorStride=sizeof(output[0]);
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(segment.NbSegment==2 && segment.SegmentDescriptorStride==sizeof(output[0]));
    CHECK(segment.PagingBufferSegmentId==TG_GPU_PAGING_APERTURE_SEGMENT &&
          segment.PagingBufferSize==TG_GPU_DMA_BUFFER_BYTES);
    CHECK(segment.PagingBufferPrivateDataSize==TG_GPU_PAGING_PRIVATE_BYTES);
    CHECK(output[0].desc.BaseAddress.QuadPart==e->Tables->Memory.SystemPhysicalAddress.QuadPart);
    CHECK(output[0].desc.Size==e->Tables->Memory.Bytes && output[0].desc.Flags.CpuVisible);
    CHECK(output[0].desc.CpuTranslatedAddress.QuadPart==output[0].desc.BaseAddress.QuadPart);
    CHECK(output[0].desc.Flags.PopulatedFromSystemMemory && !output[0].desc.Flags.Aperture &&
          !output[0].desc.Flags.CacheCoherent && !output[0].desc.Flags.PreservedDuringStandby &&
          !output[0].desc.Flags.PreservedDuringHibernate && !output[0].desc.Flags.DirectFlip);
    CHECK(output[1].desc.Flags.Value==1 && output[1].desc.Size==TG_GPU_PAGING_APERTURE_BYTES &&
          output[1].desc.CommitLimit==output[1].desc.Size);
    for(i=0;i<sizeof(output[0].extension);++i)
        CHECK(output[0].extension[i]==0xa5 && output[1].extension[i]==0xa5);
    CHECK(NT_SUCCESS(TgGpuResolveTableSegment((PVOID)e->Tables,1,0,TG_GPU_TABLE_BYTES,&address)));
    CHECK(address==(UINT64)output[0].desc.BaseAddress.QuadPart);
    segment.SegmentDescriptorStride=sizeof(output[0].desc)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_INVALID_PARAMETER);
    segment.SegmentDescriptorStride=sizeof(output[0]);input.PhysicalAdapterIndex=1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_INVALID_PARAMETER);
    input.PhysicalAdapterIndex=0;a.OutputDataSize=sizeof(segment)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_BUFFER_TOO_SMALL);
    a.OutputDataSize=sizeof(segment);a.pOutputData=NULL;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_INVALID_PARAMETER);

    const TG_GPU_PRIVATE_MEMORY scanout={(HANDLE)8,e->Tables->Memory.CpuAddress,
        {.QuadPart=0x98000000},TG_GPU_SCANOUT_SEGMENT_BYTES};
    e->Tables->Scanout=scanout;
    a.pOutputData=&segment;segment.NbSegment=0;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)) && segment.NbSegment==3);
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(output[2].desc.BaseAddress.QuadPart==0x98000000 &&
          output[2].desc.CpuTranslatedAddress.QuadPart==0x98000000 &&
          output[2].desc.Size==TG_GPU_SCANOUT_SEGMENT_BYTES &&
          output[2].desc.CommitLimit==output[2].desc.Size &&
          output[2].desc.Flags.CpuVisible && !output[2].desc.Flags.DirectFlip &&
          !output[2].desc.Flags.Aperture && !output[1].desc.Flags.DirectFlip);
    for(i=0;i<sizeof(output[2].extension);++i) CHECK(output[2].extension[i]==0xa5);
    CHECK(NT_SUCCESS(TgGpuResolveVidMmPage(e->Tables,TG_GPU_SCANOUT_SEGMENT,PAGE_SIZE,PAGE_SIZE,&address)));
    CHECK(address==0x98001000);
    CHECK(TgGpuResolveScanoutAddress(e->Tables,0x98001000,T214_GPU_POST_FB_SIZE,&address)==STATUS_SUCCESS && address==0x98001000);
    CHECK(TgGpuResolveScanoutAddress(e->Tables,PAGE_SIZE,PAGE_SIZE,&address)==STATUS_INVALID_ADDRESS);
    CHECK(TgGpuResolveScanoutAddress(e->Tables,0x99000000-PAGE_SIZE,T214_GPU_POST_FB_SIZE,&address)==STATUS_INVALID_ADDRESS);
    CHECK(TgGpuResolveScanoutSegment(e->Tables,TG_GPU_SCANOUT_SEGMENT_BYTES-PAGE_SIZE,
          T214_GPU_POST_FB_SIZE,&address)==STATUS_INVALID_ADDRESS && address==0x98001000);
    RtlZeroMemory(&e->Tables->Scanout,sizeof(e->Tables->Scanout));

    a.Type=DXGKQAITYPE_GPUMMUCAPS;a.pOutputData=&mmu;a.OutputDataSize=sizeof(mmu);
    memset(&mmu,0xa5,sizeof(mmu));
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(mmu.Value==0x21 && mmu.VirtualAddressBitCount==40 && mmu.PageTableLevelCount==2);
    CHECK(mmu.PageTableUpdateMode==DXGK_PAGETABLEUPDATE_GPU_PHYSICAL);
    CHECK(!mmu.LeafPageTableSizeFor64KPagesInBytes && !mmu.LegacyBehaviors.SourcePageTableVaInTransfer);
    a.InputDataSize=sizeof(input)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_BUFFER_TOO_SMALL);
    a.InputDataSize=sizeof(input);input.PhysicalAdapterIndex=1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_INVALID_PARAMETER);
    input.PhysicalAdapterIndex=0;
    a.Type=DXGKQAITYPE_PAGETABLELEVELDESC;a.pInputData=&level;a.InputDataSize=sizeof(level);
    a.pOutputData=&desc;a.OutputDataSize=sizeof(desc);
    for(level.LevelIndex=0;level.LevelIndex<mmu.PageTableLevelCount;++level.LevelIndex) {
        CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
        CHECK(desc.PageTableIndexBitCount==14 && desc.PageTableSegmentId==1);
        CHECK(desc.PagingProcessPageTableSegmentId==1 && desc.PageTableSizeInBytes==TG_GPU_TABLE_BYTES);
        CHECK(desc.PageTableAlignmentInBytes==PAGE_SIZE);
    }
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_INVALID_PARAMETER);
    level.LevelIndex=0;level.PhysicalAdapterIndex=1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_INVALID_PARAMETER);
    a.Type=DXGKQAITYPE_PHYSICALADAPTERCAPS;a.pInputData=&input;a.InputDataSize=sizeof(input);
    a.pOutputData=&physical;a.OutputDataSize=sizeof(physical);
    memset(&physical,0xa5,sizeof(physical));
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(physical.NumExecutionNodes==1 && physical.PagingNodeIndex==0);
    CHECK(physical.DxgkPhysicalAdapterHandle==e->Dxgk.DeviceHandle && physical.Flags.Value==2);
    CHECK(!physical.VPRPagingNode);
    a.InputDataSize=sizeof(input)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_BUFFER_TOO_SMALL);
    a.InputDataSize=sizeof(input);a.OutputDataSize=RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS,Flags)-1;
    memset(&physical,0xa5,sizeof(physical));
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_BUFFER_TOO_SMALL);
    for(i=0;i<sizeof(physical);++i) CHECK(((UCHAR *)&physical)[i]==0xa5);
    a.OutputDataSize=sizeof(physical);
    input.PhysicalAdapterIndex=1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_INVALID_PARAMETER);
    input.PhysicalAdapterIndex=0;e->Stopping=TRUE;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_DEVICE_NOT_READY);e->Stopping=FALSE;
    a.Flags.Value=1;CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_NOT_SUPPORTED);a.Flags.Value=0;
    a.Type=DXGKQAITYPE_DRIVERCAPS;
    memset(&physical,0xa5,sizeof(physical));
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_BUFFER_TOO_SMALL);
    for(i=0;i<sizeof(physical);++i) CHECK(((UCHAR *)&physical)[i]==0xa5);
    DXGK_DRIVERCAPS driver={0};
    a.pOutputData=&driver;a.OutputDataSize=sizeof(driver);
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(driver.HighestAcceptableAddress.QuadPart==T214_SYSTEM_LIMIT-1);
    CHECK(driver.WDDMVersion==DXGKDDI_WDDMv2_6 && driver.MiscCaps.ComputeOnly &&
          driver.GpuEngineTopology.NbAsymetricProcessingNodes==1);
    CHECK(!driver.SupportNonVGA && !driver.FlipCaps.FlipOnVSyncMmIo && !driver.SupportSmoothRotation);
    CHECK(!driver.SupportDirectFlip && !driver.SupportMultiPlaneOverlay);
    CHECK(!driver.PresentationCaps.Value);
    CHECK(driver.MemoryManagementCaps.GpuMmuSupported && driver.SchedulingCaps.PreemptionAware &&
          driver.MemoryManagementCaps.CrossAdapterResource && !driver.MemoryManagementCaps.IoMmuSupported);
    CHECK(driver.SupportPerEngineTDR);
    e->Tables->Scanout=scanout;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)) && driver.MiscCaps.ComputeOnly);
    CHECK(NT_SUCCESS(TgGpuDdiQueryDisplayAdapterInfo(e,&a)));
    CHECK(driver.SupportNonVGA && driver.FlipCaps.FlipOnVSyncMmIo && !driver.MiscCaps.ComputeOnly);
    CHECK(driver.SupportSmoothRotation && !driver.SupportDirectFlip &&
          !driver.SupportMultiPlaneOverlay && !driver.MaxOverlayPlanes &&
          !driver.MaxQueuedMultiPlaneOverlayFlipVSync);
    e->Tables->Scanout.Bytes=TG_GPU_DIRECT_FLIP_SEGMENT_BYTES-PAGE_SIZE;
    CHECK(NT_SUCCESS(TgGpuDdiQueryDisplayAdapterInfo(e,&a)) && !driver.SupportDirectFlip &&
          !driver.SupportMultiPlaneOverlay);
    e->Tables->Scanout.Bytes=TG_GPU_DIRECT_FLIP_SEGMENT_BYTES;
    CHECK(NT_SUCCESS(TgGpuDdiQueryDisplayAdapterInfo(e,&a)));
    CHECK(driver.SupportSmoothRotation && driver.SupportDirectFlip &&
          !driver.SupportMultiPlaneOverlay && !driver.MaxOverlayPlanes);
    CHECK(!driver.MaxQueuedMultiPlaneOverlayFlipVSync && !driver.SupportMultiPlaneOverlayImmediateFlip);
    CHECK(driver.PresentationCaps.NoCacheCoherentApertureMemory &&
          driver.PresentationCaps.NoScreenToScreenBlt && driver.PresentationCaps.NoOverlapScreenBlt &&
          !output[1].desc.Flags.CacheCoherent && !driver.PresentationCaps.SupportKernelModeCommandBuffer);
    RtlZeroMemory(&e->Tables->Scanout,sizeof(e->Tables->Scanout));
    struct {struct tg_gpu_adapter_info info;UCHAR guard[16];} abi;
    struct tg_gpu_adapter_info request={.version=TG_GPU_ADAPTER_ABI,.size=sizeof(request)};
    memset(&abi,0xa5,sizeof(abi));
    a.Type=DXGKQAITYPE_UMDRIVERPRIVATE;a.pInputData=&request;a.InputDataSize=sizeof(request);
    a.pOutputData=&abi;a.OutputDataSize=sizeof(abi);
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(abi.info.version==1 && abi.info.size==48 && !abi.info.reserved);
    CHECK(abi.info.memory_budget_bytes==UINT64_C(536870912));
    CHECK(abi.info.vendor==0x10de && abi.info.chipset==0x12e && abi.info.sm==53 && abi.info.gr_class==0xb197);
    e->GpuChipset=0x12b;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_SUCCESS && abi.info.chipset==0x12b);
    e->GpuChipset=0;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_DEVICE_NOT_READY);
    e->GpuChipset=0x12e;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_SUCCESS);
    CHECK(abi.info.flags==(e->AdapterIdentityReady?(TG_GPU_ADAPTER_LUID_VALID|
          (e->PagingOnly?0u:TG_GPU_ADAPTER_NATIVE_SUBMIT)):0u));
    CHECK(abi.info.luid_low==(e->AdapterIdentityReady?e->AdapterLuid.LowPart:0u));
    CHECK(abi.info.luid_high==(e->AdapterIdentityReady?e->AdapterLuid.HighPart:0));
    for(i=0;i<sizeof(abi.guard);++i)CHECK(abi.guard[i]==0xa5);
    /* Extended callers receive only the complete optional snapshot. Legacy
     * 48-byte queries (and their guard above) retain their exact ABI. */
    struct {struct tg_gpu_adapter_nvdec_info info;UCHAR guard[16];} ext;
    struct tg_nvdec_resource_info saved_nvdec=e->NvdecInfo;
    e->NvdecInfo=(struct tg_nvdec_resource_info){
        .version=TG_NVDEC_QUERY_ABI,.size=64,.flags=7,.resource_mask=0x1ff,
        .status=TG_NVDEC_RESOURCES_CAPTURED,.hidrev=0x22110021,
        .smmu_nvdec_asid=0x80000002};
    for(UINT form=0;form<3;++form) {
        memset(&ext,0xa5,sizeof(ext));ext.info.base=request;
        a.pOutputData=&ext;a.OutputDataSize=sizeof(ext);
        a.pInputData=form==0?&request:(form==1?&ext.info.base:NULL);
        a.InputDataSize=form==2?0:sizeof(request);
        CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
        CHECK(ext.info.base.version==TG_GPU_ADAPTER_ABI && ext.info.base.size==48);
        CHECK(!memcmp(&ext.info.nvdec,&e->NvdecInfo,sizeof(e->NvdecInfo)));
        for(i=0;i<sizeof(ext.guard);++i)CHECK(ext.guard[i]==0xa5);
    }
    memset(&ext,0xa5,sizeof(ext));
    a.OutputDataSize=sizeof(ext.info)-1;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    for(i=sizeof(ext.info.base);i<sizeof(ext);++i)CHECK(((UCHAR *)&ext)[i]==0xa5);
    e->NvdecInfo=saved_nvdec;
    struct {struct tg_gpu_adapter_nvdec_clients_info info;UCHAR guard[16];} clients;
    struct tg_nvdec_client_info saved_clients=e->NvdecClients;
    e->NvdecClients=(struct tg_nvdec_client_info){
        .version=TG_NVDEC_CLIENT_QUERY_ABI,.size=40,.flags=TG_NVDEC_CLIENT_REGS_VALID,
        .smmu_translation_enable0=1u<<22,.mc_flush=0x100};
    for(UINT form=0;form<3;++form) {
        memset(&clients,0xa5,sizeof(clients));clients.info.resource.base=request;
        a.pOutputData=&clients;a.OutputDataSize=sizeof(clients.info);
        a.pInputData=form==0?&request:(form==1?&clients.info.resource.base:NULL);
        a.InputDataSize=form==2?0:sizeof(request);
        CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
        CHECK(!memcmp(&clients.info.clients,&e->NvdecClients,sizeof(e->NvdecClients)));
        for(i=0;i<sizeof(clients.guard);++i)CHECK(clients.guard[i]==0xa5);
    }
    memset(&clients,0xa5,sizeof(clients));
    a.OutputDataSize=sizeof(clients.info)-1;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    for(i=sizeof(clients.info.resource);i<sizeof(clients);++i)CHECK(((UCHAR *)&clients)[i]==0xa5);
    e->NvdecClients=saved_clients;
    struct {struct tg_gpu_adapter_display_info info;UCHAR guard[16];} display_info;
    const BOOLEAN saved_dock=e->DockScanout;
    for(UINT supported=0;supported<2;++supported)for(UINT form=0;form<3;++form) {
        e->DockScanout=(BOOLEAN)supported;memset(&display_info,0xa5,sizeof(display_info));
        display_info.info.engines.resource.base=request;
        a.pOutputData=&display_info;a.OutputDataSize=sizeof(display_info.info);
        a.pInputData=form==0?&request:form==1?&display_info.info.engines.resource.base:NULL;
        a.InputDataSize=form==2?0:sizeof(request);
        CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_SUCCESS);
        CHECK(display_info.info.engines.resource.base.size==48&&
            !(display_info.info.engines.resource.base.flags&~3u));
        CHECK(display_info.info.display.version==TG_DISPLAY_QUERY_ABI&&display_info.info.display.size==16&&
            display_info.info.display.flags==(supported?TG_DISPLAY_QUERY_DP_SST:0)&&
            display_info.info.display.modes==(supported?3u:0u));
        for(i=0;i<sizeof(display_info.guard);++i)CHECK(display_info.guard[i]==0xa5);
    }
    memset(&display_info,0xa5,sizeof(display_info));a.OutputDataSize=sizeof(display_info.info)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_SUCCESS);
    for(i=152;i<sizeof(display_info);++i)CHECK(((UCHAR*)&display_info)[i]==0xa5);
    e->DockScanout=saved_dock;
    /* The memory trailer: the legacy rule here, as no larger working set was published. */
    struct {struct tg_gpu_adapter_memory_info info;UCHAR guard[16];} memory_info;
    for(UINT form=0;form<3;++form) {
        memset(&memory_info,0xa5,sizeof(memory_info));
        memory_info.info.display.engines.resource.base=request;
        a.pOutputData=&memory_info;a.OutputDataSize=sizeof(memory_info.info);
        a.pInputData=form==0?&request:form==1?&memory_info.info.display.engines.resource.base:NULL;
        a.InputDataSize=form==2?0:sizeof(request);
        CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_SUCCESS);
        const struct tg_gpu_memory_info *m=&memory_info.info.memory;
        CHECK(memory_info.info.display.engines.resource.base.memory_budget_bytes==TG_GPU_MEMORY_BUDGET_BYTES);
        CHECK(tg_gpu_memory_info_valid(m) && !m->flags && m->scanout_bytes==e->Tables->Scanout.Bytes &&
              m->floor_bytes==TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes &&
              m->ceiling_bytes==m->floor_bytes && m->limit_bytes==m->floor_bytes &&
              m->charged_bytes==e->AllocationBytes && m->table_bytes==e->Tables->Memory.Bytes &&
              m->physical_bytes==e->PhysicalMemoryBytes);
        for(i=0;i<sizeof(memory_info.guard);++i)CHECK(memory_info.guard[i]==0xa5);
    }
    memset(&memory_info,0xa5,sizeof(memory_info));a.OutputDataSize=sizeof(memory_info.info)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_SUCCESS);
    for(i=sizeof(struct tg_gpu_adapter_display_info);i<sizeof(memory_info);++i)
        CHECK(((UCHAR*)&memory_info)[i]==0xa5);
    a.pInputData=&request;a.InputDataSize=sizeof(request);
    a.pOutputData=&abi;a.OutputDataSize=sizeof(abi);
    const BOOLEAN saved_paging=e->PagingOnly,saved_identity=e->AdapterIdentityReady;
    e->PagingOnly=TRUE;e->AdapterIdentityReady=TRUE;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)) && abi.info.flags==TG_GPU_ADAPTER_LUID_VALID);
    e->PagingOnly=FALSE;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)) &&
          abi.info.flags==(TG_GPU_ADAPTER_LUID_VALID|TG_GPU_ADAPTER_NATIVE_SUBMIT));
    e->AdapterIdentityReady=FALSE;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)) && !abi.info.flags);
    e->PagingOnly=saved_paging;e->AdapterIdentityReady=saved_identity;
    a.OutputDataSize=sizeof(abi.info)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_BUFFER_TOO_SMALL);
    a.OutputDataSize=sizeof(abi);a.InputDataSize=sizeof(request)-1;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_BUFFER_TOO_SMALL);
    a.InputDataSize=sizeof(request);++request.version;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_GRAPHICS_DRIVER_MISMATCH);
    --request.version;--request.size;
    CHECK(d->DxgkDdiQueryAdapterInfo(e,&a)==STATUS_GRAPHICS_DRIVER_MISMATCH);
    ++request.size;
    /* Retain the in/out form where the request header aliases the reply. */
    abi.info=request;a.pInputData=&abi.info;
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(abi.info.memory_budget_bytes==UINT64_C(536870912));
    CHECK(d->DxgkDdiQueryAdapterInfo(NULL,&a)==STATUS_INVALID_PARAMETER);
    CHECK(d->DxgkDdiQueryAdapterInfo(e,NULL)==STATUS_INVALID_PARAMETER);
    /* The Lite's public KMT entry supplies a 48-byte output and no input. */
    memset(&abi,0xa5,sizeof(abi));
    a.pInputData=NULL;a.InputDataSize=0;a.OutputDataSize=sizeof(abi.info);
    CHECK(NT_SUCCESS(d->DxgkDdiQueryAdapterInfo(e,&a)));
    CHECK(abi.info.version==TG_GPU_ADAPTER_ABI && abi.info.size==sizeof(abi.info) &&
          abi.info.memory_budget_bytes==TG_GPU_MEMORY_BUDGET_BYTES);
    CHECK(abi.info.luid_low==(e->AdapterIdentityReady?e->AdapterLuid.LowPart:0u) &&
          abi.info.luid_high==(e->AdapterIdentityReady?e->AdapterLuid.HighPart:0));
    for(i=0;i<sizeof(abi.guard);++i)CHECK(abi.guard[i]==0xa5);
}

static void TestGraphicsTemplate(TG_GPU_CONTEXT_ENGINE *e)
{
    static _Alignas(PAGE_SIZE) UCHAR source[TG_GPU_GR_GOLD_OFFSET+TG_GPU_GR_IMAGE_MAX_BYTES];
    struct tg_gpu_gr_work work={source,0x94000000,sizeof(source)};
    struct tg_gpu_gr_context_status golden={.stage=9,.context_bytes=512,.gpcs=1,.tpcs=2,.zculls=4,
        .image_magic=0x600dc0de,.image_changed_words=64};
    UINT32 *image=(UINT32 *)(source+TG_GPU_GR_GOLD_OFFSET);
    memset(image,0xa5,512);image[0xfc/4]=0x600dc0de;
    golden.result=1;
    CHECK(TgGpuInitializeGraphicsTemplate(e,&work,&golden)==STATUS_INVALID_PARAMETER);
    CHECK(!e->Graphics.Memory.Handle && !e->Creating);golden.result=0;
    golden.tpcs=1;
    CHECK(TgGpuInitializeGraphicsTemplate(e,&work,&golden)==STATUS_INVALID_PARAMETER);
    golden.tpcs=2;
    image[0xfc/4]=0;
    CHECK(TgGpuInitializeGraphicsTemplate(e,&work,&golden)==STATUS_DEVICE_DATA_ERROR);
    image[0xfc/4]=0x600dc0de;fail_allocate=TRUE;
    CHECK(TgGpuInitializeGraphicsTemplate(e,&work,&golden)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!e->Graphics.Memory.Handle && !e->Creating);fail_allocate=FALSE;
    CHECK(NT_SUCCESS(TgGpuInitializeGraphicsTemplate(e,&work,&golden)));
    CHECK(e->Graphics.Memory.Handle && e->Graphics.ImageBytes==512 && e->GraphicsGeneration==1);
    CHECK(((UINT32 *)e->Graphics.Memory.CpuAddress)[0xfc/4]==0x600dc0de);
    CHECK(((UINT32 *)e->Graphics.Memory.CpuAddress)[0x100/4]==0xa5a5a5a5);
    CHECK(TgGpuInitializeGraphicsTemplate(e,&work,&golden)==STATUS_INVALID_DEVICE_STATE);
    memset(source,0,sizeof(source)); /* The engine owns an independent immutable copy. */
    CHECK(((UINT32 *)e->Graphics.Memory.CpuAddress)[0xfc/4]==0x600dc0de);
}
static void TestGraphicsImage(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT *c,TG_GPU_INTERNAL_VA *v)
{
    UINT32 *instance=c->Instance.CpuAddress;
    UINT32 *image=(UINT32 *)((UCHAR *)instance+TG_GPU_CONTEXT_GR_OFFSET);
    UINT32 *patch=(UINT32 *)((UCHAR *)image+TG_GPU_CONTEXT_PATCH_OFFSET);
    UINT64 base=v->Base+TG_GPU_CONTEXT_GR_VA_OFFSET;
    UINT64 physical=(UINT64)c->Instance.SystemPhysicalAddress.QuadPart+TG_GPU_CONTEXT_GR_OFFSET;
    UINT64 *leaf=v->Leaf.CpuAddress;
    CHECK(c->Instance.Bytes==TG_GPU_CONTEXT_PRIVATE_BYTES && c->GraphicsGeneration==e->GraphicsGeneration);
    CHECK(instance[132]==((UINT32)base|4) && instance[133]==(UINT32)(base>>32));
    CHECK(image[0xfc/4]==0x600dc0de && image[0xf0/4]==c->ContextId && !image[0xf4/4] && !image[0xf8/4]);
    CHECK(image[0x10/4]==21 && image[0x14/4]==(UINT32)(base+TG_GPU_CONTEXT_PATCH_OFFSET));
    CHECK(image[0x18/4]==(UINT32)((base+TG_GPU_CONTEXT_PATCH_OFFSET)>>32));
    CHECK(image[0xa0/4]==2 && image[0xa4/4]==(UINT32)(base+TG_GPU_CONTEXT_ACCESS_OFFSET));
    CHECK(image[0xa8/4]==(UINT32)((base+TG_GPU_CONTEXT_ACCESS_OFFSET)>>32));
    CHECK(patch[0]==0x40800c && patch[1]==(UINT32)((base+TG_GPU_CONTEXT_PAGEPOOL_OFFSET)>>8));
    CHECK(patch[12]==0x408004 && patch[13]==(UINT32)((base+TG_GPU_CONTEXT_BUNDLE_OFFSET)>>8));
    CHECK(leaf[0]==UINT64_C(0x100910007) && leaf[1]==UINT64_C(0x100910015));
    CHECK(leaf[2]==UINT64_C(0x100910023) && !leaf[3]);
    for(UINT i=0;i<TG_GPU_CONTEXT_GR_BYTES/PAGE_SIZE;++i) {
        UINT64 pte=leaf[TG_GPU_CONTEXT_GR_VA_OFFSET/PAGE_SIZE+i];
        CHECK(((pte>>4)&0xffffff)==(physical>>12)+i && (pte&3)==3 && (pte&(UINT64_C(1)<<32)));
        CHECK(!!(pte&4)==(i*PAGE_SIZE>=TG_GPU_CONTEXT_ACCESS_OFFSET));
    }
    CHECK(v->GraphicsPhysical==physical && !leaf[TG_GPU_CONTEXT_GR_VA_OFFSET/PAGE_SIZE-1]);
    CHECK(!leaf[(TG_GPU_CONTEXT_GR_VA_OFFSET+TG_GPU_CONTEXT_GR_BYTES)/PAGE_SIZE] && !leaf[TG_GPU_TABLE_ENTRIES-1]);
}
static TG_GPU_CONTEXT *RecreateContext(DRIVER_INITIALIZATION_DATA *ddi,TG_GPU_DEVICE *device,
    TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT *old,DXGKARG_SETROOTPAGETABLE *root)
{
    DXGKARG_CREATECONTEXT create={.hContext=(HANDLE)104,.EngineAffinity=1};
    create.Flags.VirtualAddressing=1;
    CHECK(NT_SUCCESS(ddi->DxgkDdiDestroyContext(old)));
    CHECK(NT_SUCCESS(ddi->DxgkDdiCreateContext(device,&create)));
    root->hContext=create.hContext;root->Address.SegmentOffset=0;root->NumEntries=2;
    ddi->DxgkDdiSetRootPageTable(e,root);
    CHECK(((TG_GPU_CONTEXT *)create.hContext)->Root.Valid);
    return create.hContext;
}

/* Exercise the real admission/activation/template path used by CE paging.
 * No channel submission occurs: retirement releases the captured reference
 * without MMIO, and this fixture makes no claim about physical DMA/recovery. */
static VOID PrepareSystemPagingImage(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT *c,UINT32 word)
{
    TG_GPU_CONTEXT_WORK work={.Engine=e,.Paging=TRUE};
    UINT accesses=hw.reads+hw.writes;
    CHECK(TgGpuCapturePagingContext(e,c,&work,NULL)==STATUS_SUCCESS);
    work.DmaAddress=work.InternalVa+TG_GPU_COMMAND_CAPTURE;work.DmaBytes=8;
    CHECK(TgGpuActivateContextWork(e,&work,NULL)==STATUS_SUCCESS);
    CHECK(TgGpuPrepareContextWork(e,&work)==STATUS_SUCCESS);
    CHECK(c->GraphicsGeneration==e->GraphicsGeneration && c->References==1);
    const UINT32 *image=(const UINT32 *)((const UCHAR *)c->Instance.CpuAddress+TG_GPU_CONTEXT_GR_OFFSET);
    CHECK(image[0x100/4]==word);
    CHECK(TgGpuRetireContextWork(e,&work,NULL,NULL)==STATUS_SUCCESS);
    CHECK(!c->References && !e->Active && !work.Context && hw.reads+hw.writes==accesses);
}

static __declspec(noinline) VOID TestSystemPagingReset(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_CONTEXT_ENGINE e;static TG_GPU_WORK_QUEUE q;static TG_GPU_HARDWARE hardware;
    static TG_GPU_WORKER worker;
    static _Alignas(PAGE_SIZE) UCHAR gold[TG_GPU_GR_GOLD_OFFSET+TG_GPU_GR_IMAGE_MAX_BYTES];
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)99,paging_tables,{.QuadPart=0x94000000},sizeof(paging_tables)},.SegmentId=1};
    DRIVER_INITIALIZATION_DATA ddi={0};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100,.Flags.SystemProcess=1};
    DXGKARG_CREATEDEVICE device={.hDevice=(HANDLE)101};
    DXGKARG_CREATECONTEXT create={.hContext=(HANDLE)102,.EngineAffinity=1,
        .Flags={.SystemContext=1,.VirtualAddressing=1}};
    DXGKARG_SETROOTPAGETABLE root={.Address={1,0,0},.NumEntries=TG_GPU_TABLE_ENTRIES};
    struct tg_gpu_gr_work next_work={gold,0x94000000,sizeof(gold)};
    struct tg_gpu_gr_context_status golden={.stage=9,.context_bytes=512,.gpcs=1,.tpcs=2,.zculls=4,
        .image_magic=0x600dc0de,.image_changed_words=64};
    UINT pools=PoolsInUse();
    memset(&e,0,sizeof(e));memset(&q,0,sizeof(q));KeInitializeSpinLock(&q.Lock);
    memset(&hardware,0,sizeof(hardware));
    memset(&worker,0,sizeof(worker));memset(paging_tables,0,sizeof(paging_tables));
    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,&tables)==STATUS_SUCCESS);TestGraphicsTemplate(&e);
    TgGpuRegisterContextDdis(&ddi);
    CHECK(ddi.DxgkDdiCreateProcess(&e,&process)==STATUS_SUCCESS);device.hKmdProcess=process.hKmdProcess;
    CHECK(ddi.DxgkDdiCreateDevice(&e,&device)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *system=create.hContext;
    root.hContext=system;ddi.DxgkDdiSetRootPageTable(&e,&root);
    CHECK(system->Root.Valid && system->RootStatus==STATUS_SUCCESS);
    create.Flags.SystemContext=0;create.hContext=(HANDLE)103;
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *application=create.hContext;
    root.hContext=application;ddi.DxgkDdiSetRootPageTable(&e,&root);
    application->GraphicsGeneration=1;
    PrepareSystemPagingImage(&e,system,0xa5a5a5a5);
    hardware.Engine=&e;hardware.GpuOwned=TRUE;e.HardwareOwner=&hardware;
    hardware.Io=(struct tg_gpu_power_io){&hw,Read,Write,ReadPmic,WritePmic,Delay,NULL};
    /* Model the ownership readbacks after queue-level isolation. The real
     * isolation helper advances the epoch; cold hardware startup itself is
     * outside this CPU fixture. */
    hw.clamp=1;hw.reset=0x01000000;
    TG_GPU_QUEUE_ENTRY pending={.Work={.Engine=&e,.Paging=TRUE}};
    CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);
    CHECK(TgGpuCapturePagingContext(&e,system,&pending.Work,NULL)==STATUS_SUCCESS && system->References==1);
    InsertTailList(&q.Pending,&pending.Link);
    for(UINT generation=2;generation<=3;++generation) {
        const D3DGPU_PHYSICAL_ADDRESS canonical=system->Root.Address;
        CHECK(TgGpuResetBackend(&e,&q,&hardware,&worker)==STATUS_SUCCESS);
        CHECK(e.GraphicsGeneration==generation && e.Resetting && e.RecoveryPending);
        CHECK(!system->References && !q.Engine && !e.QueueOwner);
        CHECK(system->Root.Valid && system->RootStatus==STATUS_SUCCESS && !system->GraphicsGeneration);
        CHECK(system->Root.Address.SegmentId==canonical.SegmentId &&
              system->Root.Address.SegmentOffset==canonical.SegmentOffset);
        CHECK(!application->Root.Valid && application->GraphicsGeneration==1);
        TG_GPU_CONTEXT_WORK blocked={.Engine=&e,.Paging=TRUE};
        CHECK(TgGpuCapturePagingContext(&e,system,&blocked,NULL)==STATUS_DEVICE_NOT_READY);
        /* An authoritative failed root update during cleanup must survive
         * restart; no saved pre-reset descriptor may revive it. */
        root.hContext=system;root.Address.SegmentId=0;
        ddi.DxgkDdiSetRootPageTable(&e,&root);
        CHECK(!system->Root.Valid);
        /* A later valid OS relocation is the sole source of a valid root.
         * Alternate two real table offsets and never restore the old one. */
        root.Address.SegmentId=1;root.Address.SegmentOffset=(generation==2)?TG_GPU_TABLE_BYTES:0;
        ddi.DxgkDdiSetRootPageTable(&e,&root);
        CHECK(system->Root.Valid && system->Root.Address.SegmentOffset==root.Address.SegmentOffset);
        CHECK(TgGpuFreePrivateMemory(&e.Dxgk,&e.Graphics.Memory)==STATUS_SUCCESS);e.Graphics.ImageBytes=0;
        memset(gold,0,sizeof(gold));UINT32 *image=(UINT32 *)(gold+TG_GPU_GR_GOLD_OFFSET);
        image[0xfc/4]=0x600dc0de;image[0x100/4]=0xabab0000u+generation;
        CHECK(TgGpuInitializeGraphicsTemplate(&e,&next_work,&golden)==STATUS_SUCCESS);
        e.Resetting=e.RecoveryPending=FALSE;e.UserdBar1Ready=TRUE;
        PrepareSystemPagingImage(&e,system,0xabab0000u+generation);
        CHECK(system->Root.Address.SegmentOffset==root.Address.SegmentOffset);
        /* Even a fresh root binding does not restore an application image
         * that belongs to the discarded hardware generation. */
        DXGKARG_SETROOTPAGETABLE app_root=root;app_root.hContext=application;
        ddi.DxgkDdiSetRootPageTable(&e,&app_root);
        DXGKARG_SUBMITCOMMANDVIRTUAL submit={.hContext=application,.DmaBufferVirtualAddress=0x10000,.DmaBufferSize=8};
        TG_GPU_CONTEXT_WORK stale={0};
        CHECK(TgGpuCaptureContextWork(&e,&submit,NULL,&stale)==STATUS_DEVICE_NOT_READY);
        DXGKARG_CREATECONTEXT fresh={.hContext=(HANDLE)104,.EngineAffinity=1,.Flags.VirtualAddressing=1};
        CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&fresh)==STATUS_SUCCESS);
        app_root.hContext=fresh.hContext;ddi.DxgkDdiSetRootPageTable(&e,&app_root);
        submit.hContext=fresh.hContext;
        CHECK(TgGpuCaptureContextWork(&e,&submit,NULL,&stale)==STATUS_SUCCESS);
        CHECK(TgGpuCancelCapturedWork(&e,&stale)==STATUS_SUCCESS);
        CHECK(ddi.DxgkDdiDestroyContext(fresh.hContext)==STATUS_SUCCESS);
        hardware.Isolated=FALSE;
    }
    /* No root update after reset: retain the canonical OS binding and rebuild
     * the next private image, without making an invalid root valid. */
    CHECK(TgGpuResetBackend(&e,&q,&hardware,&worker)==STATUS_SUCCESS);
    CHECK(e.GraphicsGeneration==4 && system->Root.Valid && !system->GraphicsGeneration);
    CHECK(TgGpuFreePrivateMemory(&e.Dxgk,&e.Graphics.Memory)==STATUS_SUCCESS);e.Graphics.ImageBytes=0;
    ((UINT32 *)(gold+TG_GPU_GR_GOLD_OFFSET))[0x100/4]=0xabab0004u;
    CHECK(TgGpuInitializeGraphicsTemplate(&e,&next_work,&golden)==STATUS_SUCCESS);
    e.Resetting=e.RecoveryPending=FALSE;e.UserdBar1Ready=TRUE;
    PrepareSystemPagingImage(&e,system,0xabab0004u);
    root.hContext=system;root.Address.SegmentId=0;ddi.DxgkDdiSetRootPageTable(&e,&root);
    hardware.Isolated=FALSE;
    CHECK(TgGpuResetBackend(&e,&q,&hardware,&worker)==STATUS_SUCCESS);
    e.Resetting=e.RecoveryPending=FALSE;
    TG_GPU_CONTEXT_WORK invalid={.Engine=&e,.Paging=TRUE};
    CHECK(!system->Root.Valid && TgGpuCapturePagingContext(&e,system,&invalid,NULL)==STATUS_DEVICE_NOT_READY);
    e.HardwareOwner=NULL;hardware.Engine=NULL;
    CHECK(ddi.DxgkDdiDestroyContext(application)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyContext(system)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyDevice(device.hDevice)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyProcess(&e,process.hKmdProcess)==STATUS_SUCCESS);
    CHECK(TgGpuStopContextEngine(&e)==STATUS_SUCCESS && PoolsInUse()==pools);
    for(UINT i=0;i<64;++i)CHECK(!memory_used[i]);
    for(UINT i=0;i<4;++i)CHECK(!graphics_used[i]);
}
/* Real paging_submit -> finish_dma control flow with register-state
 * substitutes. No generated marker is evidence about a physical GPU. */
static __declspec(noinline) VOID TestPagingCompletionEvidence(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_CONTEXT_ENGINE e;
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)99,paging_tables,{.QuadPart=0x94000000},sizeof(paging_tables)},.SegmentId=1};
    static _Alignas(PAGE_SIZE) UCHAR dma[256];TG_GPU_QUEUE_ENTRY private[2]={0};
    DRIVER_INITIALIZATION_DATA ddi={0};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100,.Flags.SystemProcess=1};
    DXGKARG_CREATEDEVICE device={.hDevice=(HANDLE)101};
    DXGKARG_CREATECONTEXT create={.hContext=(HANDLE)102,.EngineAffinity=1,
        .Flags={.SystemContext=1,.VirtualAddressing=1}};
    DXGKARG_SETROOTPAGETABLE root={.Address={1,0,0},.NumEntries=TG_GPU_TABLE_ENTRIES};
    struct tg_gpu_power power={.owned=true,.ready=true,.pmic_address=0x33,.original_enable=0x40,.original_voltage=50};
    struct tg_gpu_power_io io={&hw,Read,Write,ReadPmic,WritePmic,Delay,NULL};
    UINT before=interrupts,pools=PoolsInUse();
    memset(&e,0,sizeof(e));memset(paging_tables,0,sizeof(paging_tables));
    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,&tables)==STATUS_SUCCESS);TestGraphicsTemplate(&e);
    TgGpuRegisterContextDdis(&ddi);
    CHECK(ddi.DxgkDdiCreateProcess(&e,&process)==STATUS_SUCCESS);device.hKmdProcess=process.hKmdProcess;
    CHECK(ddi.DxgkDdiCreateDevice(&e,&device)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *c=create.hContext;root.hContext=c;ddi.DxgkDdiSetRootPageTable(&e,&root);
    DXGKARG_BUILDPAGINGBUFFER build={.Operation=DXGK_OPERATION_VIRTUAL_FILL,.hSystemContext=c,
        .pDmaBuffer=dma,.DmaSize=sizeof(dma),.DmaBufferGpuVirtualAddress=0x200000,
        .pDmaBufferPrivateData=private,.DmaBufferPrivateDataSize=sizeof(private)};
    build.FillVirtual.DestinationVirtualAddress=0x30000;build.FillVirtual.FillSizeInBytes=16;
    CHECK(TgGpuDdiBuildPagingBuffer(&e,&build)==STATUS_SUCCESS);
    UINT first=(UINT)(sizeof(dma)-build.DmaSize);build.DmaBufferWriteOffset=first;
    build.FillVirtual.DestinationVirtualAddress+=16;
    CHECK(TgGpuDdiBuildPagingBuffer(&e,&build)==STATUS_SUCCESS);
    UINT bytes=(UINT)(sizeof(dma)-build.DmaSize);
    CHECK(first && bytes==2*first);
    TG_GPU_CONTEXT_WORK work={.Engine=&e,.Paging=TRUE,.PagingBytes=bytes,.SubmissionFence=91,.CompletionFence=91};
    CHECK(TgGpuCapturePagingContext(&e,c,&work,NULL)==STATUS_SUCCESS && c->References==1);
    memset(&hw,0,sizeof(hw));hw.mc=0x100;hw.pb=hw.map=hw.sched=1;hw.enable=0x41;hw.voltage=110;
    hw.expected_root=0x940000;hw.cpu_fence=(UINT32 *)((UCHAR *)e.Commands.CpuAddress+TG_GPU_COMMAND_FENCE);
    e.UserdBar1Ready=TRUE;e.UserdBar1Offset=0x13000;
    context_trace_enabled=TRUE;context_trace_work=&work;context_trace_cursor=0;
    CHECK(TgGpuExecutePagingWork(&e,&work,dma,bytes,&io,&power)==STATUS_PENDING);
    CHECK(context_record.Operation==TgGpuContextPrepare && work.PagingDmaBytes==first &&
        !work.PagingCursor && work.Expected && !work.CompletionReady && !work.Notified);
    UINT records=context_records,marker=work.Expected,driver_fence=e.LastCompletedFence;
    CHECK(TgGpuExecutePagingWork(&e,&work,dma,bytes,&io,&power)==STATUS_PENDING &&
        context_records==records && !work.PagingCursor && work.Expected==marker &&
        !work.GpuCompleted && !work.Retired && interrupts==before && e.LastCompletedFence==driver_fence);
    hw.gpu_fence=marker;hw.fail_preempt=TRUE;hw.hold_cpu_reference=TRUE;
    CHECK(TgGpuExecutePagingWork(&e,&work,dma,bytes,&io,&power)==STATUS_IO_TIMEOUT &&
        context_records==records && !work.PagingCursor && work.Expected==marker &&
        work.GpuCompleted && !work.Retired && !work.CpuCompleted && c->References==1 && interrupts==before);
    hw.fail_preempt=FALSE;
    /* A retired but stale CPU alias is an actual DATA_ERROR in this source,
     * not a pending completion; evidence and cursor must remain unchanged. */
    CHECK(TgGpuExecutePagingWork(&e,&work,dma,bytes,&io,&power)==STATUS_DEVICE_DATA_ERROR &&
        context_records==records && !work.PagingCursor && work.Expected==marker &&
        work.Retired && work.GpuCompleted && !work.CpuCompleted &&
        work.TraceObservedValid && work.TraceObservedCpu && work.TraceObserved!=marker &&
        interrupts==before && e.LastCompletedFence==driver_fence);
    hw.hold_cpu_reference=FALSE;
    CHECK(TgGpuExecutePagingWork(&e,&work,dma,bytes,&io,&power)==STATUS_PENDING &&
        context_records==records+1 && context_record.Operation==TgGpuContextPagingDmaComplete &&
        context_record.Expected==marker && context_record.Observed==marker && context_record.SubmissionFence==91 &&
        work.PagingCursor==first && work.PagingDmaBytes==first && work.Expected!=marker &&
        !work.CompletionReady && !work.Notified && c->References==1 &&
        interrupts==before && e.LastCompletedFence==driver_fence);
    /* Completing the second CE step preserves the per-context/epoch bound. */
    hw.gpu_fence=work.Expected;context_trace_cursor=first;
    CHECK(TgGpuExecutePagingWork(&e,&work,dma,bytes,&io,&power)==STATUS_SUCCESS &&
        context_records==records+1 && work.PagingCursor==bytes && !work.Expected &&
        work.CompletionReady && !work.Notified && !work.Context && !c->References &&
        !e.Active && e.Notification==&work && interrupts==before && e.LastCompletedFence==driver_fence);
    CHECK(TgGpuCancelContextNotification(&e,&work)==STATUS_SUCCESS && !e.Notification);
    context_trace_work=NULL;context_trace_enabled=FALSE;
    CHECK(ddi.DxgkDdiDestroyContext(c)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyDevice(device.hDevice)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyProcess(&e,process.hKmdProcess)==STATUS_SUCCESS);
    CHECK(TgGpuStopContextEngine(&e)==STATUS_SUCCESS && PoolsInUse()==pools);
    for(UINT i=0;i<64;++i)CHECK(!pool_used[i] && !memory_used[i]);
    for(UINT i=0;i<4;++i)CHECK(!graphics_used[i]);
}

/* Evidence fields are tested with explicit controlled states. These records
 * are not live object identity, GPU completion, or TDR acceptance evidence. */
static __declspec(noinline) VOID TestContextEvidence(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_CONTEXT_ENGINE e;static TG_GPU_WORK_QUEUE q;
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)99,paging_tables,{.QuadPart=0x94000000},sizeof(paging_tables)},.SegmentId=1};
    static _Alignas(PAGE_SIZE) UCHAR dma[128];TG_GPU_QUEUE_ENTRY private={0};
    DRIVER_INITIALIZATION_DATA ddi={0};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100,.Flags.SystemProcess=1};
    DXGKARG_CREATEDEVICE device={.hDevice=(HANDLE)101};
    DXGKARG_CREATECONTEXT create={.hContext=(HANDLE)102,.EngineAffinity=1,
        .Flags={.SystemContext=1,.VirtualAddressing=1}};
    DXGKARG_SETROOTPAGETABLE root={.Address={1,0,0},.NumEntries=TG_GPU_TABLE_ENTRIES};
    TG_GPU_CONTEXT_WORK work={.Engine=&e,.Paging=TRUE,.SubmissionFence=73};TG_GPU_CONTEXT_EVENT event;
    UINT accesses=hw.reads+hw.writes,records=context_records;
    memset(&e,0,sizeof(e));memset(&q,0,sizeof(q));memset(paging_tables,0,sizeof(paging_tables));
    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,&tables)==STATUS_SUCCESS);TestGraphicsTemplate(&e);
    TgGpuRegisterContextDdis(&ddi);e.AdapterIdentityReady=TRUE;e.AdapterLuid.LowPart=0x12345678;
    CHECK(ddi.DxgkDdiCreateProcess(&e,&process)==STATUS_SUCCESS);device.hKmdProcess=process.hKmdProcess;
    CHECK(ddi.DxgkDdiCreateDevice(&e,&device)==STATUS_SUCCESS);
    context_trace_enabled=TRUE;
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *c=create.hContext;UINT id=c->ContextId;
    const ULONG identity=TgGpuContextFound|TgGpuContextProcessPresent|TgGpuContextAdapterValid|
        TgGpuContextSystem|TgGpuContextVirtual|TgGpuContextSystemProcess;
    CHECK(context_records==records+1 && context_record.Operation==TgGpuContextCreate &&
        context_record.Context==(ULONGLONG)(ULONG_PTR)c && context_record.ContextId==id &&
        (context_record.Flags&identity)==identity && !(context_record.Flags&TgGpuContextRootValid));
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_DEVICE_NOT_READY &&
        event.Decision==TgGpuContextRootUnavailable && event.ContextId==id);
    e.Resetting=TRUE;
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_DEVICE_NOT_READY &&
        event.Decision==TgGpuContextEngineUnavailable && (event.Flags&TgGpuContextResetting));
    e.Resetting=FALSE;
    CHECK(TgGpuCapturePagingContext(&e,(HANDLE)0x1234,&work,&event)==STATUS_INVALID_PARAMETER &&
        event.Decision==TgGpuContextInvalid && !(event.Flags&TgGpuContextFound) && event.Context==0x1234);
    c->Flags.SystemContext=0;
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_INVALID_PARAMETER &&
        event.Decision==TgGpuContextInvalid && (event.Flags&TgGpuContextFound) &&
        !(event.Flags&TgGpuContextSystem));
    c->Flags.SystemContext=1;c->Closing=TRUE;
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_INVALID_PARAMETER &&
        event.Decision==TgGpuContextInvalid && (event.Flags&TgGpuContextClosing));
    c->Closing=FALSE;
    root.hContext=c;ddi.DxgkDdiSetRootPageTable(&e,&root);
    CHECK(context_record.Operation==TgGpuContextSetRoot && context_record.Status==STATUS_SUCCESS);
    root.Address.SegmentId=0;ddi.DxgkDdiSetRootPageTable(&e,&root);
    CHECK(!NT_SUCCESS(context_record.Status) && !(context_record.Flags&TgGpuContextRootValid) &&
        !context_record.RootEntries && !context_record.RootSegmentId && !context_record.RootSegmentOffset);
    root.Address.SegmentId=1;ddi.DxgkDdiSetRootPageTable(&e,&root);
    c->RootStatus=STATUS_IO_TIMEOUT;
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_DEVICE_NOT_READY &&
        event.Decision==TgGpuContextRootFailed && event.RootStatus==STATUS_IO_TIMEOUT);
    c->RootStatus=STATUS_SUCCESS;HANDLE graphics=e.Graphics.Memory.Handle;e.Graphics.Memory.Handle=NULL;
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_DEVICE_NOT_READY &&
        event.Decision==TgGpuContextGraphicsUnavailable && !(event.Flags&TgGpuContextGraphicsReady));
    e.Graphics.Memory.Handle=graphics;c->GraphicsGeneration=2;
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_DEVICE_NOT_READY &&
        event.Decision==TgGpuContextStaleGeneration && event.ContextGeneration==2 && event.EngineGeneration==1);
    c->GraphicsGeneration=0;
    CHECK(TgGpuCapturePagingContext(&e,c,&work,&event)==STATUS_SUCCESS && !event.Version);
    work.DmaAddress=work.InternalVa+TG_GPU_COMMAND_CAPTURE;work.DmaBytes=8;
    CHECK(TgGpuActivateContextWork(&e,&work,NULL)==STATUS_SUCCESS);
    CHECK(TgGpuPrepareContextWork(&e,&work)==STATUS_SUCCESS);
    CHECK(context_record.Operation==TgGpuContextPrepare && context_record.PriorGeneration==0 &&
        context_record.ContextGeneration==1 && context_record.EngineGeneration==1 &&
        (context_record.Flags&(identity|TgGpuContextRebuilding|TgGpuContextWorkRootMatches))==
            (identity|TgGpuContextRebuilding|TgGpuContextWorkRootMatches));
    records=context_records;work.Prepared=FALSE;
    CHECK(TgGpuPrepareContextWork(&e,&work)==STATUS_SUCCESS && context_records==records);
    /* Only the complete set of observed marker predicates permits a record;
     * repeated calls in one epoch emit no additional record. */
    records=context_records;work.Submitted=work.Attempted=work.Retired=work.GpuCompleted=TRUE;
    work.TraceObservedValid=work.TraceObservedCpu=TRUE;work.TraceObserved=work.Expected;
    TgGpuTracePagingCompletion(&e,&work);CHECK(context_records==records);
    work.CpuCompleted=TRUE;work.TraceObserved^=1;
    TgGpuTracePagingCompletion(&e,&work);CHECK(context_records==records);
    work.TraceObserved=work.Expected;TgGpuTracePagingCompletion(&e,&work);
    CHECK(context_records==records+1 && context_record.Operation==TgGpuContextPagingDmaComplete &&
        context_record.ContextId==id && context_record.SubmissionFence==73 &&
        context_record.Expected==context_record.Observed && context_record.ContextGeneration==1);
    WriteContextModelWire(&context_record);
    TgGpuTracePagingCompletion(&e,&work);CHECK(context_records==records+1);
    ++e.GraphicsGeneration;TgGpuTracePagingCompletion(&e,&work);CHECK(context_records==records+1);
    c->GraphicsGeneration=e.GraphicsGeneration;c->Root.Valid=FALSE;
    TgGpuTracePagingCompletion(&e,&work);
    CHECK(context_records==records+2 && context_record.EngineGeneration==2 &&
        (context_record.Flags&TgGpuContextWorkRootValid) &&
        !(context_record.Flags&(TgGpuContextRootValid|TgGpuContextWorkRootMatches)) &&
        !context_record.RootEntries && !context_record.RootSegmentOffset && !context_record.RootSegmentId);
    c->Root.Valid=TRUE;c->Root.Address.SegmentOffset=PAGE_SIZE;
    ++e.GraphicsGeneration;c->GraphicsGeneration=e.GraphicsGeneration;
    TgGpuTracePagingCompletion(&e,&work);
    CHECK(context_records==records+3 && (context_record.Flags&TgGpuContextRootValid) &&
        !(context_record.Flags&TgGpuContextWorkRootMatches) && context_record.RootSegmentOffset==PAGE_SIZE);
    c->Root.Address.SegmentOffset=0;
    work.Submitted=work.Attempted=work.Retired=work.GpuCompleted=work.CpuCompleted=FALSE;
    CHECK(TgGpuRetireContextWork(&e,&work,NULL,NULL)==STATUS_SUCCESS && !c->References);
    /* Exercise the real queue's deferred publication after both spin locks
     * have been released, with an actual KMD-built paging descriptor. */
    DXGKARG_BUILDPAGINGBUFFER build={.Operation=DXGK_OPERATION_VIRTUAL_FILL,.hSystemContext=c,
        .pDmaBuffer=dma,.DmaSize=sizeof(dma),.DmaBufferGpuVirtualAddress=0x200000,
        .pDmaBufferPrivateData=&private,.DmaBufferPrivateDataSize=sizeof(private)};
    build.FillVirtual.DestinationVirtualAddress=0x30000;build.FillVirtual.FillSizeInBytes=16;
    CHECK(TgGpuDdiBuildPagingBuffer(&e,&build)==STATUS_SUCCESS);
    CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);
    c->Root.Valid=FALSE;c->RootStatus=STATUS_DEVICE_NOT_READY;
    DXGKARG_SUBMITCOMMANDVIRTUAL submit={.hContext=c,.DmaBufferVirtualAddress=0x200000,
        .DmaBufferSize=(UINT)(sizeof(dma)-build.DmaSize),.pDmaBufferPrivateData=&private,
        .DmaBufferPrivateDataSize=sizeof(private),.SubmissionFenceId=79,.Flags.Paging=1};
    records=context_records;
    CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_DEVICE_NOT_READY && context_records==records+1 &&
        context_record.Operation==TgGpuContextCaptureFailure &&
        context_record.Decision==TgGpuContextRootUnavailable && context_record.SubmissionFence==79 &&
        (context_record.Flags&identity)==identity && !(context_record.Flags&TgGpuContextRootValid));
    WriteContextModelWire(&context_record);
    CHECK(TgGpuStopWorkQueue(&q)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyContext(c)==STATUS_SUCCESS && context_record.Operation==TgGpuContextDestroy);
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *replacement=create.hContext;
    CHECK(replacement==c && replacement->ContextId!=id && context_record.Operation==TgGpuContextCreate &&
        context_record.Context==(ULONGLONG)(ULONG_PTR)c && context_record.ContextId==replacement->ContextId);
    CHECK(ddi.DxgkDdiDestroyContext(replacement)==STATUS_SUCCESS);
    /* Non-system fresh images do not publish the system rebuild event. */
    create.Flags.SystemContext=0;
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *application=create.hContext;root.hContext=application;
    ddi.DxgkDdiSetRootPageTable(&e,&root);
    DXGKARG_SUBMITCOMMANDVIRTUAL app_submit={.hContext=application,.DmaBufferVirtualAddress=0x10000,.DmaBufferSize=8};
    TG_GPU_CONTEXT_WORK app_work={0};
    CHECK(TgGpuCaptureContextWork(&e,&app_submit,NULL,&app_work)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&app_work,NULL)==STATUS_SUCCESS);
    records=context_records;
    CHECK(TgGpuPrepareContextWork(&e,&app_work)==STATUS_SUCCESS && context_records==records);
    CHECK(TgGpuRetireContextWork(&e,&app_work,NULL,NULL)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyContext(application)==STATUS_SUCCESS);
    DXGKARG_CREATEDEVICE system_device={.hDevice=(HANDLE)105,.Flags.SystemDevice=1};
    CHECK(ddi.DxgkDdiCreateDevice(&e,&system_device)==STATUS_SUCCESS);
    DXGKARG_CREATECONTEXT no_process={.hContext=(HANDLE)106,.EngineAffinity=1,.Flags.SystemContext=1};
    CHECK(ddi.DxgkDdiCreateContext(system_device.hDevice,&no_process)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *without_process=no_process.hContext;UINT serial=without_process->ContextId;
    CHECK(serial && context_record.ContextId==serial && !(context_record.Flags&TgGpuContextProcessPresent));
    CHECK(ddi.DxgkDdiDestroyContext(without_process)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiCreateContext(system_device.hDevice,&no_process)==STATUS_SUCCESS);
    CHECK(no_process.hContext==without_process && context_record.ContextId && context_record.ContextId!=serial);
    CHECK(ddi.DxgkDdiDestroyContext(no_process.hContext)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyDevice(system_device.hDevice)==STATUS_SUCCESS);
    context_trace_enabled=FALSE;
    CHECK(ddi.DxgkDdiDestroyDevice(device.hDevice)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyProcess(&e,process.hKmdProcess)==STATUS_SUCCESS);
    CHECK(TgGpuStopContextEngine(&e)==STATUS_SUCCESS && hw.reads+hw.writes==accesses);
    for(UINT i=0;i<64;++i)CHECK(!pool_used[i] && !memory_used[i]);
    for(UINT i=0;i<4;++i)CHECK(!graphics_used[i]);
}

static VOID TestDebugReport(TG_GPU_ADAPTER *a,DRIVER_INITIALIZATION_DATA *ddi)
{
    TG_GPU_DEBUG_REPORT report;
    UCHAR bytes[sizeof(report)+8];
    DXGKARG_COLLECTDBGINFO arg={.Reason=0x141,.pBuffer=bytes+3,.BufferSize=sizeof(report)};
    TG_GPU_RECOVERY_EVENT recovery={.Version=1,.Source=TgGpuRecoveryWorker,
        .Status=STATUS_IO_TIMEOUT,.SubmissionFence=81,.LastCompletedFence=80,.GraphicsGeneration=2};
    TG_GPU_EXECUTION_EVENT execution={.Version=1,.Source=TgGpuExecutionPreempt,
        .Stage=TgGpuExecutionGpuFence,.SubmissionFence=81,.Expected=7,.Observed=6};
    UINT accesses=hw.reads+hw.writes,pools=PoolsInUse(),fence=a->Engine.LastCompletedFence;
    PVOID queue=a->Engine.QueueOwner,hardware=a->Engine.HardwareOwner;
    a->Engine.LastCompletedFence=80;
    /* A bugcheck can interrupt a held lock or a private object's teardown. */
    a->Engine.Lock=a->Queue.Lock=1;level=HIGH_LEVEL;
    a->Engine.QueueOwner=a->Engine.HardwareOwner=(PVOID)1;
    CHECK(ddi->DxgkDdiCollectDbgInfo(a,&arg)==STATUS_SUCCESS);
    memcpy(&report,bytes+3,sizeof(report));
    CHECK(report.Signature==TG_GPU_DEBUG_SIGNATURE && report.Version==1 &&
        report.Reason==0x141 && report.LastCompletedFence==80 && !report.Flags);
    TgGpuCacheRecovery(&a->Engine.DebugCache,&recovery);
    TgGpuCacheExecution(&a->Engine.DebugCache,&execution);
    for(UINT capacity=0;capacity<=sizeof(report)+2;++capacity) {
        memset(bytes,0xa5,sizeof(bytes));arg.BufferSize=capacity;
        NTSTATUS status=ddi->DxgkDdiCollectDbgInfo(a,&arg);
        CHECK(status==(capacity<TG_GPU_DEBUG_HEADER_BYTES?STATUS_UNSUCCESSFUL:STATUS_SUCCESS));
        UINT written=capacity<TG_GPU_DEBUG_HEADER_BYTES?0:capacity<sizeof(report)?capacity:sizeof(report);
        for(UINT i=0;i<3;++i)CHECK(bytes[i]==0xa5);
        for(UINT i=3+written;i<sizeof(bytes);++i)CHECK(bytes[i]==0xa5);
        if(written) {
            memset(&report,0,sizeof(report));memcpy(&report,bytes+3,written);
            CHECK(report.ReportBytes==sizeof(report) && report.WrittenBytes==written &&
                !!(report.Flags&TgGpuDebugTruncated)==(written<sizeof(report)));
            CHECK(!!(report.Flags&TgGpuDebugRecoveryValid)==
                (written>=FIELD_OFFSET(TG_GPU_DEBUG_REPORT,Execution)));
            CHECK(!!(report.Flags&TgGpuDebugExecutionValid)==(written==sizeof(report)));
        }
    }
    CHECK(report.Recovery.SubmissionFence==81 && report.Execution.Expected==7 && report.Execution.Observed==6);
    a->Engine.DebugCache.RecoverySequence|=1;arg.BufferSize=sizeof(report);
    CHECK(ddi->DxgkDdiCollectDbgInfo(a,&arg)==STATUS_SUCCESS);
    memcpy(&report,bytes+3,sizeof(report));
    CHECK(report.Flags==(TgGpuDebugRecoveryBusy|TgGpuDebugExecutionValid) && !report.Recovery.Version);
    CHECK(hw.reads+hw.writes==accesses && PoolsInUse()==pools && a->Engine.Lock==1 && a->Queue.Lock==1);
    arg.pBuffer=NULL;CHECK(ddi->DxgkDdiCollectDbgInfo(a,&arg)==STATUS_UNSUCCESSFUL);
    CHECK(ddi->DxgkDdiCollectDbgInfo(NULL,&arg)==STATUS_UNSUCCESSFUL);
    CHECK(ddi->DxgkDdiCollectDbgInfo(a,NULL)==STATUS_UNSUCCESSFUL);
    a->Engine.Lock=a->Queue.Lock=0;level=PASSIVE_LEVEL;
    a->Engine.QueueOwner=queue;a->Engine.HardwareOwner=hardware;a->Engine.LastCompletedFence=fence;
    memset(&a->Engine.DebugCache,0,sizeof(a->Engine.DebugCache));
}
static VOID TestResetAdmission(TG_GPU_ADAPTER *a,DRIVER_INITIALIZATION_DATA *ddi)
{
    DXGKARG_QUERYENGINESTATUS query={0};
    DXGKARG_RESETENGINE reset={.LastAbortedFenceId=UINT32_MAX};
    UINT accesses=hw.reads+hw.writes;
    UINT savedFence=a->Engine.LastCompletedFence;
    UINT savedQuery=a->Engine.EngineQueryFence;
    BOOLEAN savedTdr=tdr_trace_enabled;TG_GPU_CONTEXT_ENGINE *savedTrace=trace_engine;
    tdr_trace_enabled=TRUE;trace_engine=&a->Engine;
    a->Engine.LastCompletedFence=0x1234;
    CHECK(!a->Queue.Paused && NT_SUCCESS(a->Queue.Failure) && !a->Engine.RecoveryPending);
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && query.EngineStatus.Value==1);
    CHECK(tdr_record.Operation==TgGpuTdrQueryEngine && tdr_record.Result==1 &&
        tdr_record.LastCompletedFence==0x1234 && (tdr_record.Flags&TgGpuTdrQuerySampleValid));
    CHECK(ddi->DxgkDdiResetEngine(a,&reset)==STATUS_SUCCESS &&
        reset.LastAbortedFenceId==a->Engine.LastCompletedFence);
    CHECK(tdr_record.Operation==TgGpuTdrResetEngine && tdr_record.Result==0x1234 &&
        (tdr_record.Flags&TgGpuTdrResultValid));
    /* A backlog with actual completed packets is responsive even though an
     * engine reset must still escalate while that backlog is nonempty. */
    LIST_ENTRY pending;InsertTailList(&a->Queue.Pending,&pending);
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && !query.EngineStatus.Value);
    ++a->Engine.LastCompletedFence;
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && query.EngineStatus.Value==1);
    CHECK(tdr_record.QuerySampleFence==0x1234 && tdr_record.LastCompletedFence==0x1235 &&
        (tdr_record.Flags&TgGpuTdrQueuePending));
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && !query.EngineStatus.Value);
    reset.LastAbortedFenceId=UINT32_MAX;
    CHECK(ddi->DxgkDdiResetEngine(a,&reset)==STATUS_UNSUCCESSFUL && reset.LastAbortedFenceId==UINT32_MAX);
    a->Engine.EngineQueryFence=UINT32_MAX;a->Engine.LastCompletedFence=0;
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && query.EngineStatus.Value==1);
    RemoveEntryList(&pending);
    /* A worker failure publishes Paused/Failure before requesting TDR.
     * An empty queue at that boundary cannot accept a new packet. ResetEngine
     * must escalate, without claiming a successful reset or changing fences. */
    a->Queue.Paused=TRUE;reset.LastAbortedFenceId=UINT32_MAX;
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && !query.EngineStatus.Value);
    CHECK(ddi->DxgkDdiResetEngine(a,&reset)==STATUS_UNSUCCESSFUL && reset.LastAbortedFenceId==UINT32_MAX);
    a->Queue.Paused=FALSE;a->Queue.Failure=STATUS_IO_TIMEOUT;
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && !query.EngineStatus.Value);
    CHECK(tdr_record.QueueFailure==STATUS_IO_TIMEOUT && (tdr_record.Flags&TgGpuTdrQueueFailure));
    CHECK(ddi->DxgkDdiResetEngine(a,&reset)==STATUS_UNSUCCESSFUL && reset.LastAbortedFenceId==UINT32_MAX);
    CHECK(tdr_record.Status==STATUS_UNSUCCESSFUL && !(tdr_record.Flags&TgGpuTdrResultValid));
    a->Queue.Failure=STATUS_SUCCESS;
    CHECK(ddi->DxgkDdiQueryEngineStatus(a,&query)==STATUS_SUCCESS && query.EngineStatus.Value==1);
    a->Queue.Paused=TRUE;a->Queue.Failure=STATUS_IO_TIMEOUT;
    CHECK(ddi->DxgkDdiResetEngine(a,&reset)==STATUS_UNSUCCESSFUL && reset.LastAbortedFenceId==UINT32_MAX);
    a->Queue.Paused=FALSE;a->Queue.Failure=STATUS_SUCCESS;
    DXGKARG_QUERYCURRENTFENCE current={0};a->Engine.LastCompletedFence=0x4321;
    a->Engine.Lock=1;level=DISPATCH_LEVEL;
    CHECK(TgGpuDdiQueryCurrentFence(&a->Engine,&current)==STATUS_SUCCESS && current.CurrentFence==0x4321 && a->Engine.Lock==1);
    CHECK(tdr_record.Operation==TgGpuTdrQueryFence && tdr_record.Result==0x4321 &&
        tdr_record.Flags==TgGpuTdrResultValid);
    a->Engine.Lock=0;level=PASSIVE_LEVEL;
    a->Engine.LastCompletedFence=savedFence;
    a->Engine.EngineQueryFence=savedQuery;
    tdr_trace_enabled=savedTdr;trace_engine=savedTrace;
    CHECK(hw.reads+hw.writes==accesses);
}
static __declspec(noinline) VOID TestAdapterResetFences(VOID)
{
    static TG_GPU_ADAPTER a;
    DXGKARG_QUERYCURRENTFENCE fence={0};UINT accesses=hw.reads+hw.writes,pools=PoolsInUse();
    BOOLEAN savedTdr=tdr_trace_enabled;TG_GPU_CONTEXT_ENGINE *savedTrace=trace_engine;
    tdr_trace_enabled=TRUE;trace_engine=&a.Engine;
    memset(&a,0,sizeof(a));a.State=TgGpuAdapterReady;a.EngineReady=TRUE;
    KeInitializeSpinLock(&a.Engine.Lock);KeInitializeSpinLock(&a.Queue.Lock);
    InitializeListHead(&a.Engine.Contexts);
    a.Engine.Commands.Handle=(HANDLE)1;a.Hardware.Isolated=TRUE;
    a.Engine.LastCompletedFence=7;a.Engine.LastSubmittedFence=11;a.Engine.SubmittedFenceValid=TRUE;
    /* Hardware is already isolated and there is no queue or worker. These
     * direct production calls test DDI bookkeeping, not physical recovery. */
    CHECK(TgGpuResetBackend(&a.Engine,&a.Queue,&a.Hardware,&a.Worker)==STATUS_SUCCESS);
    CHECK(a.Engine.LastCompletedFence==7); /* generic cleanup never advances */
    UINT beforeTdr=tdr_records;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS);
    CHECK(tdr_records==beforeTdr+2);
    CHECK(tdr_previous.Operation==TgGpuTdrResetAdapter && !tdr_previous.Phase &&
        tdr_previous.LastCompletedFence==7 && tdr_previous.LastSubmittedFence==11);
    CHECK(tdr_record.Operation==TgGpuTdrResetAdapter && tdr_record.Phase==1 &&
        tdr_record.Status==STATUS_SUCCESS && tdr_record.LastCompletedFence==11);
    CHECK(TgGpuDdiQueryCurrentFence(&a.Engine,&fence)==STATUS_SUCCESS && fence.CurrentFence==11);
    a.State=TgGpuAdapterReady;a.Engine.LastCompletedFence=UINT32_MAX-1;a.Engine.LastSubmittedFence=1;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && a.Engine.LastCompletedFence==1);
    a.State=TgGpuAdapterReady;a.Hardware.Isolated=FALSE;
    a.Engine.LastCompletedFence=5;a.Engine.LastSubmittedFence=9;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_DEVICE_NOT_READY && a.Engine.LastCompletedFence==5);
    /* The fatal return keeps its status and names the failing backend step. */
    CHECK(a.Engine.DiagResetSite==TgGpuResetSiteIsolate &&
        a.Engine.DiagResetStatus==STATUS_DEVICE_NOT_READY &&
        tdr_record.Operation==TgGpuTdrResetAdapter && tdr_record.Phase==1 &&
        tdr_record.Status==STATUS_DEVICE_NOT_READY &&
        (tdr_record.Flags&TgGpuTdrResetSiteValid) && tdr_record.Result==TgGpuResetSiteIsolate);
    a.State=TgGpuAdapterReady;a.Hardware.Isolated=TRUE;a.Engine.SubmittedFenceValid=FALSE;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && a.Engine.LastCompletedFence==5);
    CHECK(!a.Engine.DiagResetSite && !a.Engine.DiagResetStatus &&
        !(tdr_record.Flags&TgGpuTdrResetSiteValid) && !tdr_record.Result);
    /* Drive both DDI submission returns before the reset: a valid software
     * packet followed by a pending malformed-payload rejection marker. */
    memset(&a,0,sizeof(a));a.State=TgGpuAdapterReady;a.EngineReady=TRUE;
    KeInitializeSpinLock(&a.Engine.Lock);InitializeListHead(&a.Engine.Contexts);
    a.Engine.Commands.Handle=(HANDLE)1;a.Engine.Dxgk.DeviceHandle=(HANDLE)1;
    a.Engine.PagingOnly=TRUE;a.Engine.LastCompletedFence=20;
    CHECK(TgGpuInitializeWorkQueue(&a.Queue,&a.Engine)==STATUS_SUCCESS);
    a.Hardware.Engine=&a.Engine;a.Hardware.Ready=TRUE;
    a.Hardware.Power.owned=a.Hardware.Power.ready=true;a.Engine.HardwareOwner=&a.Hardware;
    a.Queue.Servicing=TRUE; /* keep both records pending; no modeled GPU work */
    DXGKARG_SUBMITCOMMANDVIRTUAL submit={.SubmissionFenceId=21,.Flags.ContextSwitch=1};
    CHECK(TgGpuDdiSubmitCommandVirtual(&a.Engine,&submit)==STATUS_SUCCESS && a.Engine.LastSubmittedFence==21);
    submit.Flags.Value=0;submit.SubmissionFenceId=22;submit.DmaBufferSize=3;
    CHECK(TgGpuDdiSubmitCommandVirtual(&a.Engine,&submit)==STATUS_INVALID_PARAMETER);
    CHECK(a.Engine.SubmittedFenceValid && a.Engine.LastSubmittedFence==22 && a.Engine.LastCompletedFence==20);
    /* Model the worker having stopped and hardware already being isolated.
     * The production DDI must now account for both discarded queue records. */
    a.Queue.Servicing=FALSE;a.Hardware.Engine=NULL;a.Hardware.Power.owned=false;a.Hardware.Isolated=TRUE;
    trace_engine=&a.Engine;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && a.Engine.LastCompletedFence==22);
    CHECK(!tdr_previous.Phase && tdr_previous.LastSubmittedFence==22 && tdr_previous.LastCompletedFence==20 &&
        tdr_record.Phase==1 && tdr_record.LastSubmittedFence==22 && tdr_record.LastCompletedFence==22);
    CHECK(TgGpuDdiQueryCurrentFence(&a.Engine,&fence)==STATUS_SUCCESS && fence.CurrentFence==22);
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && a.Engine.LastCompletedFence==22);
    DRIVER_INITIALIZATION_DATA ddi={0};DXGKARG_SUBMITCOMMAND legacy={.SubmissionFenceId=23};
    TgGpuRegisterDisplaySubmissionDdis(&ddi);level=DISPATCH_LEVEL;
    CHECK(ddi.DxgkDdiSubmitCommand(&a.Engine,&legacy)==STATUS_SUCCESS);
    level=PASSIVE_LEVEL;
    CHECK(a.Engine.LastSubmittedFence==23 && a.Engine.LastCompletedFence==22);
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && a.Engine.LastCompletedFence==23);
    submit.NodeOrdinal=1;submit.SubmissionFenceId=UINT32_MAX;
    CHECK(TgGpuDdiSubmitCommandVirtual(&a.Engine,&submit)==STATUS_INVALID_PARAMETER && a.Engine.LastSubmittedFence==23);
    submit.NodeOrdinal=0;submit.EngineOrdinal=1;
    CHECK(TgGpuDdiSubmitCommandVirtual(&a.Engine,&submit)==STATUS_INVALID_PARAMETER && a.Engine.LastSubmittedFence==23);
    trace_engine=savedTrace;
    tdr_trace_enabled=savedTdr;
    CHECK(PoolsInUse()==pools);
    CHECK(hw.reads+hw.writes==accesses);
}
NTSTATUS TgGpuStartHardware(TG_GPU_HARDWARE *h,TG_GPU_CONTEXT_ENGINE *e,
    const struct tg_gpu_power_io *io,UCHAR address,const struct tg_gpu_gr_payload *firmware)
{
    KIRQL irql;NTSTATUS status;struct tg_gpu_gr_work work;UINT32 *image;
    CHECK(restart_fixture.active && h && e && io && firmware && address==0x33 &&
        e->Commands.Handle && !h->Engine && !h->Boot.Handle && !h->Work.Handle &&
        !h->Power.owned && !h->Clock.owned && level==PASSIVE_LEVEL);
    KeAcquireSpinLock(&e->Lock,&irql);
    if(e->Stopping || e->HardwareOwner || e->Active || e->Notification || e->Creating ||
       e->Channel.referenced || e->Graphics.Memory.Handle) {
        KeReleaseSpinLock(&e->Lock,irql);return STATUS_INVALID_DEVICE_STATE;
    }
    RtlZeroMemory(h,sizeof(*h));h->Engine=e;h->Io=*io;
    e->HardwareOwner=h;e->UserdBar1Ready=FALSE;
    KeReleaseSpinLock(&e->Lock,irql);
    status=TgGpuAllocatePrivateMemory(&e->Dxgk,TG_GPU_ARENA_BYTES,0x80000000,0xffffffff,&h->Boot);
    if(!NT_SUCCESS(status))return status;
    status=TgGpuAllocatePrivateMemory(&e->Dxgk,TG_GPU_GR_CHANNEL_WORK_BYTES,0x80000000,0xffffffff,&h->Work);
    if(!NT_SUCCESS(status))return status;
    h->Power.pmic_address=address;
    if(!io->read_pmic(io->context,address,0x06u,&h->Power.original_enable) ||
       !io->read_pmic(io->context,address,0x23u,&h->Power.original_voltage))
        return STATUS_DEVICE_NOT_READY;
    h->Power.owned=true;h->GpuOwned=TRUE;
    if(!io->write_pmic(io->context,address,0x23u,110u) ||
       !io->write_pmic(io->context,address,0x06u,0x41u))
        return STATUS_DEVICE_NOT_READY;
    h->Power.ready=true;h->Power.stage=TG_GPU_STAGE_READY;
    h->Clock.owned=h->Clock.running=true;
    h->Clock.target_khz=h->Clock.measured_khz=TG_GPU_RENDER_KHZ;
    h->Clock.rail_uv=800000u;h->Clock.gpu_speedo=1659u;
    h->Execution.owned=h->Execution.boot_ready=h->Execution.fifo_ready=true;
    work=(struct tg_gpu_gr_work){h->Work.CpuAddress,(UINT64)h->Work.SystemPhysicalAddress.QuadPart,h->Work.Bytes};
    image=(UINT32 *)((UCHAR *)h->Work.CpuAddress+TG_GPU_GR_GOLD_OFFSET);
    memset(image,0,512);image[0xfc/4]=0x600dc0deu;
    image[0x100/4]=0xc01d0000u+e->GraphicsGeneration;
    h->Status.graphics=(struct tg_gpu_gr_context_status){.stage=9,.context_bytes=512,
        .gpcs=1,.tpcs=2,.zculls=4,.image_magic=0x600dc0deu,.image_changed_words=64};
    status=TgGpuInitializeGraphicsTemplate(e,&work,&h->Status.graphics);
    if(!NT_SUCCESS(status))return status;
    /* Simulate a void MMIO write faulting into Platform.IoStatus without
     * aborting cold bootstrap so RestartBackend returns STATUS_SUCCESS. */
    if(restart_fixture.poison_unmapped_write)
        io->write32(io->context,0x57fffffcu,0u);
    KeAcquireSpinLock(&e->Lock,&irql);
    e->UserdBar1Offset=TG_GPU_BOOT_USERD_BAR1_OFFSET;
    e->UserdBar1Ready=TRUE;h->Ready=TRUE;
    KeReleaseSpinLock(&e->Lock,irql);
    return STATUS_SUCCESS;
}
NTSTATUS TgGpuIsolateHardware(TG_GPU_HARDWARE *h)
{
    TG_GPU_CONTEXT_ENGINE *e;KIRQL irql;UINT32 clamp,reset;
    if(!h)return STATUS_INVALID_PARAMETER;
    e=h->Engine;if(!e)return STATUS_SUCCESS;
    KeAcquireSpinLock(&e->Lock,&irql);
    if(e->HardwareOwner!=h){KeReleaseSpinLock(&e->Lock,irql);return STATUS_INVALID_DEVICE_STATE;}
    if(e->QueueOwner || e->Active || e->Notification || e->Channel.referenced || e->Creating) {
        KeReleaseSpinLock(&e->Lock,irql);return STATUS_DEVICE_BUSY;
    }
    h->Ready=FALSE;e->UserdBar1Ready=FALSE;
    KeReleaseSpinLock(&e->Lock,irql);
    if(!h->Isolated) {
        if(h->Power.ready && restart_fixture.active && restart_fixture.fail_isolate_drain) {
            h->Status.restore_result=TG_GPU_POWER_MC_TIMEOUT;
            return STATUS_IO_TIMEOUT;
        }
        if(h->Power.proof_pending) {
            h->Power.owned=h->Power.proof_pending=false;
        } else if(h->Power.owned) {
            if(h->Io.release_pmic &&
               !h->Io.release_pmic(h->Io.context,h->Power.pmic_address,
                                   h->Power.original_enable,h->Power.original_voltage)) {
                h->Status.restore_result=TG_GPU_POWER_PMIC_ERROR;
                h->Power.ready=false; /* clamp/reset precede provider release */
                h->Power.release_pending=true;
                return STATUS_DEVICE_DATA_ERROR;
            }
            h->Power.owned=h->Power.ready=h->Power.release_pending=false;
        }
        h->Status.restore_result=0;
        if(h->GpuOwned) {
            clamp=h->Io.read32(h->Io.context,0x7000e6d4u);
            reset=h->Io.read32(h->Io.context,0x6000628cu);
            if(clamp==UINT32_MAX || reset==UINT32_MAX || !(clamp&1u) || !(reset&0x01000000u)) {
                tg_gpu_power_retain_for_proof(&h->Power);return STATUS_DEVICE_DATA_ERROR;
            }
        }
        h->Isolated=TRUE;
        if(h->GpuOwned) {
            KeAcquireSpinLock(&e->Lock,&irql);
            if(!++e->GraphicsGeneration)++e->GraphicsGeneration;
            KeReleaseSpinLock(&e->Lock,irql);
        }
        h->Clock.owned=h->Clock.running=false;h->Execution.owned=false;
    }
    return h->Status.restore_result?STATUS_DEVICE_DATA_ERROR:STATUS_SUCCESS;
}
/* Fixture counterpart of the step RestartAdapterHardware runs before
 * preflight: retry the release the isolation above left pending, and clear
 * the record only while clamp and reset still read back. */
NTSTATUS TgGpuResolveIsolatedHardware(TG_GPU_HARDWARE *h)
{
    UINT32 clamp,reset;
    if(!h)return STATUS_INVALID_PARAMETER;
    if(!h->Isolated || (!h->Power.owned && !h->Status.restore_result))return STATUS_SUCCESS;
    if(h->Power.owned && (h->Power.ready || !h->Power.release_pending))
        return STATUS_INVALID_DEVICE_STATE;
    clamp=h->Io.read32(h->Io.context,0x7000e6d4u);
    reset=h->Io.read32(h->Io.context,0x6000628cu);
    if(clamp==UINT32_MAX || reset==UINT32_MAX || !(clamp&1u) || !(reset&0x01000000u))
        return STATUS_DEVICE_DATA_ERROR;
    if(h->Power.owned) {
        if(h->Io.release_pmic &&
           !h->Io.release_pmic(h->Io.context,h->Power.pmic_address,
                               h->Power.original_enable,h->Power.original_voltage))
            return STATUS_DEVICE_DATA_ERROR;
        h->Power.owned=h->Power.release_pending=false;
    }
    h->Status.restore_result=0;
    return STATUS_SUCCESS;
}
NTSTATUS TgGpuStopHardware(TG_GPU_HARDWARE *h)
{
    TG_GPU_CONTEXT_ENGINE *e;KIRQL irql;NTSTATUS status;
    if(!h)return STATUS_INVALID_PARAMETER;
    e=h->Engine;if(!e)return STATUS_SUCCESS;
    status=TgGpuIsolateHardware(h);
    if(!h->Isolated || (status!=STATUS_SUCCESS && status!=STATUS_DEVICE_DATA_ERROR))return status;
    status=TgGpuFreePrivateMemory(&e->Dxgk,&h->Work);
    if(!NT_SUCCESS(status))return status;
    status=TgGpuFreePrivateMemory(&e->Dxgk,&h->Boot);
    if(!NT_SUCCESS(status))return status;
    KeAcquireSpinLock(&e->Lock,&irql);
    e->HardwareOwner=NULL;h->Engine=NULL;
    KeReleaseSpinLock(&e->Lock,irql);
    return h->Status.restore_result?STATUS_DEVICE_DATA_ERROR:STATUS_SUCCESS;
}
static __declspec(noinline) VOID TestAdapterTerminalShutdown(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_ADAPTER a;
    extern NTSTATUS TgDockFixtureStopStatus;
    memset(&a,0,sizeof(a));TgGpuInitializeContextLifetime(&a.Engine);
    a.EngineReady=TRUE;a.State=TgGpuAdapterReady;
    TgDockFixtureStopStatus=STATUS_IO_TIMEOUT;
    CHECK(TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,PowerActionShutdownOff)==STATUS_IO_TIMEOUT);
    CHECK(a.ShutdownFinal&&a.Engine.ShutdownFinal&&a.Engine.Resetting&&a.State==TgGpuAdapterSuspended);
    CHECK(TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD0,PowerActionNone)==STATUS_INVALID_DEVICE_STATE);
    TgDockFixtureStopStatus=STATUS_SUCCESS;
    static TG_GPU_TABLE_SEGMENT tables;
    static ULONG shutdown_lic_regs[T214_GPU_LIC_SIZE/4];
    static ULONG ap[TgGpuApertureCount][4];
    static const ULONG ap_bases[]={T214_GPU_REG_BASE,T214_GPU_BAR1_BASE,T214_GPU_AUX_BASE,
#define BASE(b,s) b,
        T214_GPU_EXTRA_RESOURCES(BASE)
#undef BASE
    };
    static const POWER_ACTION actions[]={PowerActionShutdown,PowerActionShutdownReset,
        PowerActionShutdownOff,PowerActionShutdownReset,PowerActionShutdown,PowerActionShutdownOff};
    const UINT pools=PoolsInUse();
    restart_driver.DeviceObject=&restart_owner_device;
    TgGpuSetPlatformDriverObject(&restart_driver);
    for(UINT scenario=0;scenario<RTL_NUMBER_OF(actions);++scenario) {
        TG_GPU_CONTEXT lost={0};UCHAR address=0;NTSTATUS status;
        memset(&a,0,sizeof(a));memset(&restart_fixture,0,sizeof(restart_fixture));
        memset(restart_gpu_regs,0,sizeof(restart_gpu_regs));
        memset(shutdown_lic_regs,0,sizeof(shutdown_lic_regs));memset(ap,0,sizeof(ap));
        bounded_shutdown_gate=NULL;bounded_shutdown_gate_waits=bounded_shutdown_gate_timeouts=0;
        restart_fixture.active=TRUE;restart_fixture.enable=0x40;restart_fixture.voltage=0x46;
        tables=(TG_GPU_TABLE_SEGMENT){.Memory={(HANDLE)98,paging_tables,
            {.QuadPart=0x94000000},sizeof(paging_tables)},.SegmentId=1};
        TgGpuInitializeContextLifetime(&a.Engine);
        CHECK(TgGpuInitializeContextEngine(&a.Engine,dxgk,&tables)==STATUS_SUCCESS);
        a.EngineReady=TRUE;a.State=TgGpuAdapterReady;a.Engine.GraphicsGeneration=1;
        CHECK(TgGpuInitializeWorkQueue(&a.Queue,&a.Engine)==STATUS_SUCCESS);a.QueueReady=TRUE;
        bounded_shutdown_gate=&a.Queue.DispatchGate;
        for(UINT i=0;i<TgGpuApertureCount;++i) {
            a.Resources.Memory[i].Type=CmResourceTypeMemory;
            a.Resources.Memory[i].u.Memory.Start.QuadPart=ap_bases[i];
            a.Resources.Memory[i].u.Memory.Length=sizeof(ap[i]);a.Resources.Mapping[i]=ap[i];
            if(ap_bases[i]==0x60006280u)ap[i][3]=0x01000000u;
            if(ap_bases[i]==0x7000e6d4u)ap[i][0]=1u;
        }
        a.Resources.Memory[TgGpuRegisters].u.Memory.Length=T214_GPU_REG_SIZE;
        a.Resources.Mapping[TgGpuRegisters]=restart_gpu_regs;
        a.Resources.Lic.u.Memory.Length=T214_GPU_LIC_SIZE;a.Resources.LicMapping=shutdown_lic_regs;
        CHECK(TgGpuOpenPlatform(&a.Platform,&a.Resources)==STATUS_SUCCESS);
        CHECK(TgGpuPlatformPreflight(&a.Platform,&address)==STATUS_SUCCESS && address==0x33);
        struct tg_gpu_pmic_request claim={address,TG_GPU_PMIC_CLAIM_RAIL,1,TG_GPU_EMC_VOTE_ABI};
        CHECK(TgGpuPlatformRequest(&a.Platform,&claim)==STATUS_SUCCESS &&
              a.Platform.EmcRailOwner && a.Platform.RailClaimed);
        a.Hardware.Engine=&a.Engine;a.Hardware.Io=TgGpuPlatformIo(&a.Platform);
        a.Hardware.Power=(struct tg_gpu_power){.owned=true,.ready=true,.stage=TG_GPU_STAGE_READY,
            .pmic_address=address,.original_enable=0x40,.original_voltage=0x46};
        a.Hardware.Ready=a.Hardware.GpuOwned=TRUE;
        a.Hardware.Clock.owned=a.Hardware.Clock.running=true;a.Hardware.Execution.owned=true;
        a.Engine.HardwareOwner=&a.Hardware;a.Engine.UserdBar1Ready=TRUE;
        lost.Flags.VirtualAddressing=1;lost.Root.Valid=TRUE;lost.RootStatus=STATUS_SUCCESS;
        lost.GraphicsGeneration=1;InsertTailList(&a.Engine.Contexts,&lost.Link);
        restart_gpu_regs[0x100/4]=0u;restart_gpu_regs[0x2140/4]=0x40000001u;
        restart_gpu_regs[0x4010c/4]=0x01000010u;restart_gpu_regs[0x640/4]=0x40u;
        restart_gpu_regs[0x140/4]=0u;
        TgTestFaultLic(shutdown_lic_regs,FALSE,FALSE);
        shutdown_lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
        shutdown_lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
        CHECK(TgGpuArmFaultIsr(&a.Engine.FaultIsr,&a.Engine.Dxgk,
              restart_gpu_regs,shutdown_lic_regs)==STATUS_SUCCESS);
        CHECK(TgGpuStartWorker(&a.Worker,&a.Queue,&a.Hardware)==STATUS_SUCCESS);
        /* Native adapters retain the old recoverable-transition rejection. */
        const POWER_ACTION recoverable[]={PowerActionSleep,PowerActionHibernate,PowerActionNone};
        for(UINT i=0;i<RTL_NUMBER_OF(recoverable);++i)
            CHECK(TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,
                  recoverable[i])==STATUS_NOT_SUPPORTED && a.State==TgGpuAdapterReady &&
                  !a.ShutdownFinal && a.Engine.FaultIsr.Armed==1 && a.Worker.Thread &&
                  !restart_fixture.releases);
        if(scenario==3)restart_fixture.release_status=STATUS_IO_DEVICE_ERROR;
        if(scenario==4) {
            KIRQL old;
            restart_gpu_regs[0x100/4]=TG_GPU_MC_STALL_PFIFO;
            old=level;level=3;in_sync=TRUE;
            CHECK(TgGpuServiceFaultIsr(&a.Engine.FaultIsr,&a.Engine.Dxgk));
            in_sync=FALSE;level=old;
            old=level;level=DISPATCH_LEVEL;TgGpuDdiDpcRoutine(&a.Engine);level=old;
            CHECK(TgGpuServiceDeferredFault(&a.Engine));
            CHECK(a.Engine.FaultIsr.Faulted==1 && a.Engine.RecoveryPending &&
                  a.Engine.RecoveryNotified && a.Queue.Paused);
            a.Queue.Failure=STATUS_IO_TIMEOUT;
        }
        if(scenario==5) {
            a.Queue.DispatchGate.Header.SignalState=0;
        }
        const UINT recovery_before=recovery_records,recovery_irq_before=recovery_interrupts;
        const UINT null_waits_before=null_timeout_on_owned_gate;
        status=TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,actions[scenario]);
        if(scenario==5) {
            CHECK(status==STATUS_DEVICE_BUSY && bounded_shutdown_gate_waits==1 &&
                  bounded_shutdown_gate_timeouts==1 && null_timeout_on_owned_gate==null_waits_before);
            CHECK(a.ShutdownFinal && a.State==TgGpuAdapterSuspended && !a.Engine.FaultIsr.Armed &&
                  !a.Worker.Thread && a.Queue.Engine==&a.Engine && !a.Hardware.Isolated &&
                  a.Hardware.Power.ready && !restart_fixture.releases);
            CHECK(TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD0,
                  PowerActionNone)==STATUS_INVALID_DEVICE_STATE);
            a.Queue.DispatchGate.Header.SignalState=1;
            status=TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,actions[scenario]);
            CHECK(bounded_shutdown_gate_waits==2 && bounded_shutdown_gate_timeouts==1);
        }
        CHECK(status==STATUS_SUCCESS && a.ShutdownFinal && a.State==TgGpuAdapterSuspended &&
              a.Engine.Resetting && !a.QueueReady && !a.Queue.Engine && !a.Engine.QueueOwner &&
              a.Queue.Paused && !a.Worker.Thread && !a.Engine.FaultIsr.Armed &&
              a.Hardware.Isolated && !a.Hardware.Ready && !a.Hardware.Clock.owned &&
              !a.Hardware.Execution.owned && !a.Engine.UserdBar1Ready &&
              a.Engine.GraphicsGeneration==2 && !lost.Root.Valid &&
              lost.RootStatus==STATUS_DEVICE_NOT_READY && restart_fixture.releases==1 &&
              recovery_records==recovery_before && recovery_interrupts==recovery_irq_before &&
              null_timeout_on_owned_gate==null_waits_before);
        if(scenario==3)
            CHECK(a.Hardware.Power.owned && !a.Hardware.Power.ready &&
                  (a.Hardware.Status.restore_result&0xffffu)==TG_GPU_POWER_PMIC_ERROR);
        else CHECK(!a.Hardware.Power.owned && !a.Hardware.Power.ready);
        if(scenario==4)
            CHECK(a.Engine.FaultIsr.Faulted==1 && a.Engine.RecoveryPending);
        /* Neither D0 nor a direct scheduler restart/reset/SetRootPageTable may revive native roots. */
        CHECK(a.Engine.ShutdownFinal);
        CHECK(TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD0,
              PowerActionNone)==STATUS_INVALID_DEVICE_STATE);
        CHECK(TgGpuRestartAdapterHardware(&a)==STATUS_INVALID_DEVICE_STATE &&
              TgGpuDdiResetFromTimeout(&a)==STATUS_INVALID_DEVICE_STATE &&
              TgGpuDdiRestartFromTimeout(&a)==STATUS_INVALID_DEVICE_STATE &&
              !restart_fixture.fw_loads && !restart_fixture.fw_frees && !a.Engine.FaultIsr.Armed);
        {
            DXGKARG_SETROOTPAGETABLE late_root={.hContext=&lost,.Address={1,0,0},
                .NumEntries=TG_GPU_TABLE_ENTRIES};
            TgGpuDdiSetRootPageTable(&a.Engine,&late_root);
            CHECK(!lost.Root.Valid && lost.RootStatus==STATUS_DEVICE_NOT_READY);
        }
        CHECK(TgGpuSetAdapterPowerState(&a,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,
              actions[scenario])==STATUS_SUCCESS && a.Engine.GraphicsGeneration==2 &&
              restart_fixture.releases==1 && !a.Engine.FaultIsr.Armed);
        if(scenario==3) {
            BOOLEAN isolated=FALSE;UCHAR owed=0;
            CHECK(TgGpuQueryUnresolvedRail(&isolated,&owed,NULL,NULL) && isolated && owed==address);
            restart_fixture.release_status=STATUS_SUCCESS;
            CHECK(TgGpuPlatformAbandonRail(&a.Platform,address)==STATUS_SUCCESS &&
                  restart_fixture.releases==2 && !TgGpuQueryUnresolvedRail(NULL,NULL,NULL,NULL));
        }
        CHECK(!TgGpuQueryUnresolvedRail(NULL,NULL,NULL,NULL));
        RemoveEntryList(&lost.Link);
        status=TgGpuStopHardware(&a.Hardware);
        CHECK(status==(scenario==3?STATUS_DEVICE_DATA_ERROR:STATUS_SUCCESS) &&
              !a.Hardware.Engine && !a.Engine.HardwareOwner);
        CHECK(TgGpuStopContextEngine(&a.Engine)==STATUS_SUCCESS);
        CHECK(TgGpuClosePlatform(&a.Platform)==STATUS_SUCCESS);
        CHECK(!restart_fixture.file_refs && !restart_fixture.owner_refs && !restart_fixture.live_irps &&
              restart_fixture.threads_started==1 && restart_fixture.threads_joined==1 &&
              restart_fixture.threads_closed==1 && PoolsInUse()==pools);
        restart_fixture.active=FALSE;
    }
    bounded_shutdown_gate=NULL;TgGpuSetPlatformDriverObject(NULL);
}
static __declspec(noinline) VOID TestAdapterRestartFromTimeout(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_ADAPTER a;
    static TG_GPU_RESOURCES res;
    static ULONG regs[TgGpuApertureCount][4],lic_regs[T214_GPU_LIC_SIZE/4];
    static const ULONG aperture_bases[]={T214_GPU_REG_BASE,T214_GPU_BAR1_BASE,T214_GPU_AUX_BASE,
#define BASE(b,s) b,
        T214_GPU_EXTRA_RESOURCES(BASE)
#undef BASE
    };
    DRIVER_INITIALIZATION_DATA ddi={0};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100,.Flags.SystemProcess=1};
    DXGKARG_CREATEDEVICE sys_dev={.hDevice=(HANDLE)101};
    DXGKARG_CREATECONTEXT sys_create={.hContext=(HANDLE)102,.EngineAffinity=1,
        .Flags={.SystemContext=1,.VirtualAddressing=1}};
    DXGKARG_CREATECONTEXT app_create={.hContext=(HANDLE)103,.EngineAffinity=1,
        .Flags={.VirtualAddressing=1}};
    DXGKARG_SETROOTPAGETABLE root={.Address={1,0,0},.NumEntries=TG_GPU_TABLE_ENTRIES};
    UINT pools=PoolsInUse();
    BOOLEAN savedTdr=tdr_trace_enabled;TG_GPU_CONTEXT_ENGINE *savedTrace=trace_engine;

    memset(&a,0,sizeof(a));memset(&res,0,sizeof(res));
    memset(regs,0,sizeof(regs));memset(lic_regs,0,sizeof(lic_regs));
    memset(&restart_fixture,0,sizeof(restart_fixture));
    memset(paging_tables,0,sizeof(paging_tables));
    for(UINT i=0;i<TgGpuApertureCount;++i) {
        res.Memory[i].Type=CmResourceTypeMemory;
        res.Memory[i].u.Memory.Start.QuadPart=aperture_bases[i];
        res.Memory[i].u.Memory.Length=sizeof(regs[i]);
        res.Mapping[i]=regs[i];
        if(aperture_bases[i]==0x60006280u)regs[i][3]=0x01000000u; /* CAR_RESET_X: GPU_GATE */
        if(aperture_bases[i]==0x7000e6d4u)regs[i][0]=1u;          /* PMC_GPU_CLAMP: clamped */
    }
    res.LicMapping=lic_regs;

    restart_driver.DeviceObject=&restart_owner_device;
    restart_fixture.active=TRUE;
    restart_fixture.enable=0x40;
    restart_fixture.voltage=0x46;
    TgGpuSetPlatformDriverObject(&restart_driver);

    RtlZeroMemory(&a.Tables,sizeof(a.Tables));
    a.Tables.Memory=(TG_GPU_PRIVATE_MEMORY){(HANDLE)99,paging_tables,{.QuadPart=0x94000000},sizeof(paging_tables)};
    a.Tables.SegmentId=1;
    TgGpuInitializeContextLifetime(&a.Engine);
    CHECK(TgGpuInitializeContextEngine(&a.Engine,dxgk,&a.Tables)==STATUS_SUCCESS);
    TestGraphicsTemplate(&a.Engine);
    a.EngineReady=TRUE;a.State=TgGpuAdapterReady;
    CHECK(TgGpuOpenPlatform(&a.Platform,&res)==STATUS_SUCCESS);
    TgGpuRegisterContextDdis(&ddi);
    CHECK(ddi.DxgkDdiCreateProcess(&a.Engine,&process)==STATUS_SUCCESS);
    sys_dev.hKmdProcess=process.hKmdProcess;
    CHECK(ddi.DxgkDdiCreateDevice(&a.Engine,&sys_dev)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiCreateContext(sys_dev.hDevice,&sys_create)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiCreateContext(sys_dev.hDevice,&app_create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *system=sys_create.hContext,*app=app_create.hContext;
    root.hContext=system;ddi.DxgkDdiSetRootPageTable(&a.Engine,&root);
    root.hContext=app;ddi.DxgkDdiSetRootPageTable(&a.Engine,&root);
    app->GraphicsGeneration=1;

    /* Invalid state guards must not touch Platform.IoStatus. */
    CHECK(TgGpuDdiRestartFromTimeout(NULL)==STATUS_INVALID_DEVICE_STATE);
    a.Platform.IoStatus=STATUS_IO_TIMEOUT;
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_INVALID_DEVICE_STATE);
    CHECK(TgGpuRestartAdapterHardware(&a)==STATUS_INVALID_DEVICE_STATE &&
          a.Platform.IoStatus==STATUS_IO_TIMEOUT);

    /* Cold-start baseline before injecting faulted TDR epoch. */
    a.Platform.IoStatus=STATUS_SUCCESS;
    {
        UCHAR addr=0;struct tg_gpu_gr_payload fw={0};struct tg_gpu_power_io io;
        CHECK(TgGpuPlatformPreflight(&a.Platform,&addr)==STATUS_SUCCESS && addr==0x33);
        io=TgGpuPlatformIo(&a.Platform);
        CHECK(TgGpuFreePrivateMemory(&a.Engine.Dxgk,&a.Engine.Graphics.Memory)==STATUS_SUCCESS);
        a.Engine.Graphics.ImageBytes=0;
        CHECK(TgGpuStartHardware(&a.Hardware,&a.Engine,&io,addr,&fw)==STATUS_SUCCESS);
        CHECK(TgGpuInitializeWorkQueue(&a.Queue,&a.Engine)==STATUS_SUCCESS);
        CHECK(TgGpuStartWorker(&a.Worker,&a.Queue,&a.Hardware)==STATUS_SUCCESS);
        a.QueueReady=TRUE;
    }

    /* 1. Poison Platform.IoStatus via a real failed PMIC read before TDR.
     *    TgGpuRestartAdapterHardware must clear the stale IoStatus and recover. */
    {
        UINT8 v=0;struct tg_gpu_power_io io=TgGpuPlatformIo(&a.Platform);
        restart_fixture.pmic_read_status=STATUS_IO_TIMEOUT;
        CHECK(!io.read_pmic(io.context,0x33u,0x23u,&v) && a.Platform.IoStatus==STATUS_IO_TIMEOUT);
        restart_fixture.pmic_read_status=STATUS_SUCCESS;
    }
    a.Engine.LastCompletedFence=30;a.Engine.LastSubmittedFence=34;a.Engine.SubmittedFenceValid=TRUE;
    tdr_trace_enabled=TRUE;trace_engine=&a.Engine;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS);
    CHECK(a.State==TgGpuAdapterResetting && !a.QueueReady && a.Engine.Resetting &&
          a.Hardware.Isolated && !a.Worker.Thread && a.Engine.LastCompletedFence==34);
    CHECK(a.Platform.IoStatus==STATUS_IO_TIMEOUT); /* still poisoned entering RestartFromTimeout */
    CHECK(system->Root.Valid && !app->Root.Valid);

    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_SUCCESS);
    CHECK(a.Platform.IoStatus==STATUS_SUCCESS && a.State==TgGpuAdapterReady && a.QueueReady);
    CHECK(!a.Engine.Resetting && !a.Engine.RecoveryPending && a.Worker.Thread==(HANDLE)0x777);
    CHECK(a.Hardware.Ready && a.Hardware.Power.owned && a.Platform.RailClaimed);
    CHECK(a.Hardware.Dvfs.Configured==1 && restart_fixture.fw_loads==restart_fixture.fw_frees);
    PrepareSystemPagingImage(&a.Engine,system,0xc01d0000u+2u);

    /* 2. Preflight, firmware load, and worker-thread creation failures unwind cleanly. */
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS);
    restart_fixture.preflight_status=STATUS_ACCESS_DENIED;
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_ACCESS_DENIED &&
          a.Platform.IoStatus==STATUS_ACCESS_DENIED && !a.Platform.RailClaimed);
    CHECK(a.Engine.DiagRestartSite==TgGpuRestartPreflight && a.Engine.DiagRestartStatus==STATUS_ACCESS_DENIED);
    restart_fixture.preflight_status=STATUS_SUCCESS;

    ULONG releases_before=restart_fixture.releases;
    restart_fixture.fw_status=STATUS_OBJECT_NAME_NOT_FOUND;
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_OBJECT_NAME_NOT_FOUND);
    CHECK(a.Engine.DiagRestartSite==TgGpuRestartFirmware && a.Engine.DiagRestartStatus==STATUS_OBJECT_NAME_NOT_FOUND);
    restart_fixture.fw_status=STATUS_SUCCESS;
    CHECK(a.State==TgGpuAdapterResetting && !a.QueueReady && a.Engine.Resetting &&
          a.Hardware.Isolated && !a.Worker.Thread && !a.Hardware.Power.owned &&
          !a.Platform.RailClaimed && restart_fixture.releases==releases_before+1);

    releases_before=restart_fixture.releases;
    restart_fixture.thread_status=STATUS_INSUFFICIENT_RESOURCES;
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(a.Engine.DiagRestartSite==TgGpuRestartStartWorker &&
          a.Engine.DiagRestartStatus==STATUS_INSUFFICIENT_RESOURCES && !a.Engine.DiagRestartCleanup);
    restart_fixture.thread_status=STATUS_SUCCESS;
    CHECK(a.State==TgGpuAdapterResetting && !a.QueueReady && a.Engine.Resetting &&
          a.Hardware.Isolated && !a.Worker.Thread && !a.Hardware.Power.owned &&
          !a.Platform.RailClaimed && restart_fixture.releases==releases_before+1);

    /* 3. AB06 atomic restart: if Platform.IoStatus latched an unmapped write error
     *    during cold StartHardware, RestartBackendEx must roll back BEFORE starting
     *    the worker or opening admission (0 wasted worker launches/joins)! */
    restart_fixture.poison_unmapped_write=TRUE;
    ULONG joins_before=restart_fixture.threads_joined;
    releases_before=restart_fixture.releases;
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_DEVICE_CONFIGURATION_ERROR);
    restart_fixture.poison_unmapped_write=FALSE;
    CHECK(a.State==TgGpuAdapterResetting && !a.QueueReady && !a.Queue.Engine && !a.Engine.QueueOwner);
    CHECK(!a.Worker.Thread && restart_fixture.threads_joined==joins_before &&
          restart_fixture.threads_closed==restart_fixture.threads_joined);
    CHECK(a.Engine.Resetting && a.Engine.RecoveryPending && !a.Engine.UserdBar1Ready);
    CHECK(a.Hardware.Isolated && !a.Hardware.Ready && !a.Hardware.Power.owned &&
          !a.Hardware.Dvfs.Configured && !a.Platform.RailClaimed &&
          restart_fixture.releases==releases_before+1);
    CHECK(system->Root.Valid);

    /* Immediate retry after rollback must succeed cleanly without wedging. */
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_SUCCESS);
    CHECK(a.State==TgGpuAdapterReady && a.QueueReady && a.Platform.IoStatus==STATUS_SUCCESS &&
          !a.Engine.Resetting && a.Worker.Thread==(HANDLE)0x777 && a.Platform.RailClaimed);

    /* 4. Rollback failure propagation: if hardware drain times out during rollback,
     *    worker/queue stop, the primary status survives, and the live rail is retained. */
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS);
    restart_fixture.poison_unmapped_write=TRUE;
    restart_fixture.fail_isolate_drain=TRUE;
    releases_before=restart_fixture.releases;
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(a.Engine.DiagRestartSite==TgGpuRestartIoStatus &&
          a.Engine.DiagRestartStatus==STATUS_DEVICE_CONFIGURATION_ERROR &&
          a.Engine.DiagRestartCleanup==STATUS_IO_TIMEOUT && !a.Hardware.Dvfs.Configured);
    CHECK(a.State==TgGpuAdapterResetting && !a.QueueReady && !a.Worker.Thread &&
          a.Engine.Resetting && !a.Hardware.Isolated && a.Hardware.Power.owned &&
          a.Platform.RailClaimed && restart_fixture.releases==releases_before);
    restart_fixture.poison_unmapped_write=FALSE;
    restart_fixture.fail_isolate_drain=FALSE;
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS && a.Hardware.Isolated && !a.Hardware.Power.owned);
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_SUCCESS && a.State==TgGpuAdapterReady);

    /* 4b. The rail provider cannot fail a reset whose clamp and reset were
     *     read back. The reset succeeds with the claim named on its return
     *     event and resident words; RestartFromTimeout is refused, before any
     *     preflight claim or firmware load, until a retried release succeeds. */
    {
        const ULONG claims_before=restart_fixture.claims,loads_before=restart_fixture.fw_loads;
        releases_before=restart_fixture.releases;
        restart_fixture.release_status=STATUS_IO_DEVICE_ERROR;
        CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS);
        CHECK(a.Engine.DiagResetSite==TgGpuResetSiteDeferredRail &&
              a.Engine.DiagResetStatus==STATUS_DEVICE_DATA_ERROR &&
              tdr_record.Operation==TgGpuTdrResetAdapter && tdr_record.Phase==1 &&
              tdr_record.Status==STATUS_SUCCESS && (tdr_record.Flags&TgGpuTdrResetSiteValid) &&
              tdr_record.Result==TgGpuResetSiteDeferredRail);
        CHECK(a.State==TgGpuAdapterResetting && !a.QueueReady && !a.Worker.Thread &&
              a.Hardware.Isolated && a.Hardware.Power.owned && !a.Hardware.Power.ready &&
              a.Hardware.Power.release_pending && a.Platform.RailClaimed &&
              restart_fixture.releases==releases_before+1);
        CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_DEVICE_DATA_ERROR);
        CHECK(a.Engine.DiagRestartSite==TgGpuRestartRestoreResult &&
              a.Engine.DiagRestartStatus==STATUS_DEVICE_DATA_ERROR &&
              a.State==TgGpuAdapterResetting && a.Hardware.Isolated && a.Hardware.Power.owned &&
              a.Platform.RailClaimed && restart_fixture.releases==releases_before+2 &&
              restart_fixture.claims==claims_before && restart_fixture.fw_loads==loads_before);
        restart_fixture.release_status=STATUS_SUCCESS;
        CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_SUCCESS && a.State==TgGpuAdapterReady &&
              a.QueueReady && a.Platform.IoStatus==STATUS_SUCCESS && a.Hardware.Ready &&
              a.Hardware.Power.owned && !a.Hardware.Power.release_pending &&
              a.Platform.RailClaimed && restart_fixture.releases==releases_before+3 &&
              restart_fixture.claims==claims_before+1);
        CHECK(!a.Engine.DiagRestartSite && !a.Engine.DiagRestartStatus);
    }

    /* 5. Suspended PagingOnly D0 wake rollback preserves non-system roots too. */
    a.Engine.PagingOnly=TRUE;
    root.hContext=app;ddi.DxgkDdiSetRootPageTable(&a.Engine,&root);
    CHECK(app->Root.Valid);
    CHECK(TgGpuSuspendBackend(&a.Engine,&a.Queue,&a.Hardware,&a.Worker)==STATUS_SUCCESS);
    a.State=TgGpuAdapterSuspended;a.QueueReady=FALSE;
    restart_fixture.poison_unmapped_write=TRUE;
    CHECK(TgGpuRestartAdapterHardware(&a)==STATUS_DEVICE_CONFIGURATION_ERROR);
    restart_fixture.poison_unmapped_write=FALSE;
    CHECK(a.State==TgGpuAdapterSuspended && !a.QueueReady && !a.Worker.Thread &&
          a.Engine.Resetting && a.Hardware.Isolated && app->Root.Valid && system->Root.Valid);
    CHECK(TgGpuRestartAdapterHardware(&a)==STATUS_SUCCESS && a.State==TgGpuAdapterReady && app->Root.Valid);
    a.Engine.PagingOnly=FALSE;

    /* A real PRIV_RING source already pending at cold arm. Deliver it while
     * the worker is being started, before AB06 opens scheduler admission. */
    CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS);
    res.Mapping[TgGpuRegisters]=restart_gpu_regs;
    res.Memory[TgGpuRegisters].u.Memory.Length=sizeof(restart_gpu_regs);
    res.Lic.u.Memory.Length=sizeof(lic_regs);
    a.Resources=res;
    memset(restart_gpu_regs,0,sizeof(restart_gpu_regs));
    TgTestFaultLic(lic_regs,FALSE,FALSE);
    restart_gpu_regs[TG_GPU_PMC_INTR_0/4]=TG_GPU_MC_STALL_PRIV_RING;
    for(UINT pass=0;pass<2;++pass) {
        restart_fixture.irq_at_worker_start=TRUE;
        restart_fixture.fail_restart_disarm=pass!=0;
        CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_DEVICE_DATA_ERROR);
        CHECK(a.Engine.DiagRestartSite==TgGpuRestartEpochUnhealthy &&
              a.Engine.DiagRestartStatus==STATUS_DEVICE_DATA_ERROR &&
              a.Engine.DiagRestartPmcSampled && a.Engine.DiagRestartPmcIntr==TG_GPU_MC_STALL_PRIV_RING &&
              a.Engine.Resetting && a.Engine.RecoveryPending && !a.Hardware.Dvfs.Configured);
        CHECK(a.Engine.DiagRestartCleanup==(pass?STATUS_UNSUCCESSFUL:STATUS_SUCCESS));
        CHECK(restart_gpu_regs[TG_GPU_PMC_INTR_0/4]==TG_GPU_MC_STALL_PRIV_RING);
        fail_sync=FALSE;
        CHECK(TgGpuDdiResetFromTimeout(&a)==STATUS_SUCCESS);
    }
    restart_fixture.irq_at_worker_start=restart_fixture.fail_restart_disarm=FALSE;
    restart_gpu_regs[TG_GPU_PMC_INTR_0/4]=0;
    CHECK(TgGpuDdiRestartFromTimeout(&a)==STATUS_SUCCESS && !a.Engine.DiagRestartSite &&
          !a.Engine.DiagRestartCleanup && a.Engine.DiagRestartPmcSampled && !a.Engine.DiagRestartPmcIntr);
    CHECK(TgGpuDisarmFaultIsr(&a.Engine.FaultIsr,&a.Engine.Dxgk,TRUE)==STATUS_SUCCESS);
    TgTestFaultLic(NULL,FALSE,FALSE);

    /* Teardown and leak verification. */
    tdr_trace_enabled=savedTdr;trace_engine=savedTrace;
    CHECK(TgGpuResetBackend(&a.Engine,&a.Queue,&a.Hardware,&a.Worker)==STATUS_SUCCESS);
    CHECK(TgGpuStopHardware(&a.Hardware)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyContext(app)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyContext(system)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyDevice(sys_dev.hDevice)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyProcess(&a.Engine,process.hKmdProcess)==STATUS_SUCCESS);
    CHECK(TgGpuStopContextEngine(&a.Engine)==STATUS_SUCCESS);
    CHECK(TgGpuClosePlatform(&a.Platform)==STATUS_SUCCESS);
    TgGpuSetPlatformDriverObject(NULL);
    CHECK(!restart_fixture.boot_used && !restart_fixture.work_used &&
          !restart_fixture.file_refs && !restart_fixture.owner_refs && !restart_fixture.live_irps &&
          restart_fixture.fw_loads==restart_fixture.fw_frees &&
          restart_fixture.threads_started==restart_fixture.threads_closed &&
          PoolsInUse()==pools);
    for(UINT i=0;i<64;++i)CHECK(!memory_used[i]);
    for(UINT i=0;i<4;++i)CHECK(!graphics_used[i]);
    restart_fixture.active=FALSE;
}
static __declspec(noinline) VOID TestContextCacheReinitialize(const DXGKRNL_INTERFACE *dxgk,
    TG_GPU_TABLE_SEGMENT *tables)
{
    static TG_GPU_CONTEXT_ENGINE e;
    TG_GPU_RECOVERY_EVENT record={.Version=1,.Source=TgGpuRecoveryWorker,.SubmissionFence=31};
    TG_GPU_DEBUG_REPORT report;UINT pools=PoolsInUse();
    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,tables)==STATUS_SUCCESS);
    TgGpuCacheRecovery(&e.DebugCache,&record);
    CHECK(e.DebugCache.RecoverySequence==2);
    CHECK(TgGpuStopContextEngine(&e)==STATUS_SUCCESS);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,tables)==STATUS_SUCCESS);
    CHECK(e.DebugCache.RecoverySequence==3);
    CHECK(TgGpuCopyDebugReport(&e.DebugCache,0,0x117,&report,sizeof(report))==STATUS_SUCCESS &&
        report.Flags==TgGpuDebugRecoveryBusy && !report.Recovery.Version);
    record.SubmissionFence=32;TgGpuCacheRecovery(&e.DebugCache,&record);
    CHECK(e.DebugCache.RecoverySequence==4);
    CHECK(TgGpuCopyDebugReport(&e.DebugCache,0,0x117,&report,sizeof(report))==STATUS_SUCCESS &&
        report.Flags==TgGpuDebugRecoveryValid && report.Recovery.SubmissionFence==32);
    CHECK(TgGpuStopContextEngine(&e)==STATUS_SUCCESS && PoolsInUse()==pools);
}
static void TestStoppedContextLists(TG_GPU_ADAPTER *a,DRIVER_INITIALIZATION_DATA *d)
{
    TG_GPU_CONTEXT_ENGINE *e=&a->Engine;
    LIST_ENTRY *heads[]={&e->Processes,&e->Devices,&e->Contexts};
    DXGKARG_SETROOTPAGETABLE root={.hContext=a,.NumEntries=TG_GPU_TABLE_ENTRIES};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100};
    CHECK(e->Stopping);
    for(UINT i=0;i<RTL_NUMBER_OF(heads);++i)
        CHECK(heads[i]->Flink==heads[i] && heads[i]->Blink==heads[i]);
    d->DxgkDdiSetRootPageTable(a,&root);
    CHECK(!TgGpuIsGdiContext(e,root.hContext));
    CHECK(d->DxgkDdiCreateProcess(a,&process)==STATUS_DEVICE_NOT_READY && !process.hKmdProcess);
}

static void TestAdapterCallbackSizes(const DXGKRNL_INTERFACE *callbacks)
{
    const ULONG v24=DXGKDDI_INTERFACE_VERSION_WDDM2_4,v25=DXGKDDI_INTERFACE_VERSION_WDDM2_5;
    const ULONG v26=DXGKDDI_INTERFACE_VERSION_WDDM2_6,full=sizeof(*callbacks);
    const ULONG required=RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE,DxgkCbFreeContiguousMemory);
    const ULONG v24bytes=RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE,DxgkCbReportDiagnostic);
    const ULONG v25bytes=RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE,DxgkCbSignalEvent);
    const struct { ULONG version,advertised,available,copied; } cases[]={
        {v26,full,full,full},
        {v24,required,required,required},
        {v26,required+1,required+sizeof(PVOID),required},
        {v24,full,full,v24bytes},
        {v25,full,full,v25bytes},
        {v26+1,full+sizeof(PVOID),full,full},
        {v26,required-sizeof(PVOID),required-sizeof(PVOID),0},
        {v26,sizeof(ULONG),sizeof(PVOID),0},
        {DXGKDDI_INTERFACE_VERSION_WDDM2_3,full,full,0},
    };
    DXGK_START_INFO start={0};
    TG_GPU_ADAPTER *a=NULL;
    UCHAR *pages=VirtualAlloc(NULL,2*PAGE_SIZE,MEM_RESERVE,PAGE_NOACCESS);
    CHECK(pages && VirtualAlloc(pages,PAGE_SIZE,MEM_COMMIT,PAGE_READWRITE)==pages);
    CHECK(TgGpuDdiAddDevice((PDEVICE_OBJECT)1,(PVOID *)&a)==STATUS_SUCCESS);
    for(UINT i=0;i<RTL_NUMBER_OF(cases);++i) {
        DXGKRNL_INTERFACE supplied=*callbacks;
        supplied.Version=cases[i].version;supplied.Size=cases[i].advertised;
        supplied.DxgkCbAllocatePagesForMdl=(DXGKCB_ALLOCATEPAGESFORMDL)(ULONG_PTR)1;
        supplied.DxgkCbReportDiagnostic=(DXGKCB_REPORT_DIAGNOSTIC)(ULONG_PTR)2;
        supplied.DxgkCbSignalEvent=(DXGKCB_SIGNALEVENT)(ULONG_PTR)3;
        supplied.DxgkCbSaveMemoryForHotUpdate=(DXGKCB_SAVEMEMORYFORHOTUPDATE)(ULONG_PTR)4;
        /* A read beyond the actual OS prefix crosses into an uncommitted page. */
        PVOID input=pages+PAGE_SIZE-cases[i].available;
        memcpy(input,&supplied,cases[i].available);
        ULONG sources=5,children=6;
        ResourceList(TRUE);
        NTSTATUS status=TgGpuDdiStartDevice(a,&start,input,&sources,&children);
        if(cases[i].copied) {
            CHECK(status==STATUS_SUCCESS && !sources && !children);
            memset(input,0,cases[i].available);
            supplied.Size=cases[i].copied;
            CHECK(!memcmp(&a->Engine.Dxgk,&supplied,supplied.Size));
            for(UINT j=supplied.Size;j<full;++j)CHECK(!((UCHAR *)&a->Engine.Dxgk)[j]);
            CHECK(TgGpuDdiStopDevice(a)==STATUS_SUCCESS);
        } else {
            CHECK(status==STATUS_INVALID_PARAMETER && sources==5 && children==6);
        }
        CHECK(a->State==TgGpuAdapterAdded && !resource_live && !adapter_table_used);
    }
    DXGKRNL_INTERFACE missing=*callbacks;
    ULONG sources=5,children=6;
    missing.DxgkCbFreeContiguousMemory=NULL;
    CHECK(TgGpuDdiStartDevice(a,&start,&missing,&sources,&children)==STATUS_INVALID_PARAMETER);
    missing=*callbacks;missing.DxgkCbAcquireHandleData=NULL;
    CHECK(TgGpuDdiStartDevice(a,&start,&missing,&sources,&children)==STATUS_INVALID_PARAMETER);
    CHECK(sources==5 && children==6 && !resource_live && !adapter_table_used);
    CHECK(TgGpuDdiRemoveDevice(a)==STATUS_SUCCESS);
    CHECK(VirtualFree(pages,0,MEM_RELEASE));
}

static __declspec(noinline) void TestAdapterLifecycle(const DXGKRNL_INTERFACE *callbacks)
{
    DXGKRNL_INTERFACE dxgk=*callbacks;DRIVER_INITIALIZATION_DATA d={0};
    DXGK_START_INFO start={.RequiredDmaQueueEntry=32,.AdapterLuid={0x12345678,-3}};
    TG_GPU_ADAPTER *a=NULL;ULONG sources=5,children=6;UINT before=hw.reads+hw.writes;
    dxgk.Size=sizeof(dxgk);dxgk.DxgkCbGetDeviceInformation=ResourceInfo;
    dxgk.DxgkCbMapMemory=ResourceMap;dxgk.DxgkCbUnmapMemory=ResourceUnmap;
    TgGpuRegisterAdapterDdis(&d);
    CHECK(d.DxgkDdiAddDevice==TgGpuDdiAddDevice && d.DxgkDdiStartDevice==TgGpuDdiStartDevice);
    CHECK(d.DxgkDdiStopDevice==TgGpuDdiStopDevice && d.DxgkDdiRemoveDevice==TgGpuDdiRemoveDevice);
    CHECK(d.DxgkDdiResetEngine && d.DxgkDdiQueryEngineStatus &&
          d.DxgkDdiQueryDependentEngineGroup && d.DxgkDdiCollectDbgInfo);
    CHECK(d.DxgkDdiSubmitCommandVirtual==TgGpuDdiSubmitCommandVirtual && d.DxgkDdiInterruptRoutine==NULL);
    CHECK(!d.DxgkDdiRender && !d.DxgkDdiPatch && !d.DxgkDdiSubmitCommand && !d.DxgkDdiPresent);
    TgGpuRegisterDisplaySubmissionDdis(&d);
    CHECK(d.DxgkDdiRender && d.DxgkDdiPatch && d.DxgkDdiSubmitCommand && d.DxgkDdiPresent &&
          d.DxgkDdiSubmitCommandVirtual==TgGpuDdiSubmitCommandVirtual &&
          d.DxgkDdiQueryCurrentFence==TgGpuDdiQueryCurrentFence);
    DXGKARG_PRESENT flip={.Flags.Flip=1};
    CHECK(d.DxgkDdiPresent((HANDLE)1,&flip)==STATUS_SUCCESS);
    flip.pDmaBuffer=(PVOID)1;
    CHECK(d.DxgkDdiPresent((HANDLE)1,&flip)==STATUS_NOT_SUPPORTED);
    flip.pDmaBuffer=NULL;flip.Flags.Rotate=1;
    CHECK(d.DxgkDdiPresent((HANDLE)1,&flip)==STATUS_NOT_SUPPORTED);
    flip.Flags.Rotate=0;
    CHECK(d.DxgkDdiPresent((HANDLE)1,&flip)==STATUS_SUCCESS);
    DXGKARG_PATCH patch={0};
    CHECK(d.DxgkDdiPatch((HANDLE)1,&patch)==STATUS_SUCCESS);
    patch.PatchLocationListSubmissionLength=1;
    CHECK(d.DxgkDdiPatch((HANDLE)1,&patch)==STATUS_SUCCESS);
    CHECK(d.DxgkDdiAddDevice(NULL,(PVOID *)&a)==STATUS_INVALID_PARAMETER && !a);
    fail_pool=TRUE;
    CHECK(d.DxgkDdiAddDevice((PDEVICE_OBJECT)1,(PVOID *)&a)==STATUS_NO_MEMORY && !a);
    fail_pool=FALSE;
    CHECK(NT_SUCCESS(d.DxgkDdiAddDevice((PDEVICE_OBJECT)1,(PVOID *)&a)));
    CHECK(a && a->PhysicalDevice==(PDEVICE_OBJECT)1 && a->State==TgGpuAdapterAdded);
    published_context_lock=&a->Engine.Lock;
    TestStoppedContextLists(a,&d);
    TestDebugReport(a,&d);
    const DXGK_WDDMDEVICECAPSIN caps_in={.DxgkrnlInterfaceVersion=DXGKDDI_INTERFACE_VERSION};
    DXGK_WDDMDEVICECAPS caps={0};
    DXGKARG_QUERYADAPTERINFO query={
        .Type=DXGKQAITYPE_WDDMDEVICECAPS,.pInputData=(PVOID)&caps_in,
        .InputDataSize=sizeof(caps_in),.pOutputData=&caps,.OutputDataSize=sizeof(caps)-1
    };
    CHECK(!a->Engine.Dxgk.DeviceHandle && !a->Engine.Tables);
    CHECK(d.DxgkDdiQueryAdapterInfo(a,&query)==STATUS_BUFFER_TOO_SMALL);
    query.OutputDataSize=sizeof(caps);
    CHECK(NT_SUCCESS(d.DxgkDdiQueryAdapterInfo(a,&query)) && caps.WDDMVersion==DXGKDDI_WDDMv2_6);
    query.pInputData=NULL;query.InputDataSize=0;
    CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_SUCCESS && caps.WDDMVersion==DXGKDDI_WDDMv2_6);
    query.pInputData=(PVOID)&caps_in;query.InputDataSize=sizeof(caps_in)-1;
    CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_BUFFER_TOO_SMALL);
    /* Both package entry points must answer before the first table or device handle. */
    struct { DXGK_DRIVERCAPS caps; UCHAR newer[32], guard[8]; } driver;
    const UINT prefix=RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS,MiscCaps);
    const UINT lengths[]={prefix-1,prefix,sizeof(driver.caps),sizeof(driver.caps)+sizeof(driver.newer)};
    query=(DXGKARG_QUERYADAPTERINFO){.Type=DXGKQAITYPE_DRIVERCAPS,.pOutputData=&driver};
    for (UINT display=0;display<2;++display) {
        for (UINT n=0;n<RTL_NUMBER_OF(lengths);++n) {
            memset(&driver,0xa5,sizeof(driver));
            query.OutputDataSize=lengths[n];
            NTSTATUS reply=display ? TgGpuDdiQueryDisplayAdapterInfo(a,&query) :
                d.DxgkDdiQueryAdapterInfo(a,&query);
            CHECK(reply==(n ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL));
            if (n) {
                CHECK(driver.caps.MiscCaps.ComputeOnly==!display &&
                      driver.caps.FlipCaps.FlipOnVSyncMmIo==display &&
                      driver.caps.MaxQueuedFlipOnVSync==display &&
                      driver.caps.FlipCaps.FlipIndependent==display &&
                      driver.caps.WDDMVersion==caps.WDDMVersion &&
                      driver.caps.HighestAcceptableAddress.QuadPart==T214_SYSTEM_LIMIT-1 &&
                      display_caps_bytes==lengths[n]);
                for (UINT i=prefix;i<lengths[n];++i) CHECK(((UCHAR *)&driver)[i]==0);
            }
            for (UINT i=n ? lengths[n] : 0;i<sizeof(driver);++i) CHECK(((UCHAR *)&driver)[i]==0xa5);
        }
    }
    query.OutputDataSize=sizeof(driver.caps);
    for (policy_vsync=0;policy_vsync<2;++policy_vsync) {
        TgGpuReadSchedulingPolicy();
        CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_SUCCESS &&
              driver.caps.SchedulingCaps.VSyncPowerSaveAware==policy_vsync &&
              driver.caps.SchedulingCaps.HwQueuePacketCap==1);
        CHECK(d.DxgkDdiQueryAdapterInfo(a,&query)==STATUS_SUCCESS &&
              !driver.caps.SchedulingCaps.VSyncPowerSaveAware && driver.caps.SchedulingCaps.HwQueuePacketCap==1);
    }
    policy_vsync=0; policy_independent=0; TgGpuReadSchedulingPolicy();
    CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_SUCCESS &&
          !driver.caps.FlipCaps.FlipIndependent && driver.caps.FlipCaps.FlipOnVSyncMmIo &&
          driver.caps.MaxQueuedFlipOnVSync==1 && !driver.caps.SchedulingCaps.VSyncPowerSaveAware);
    policy_independent=1;
    for (UINT setting=0;setting<2;++setting) {
        policy_max_flip=setting; policy_packet=!setting; TgGpuReadSchedulingPolicy();
        CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_SUCCESS &&
              driver.caps.FlipCaps.FlipIndependent && driver.caps.MaxQueuedFlipOnVSync==setting &&
              driver.caps.SchedulingCaps.HwQueuePacketCap==!setting);
        CHECK(d.DxgkDdiQueryAdapterInfo(a,&query)==STATUS_SUCCESS &&
              !driver.caps.MaxQueuedFlipOnVSync && driver.caps.SchedulingCaps.HwQueuePacketCap==!setting);
    }
    policy_max_flip=policy_packet=1; TgGpuReadSchedulingPolicy();
    DXGK_64_BIT_ONLY_CAPS only64;
    query.Type=DXGKQAITYPE_64BITONLYCAPS;query.pOutputData=&only64;query.OutputDataSize=sizeof(only64)-1;
    CHECK(d.DxgkDdiQueryAdapterInfo(a,&query)==STATUS_BUFFER_TOO_SMALL && !wow_opened);
    query.OutputDataSize=sizeof(only64);
    PDEVICE_OBJECT pdo=a->PhysicalDevice;a->PhysicalDevice=NULL;only64.Value=MAXULONG;
    CHECK(d.DxgkDdiQueryAdapterInfo(a,&query)==STATUS_DEVICE_NOT_READY && !wow_opened && only64.Value==MAXULONG);
    a->PhysicalDevice=pdo;
    CHECK(d.DxgkDdiQueryAdapterInfo(a,&query)==STATUS_SUCCESS && only64.Value==1);
    for (wow_registration=WowDll;wow_registration<=WowEmpty;++wow_registration) {
        only64.Value=MAXULONG;
        CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_SUCCESS &&
              only64.Value==(UINT)(wow_registration==WowEmpty));
    }
    CHECK(wow_opened==5 && wow_closed==5);
    DXGK_DISPLAY_DRIVERCAPS_EXTENSION extension;
    query=(DXGKARG_QUERYADAPTERINFO){.Type=DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION,
        .pOutputData=&extension,.OutputDataSize=sizeof(extension)};
    CHECK(d.DxgkDdiQueryAdapterInfo(a,&query)==STATUS_NOT_SUPPORTED);
    CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_SUCCESS);
    query.Type=DXGKQAITYPE_QUERYSEGMENT4;
    CHECK(TgGpuDdiQueryDisplayAdapterInfo(a,&query)==STATUS_DEVICE_NOT_READY);
    UINT physical_index=0;
    struct { DXGK_GPUVERSION info; UCHAR guard[8]; } gpu_version;
    const WCHAR architecture[]=L"Maxwell GM20B";
    memset(&gpu_version,0xa5,sizeof(gpu_version));
    DXGKARG_QUERYADAPTERINFO version_query={
        .Type=DXGKQAITYPE_GPUVERSION,.pInputData=&physical_index,.InputDataSize=sizeof(physical_index),
        .pOutputData=&gpu_version.info,.OutputDataSize=sizeof(gpu_version),
    };
    CHECK(NT_SUCCESS(d.DxgkDdiQueryAdapterInfo(a,&version_query)));
    CHECK(!gpu_version.info.BiosVersion[0]);
    for (UINT i=0;i<sizeof(architecture)/sizeof(architecture[0]);++i)
        CHECK(gpu_version.info.GpuArchitecture[i]==architecture[i]);
    for (UINT i=0;i<sizeof(gpu_version.guard);++i)
        CHECK(gpu_version.guard[i]==0xa5);
    physical_index=1;
    CHECK(d.DxgkDdiQueryAdapterInfo(a,&version_query)==STATUS_INVALID_PARAMETER);
    physical_index=0;version_query.OutputDataSize=sizeof(gpu_version.info)-1;
    CHECK(d.DxgkDdiQueryAdapterInfo(a,&version_query)==STATUS_BUFFER_TOO_SMALL);
    CHECK(NT_SUCCESS(d.DxgkDdiStopDevice(a)));
    dxgk.Size=FIELD_OFFSET(DXGKRNL_INTERFACE,DxgkCbFreeContiguousMemory);
    CHECK(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)==STATUS_INVALID_PARAMETER);
    dxgk.Size=sizeof(dxgk);
    CHECK(sources==5 && children==6 && a->State==TgGpuAdapterAdded);
    ResourceList(FALSE); /* Native completion requires the declared LIC resource. */
    CHECK(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)==STATUS_DEVICE_CONFIGURATION_ERROR);
    CHECK(!sources && !children && !resource_live && a->State==TgGpuAdapterAdded);
    TestStoppedContextLists(a,&d);
    ResourceList(TRUE);resource_fail_map=4;resource_fail_unmap=2;
    CHECK(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)==STATUS_UNSUCCESSFUL);
    CHECK(resource_live==2 && a->State==TgGpuAdapterStopping);
    TestStoppedContextLists(a,&d);
    CHECK(d.DxgkDdiRemoveDevice(a)==STATUS_DEVICE_BUSY);
    CHECK(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)==STATUS_INVALID_DEVICE_STATE);
    resource_fail_unmap=0;CHECK(NT_SUCCESS(d.DxgkDdiStopDevice(a)) && !resource_live);
    for(UINT n=0;n<2;++n) {
        ResourceList(TRUE);memory_fail_after=n;
        CHECK(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)==STATUS_INSUFFICIENT_RESOURCES);
        CHECK(a->State==TgGpuAdapterAdded && !adapter_table_used && !resource_live);
        TestStoppedContextLists(a,&d);
    }
    memory_fail_after=UINT32_MAX;
    ResourceList(TRUE);CHECK(NT_SUCCESS(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)));
    CHECK(!sources && !children && a->State==TgGpuAdapterReady && a->EngineReady && a->QueueReady);
    TestResetAdmission(a,&d);
    CHECK(a->Engine.Tables==&a->Tables && a->Queue.Engine==&a->Engine && a->Engine.QueueOwner==&a->Queue);
    CHECK(a->Tables.Memory.Bytes==16u*1024*1024 && adapter_table_used);
    CHECK(physical_range_queries && a->Engine.WorkingSetBytes==TG_GPU_MEMORY_BUDGET_BYTES &&
          !a->Engine.PhysicalMemoryBytes && !a->Engine.LowMemory);
    /* Exercise translations beyond the old 16-table pool, including the
     * final complete table and rejection beyond the actual backing. */
    PVOID table_cpu=NULL;UINT64 table_device=0;
    CHECK(NT_SUCCESS(TgGpuMapTableSegment(&a->Tables,16u*TG_GPU_TABLE_BYTES,
        TG_GPU_TABLE_BYTES,&table_cpu,&table_device)));
    CHECK(table_cpu==adapter_table+16u*TG_GPU_TABLE_BYTES &&
          table_device==0x92000000ull+16u*TG_GPU_TABLE_BYTES);
    CHECK(NT_SUCCESS(TgGpuMapTableSegment(&a->Tables,TG_GPU_ADAPTER_TABLE_BYTES-TG_GPU_TABLE_BYTES,
        TG_GPU_TABLE_BYTES,&table_cpu,&table_device)));
    CHECK(table_cpu==adapter_table+TG_GPU_ADAPTER_TABLE_BYTES-TG_GPU_TABLE_BYTES &&
          table_device==0x92000000ull+TG_GPU_ADAPTER_TABLE_BYTES-TG_GPU_TABLE_BYTES);
    CHECK(TgGpuMapTableSegment(&a->Tables,TG_GPU_ADAPTER_TABLE_BYTES,
        PAGE_SIZE,&table_cpu,&table_device)==STATUS_INVALID_ADDRESS);
    CHECK(a->Engine.AdapterIdentityReady && a->Engine.AdapterLuid.LowPart==0x12345678);
    TestAdapterQueries(&a->Engine,&d);
    CHECK(d.DxgkDdiRemoveDevice(a)==STATUS_DEVICE_BUSY);
    CHECK(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)==STATUS_INVALID_DEVICE_STATE);
    DXGKARG_CREATEDEVICE device={.hDevice=(HANDLE)500};device.Flags.SystemDevice=1;
    CHECK(NT_SUCCESS(d.DxgkDdiCreateDevice(a,&device)));
    a->Panel.ChildReported=TRUE; /* Emulate the display miniport publication. */
    CHECK(d.DxgkDdiStopDevice(a)==STATUS_DEVICE_BUSY && a->EngineReady && !a->QueueReady);
    CHECK(a->Panel.ChildReported);
    CHECK(a->Engine.Stopping && !a->Engine.AdapterIdentityReady && resource_live && adapter_table_used);
    CHECK(NT_SUCCESS(d.DxgkDdiDestroyDevice(device.hDevice)));
    fail_free=TRUE;CHECK(d.DxgkDdiStopDevice(a)==STATUS_UNSUCCESSFUL && a->Engine.Commands.Handle);
    fail_free=FALSE;adapter_table_fail_free=TRUE;
    CHECK(d.DxgkDdiStopDevice(a)==STATUS_UNSUCCESSFUL && !a->EngineReady && adapter_table_used);
    CHECK(resource_live && a->State==TgGpuAdapterStopping);
    adapter_table_fail_free=FALSE;resource_fail_unmap=5;
    CHECK(d.DxgkDdiStopDevice(a)==STATUS_UNSUCCESSFUL && resource_live==16 && !adapter_table_used);
    resource_fail_unmap=0;
    CHECK(NT_SUCCESS(d.DxgkDdiStopDevice(a)) && !resource_live && a->State==TgGpuAdapterAdded);
    CHECK(!a->Panel.ChildReported && !a->Engine.WorkingSetBytes && !a->Engine.LowMemory);
    TestStoppedContextLists(a,&d);
    ResourceList(TRUE);CHECK(NT_SUCCESS(d.DxgkDdiStartDevice(a,&start,&dxgk,&sources,&children)));
    CHECK(NT_SUCCESS(d.DxgkDdiStopDevice(a)));
    TestStoppedContextLists(a,&d);
    CHECK(NT_SUCCESS(d.DxgkDdiRemoveDevice(a)));
    published_context_lock=NULL;
    TestAdapterCallbackSizes(&dxgk);
    CHECK(hw.reads+hw.writes==before); /* This module never touches hardware. */
    for(UINT i=0;i<64;++i)CHECK(!pool_used[i] && !memory_used[i]);
    CHECK(!adapter_table_used && !resource_live);
}

__declspec(noinline) static void TestPagingDispatch(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_CONTEXT_ENGINE e;static TG_GPU_WORK_QUEUE q;static TG_GPU_HARDWARE hardware;
    static TG_GPU_QUEUE_ENTRY priv[5];static _Alignas(PAGE_SIZE) UCHAR commands[2][512];
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)99,paging_tables,{.QuadPart=0x94000000},sizeof(paging_tables)},.SegmentId=1};
    DRIVER_INITIALIZATION_DATA ddi={0};DXGKARG_GETROOTPAGETABLESIZE size={.NumberOfPte=1};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100,.Flags.SystemProcess=1};
    DXGKARG_CREATEDEVICE device={.hDevice=(HANDLE)101};
    DXGKARG_CREATECONTEXT context={.hContext=(HANDLE)102,.EngineAffinity=1,.Flags.VirtualAddressing=1};
    DXGKARG_SETROOTPAGETABLE set={.Address={1,0,0},.NumEntries=TG_GPU_TABLE_ENTRIES};
    DXGKARG_BUILDPAGINGBUFFER a={.Operation=DXGK_OPERATION_UPDATE_PAGE_TABLE};
    DXGKARG_SUBMITCOMMANDVIRTUAL submit={.DmaBufferVirtualAddress=0x10000,.DmaBufferSize=40,
        .SubmissionFenceId=100,.pDmaBufferPrivateData=&priv[4],.DmaBufferPrivateDataSize=sizeof(priv[4])};
    DXGK_PTE ptes[3]={{.Valid=1,.Segment=1,.PageAddress=TG_GPU_TABLE_BYTES>>PAGE_SHIFT}};
    struct tg_gpu_power power={.owned=true,.ready=true,.pmic_address=0x33,.original_enable=0x40,.original_voltage=50};
    struct tg_gpu_clock clock={0};
    struct tg_gpu_power_io io={&hw,Read,Write,ReadPmic,WritePmic,Delay, NULL};
    UINT64 *leaf=(UINT64 *)(paging_tables+TG_GPU_TABLE_BYTES);UINT before=interrupts;
    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,&tables)==STATUS_SUCCESS);TestGraphicsTemplate(&e);
    TgGpuRegisterContextDdis(&ddi);
    CHECK(ddi.DxgkDdiBuildPagingBuffer==TgGpuDdiBuildPagingBuffer && !ddi.DxgkDdiSubmitCommandVirtual);
    CHECK(ddi.DxgkDdiGetRootPageTableSize(&e,&size)==TG_GPU_TABLE_BYTES && size.NumberOfPte==TG_GPU_TABLE_ENTRIES);
    CHECK(ddi.DxgkDdiCreateProcess(&e,&process)==STATUS_SUCCESS);device.hKmdProcess=process.hKmdProcess;
    CHECK(ddi.DxgkDdiCreateDevice(&e,&device)==STATUS_SUCCESS);
    DXGKARG_CREATECONTEXT paging_context={.hContext=(HANDLE)103,.EngineAffinity=1,
        .Flags={.SystemContext=1,.VirtualAddressing=1}};
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&paging_context)==STATUS_SUCCESS);
    CHECK(paging_context.ContextInfo.DmaBufferSize==TG_GPU_DMA_BUFFER_BYTES &&
          paging_context.ContextInfo.DmaBufferPrivateDataSize==TG_GPU_PAGING_PRIVATE_BYTES &&
          paging_context.ContextInfo.DmaBufferSegmentSet==(1u<<(TG_GPU_PAGING_APERTURE_SEGMENT-1)));
    CHECK(ddi.DxgkDdiDestroyContext(paging_context.hContext)==STATUS_SUCCESS);
    DXGKARG_CREATECONTEXT gdi_context={.hContext=(HANDLE)104,.EngineAffinity=1,
        .Flags={.GdiContext=1,.VirtualAddressing=1}};
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&gdi_context)==STATUS_SUCCESS);
    CHECK(gdi_context.ContextInfo.AllocationListSize==256 && gdi_context.ContextInfo.Caps.NoPatchingRequired &&
          gdi_context.ContextInfo.DmaBufferPrivateDataSize==sizeof(TG_GPU_QUEUE_ENTRY));
    /* A virtual GDI DMA pool must take VidMm's aperture allocation path. */
    CHECK(gdi_context.ContextInfo.DmaBufferSegmentSet==(1u<<(TG_GPU_PAGING_APERTURE_SEGMENT-1)));
    CHECK(ddi.DxgkDdiDestroyContext(gdi_context.hContext)==STATUS_SUCCESS);
    DXGKARG_CREATECONTEXT physical_context={.hContext=(HANDLE)105,.EngineAffinity=1};
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&physical_context)==STATUS_SUCCESS);
    CHECK(!physical_context.ContextInfo.DmaBufferSegmentSet && !physical_context.ContextInfo.Caps.NoPatchingRequired);
    CHECK(ddi.DxgkDdiDestroyContext(physical_context.hContext)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&context)==STATUS_SUCCESS);
    CHECK(context.ContextInfo.DmaBufferSegmentSet==(1u<<(TG_GPU_PAGING_APERTURE_SEGMENT-1)));
    CHECK(!context.ContextInfo.AllocationListSize);
    set.hContext=context.hContext;ddi.DxgkDdiSetRootPageTable(&e,&set);
    a.UpdatePageTable=(DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE){.PageTableLevel=1,
        .UpdateMode=DXGK_PAGETABLEUPDATE_CPU_VIRTUAL,.PageTableAddress.CpuVirtual=paging_tables,
        .pPageTableEntries=ptes,.NumPageTableEntries=1,.Flags.InitialUpdate=1};
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_INVALID_PARAMETER); /* missing process */
    a.UpdatePageTable.hProcess=process.hKmdProcess;
    ((TG_GPU_PROCESS *)process.hKmdProcess)->Flags.SystemProcess=0;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_INVALID_PARAMETER);
    ((TG_GPU_PROCESS *)process.hKmdProcess)->Flags.SystemProcess=1;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_SUCCESS);
    CHECK(((UINT64 *)paging_tables)[0]!=0 && !e.Creating && !((TG_GPU_PROCESS *)process.hKmdProcess)->PagingReferences);
    /* VidMm maps its table backing in CPU_VIRTUAL mode after the clear. */
    a.UpdatePageTable.PageTableLevel=0;
    a.UpdatePageTable.Flags.InitialUpdate=0;
    a.UpdatePageTable.PageTableAddress.CpuVirtual=leaf;
    a.pDmaBuffer=commands[0];a.DmaSize=sizeof(commands[0]);
    a.pDmaBufferPrivateData=&priv[0];a.DmaBufferPrivateDataSize=sizeof(priv[0]);
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_SUCCESS);
    CHECK(leaf[0]==UINT64_C(0x100940201) && a.pDmaBuffer==commands[0] &&
          a.DmaSize==sizeof(commands[0]) && !priv[0].Paging.Magic &&
          a.pDmaBufferPrivateData==&priv[0] && a.DmaBufferPrivateDataSize==sizeof(priv[0]));
    /* VidMm's aperture offsets must become the two distinct system PFNs. */
    struct { MDL Mdl; PFN_NUMBER Pages[3]; } backing={0};
    DXGKARG_BUILDPAGINGBUFFER aperture={.Operation=DXGK_OPERATION_MAP_APERTURE_SEGMENT};
    UINT64 expected;
    backing.Mdl.ByteCount=3*PAGE_SIZE;
    backing.Pages[1]=0x140005;backing.Pages[2]=0x80234;
    aperture.MapApertureSegment.SegmentId=TG_GPU_PAGING_APERTURE_SEGMENT;
    aperture.MapApertureSegment.OffsetInPages=3;
    aperture.MapApertureSegment.NumberOfPages=2;
    aperture.MapApertureSegment.pMdl=&backing.Mdl;
    aperture.MapApertureSegment.MdlOffset=1;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&aperture)==STATUS_SUCCESS);
    backing.Pages[1]=0x88234;backing.Pages[2]=1;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&aperture)==STATUS_INVALID_ADDRESS);
    for(UINT i=0;i<2;++i)ptes[i]=(DXGK_PTE){.Valid=1,.Segment=TG_GPU_PAGING_APERTURE_SEGMENT,.PageAddress=3+i};
    a.UpdatePageTable.NumPageTableEntries=2;a.UpdatePageTable.StartIndex=2;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_SUCCESS);
    CHECK(tg_gpu_pte_4k(UINT64_C(0x140005000),false,true,&expected) && leaf[2]==expected);
    CHECK(tg_gpu_pte_4k(UINT64_C(0x80234000),false,true,&expected) && leaf[3]==expected);
    aperture=(DXGKARG_BUILDPAGINGBUFFER){.Operation=DXGK_OPERATION_UNMAP_APERTURE_SEGMENT};
    aperture.UnmapApertureSegment.SegmentId=TG_GPU_PAGING_APERTURE_SEGMENT;
    aperture.UnmapApertureSegment.OffsetInPages=3;
    aperture.UnmapApertureSegment.NumberOfPages=2;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&aperture)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_INVALID_ADDRESS);
    leaf[2]=leaf[3]=0;
    for(UINT i=0;i<3;++i)ptes[i]=(DXGK_PTE){.Valid=1,.PageAddress=(0x80010000u>>PAGE_SHIFT)+i};
    ptes[0].ReadOnly=ptes[1].ReadOnly=1;
    a.UpdatePageTable.PageTableLevel=0;a.UpdatePageTable.UpdateMode=DXGK_PAGETABLEUPDATE_GPU_PHYSICAL;
    a.UpdatePageTable.PageTableAddress.GpuPhysical=(D3DGPU_PHYSICAL_ADDRESS){1,0,TG_GPU_TABLE_BYTES};
    a.UpdatePageTable.StartIndex=7;a.UpdatePageTable.NumPageTableEntries=3;
    a.DmaSize=64;
    a.DmaBufferGpuVirtualAddress=0x100000;
    fail_pool=TRUE;CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_NO_MEMORY);fail_pool=FALSE;
    a.hSystemContext=context.hContext;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_INVALID_PARAMETER);a.hSystemContext=NULL;
    ptes[2].NoExecute=1;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_NOT_SUPPORTED && !priv[0].Paging.Magic);
    ptes[2].NoExecute=0;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER);
    CHECK(!a.MultipassOffset && a.DmaSize==64 && a.pDmaBuffer==commands[0] &&
          a.pDmaBufferPrivateData==&priv[0] && a.DmaBufferPrivateDataSize==sizeof(priv[0]));
    a.DmaSize=72;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER);
    CHECK(a.MultipassOffset==1 && !a.DmaSize && priv[0].Paging.BuiltBytes==72 && !leaf[7] &&
          a.pDmaBufferPrivateData==&priv[0]+1 && !a.DmaBufferPrivateDataSize);
    UINT private_used=sizeof(priv[0])-a.DmaBufferPrivateDataSize;
    a.pDmaBuffer=commands[1];a.DmaSize=sizeof(commands[1]);
    a.pDmaBufferPrivateData=&priv[1];a.DmaBufferPrivateDataSize=3*sizeof(priv[1]);
    a.DmaBufferGpuVirtualAddress=0x200000;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_SUCCESS && !a.MultipassOffset);
    CHECK(priv[1].Paging.BuiltBytes==80 && !leaf[8] && !leaf[9]);
    a.Operation=DXGK_OPERATION_FLUSH_TLB;a.DmaBufferWriteOffset=80;
    a.FlushTlb=(DXGK_BUILDPAGINGBUFFER_FLUSHTLB){.RootPageTableAddress={1,0,0},.hProcess=process.hKmdProcess};
    DXGKARG_BUILDPAGINGBUFFER exhausted=a;exhausted.DmaBufferPrivateDataSize=0;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&exhausted)==STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER);
    CHECK(exhausted.pDmaBuffer==a.pDmaBuffer && exhausted.DmaSize==a.DmaSize &&
          exhausted.pDmaBufferPrivateData==a.pDmaBufferPrivateData && !exhausted.DmaBufferPrivateDataSize);
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_SUCCESS);
    CHECK(priv[1].Paging.BuiltBytes==80 && priv[2].Paging.WriteOffset==80 &&
          priv[2].Paging.BuiltBytes==144 && a.DmaSize==sizeof(commands[1])-144 &&
          a.pDmaBufferPrivateData==&priv[3] && a.DmaBufferPrivateDataSize==sizeof(priv[3]));
    memset(ptes,0,sizeof(ptes)); /* builder retained no OS PTE array */
    memset(&hw,0,sizeof(hw));hw.mc=0x100;hw.pb=hw.map=hw.sched=1;hw.enable=0x41;hw.voltage=110;
    hw.expected_root=0x940000;hw.cpu_fence=(UINT32 *)((UCHAR *)e.Commands.CpuAddress+TG_GPU_COMMAND_FENCE);
    e.UserdBar1Ready=TRUE;e.UserdBar1Offset=0x13000;
    CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);
    submit.hContext=context.hContext;CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_SUCCESS);
    submit.Flags.Paging=1;submit.hContext=NULL;submit.DmaBufferVirtualAddress=0x100000;submit.DmaBufferSize=72;
    submit.pDmaBufferPrivateData=&priv[0];submit.DmaBufferPrivateDataSize=private_used;submit.SubmissionFenceId=101;
    submit.DmaBufferUmdPrivateDataSize=1;CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_INVALID_PARAMETER);
    submit.DmaBufferUmdPrivateDataSize=0;CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_SUCCESS);
    CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_DEVICE_BUSY);
    submit.DmaBufferVirtualAddress=0x200000;submit.DmaBufferSize=144;submit.pDmaBufferPrivateData=&priv[1];submit.SubmissionFenceId=102;
    submit.DmaBufferPrivateDataSize=sizeof(priv[1]);
    CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_INVALID_PARAMETER);
    submit.DmaBufferPrivateDataSize=3*sizeof(priv[1])-a.DmaBufferPrivateDataSize;
    CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_SUCCESS);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING && !leaf[7]);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING && !leaf[7] && interrupts==before);
    hw.gpu_fence=q.Current.Expected;expected_fence=100;reuse_private=&priv[4];
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && !reuse_private && !leaf[7]);
    expected_fence=101;reuse_private=&priv[0];
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && !reuse_private && leaf[7] && !leaf[8]);
    expected_fence=102;reuse_private=&priv[1];
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && !reuse_private && leaf[8] && leaf[9]);
    CHECK(e.LastCompletedFence==102 && interrupts==before+3 && !e.Active && !e.Notification && hw.root==0x940000);
    /* Real DDI statuses with controlled hardware readiness. Rejected 104
     * follows running 103 but precedes the valid null-render packet 105. */
    hardware.Engine=&e;hardware.Ready=TRUE;hardware.Power.owned=hardware.Power.ready=true;e.HardwareOwner=&hardware;
    TgGpuRegisterSubmissionDdi(&ddi);UINT pools=PoolsInUse(),accesses;
    /* The fixture also maps the two read-only pages into a shader region
     * at 4 GiB, outside the process's reserved internal VA.
     */
    ((UINT64 *)paging_tables)[1u << (32 - TG_GPU_DIRECTORY_SHIFT)]=((UINT64 *)paging_tables)[0];
    struct {struct tg_gpu_submit_request Header;UINT Words[11];} pool_payload={
        {TG_GPU_SUBMIT_ABI,sizeof(pool_payload),sizeof(pool_payload.Words),0},
        {
            0x2003055d,0,0x7fe0,1, /* SET_TEX_HEADER_POOL_A/B/C */
            0x20020582,1,0,        /* SET_PROGRAM_REGION_A/B */
            0x80110810,            /* Enable vertex shader (stage 1). */
            0x20010811,0x7fb0,     /* SET_PIPELINE_PROGRAM(1) */
            0x8003035e,            /* DRAW_VERTEX_ARRAY */
        }
    };
    DXGKARG_SUBMITCOMMANDVIRTUAL pool_submit={.hContext=context.hContext,.DmaBufferVirtualAddress=0x10000,
        .DmaBufferSize=sizeof(pool_payload.Words),.pDmaBufferPrivateData=&pool_payload,
        .DmaBufferPrivateDataSize=sizeof(pool_payload),.DmaBufferUmdPrivateDataSize=sizeof(pool_payload),
        .SubmissionFenceId=103};
    CHECK(ddi.DxgkDdiSubmitCommandVirtual(&e,&pool_submit)==STATUS_SUCCESS && PoolsInUse()==pools+2);
    submit=(DXGKARG_SUBMITCOMMANDVIRTUAL){.hContext=context.hContext,.DmaBufferVirtualAddress=0x10000};
    submit.SubmissionFenceId=104;submit.DmaBufferSize=3;submit.pDmaBufferPrivateData=NULL;submit.DmaBufferPrivateDataSize=0;
    CHECK(SubmitModel(&e,&submit)==STATUS_INVALID_PARAMETER && PoolsInUse()==pools+3);
    CHECK(e.LastCompletedFence==102 && !e.RecoveryPending);
    /* Match the native probe's ABI1 payload. Null rendering must keep its
     * fence behind 103/104 without retaining these ignored private bytes. */
    const struct {struct tg_gpu_submit_request Header;UINT Words[2];} null_payload={
        {TG_GPU_SUBMIT_ABI,sizeof(null_payload),sizeof(null_payload.Words),0},
        {0x20010000,0xb197},
    };
    memcpy(&priv[1],&null_payload,sizeof(null_payload));
    submit.SubmissionFenceId=105;submit.DmaBufferSize=sizeof(null_payload.Words);submit.Flags.NullRendering=1;
    submit.pDmaBufferPrivateData=&priv[1];submit.DmaBufferPrivateDataSize=sizeof(priv[1]);
    submit.DmaBufferUmdPrivateDataSize=sizeof(null_payload);
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    memset(&priv[1],0xcc,sizeof(priv[1]));
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING && e.LastCompletedFence==102);
    hw.gpu_fence=q.Current.Expected;expected_fence=103;notify_engine=&e;expected_driver_fence=104;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && e.LastCompletedFence==104);
    const TG_GPU_CONTEXT *render_context=context.hContext;
    const struct tg_gpu_texture_pool_range *retired =
        &render_context->TexturePool[TG_GPU_PROGRAM_3D][TG_GPU_TEXTURE_HEADERS];
    CHECK(retired->base==0x7fe0 && retired->end==0x8020);
    CHECK(render_context->Programs.end[TG_GPU_PROGRAM_3D]==0x200000000 &&
          render_context->Programs.graphics_enabled==(1u<<1) &&
          render_context->Programs.graphics_offset[1]==0x7fb0);
    CHECK(interrupts==before+4); /* no extra DMA event for 104 */
    CHECK(PoolsInUse()==pools+1); /* owned 105 is still pending */
    accesses=hw.reads+hw.writes;expected_fence=expected_driver_fence=105;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && e.LastCompletedFence==105);
    CHECK(hw.reads+hw.writes==accesses && interrupts==before+5 && PoolsInUse()==pools);
    submit.DmaBufferUmdPrivateDataSize=0;
    submit.Flags.Value=0;submit.SubmissionFenceId=106;submit.DmaBufferSize=3;
    submit.pDmaBufferPrivateData=NULL;submit.DmaBufferPrivateDataSize=0;
    CHECK(SubmitModel(&e,&submit)==STATUS_INVALID_PARAMETER && e.LastCompletedFence==106);
    CHECK(e.SubmittedFenceValid && e.LastSubmittedFence==106);
    CHECK(PoolsInUse()==pools && interrupts==before+5 && hw.reads+hw.writes==accesses);
    /* Context-switch-to-null may carry no private/DMA buffer. */
    submit.Flags.ContextSwitch=1;submit.Flags.Paging=1;submit.hContext=NULL;submit.SubmissionFenceId=107;submit.DmaBufferSize=0;
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    expected_fence=expected_driver_fence=107;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && e.LastCompletedFence==107);
    CHECK(PoolsInUse()==pools && hw.reads+hw.writes==accesses && interrupts==before+6);
    notify_engine=NULL;
    /* An otherwise valid bind must not start when a later PTE is writable. */
    UINT64 saved_pte=leaf[8];
    leaf[8]&=~UINT64_C(4);
    pool_submit.SubmissionFenceId=108;
    CHECK(ddi.DxgkDdiSubmitCommandVirtual(&e,&pool_submit)==STATUS_SUCCESS && PoolsInUse()==pools+2);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_INVALID_ADDRESS && !q.Current.Expected &&
          !e.Active && e.LastCompletedFence==107 && hw.reads+hw.writes==accesses && interrupts==before+6);
    CHECK(TgGpuResetWorkQueue(&q,NULL,&power,&clock)==STATUS_SUCCESS && PoolsInUse()==pools);
    CHECK(TgGpuResumeWorkQueue(&q,&power)==STATUS_SUCCESS);
    /* A draw without new bindings must check the retired vertex shader.
     * Its header still fits, but the first instruction page is writable. */
    pool_payload.Words[0]=0x8003035e;
    pool_payload.Header=(struct tg_gpu_submit_request){TG_GPU_SUBMIT_ABI,
        sizeof(pool_payload.Header)+sizeof(UINT),sizeof(UINT),0};
    pool_submit.DmaBufferSize=sizeof(UINT);
    pool_submit.DmaBufferUmdPrivateDataSize=pool_payload.Header.size;
    CHECK(ddi.DxgkDdiSubmitCommandVirtual(&e,&pool_submit)==STATUS_SUCCESS && PoolsInUse()==pools+2);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_INVALID_ADDRESS && !q.Current.Expected &&
          !e.Active && e.LastCompletedFence==107 && hw.reads+hw.writes==accesses && interrupts==before+6);
    CHECK(TgGpuResetWorkQueue(&q,NULL,&power,&clock)==STATUS_SUCCESS && PoolsInUse()==pools);
    leaf[8]=saved_pte;
    CHECK(TgGpuResumeWorkQueue(&q,&power)==STATUS_SUCCESS);
    /* An I2M packet cannot write an otherwise valid read-only USER page. */
    const UINT upload[] = {
        0x20040060,4,1,0,0x9000, /* LINE_LENGTH_IN, one row and destination. */
        0xa002006c,0x11,0x1234,  /* LAUNCH_DMA and LOAD_INLINE_DATA. */
    };
    RtlCopyMemory(pool_payload.Words,upload,sizeof(upload));
    pool_payload.Header=(struct tg_gpu_submit_request){TG_GPU_SUBMIT_ABI,
        sizeof(pool_payload.Header)+sizeof(upload),sizeof(upload),0};
    pool_submit.DmaBufferSize=sizeof(upload);
    pool_submit.DmaBufferUmdPrivateDataSize=pool_payload.Header.size;
    saved_pte=leaf[9];
    leaf[9]|=UINT64_C(4);
    CHECK(ddi.DxgkDdiSubmitCommandVirtual(&e,&pool_submit)==STATUS_SUCCESS && PoolsInUse()==pools+2);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_INVALID_ADDRESS && !q.Current.Expected &&
          !e.Active && e.LastCompletedFence==107 && hw.reads+hw.writes==accesses && interrupts==before+6);
    CHECK(TgGpuResetWorkQueue(&q,NULL,&power,&clock)==STATUS_SUCCESS && PoolsInUse()==pools);
    leaf[9]=saved_pte;
    CHECK(TgGpuResumeWorkQueue(&q,&power)==STATUS_SUCCESS);
    /* A second submission can use the unused tail of the same DMA buffer.
     * Failed TLB invalidation pins its slot until reset proves isolation. */
    a.DmaBufferWriteOffset=144;
    CHECK(ddi.DxgkDdiBuildPagingBuffer(&e,&a)==STATUS_SUCCESS);
    CHECK(priv[3].Paging.WriteOffset==144 && priv[3].Paging.BuiltBytes==208 &&
          a.pDmaBufferPrivateData==&priv[4] && !a.DmaBufferPrivateDataSize);
    submit.Flags.Value=1;submit.pDmaBufferPrivateData=&priv[3];submit.DmaBufferPrivateDataSize=sizeof(priv[3]);
    submit.DmaBufferVirtualAddress=0x200000+144;submit.DmaBufferSize=64;submit.SubmissionFenceId=108;
    CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_SUCCESS);
    {
        DXGKARG_PREEMPTCOMMAND preempt={.PreemptionFenceId=900};
        TG_GPU_PAGING_BUFFER saved=priv[3].Paging;UINT events=preemption_interrupts;
        UINT accesses_before=hw.reads+hw.writes;
        notify_engine=&e;notify_context=NULL;expected_preemption=900;expected_preempt_completed=107;
        level=DISPATCH_LEVEL;CHECK(TgGpuDdiPreemptCommand(&e,&preempt)==STATUS_SUCCESS);level=PASSIVE_LEVEL;
        CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && preemption_interrupts==events+1);
        CHECK(hw.reads+hw.writes==accesses_before && e.LastCompletedFence==107);
        CHECK(priv[3].Paging.Magic==saved.Magic && priv[3].Paging.CpuAddress==saved.CpuAddress &&
            priv[3].Paging.GpuAddress==saved.GpuAddress && priv[3].Paging.BuiltBytes==saved.BuiltBytes);
        notify_engine=NULL;
    }
    CHECK(TgGpuQueueSubmit(&q,&submit)==STATUS_SUCCESS);hw.fail_tlb=TRUE;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_IO_TIMEOUT && e.Active==&q.Current);
    CHECK(q.Current.Paging && e.LastCompletedFence==107 && interrupts==before+6);
    hw.fail_tlb=FALSE;hw.fail_reset=TRUE;
    CHECK(TgGpuResetWorkQueue(&q,&io,&power,&clock)==STATUS_DEVICE_DATA_ERROR && q.Current.Engine);
    hw.fail_reset=FALSE;CHECK(TgGpuResetWorkQueue(&q,&io,&power,&clock)==STATUS_SUCCESS);
    CHECK(!q.Current.Engine && !e.Active && !e.Notification && e.LastCompletedFence==107 && interrupts==before+6);
    fail_pool=fail_sync=TRUE;UINT faults=recovery_interrupts,records=recovery_records;
    trace_engine=&e;
    submit.SubmissionFenceId=109;
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    trace_engine=NULL;
    fail_pool=fail_sync=FALSE;
    CHECK(e.SubmittedFenceValid && e.LastSubmittedFence==submit.SubmissionFenceId);
    CHECK(e.RecoveryPending && !e.RecoveryNotified && e.RecoveryStatus==STATUS_NO_MEMORY && q.Paused);
    CHECK(e.LastCompletedFence==107 && recovery_interrupts==faults);
    CHECK(recovery_records==records+1 && recovery_interrupts_at_trace==faults &&
        recovery_trace_level==PASSIVE_LEVEL && recovery_record.Source==TgGpuRecoverySubmit &&
        recovery_record.Status==STATUS_NO_MEMORY && recovery_record.LastCompletedFence==107);
    CHECK(recovery_record.AdapterLuid.LowPart==e.AdapterLuid.LowPart &&
        recovery_record.AdapterLuid.HighPart==e.AdapterLuid.HighPart &&
        recovery_record.GraphicsGeneration==e.GraphicsGeneration &&
        recovery_record.CachedFifo==e.Channel.fifo_interrupt &&
        recovery_record.CachedMmu==e.Channel.mmu_fault &&
        recovery_record.CachedPbdma==e.Channel.pbdma_interrupt &&
        recovery_record.CachedPbdma1==e.Channel.pbdma_interrupt_1);
    CHECK(recovery_record.Flags==submit.Flags.Value &&
        recovery_record.Context==(ULONGLONG)(ULONG_PTR)submit.hContext &&
        recovery_record.DmaBytes==submit.DmaBufferSize &&
        recovery_record.PrivateBytes==submit.DmaBufferPrivateDataSize &&
        recovery_record.UmdPrivateBytes==submit.DmaBufferUmdPrivateDataSize &&
        recovery_record.SubmissionFence==submit.SubmissionFenceId);
    TG_GPU_DEBUG_REPORT retained;
    CHECK(TgGpuCopyDebugReport(&e.DebugCache,e.LastCompletedFence,0x117,&retained,sizeof(retained))==STATUS_SUCCESS);
    CHECK((retained.Flags&TgGpuDebugRecoveryValid) && retained.Recovery.Source==TgGpuRecoverySubmit &&
        retained.Recovery.Status==STATUS_NO_MEMORY && retained.Recovery.SubmissionFence==submit.SubmissionFenceId);
    CHECK(TgGpuRequestEngineRecovery(&e,STATUS_DEVICE_DATA_ERROR)==STATUS_SUCCESS && recovery_interrupts==faults+1);
    CHECK(TgGpuRequestEngineRecovery(&e,STATUS_DEVICE_NOT_READY)==STATUS_SUCCESS && recovery_interrupts==faults+1);
    CHECK(e.RecoveryStatus==STATUS_NO_MEMORY && e.LastCompletedFence==107);
    CHECK(recovery_records==records+1 && recovery_record.Source==TgGpuRecoverySubmit &&
        recovery_record.Status==STATUS_NO_MEMORY);
    CHECK(TgGpuStopWorkQueue(&q)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyContext(context.hContext)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyDevice(device.hDevice)==STATUS_SUCCESS);
    CHECK(ddi.DxgkDdiDestroyProcess(&e,process.hKmdProcess)==STATUS_SUCCESS);
    e.HardwareOwner=NULL;CHECK(TgGpuStopContextEngine(&e)==STATUS_SUCCESS);
    for(UINT i=0;i<64;++i)CHECK(!pool_used[i] && !memory_used[i]);
    for(UINT i=0;i<4;++i)CHECK(!graphics_used[i]);
}

/* Existing scheduler fixtures now supply the real inline submission ABI.
 * GPU execution is still an explicit model; these NOPs are not a draw. */
static NTSTATUS SubmitModel(TG_GPU_CONTEXT_ENGINE *e,const DXGKARG_SUBMITCOMMANDVIRTUAL *input)
{
    struct {struct tg_gpu_submit_request Header;UINT Words[64];} payload={0};
    DXGKARG_SUBMITCOMMANDVIRTUAL a=*input;
    if(!a.Flags.Paging && !a.Flags.ContextSwitch && !a.Flags.NullRendering &&
       a.DmaBufferSize && !(a.DmaBufferSize&3) && a.DmaBufferSize<=sizeof(payload.Words) &&
       !a.DmaBufferUmdPrivateDataSize && a.pDmaBufferPrivateData &&
       a.DmaBufferPrivateDataSize>=sizeof(TG_GPU_QUEUE_ENTRY)) {
        payload.Header=(struct tg_gpu_submit_request){TG_GPU_SUBMIT_ABI,
            sizeof(payload.Header)+a.DmaBufferSize,a.DmaBufferSize,0};
        a.pDmaBufferPrivateData=&payload;a.DmaBufferPrivateDataSize=sizeof(payload);
        a.DmaBufferUmdPrivateDataSize=payload.Header.size;
    }
    NTSTATUS status=TgGpuDdiSubmitCommandVirtual(e,&a);
    memset(payload.Words,0xdd,sizeof(payload.Words));
    return status;
}

static void NewerTimedOutSubmit(void)
{
    DXGKARG_SUBMITCOMMANDVIRTUAL newer={.SubmissionFenceId=0};
    CHECK(wait_test_engine && wait_test_engine->Creating==1);
    CHECK(wait_test_engine->LastSubmittedFence==UINT32_MAX);
    CHECK(TgGpuDdiSubmitCommandVirtual(wait_test_engine,&newer)==STATUS_SUCCESS);
    CHECK(wait_test_engine->Creating==1 && wait_test_engine->LastSubmittedFence==0);
}
static void TestSubmitGateFailure(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_CONTEXT_ENGINE e;static TG_GPU_WORK_QUEUE q;
    for(UINT path=0;path<3;++path) {
        memset(&e,0,sizeof(e));memset(&q,0,sizeof(q));
        TgGpuInitializeContextLifetime(&e);e.Stopping=FALSE;e.Dxgk=*dxgk;e.Commands.Handle=(HANDLE)1;
        CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);
        e.LastCompletedFence=17;q.DispatchGate.Header.SignalState=0; /* another owner */
        const UINT pools=PoolsInUse(),dma=interrupts,faults=recovery_interrupts,accesses=hw.reads+hw.writes;
        wait_test_engine=&e;wait_test_fence=path==2?0:88;
        DXGKARG_SUBMITCOMMANDVIRTUAL a={.SubmissionFenceId=path==2?UINT32_MAX:88};
        dispatch_wait_status=STATUS_TIMEOUT;
        if(path==1){e.Stopping=TRUE;TgGpuPauseWorkQueue(&q);}
        if(path==2)dispatch_wait_hook=NewerTimedOutSubmit;
        CHECK(TgGpuDdiSubmitCommandVirtual(&e,&a)==STATUS_SUCCESS);
        CHECK(e.SubmittedFenceValid && e.LastSubmittedFence==wait_test_fence && e.LastCompletedFence==17 && !e.Creating);
        CHECK(PoolsInUse()==pools && interrupts==dma && hw.reads+hw.writes==accesses &&
            IsListEmpty(&q.Pending) && !q.Current.Engine && !q.Servicing && q.DispatchGate.Header.SignalState==0);
        CHECK(recovery_interrupts==faults+(path!=1));
        if(path!=1)CHECK(e.RecoveryPending && e.RecoveryStatus==STATUS_IO_TIMEOUT &&
            recovery_record.Source==TgGpuRecoverySubmitGate && recovery_record.SubmissionFence==wait_test_fence);
        else {
            CHECK(!e.RecoveryPending);
            struct tg_gpu_power power={.owned=true,.ready=true};
            e.UserdBar1Ready=TRUE;
            CHECK(TgGpuResumeWorkQueue(&q,&power)==STATUS_DEVICE_NOT_READY && q.Paused);
        }
        CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==(path==1?STATUS_CANCELLED:STATUS_IO_TIMEOUT));
        CHECK(!q.Servicing && q.DispatchGate.Header.SignalState==0 && PoolsInUse()==pools);
        q.DispatchGate.Header.SignalState=1;dispatch_wait_status=STATUS_SUCCESS;wait_test_engine=NULL;
        CHECK(TgGpuStopWorkQueue(&q)==STATUS_SUCCESS);
    }
}

static VOID RequestPreempt(TG_GPU_CONTEXT_ENGINE *e,UINT fence)
{
    DXGKARG_PREEMPTCOMMAND a={.PreemptionFenceId=fence};UINT accesses=hw.reads+hw.writes;
    UINT pools_before=PoolsInUse(),traces_before=execution_records,faults_before=recovery_interrupts;
    level=DISPATCH_LEVEL;CHECK(TgGpuDdiPreemptCommand(e,&a)==STATUS_SUCCESS);
    CHECK(level==DISPATCH_LEVEL && !e->Creating && hw.reads+hw.writes==accesses &&
        PoolsInUse()==pools_before && execution_records==traces_before && recovery_interrupts==faults_before);
    level=PASSIVE_LEVEL;
}
static __declspec(noinline) VOID TestPreemption(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_CONTEXT_ENGINE e;static TG_GPU_WORK_QUEUE q;static TG_GPU_HARDWARE owner;
    static TG_GPU_QUEUE_ENTRY entries[3];static _Alignas(PAGE_SIZE) UCHAR table[TG_GPU_TABLE_BYTES];
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)4,table,{.QuadPart=0x90000000},sizeof(table)},.SegmentId=1};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100};DXGKARG_CREATEDEVICE device={0};
    DXGKARG_CREATECONTEXT create={.EngineAffinity=1,.Flags.VirtualAddressing=1};
    DXGKARG_SETROOTPAGETABLE root={.Address={1,0,0},.NumEntries=2};
    DXGKARG_SUBMITCOMMANDVIRTUAL submit={.DmaBufferVirtualAddress=0x10000,.DmaBufferSize=40,
        .pDmaBufferPrivateData=&entries[0],.DmaBufferPrivateDataSize=sizeof(entries[0])};
    struct tg_gpu_power power={.owned=true,.ready=true,.stage=TG_GPU_STAGE_READY};
    struct tg_gpu_power_io io={&hw,Read,Write,ReadPmic,WritePmic,Delay, NULL};
    struct tg_gpu_clock clock={0};DRIVER_INITIALIZATION_DATA ddi={0};TG_GPU_CONTEXT *c;
    UINT events=preemption_interrupts,dma=interrupts,pools,accesses,faults=recovery_interrupts;
    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,&tables)==STATUS_SUCCESS);TestGraphicsTemplate(&e);
    CHECK(TgGpuDdiCreateProcess(&e,&process)==STATUS_SUCCESS);device.hKmdProcess=process.hKmdProcess;
    CHECK(TgGpuDdiCreateDevice(&e,&device)==STATUS_SUCCESS);
    CHECK(TgGpuDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);c=create.hContext;
    root.hContext=c;TgGpuDdiSetRootPageTable(&e,&root);CHECK(c->Root.Valid);
    UINT before_reserve=PoolsInUse();
    fail_pool=TRUE;
    CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_NO_MEMORY && !q.Engine &&
        !e.QueueOwner && PoolsInUse()==before_reserve);
    fail_pool=FALSE;
    CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);pools=PoolsInUse();
    TG_GPU_WORK_QUEUE refused={0};
    CHECK(TgGpuInitializeWorkQueue(&refused,&e)==STATUS_DEVICE_BUSY && !refused.Engine &&
        e.QueueOwner==&q && PoolsInUse()==pools);
    memset(&hw,0,sizeof(hw));hw.mc=0x100;hw.pb=hw.map=hw.sched=1;hw.expected_root=0x900000;
    hw.cpu_fence=(UINT32 *)((UCHAR *)e.Commands.CpuAddress+TG_GPU_COMMAND_FENCE);
    owner.Engine=&e;owner.Ready=TRUE;owner.Power=power;e.HardwareOwner=&owner;
    e.UserdBar1Ready=TRUE;e.UserdBar1Offset=0x13000;e.LastCompletedFence=17;
    /* Preallocated records survive allocator failure, and stop cannot release
     * the pool while a DISPATCH caller still owns a detached record. */
    TG_GPU_QUEUE_ENTRY *held[TG_GPU_PREEMPT_RESERVE];
    level=DISPATCH_LEVEL;
    for(UINT i=0;i<TG_GPU_PREEMPT_RESERVE;++i) {
        held[i]=TgGpuReservePreempt(&q);CHECK(held[i]);
        for(UINT j=0;j<i;++j)CHECK(held[i]!=held[j]);
    }
    CHECK(!TgGpuReservePreempt(&q) && PoolsInUse()==pools);
    level=PASSIVE_LEVEL;CHECK(TgGpuStopWorkQueue(&q)==STATUS_DEVICE_BUSY && q.Engine==&e);
    level=DISPATCH_LEVEL;
    for(UINT i=0;i<TG_GPU_PREEMPT_RESERVE;++i)TgGpuReturnUnusedPreempt(&q,held[i]);
    level=PASSIVE_LEVEL;CHECK(!q.PreemptReserved && TgGpuResumeWorkQueue(&q,&power)==STATUS_SUCCESS);
    e.Creating=1;CHECK(TgGpuStopWorkQueue(&q)==STATUS_DEVICE_BUSY && q.PreemptStorage);
    e.Creating=0;CHECK(TgGpuResumeWorkQueue(&q,&power)==STATUS_SUCCESS);
    notify_engine=&e;notify_context=c;notify_references=0;
    TgGpuRegisterAdapterDdis(&ddi);CHECK(ddi.DxgkDdiPreemptCommand==TgGpuDdiPreemptCommand);
    CHECK(ddi.DxgkDdiResetFromTimeout==TgGpuDdiResetFromTimeout &&
        ddi.DxgkDdiRestartFromTimeout==TgGpuDdiRestartFromTimeout);
    trace_engine=&e;
    UINT execution_before=execution_records;
    expected_preemption=500;expected_preempt_completed=17;fail_pool=TRUE;RequestPreempt(&e,500);fail_pool=FALSE;
    CHECK(execution_records==execution_before && q.Preemptions==1 && q.PreemptReserved==1 &&
        PoolsInUse()==pools && preemption_interrupts==events);
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && preemption_interrupts==events+1);
    CHECK(execution_records==execution_before+1 &&
        execution_record.Source==TgGpuExecutionPreemptDequeued && execution_record.Status==STATUS_SUCCESS &&
        execution_record.RequestFence==500 && execution_record.LastCompletedFence==17 &&
        execution_trace_level==PASSIVE_LEVEL && execution_gate_held);
    TG_GPU_DEBUG_REPORT debug;
    CHECK(TgGpuCopyDebugReport(&e.DebugCache,e.LastCompletedFence,0x141,&debug,sizeof(debug))==STATUS_SUCCESS);
    CHECK(debug.Flags==TgGpuDebugExecutionValid && debug.Execution.RequestFence==500 &&
        debug.Execution.Source==TgGpuExecutionPreemptDequeued);
    CHECK(!q.Preemptions && !q.PreemptReserved && PoolsInUse()==pools && e.LastCompletedFence==17 && interrupts==dma);
    /* Cancel only the admitted prefix; the newer null-render packet remains. */
    e.EngineQueryFence=UINT32_MAX; /* the new idle-to-busy admission must resample */
    submit.hContext=c;submit.SubmissionFenceId=200;CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    CHECK(e.SubmittedFenceValid && e.LastSubmittedFence==200 && e.EngineQueryFence==17);
    expected_preemption=501;RequestPreempt(&e,501);
    CHECK(e.LastSubmittedFence==200); /* never substitute the preempt sequence */
    submit.Flags.NullRendering=1;submit.SubmissionFenceId=201;submit.pDmaBufferPrivateData=&entries[1];
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS && c->References==1);
    accesses=hw.reads+hw.writes;
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && preemption_interrupts==events+2);
    CHECK(!c->References && !entries[0].Work.Engine && e.LastCompletedFence==17 && interrupts==dma);
    CHECK(hw.reads+hw.writes==accesses && !IsListEmpty(&q.Pending));
    expected_fence=expected_driver_fence=201;
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && e.LastCompletedFence==201);
    /* A real in-flight record must finish and retire before preemption; the
     * second captured record is canceled without touching its command bytes. */
    submit.Flags.Value=0;submit.SubmissionFenceId=202;submit.pDmaBufferPrivateData=&entries[0];
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    submit.SubmissionFenceId=203;submit.pDmaBufferPrivateData=&entries[1];
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    ((UCHAR *)e.Commands.CpuAddress)[TG_GPU_COMMAND_BYTES-1]=0xa5;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING && c->References==2);
    CHECK(q.CurrentOwned && q.CurrentOwned->Snapshot && q.CurrentOwned->Snapshot->Bytes==40);
    CHECK(q.Current.DmaAddress==q.Current.InternalVa+TG_GPU_COMMAND_CAPTURE &&
        !*(UINT *)((UCHAR *)e.Commands.CpuAddress+TG_GPU_COMMAND_CAPTURE) &&
        !((UCHAR *)e.Commands.CpuAddress)[TG_GPU_COMMAND_BYTES-1]);
    expected_preemption=502;expected_preempt_completed=202;RequestPreempt(&e,502);
    /* Full snapshots remain available to an explicit PASSIVE observer. */
    TgGpuTraceExecutionState(&e,TgGpuExecutionPreempt,STATUS_SUCCESS,502,NULL);
    CHECK(execution_record.Source==TgGpuExecutionPreempt && execution_record.RequestFence==502 &&
        execution_record.Context==(UINT64)(ULONG_PTR)c && execution_record.SubmissionFence==202 &&
        execution_record.LastCompletedFence==201 && execution_record.Stage==TgGpuExecutionGpuFence &&
        execution_record.DmaBytes==40 && execution_record.Expected==q.Current.Expected &&
        execution_record.Observed==~execution_record.Expected &&
        execution_record.Observed==hw.gpu_fence && execution_record.PollCount==1 &&
        (execution_record.WorkFlags&(1u|256u|32768u))==(1u|256u|32768u) &&
        !(execution_record.WorkFlags&(1024u|65536u)) && (execution_record.QueueFlags&256u));
    q.Current.HardwareBusy=TRUE;accesses=hw.reads+hw.writes;
    TgGpuTraceExecutionState(&e,TgGpuExecutionPreempt,STATUS_SUCCESS,502,NULL);
    CHECK((execution_record.WorkFlags&64u) && !(execution_record.QueueFlags&256u) &&
        !execution_record.ChannelStage && !execution_record.ChannelRegister &&
        !execution_record.ChannelValue && hw.reads+hw.writes==accesses);
    q.Current.HardwareBusy=FALSE;
    /* Retain only the owned snapshot, after admission is paused and the
     * worker is out. Inspect chunk boundaries and exact copied bytes without
     * issuing GPU I/O or changing completion/ownership state. */
    CHECK(TgGpuWaitForGate(&q.DispatchGate,NULL)==STATUS_SUCCESS);
    q.Paused=TRUE;accesses=hw.reads+hw.writes;
    UINT trace_pools=PoolsInUse(),trace_refs=c->References;
    packet_trace_enabled=FALSE;TgGpuTraceResetWork(&q,&io,&power);
    CHECK(!packet_trace_chunks && hw.reads+hw.writes==accesses);
    packet_trace_enabled=TRUE;TgGpuTraceResetWork(&q,NULL,NULL);
    CHECK(packet_trace_chunks==1 && packet_trace_bytes==40 && packet_trace_record.SubmissionFence==202 &&
        packet_trace_record.Expected==q.Current.Expected && !packet_trace_record.Hardware.flags);
    for(UINT i=0;i<40;++i)CHECK(packet_trace_data[i]==((UCHAR *)q.CurrentOwned->Snapshot->Words)[i]);
    static _Alignas(8) UCHAR large_capture[sizeof(TG_GPU_COMMAND_SNAPSHOT)+2052];
    TG_GPU_COMMAND_SNAPSHOT *original=q.CurrentOwned->Snapshot,*large=(void *)large_capture;
    large->Bytes=2052;for(UINT i=0;i<2052;++i)((UCHAR *)large->Words)[i]=(UCHAR)(i*37+11);
    q.CurrentOwned->Snapshot=large;q.Current.DmaBytes=2052;packet_trace_bytes=packet_trace_chunks=0;
    TgGpuTraceResetWork(&q,NULL,NULL);
    CHECK(packet_trace_chunks==3 && packet_trace_bytes==2052 && packet_trace_record.Offset==2048 &&
        packet_trace_record.ChunkBytes==4 && packet_trace_record.CommandBytes==2052);
    for(UINT i=0;i<2052;++i)CHECK(packet_trace_data[i]==(UCHAR)(i*37+11));
    q.CurrentOwned->Snapshot=original;q.Current.DmaBytes=40;q.Paused=FALSE;
    (VOID)KeReleaseMutex(&q.DispatchGate,FALSE);
    CHECK(hw.reads+hw.writes==accesses && PoolsInUse()==trace_pools && c->References==trace_refs &&
        !q.Current.GpuCompleted && !q.Current.Retired && e.LastCompletedFence==201);
    submit.Flags.NullRendering=1;submit.SubmissionFenceId=204;submit.pDmaBufferPrivateData=&entries[2];
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING && c->References==2);
    CHECK(preemption_interrupts==events+2 && e.LastCompletedFence==201);
    hw.gpu_fence=q.Current.Expected;expected_fence=expected_driver_fence=202;notify_references=1;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && e.LastCompletedFence==202);
    CHECK(preemption_interrupts==events+2 && c->References==1);notify_references=0;accesses=hw.reads+hw.writes;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS && preemption_interrupts==events+3);
    CHECK(hw.reads+hw.writes==accesses && !c->References && e.LastCompletedFence==202);
    expected_fence=expected_driver_fence=204;
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && e.LastCompletedFence==204);
    /* Several preemption fences must each notify exactly once, in order. */
    submit.Flags.Value=0;submit.SubmissionFenceId=205;submit.pDmaBufferPrivateData=&entries[0];
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);RequestPreempt(&e,503);
    submit.SubmissionFenceId=206;submit.pDmaBufferPrivateData=&entries[1];
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);RequestPreempt(&e,504);
    expected_preemption=503;expected_preempt_completed=204;notify_references=1;
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && q.Preemptions==1 && c->References==1);
    expected_preemption=504;notify_references=0;
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && !q.Preemptions && !c->References);
    CHECK(preemption_interrupts==events+5 && e.LastCompletedFence==204 && PoolsInUse()==pools);
    /* A rejected fence behind an aborted packet must not overtake it. */
    submit.SubmissionFenceId=207;submit.pDmaBufferPrivateData=&entries[0];
    CHECK(SubmitModel(&e,&submit)==STATUS_SUCCESS);
    submit.SubmissionFenceId=208;submit.DmaBufferSize=3;submit.pDmaBufferPrivateData=&entries[1];
    CHECK(SubmitModel(&e,&submit)==STATUS_INVALID_PARAMETER);
    CHECK(execution_record.Source==TgGpuExecutionSubmitFailure &&
        execution_record.Status==STATUS_INVALID_PARAMETER && execution_record.RequestFence==208 &&
        execution_record.RequestContext==(UINT64)(ULONG_PTR)c && execution_record.RequestDmaBytes==3 &&
        execution_record.PrivateBytes==submit.DmaBufferPrivateDataSize && execution_gate_held);
    RequestPreempt(&e,505);expected_preemption=505;expected_preempt_completed=204;
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_SUCCESS && e.LastCompletedFence==204 && !c->References);
    CHECK(preemption_interrupts==events+6 && PoolsInUse()==pools);
    /* Failed interrupt synchronization retains the owned marker until reset. */
    RequestPreempt(&e,506);fail_sync=TRUE;
    CHECK(TgGpuServiceWorkQueue(&q,NULL,NULL)==STATUS_UNSUCCESSFUL && e.Notification==&q.Current);
    CHECK(execution_record.Source==TgGpuExecutionWorkerFailure &&
        execution_record.Status==STATUS_UNSUCCESSFUL && execution_record.QueueFailure==STATUS_UNSUCCESSFUL &&
        execution_record.Stage==TgGpuExecutionNotify && execution_gate_held &&
        execution_trace_level==PASSIVE_LEVEL);
    CHECK(PoolsInUse()==pools && q.PreemptReserved==1 && preemption_interrupts==events+6);
    fail_sync=FALSE;CHECK(TgGpuResetWorkQueue(&q,NULL,&power,&clock)==STATUS_SUCCESS);
    CHECK(!e.Notification && !q.Current.Engine && PoolsInUse()==pools && e.LastCompletedFence==204);
    CHECK(TgGpuResumeWorkQueue(&q,&power)==STATUS_SUCCESS);
    UINT records=recovery_records;
    level=DISPATCH_LEVEL;
    for(UINT i=0;i<TG_GPU_PREEMPT_RESERVE;++i){held[i]=TgGpuReservePreempt(&q);CHECK(held[i]);}
    level=PASSIVE_LEVEL;
    trace_engine=&e;accesses=hw.reads+hw.writes;RequestPreempt(&e,507);
    CHECK(!e.RecoveryPending && !e.RecoveryNotified && e.DeferredRecovery &&
        recovery_interrupts==faults && recovery_records==records && e.LastCompletedFence==204);
    CHECK(TgGpuServiceDeferredFault(&e));
    level=DISPATCH_LEVEL;
    for(UINT i=0;i<TG_GPU_PREEMPT_RESERVE;++i)TgGpuReturnUnusedPreempt(&q,held[i]);
    level=PASSIVE_LEVEL;
    trace_engine=NULL;
    CHECK(e.RecoveryPending && e.RecoveryNotified && e.RecoveryStatus==STATUS_NO_MEMORY && q.Paused);
    CHECK(recovery_interrupts==faults+1 && preemption_interrupts==events+6 && e.LastCompletedFence==204);
    CHECK(recovery_records==records+1 && recovery_interrupts_at_trace==faults &&
        recovery_trace_level==PASSIVE_LEVEL && recovery_record.Source==TgGpuRecoveryPreempt &&
        recovery_record.Status==STATUS_NO_MEMORY && recovery_record.LastCompletedFence==204 &&
        !recovery_record.Context && !recovery_record.Flags && !recovery_record.DmaBytes &&
        !recovery_record.PrivateBytes && !recovery_record.UmdPrivateBytes && !recovery_record.SubmissionFence);
    CHECK(hw.reads+hw.writes==accesses && PoolsInUse()==pools);
    e.Resetting=TRUE;
    CHECK(TgGpuRequestEngineRecovery(&e,STATUS_DEVICE_DATA_ERROR)==STATUS_DEVICE_NOT_READY);
    CHECK(recovery_interrupts==faults+1 && e.RecoveryStatus==STATUS_NO_MEMORY);e.Resetting=FALSE;
    CHECK(recovery_records==records+1 && recovery_record.Source==TgGpuRecoveryPreempt);
    CHECK(TgGpuStopWorkQueue(&q)==STATUS_SUCCESS);e.HardwareOwner=NULL;
    notify_engine=NULL;notify_context=NULL;
    CHECK(TgGpuDdiDestroyContext(c)==STATUS_SUCCESS && TgGpuDdiDestroyDevice(device.hDevice)==STATUS_SUCCESS);
    CHECK(TgGpuDdiDestroyProcess(&e,process.hKmdProcess)==STATUS_SUCCESS && TgGpuStopContextEngine(&e)==STATUS_SUCCESS);
    for(UINT i=0;i<64;++i)CHECK(!pool_used[i] && !memory_used[i]);
    for(UINT i=0;i<4;++i)CHECK(!graphics_used[i]);
}

static __declspec(noinline) VOID TestQueuedProgramState(const DXGKRNL_INTERFACE *dxgk)
{
    static TG_GPU_CONTEXT_ENGINE e;static TG_GPU_WORK_QUEUE q;static TG_GPU_HARDWARE owner;
    static _Alignas(PAGE_SIZE) UCHAR mapping[2*TG_GPU_TABLE_BYTES];
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)99,mapping,{.QuadPart=0x94000000},sizeof(mapping)},.SegmentId=1};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100};
    DXGKARG_CREATEDEVICE device={0};
    DXGKARG_CREATECONTEXT create={.EngineAffinity=1,.Flags.VirtualAddressing=1};
    DXGKARG_SETROOTPAGETABLE root={.Address={1,0,0},.NumEntries=TG_GPU_TABLE_ENTRIES};
    struct tg_gpu_power power={.owned=true,.ready=true,.stage=TG_GPU_STAGE_READY};
    struct tg_gpu_power_io io={&hw,Read,Write,ReadPmic,WritePmic,Delay, NULL};
    enum { MME_WORDS=sizeof(tg_gpu_nvk_mme_init)/sizeof(UINT) };
    static struct {
        struct tg_gpu_submit_request Header;
        UINT Words[MME_WORDS+19];
    } bind;
    const UINT setup[]={
         0x20020000|(TG_GPU_NVK_MME_CB0_ADDR_HI>>2),0,0x18000,
         0xa0010000|(NVB197_CALL_MME_MACRO(NVK_MME_SELECT_CB0)>>2),0,
         0x2003055d,0,0x7fe0,1, /* Texture headers, spanning two mapped pages. */
         0x20030000|(NVB197_SET_TEX_SAMPLER_POOL_A>>2),0,0x9000,0,
         0x20020582,1,0,        /* Program region at 4 GiB. */
         0x80110810,0x20010811,0x7fb0 /* Vertex program header/instructions. */
    };
    struct {struct tg_gpu_submit_request Header;UINT Words[6];} draw={
        {TG_GPU_SUBMIT_ABI,sizeof(draw),sizeof(draw.Words),0},
        {0xa0050000|(NVB197_CALL_MME_MACRO(NVK_MME_DRAW)>>2),3,3,1,0,0}
    };
    DXGKARG_SUBMITCOMMANDVIRTUAL submit={.DmaBufferVirtualAddress=0x10000,
        .DmaBufferSize=sizeof(bind.Words),.pDmaBufferPrivateData=&bind,
        .DmaBufferPrivateDataSize=sizeof(bind),.DmaBufferUmdPrivateDataSize=sizeof(bind),
        .SubmissionFenceId=300};
    UINT64 *directory=(UINT64 *)mapping,*leaf=(UINT64 *)(mapping+TG_GPU_TABLE_BYTES);
    UINT before=interrupts;
    CHECK(sizeof(setup)==19*sizeof(UINT));
    bind.Header=(struct tg_gpu_submit_request){TG_GPU_SUBMIT_ABI,sizeof(bind),sizeof(bind.Words),0};
    RtlCopyMemory(bind.Words,tg_gpu_nvk_mme_init,sizeof(tg_gpu_nvk_mme_init));
    RtlCopyMemory(bind.Words+MME_WORDS,setup,sizeof(setup));
    CHECK(tg_gpu_pde_small(0x94020000,&directory[0]));
    directory[1u<<(32-TG_GPU_DIRECTORY_SHIFT)]=directory[0];
    CHECK(tg_gpu_pte_4k(0x80010000,true,true,&leaf[7]));
    CHECK(tg_gpu_pte_4k(0x80011000,true,true,&leaf[8]));
    CHECK(tg_gpu_pte_4k(0x80012000,true,true,&leaf[9]));
    CHECK(tg_gpu_pte_4k(0x80013000,false,true,&leaf[24]));
    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,&tables)==STATUS_SUCCESS);TestGraphicsTemplate(&e);
    CHECK(TgGpuDdiCreateProcess(&e,&process)==STATUS_SUCCESS);device.hKmdProcess=process.hKmdProcess;
    CHECK(TgGpuDdiCreateDevice(&e,&device)==STATUS_SUCCESS);
    CHECK(TgGpuDdiCreateContext(device.hDevice,&create)==STATUS_SUCCESS);
    TG_GPU_CONTEXT *c=create.hContext;root.hContext=c;
    TgGpuDdiSetRootPageTable(&e,&root);CHECK(c->Root.Valid);
    CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);
    memset(&hw,0,sizeof(hw));hw.mc=0x100;hw.pb=hw.map=hw.sched=1;hw.expected_root=0x940000;
    hw.cpu_fence=(UINT32 *)((UCHAR *)e.Commands.CpuAddress+TG_GPU_COMMAND_FENCE);
    owner.Engine=&e;owner.Ready=TRUE;owner.Power=power;e.HardwareOwner=&owner;
    e.UserdBar1Ready=TRUE;e.UserdBar1Offset=0x13000;
    submit.hContext=c;
    CHECK(TgGpuDdiSubmitCommandVirtual(&e,&submit)==STATUS_SUCCESS);
    CHECK(!c->Programs.end[TG_GPU_PROGRAM_3D] && c->References==1);
    /* Queue the dependent draw before the binding packet executes. It is
     * well-formed; validating against retired state here falsely removes
     * the device. Both packets must retain their place and context owner. */
    submit.DmaBufferSize=sizeof(draw.Words);submit.pDmaBufferPrivateData=&draw;
    submit.DmaBufferPrivateDataSize=submit.DmaBufferUmdPrivateDataSize=sizeof(draw);
    submit.SubmissionFenceId=301;
    struct tg_gpu_command_va va;TG_GPU_COMMAND_SNAPSHOT *snapshot=NULL;
    CHECK(TgGpuGetCommandVa(&e,c,&va)==STATUS_SUCCESS);
    CHECK(TgGpuCaptureCommandSnapshot(&submit,&va,&snapshot)==STATUS_SUCCESS);
    CHECK(snapshot->Info.requires_mme && snapshot->Info.requires_cb0 &&
          snapshot->Info.requires_program==(1u<<TG_GPU_PROGRAM_3D));
    TgGpuFreeCommandSnapshot(snapshot);
    CHECK(TgGpuDdiSubmitCommandVirtual(&e,&submit)==STATUS_SUCCESS);
    CHECK(c->References==2 && !e.RecoveryPending && !c->Programs.end[TG_GPU_PROGRAM_3D]);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING);
    hw.gpu_fence=q.Current.Expected;expected_fence=expected_driver_fence=300;
    notify_engine=&e;notify_context=c;notify_references=1;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS);
    CHECK(e.LastCompletedFence==300 && c->Programs.end[TG_GPU_PROGRAM_3D]==0x200000000);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING);
    hw.gpu_fence=q.Current.Expected;expected_fence=expected_driver_fence=301;notify_references=0;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS);
    CHECK(e.LastCompletedFence==301 && interrupts==before+2 && !c->References);
    CHECK(IsListEmpty(&q.Pending) && !q.Current.Engine && !e.Active && !e.Notification);
    /* Verify 3-entry indirect draw submission through snapshot, mapping check, and GPFIFO put=3. */
    struct {
        struct tg_gpu_submit_request Header;
        struct tg_gpu_submit_indirect Indirect;
        UINT Words[4];
    } ind_draw={
        {TG_GPU_SUBMIT_ABI_INDIRECT,sizeof(ind_draw),sizeof(ind_draw.Words),0},
        {.address=0x9000,.bytes=16,.suffix_offset=0},
        {0x8001001e, /* IMMD WFI SCOPE_ALL */
         0xa0060000|(NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDIRECT)>>2),1,0}
    };
    submit.DmaBufferSize=sizeof(ind_draw.Words);submit.pDmaBufferPrivateData=&ind_draw;
    submit.DmaBufferPrivateDataSize=submit.DmaBufferUmdPrivateDataSize=sizeof(ind_draw);
    submit.SubmissionFenceId=302;
    CHECK(TgGpuDdiSubmitCommandVirtual(&e,&submit)==STATUS_SUCCESS && c->References==1);
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_PENDING);
    CHECK(q.Current.IndirectBytes==16 && q.Current.IndirectAddress==0x9000 &&
          q.Current.GpPut==3 && hw.userd_put==3);
    hw.gpu_fence=q.Current.Expected;expected_fence=expected_driver_fence=302;notify_references=0;
    CHECK(TgGpuServiceWorkQueue(&q,&io,&power)==STATUS_SUCCESS);
    CHECK(e.LastCompletedFence==302 && interrupts==before+3 && !c->References);
    notify_engine=NULL;notify_context=NULL;
    CHECK(TgGpuStopWorkQueue(&q)==STATUS_SUCCESS);e.HardwareOwner=NULL;
    CHECK(TgGpuDdiDestroyContext(c)==STATUS_SUCCESS && TgGpuDdiDestroyDevice(device.hDevice)==STATUS_SUCCESS);
    CHECK(TgGpuDdiDestroyProcess(&e,process.hKmdProcess)==STATUS_SUCCESS && TgGpuStopContextEngine(&e)==STATUS_SUCCESS);
    for(UINT i=0;i<64;++i)CHECK(!pool_used[i] && !memory_used[i]);
    for(UINT i=0;i<4;++i)CHECK(!graphics_used[i]);
}

static VOID TestCommandSnapshots(void)
{
    static struct {struct tg_gpu_submit_request Header;UINT Words[TG_GPU_SUBMIT_MAX_BYTES/4];} payload;
    TG_GPU_COMMAND_SNAPSHOT *snapshot=NULL;UINT pools=PoolsInUse();
    DXGKARG_SUBMITCOMMANDVIRTUAL a={.DmaBufferSize=TG_GPU_SUBMIT_MAX_BYTES,
        .pDmaBufferPrivateData=&payload,.DmaBufferPrivateDataSize=sizeof(payload),
        .DmaBufferUmdPrivateDataSize=sizeof(payload)};
    payload.Header=(struct tg_gpu_submit_request){TG_GPU_SUBMIT_ABI,sizeof(payload),a.DmaBufferSize,0};
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_SUCCESS && snapshot &&
        snapshot->Bytes==TG_GPU_SUBMIT_MAX_BYTES && PoolsInUse()==pools+1 &&
        !snapshot->Info.requires_mme && !snapshot->Info.uploads_mme);
    payload.Words[0]=0x20010014;CHECK(!snapshot->Words[0]);
    TgGpuFreeCommandSnapshot(snapshot);snapshot=NULL;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER && !snapshot);
    payload.Words[0]=0xa0010e00; /* SELECT_CB0 with no preceding upload. */
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_SUCCESS && snapshot &&
        snapshot->Info.requires_mme && snapshot->Info.requires_cb0 && !snapshot->Info.uploads_mme);
    TgGpuFreeCommandSnapshot(snapshot);snapshot=NULL;
    const struct tg_gpu_command_va va={0x30000,0x20000,0x30000};
    /* A complete FIFO event acquire, followed by the zero-filled NOPs. */
    payload.Words[0]=0x20040004;
    payload.Words[2]=0x1fffc;
    payload.Words[3]=1;
    payload.Words[4]=0x01001001;
    CHECK(TgGpuCaptureCommandSnapshot(&a,&va,&snapshot)==STATUS_SUCCESS && snapshot &&
        snapshot->Info.va_end==va.reserved_base && snapshot->Info.reserved_base==va.reserved_base);
    TgGpuFreeCommandSnapshot(snapshot);snapshot=NULL;
    payload.Words[2]=(UINT)va.reserved_base;
    CHECK(TgGpuCaptureCommandSnapshot(&a,&va,&snapshot)==STATUS_INVALID_PARAMETER && !snapshot);
    RtlZeroMemory(payload.Words,5*sizeof(UINT));
    payload.Words[0]=0;payload.Header.reserved=1;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER);
    payload.Header.reserved=0;payload.Header.version++;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER);
    payload.Header.version--;payload.Header.size--;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER);
    payload.Header.size++;a.DmaBufferUmdPrivateDataSize--;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER);
    a.DmaBufferUmdPrivateDataSize++;a.DmaBufferPrivateDataSize--;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER);
    a.DmaBufferPrivateDataSize++;a.DmaBufferSize+=4;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER);
    a.DmaBufferSize-=4;fail_pool=TRUE;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_NO_MEMORY && !snapshot);fail_pool=FALSE;
    a.pDmaBufferPrivateData=NULL;
    CHECK(TgGpuCaptureCommandSnapshot(&a,NULL,&snapshot)==STATUS_INVALID_PARAMETER && PoolsInUse()==pools);
}

static UINT32 fault_test_read32(void *ctx, UINT32 address)
{
    const ULONG *regs = ctx;
    if (address < 0x57000000u || address >= 0x57800010u) return UINT32_MAX;
    return regs[(address - 0x57000000u) / 4u];
}

static __declspec(noinline) VOID TestFaultIsr(const DXGKRNL_INTERFACE *dxgk,
    TG_GPU_TABLE_SEGMENT *tables)
{
    static ULONG gpu_regs[0x800010u / sizeof(ULONG)];
    static ULONG lic_regs[T214_GPU_LIC_SIZE / sizeof(ULONG)];
    static TG_GPU_CONTEXT_ENGINE e;
    static TG_GPU_WORK_QUEUE q;
    struct tg_gpu_fault_status status={0};
    UINT pools=PoolsInUse();

    memset(gpu_regs,0,sizeof(gpu_regs));
    memset(lic_regs,0,sizeof(lic_regs));
    memset(&e,0,sizeof(e));
    memset(&q,0,sizeof(q));

    TgGpuInitializeContextLifetime(&e);
    CHECK(TgGpuInitializeContextEngine(&e,dxgk,tables)==STATUS_SUCCESS);
    CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);
    e.AdapterLuid=(LUID){0x55aa,1};

    TgTestFaultLic(lic_regs,FALSE,FALSE);
    /* An invalid snapshot must still gate inherited delivery on both sides.
     * Never RMW an unreadable class or sample GPU fault status while unarmed. */
    gpu_regs[0x140/4]=1;
    lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
    lic_regs[0]=T214_GPU_LIC_STALL;
    lic_regs[24/4]=MAXULONG;
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_DEVICE_DATA_ERROR);
    CHECK(!e.FaultIsr.Armed && !gpu_regs[0x140/4] && !lic_regs[0] &&
          lic_regs[12/4]==0x1234u && lic_regs[24/4]==MAXULONG);

    /* B09: arm_sync rejects 0xffffffff on LIC_CLASS without modifying it. */
    lic_regs[12/4]=0x00001234u;
    lic_regs[24/4]=MAXULONG;
    gpu_regs[0x2140/4]=0x40000000u|TG_GPU_FIFO_ERROR_MASK;
    gpu_regs[0x4010c/4]=0x01000010u;
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_DEVICE_DATA_ERROR);
    CHECK(lic_regs[24/4]==MAXULONG && e.FaultIsr.Armed==0);

    lic_regs[0]=T214_GPU_LIC_STALL;
    lic_regs[12/4]=T214_GPU_LIC_STALL|2;
    lic_regs[24/4]=T214_GPU_LIC_STALL|8;
    gpu_regs[0x140/4]=1;
    TgTestDropNextFirClear=TRUE; /* Post-enable verification sees pending. */
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_DEVICE_DATA_ERROR);
    CHECK(!e.FaultIsr.Armed && !e.FaultIsr.PendingRestore &&
          !gpu_regs[0x140/4] && !lic_regs[0] && lic_regs[12/4]==2 &&
          lic_regs[24/4]==(T214_GPU_LIC_STALL|8));
    gpu_regs[0x140/4]=MAXULONG; /* Retain the unverified GPU gate until retry. */
    lic_regs[12/4]|=T214_GPU_LIC_STALL;
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_DEVICE_DATA_ERROR);
    CHECK(!e.FaultIsr.Armed && e.FaultIsr.PendingRestore && e.FaultIsr.GpuRegs==gpu_regs &&
          !e.FaultIsr.LicRegs && lic_regs[12/4]==2 && gpu_regs[0x140/4]==MAXULONG);
    CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);
    CHECK(!e.FaultIsr.PendingRestore && !e.FaultIsr.GpuRegs && !gpu_regs[0x140/4]);

    /* B09: arm_sync rolls back GPU masks when LIC_IER readback lacks SPI 157. */
    TgTestFaultLic(lic_regs,TRUE,FALSE);
    lic_regs[12/4]=0x00001234u; /* ignored IER_SET */
    lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
    gpu_regs[0x2140/4]=0x40000000u|0x1u;
    gpu_regs[0x4010c/4]=0x01000010u;
    gpu_regs[0x640/4]=0x00000040u;
    gpu_regs[0x140/4]=1u; /* inherited master must not be restored */
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_DEVICE_DATA_ERROR);
    CHECK(e.FaultIsr.Armed==0 && gpu_regs[0x140/4]==0u &&
          gpu_regs[0x2140/4]==(0x40000000u|0x1u) &&
          gpu_regs[0x4010c/4]==0x01000010u &&
          gpu_regs[0x640/4]==0x00000040u &&
          lic_regs[24/4]==(T214_GPU_LIC_STALL|0x8u));

    /* Arm succeeds only when LIC_IER readback shows SPI 157 enabled (simulate W1S on IER).
     * Physical GM20B cold reset leaves NV_PMC_INTR_MSK_0 (0x640) at ~0u (0xffffffff)
     * and LIC_IER can also be a full 32-bit enabled bitmap (~0u): verify both rollback
     * and arm/disarm preserve full-bitmap snapshots without false MAXULONG rejection! */
    lic_regs[12/4]=0x00001234u; /* missing T214_GPU_LIC_STALL -> triggers rollback of 0x640=~0u */
    lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
    gpu_regs[0x640/4]=MAXULONG;
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_DEVICE_DATA_ERROR);
    CHECK(e.FaultIsr.Armed==0 && !e.FaultIsr.GpuSaved && !e.FaultIsr.PendingRestore &&
          gpu_regs[0x640/4]==MAXULONG);

    TgTestFaultLic(lic_regs,FALSE,FALSE);
    lic_regs[12/4]=MAXULONG;
    lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
    gpu_regs[0x640/4]=MAXULONG;
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);
    CHECK(e.FaultIsr.Armed==1 && gpu_regs[0x640/4]==TG_GPU_MC_STALL_MASK &&
          e.FaultIsr.SavedPmcMask==MAXULONG && lic_regs[12/4]==(MAXULONG & ~T214_GPU_LIC_NONSTALL));
    CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);
    CHECK(!e.FaultIsr.LicSaved && !e.FaultIsr.GpuSaved && !e.FaultIsr.PendingRestore);
    CHECK(lic_regs[12/4]==(MAXULONG & ~(T214_GPU_LIC_STALL | T214_GPU_LIC_NONSTALL)) && !gpu_regs[0x140/4]);
    /* Reset Epoch back to 0 so the existing Epoch==1 sequence below runs identically. */
    e.FaultIsr.Epoch=0;
    gpu_regs[0x640/4]=MAXULONG;

    lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
    lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);
    CHECK(e.FaultIsr.Armed==1 && e.FaultIsr.Epoch==1 && gpu_regs[0x140/4]==1u && gpu_regs[0x640/4]==TG_GPU_MC_STALL_MASK);
    CHECK(!(gpu_regs[0x2140/4]&0x40000000u) && !(gpu_regs[0x4010c/4]&0x01000000u));
    CHECK(!(lic_regs[24/4]&T214_GPU_LIC_STALL) && (lic_regs[16/4]&T214_GPU_LIC_STALL));

    /* An unclaimed nonstall route is closed at both gates without faulting. */
    lic_regs[0]=T214_GPU_LIC_NONSTALL|4u;
    lic_regs[12/4]|=T214_GPU_LIC_NONSTALL;
    gpu_regs[0x144/4]=1u;
    CHECK(!TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk) && e.FaultIsr.Armed==1);
    CHECK(e.FaultIsr.UnclaimedCount==1 && e.FaultIsr.NonstallMaskCount==1 &&
          !gpu_regs[0x144/4] && lic_regs[0]==4u && lic_regs[12/4]==(0x1234u|T214_GPU_LIC_STALL));
    CHECK(e.FaultIsr.IsrProbeEnterCount==1 && e.FaultIsr.IsrProbeDoneCount==1);

    /* B03/B04/B08: Minimal DIRQL top-half masks GPU 0x140 and LIC only, NEVER
     * touches SCHED_DISABLE (0x2630), PMC_ENABLE_PB (0x204), or W1C 0x259c/0x2100.
     * Use real NVIDIA GM20B SYS (0x122120..12c, STATUS0 bit8) and GPC0
     * (0x128120..12c, STATUS1 bit0) addresses with 8 distinct values (T4/B08). */
    gpu_regs[0x100/4]=TG_GPU_MC_STALL_PFIFO|TG_GPU_MC_STALL_PRIV_RING;
    gpu_regs[0x2100/4]=0x10000000u;
    gpu_regs[0x259c/4]=(1u<<2)|(1u<<5);
    gpu_regs[0x204/4]=1u;
    gpu_regs[0x2630/4]=0u;
    gpu_regs[0x1100/4]=0x8u;
    gpu_regs[0x9084/4]=0x80123400u;
    gpu_regs[0x9088/4]=0x00abcdefu;
    gpu_regs[0x908c/4]=0xbad00002u;
    gpu_regs[(0x2800+2*16)/4]=0x80094000u;
    gpu_regs[(0x2804+2*16)/4]=0xdeadbee0u;
    gpu_regs[(0x2808+2*16)/4]=0x00000001u;
    gpu_regs[(0x280c+2*16)/4]=0x800000eau;
    gpu_regs[(0x2800+5*16)/4]=0x80095000u;
    gpu_regs[(0x2804+5*16)/4]=0xcafeb000u;
    gpu_regs[(0x2808+5*16)/4]=0x00000002u;
    gpu_regs[(0x280c+5*16)/4]=0x800000ebu;
    gpu_regs[0x120058/4]=0x100u; /* STATUS0 bit 8 = SYS write error */
    gpu_regs[0x12005c/4]=0x001u; /* STATUS1 bit 0 = GPC0 error */
    gpu_regs[0x122120/4]=0x11112222u;
    gpu_regs[0x122124/4]=0x33334444u;
    gpu_regs[0x122128/4]=0x000000a5u;
    gpu_regs[0x12212c/4]=0xbad00101u;
    gpu_regs[0x128120/4]=0x55556666u;
    gpu_regs[0x128124/4]=0x77778888u;
    gpu_regs[0x128128/4]=0x0000005au;
    gpu_regs[0x12812c/4]=0xbad00202u;
    const UINT before_isr=fault_isr_records,before_rec=recovery_records;
    KIRQL old=level;level=3;in_sync=TRUE;
    CHECK(TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk));
    in_sync=FALSE;level=old;
    CHECK(e.FaultIsr.Armed==0 && e.FaultIsr.Faulted==1 && e.FaultIsr.DpcPending==1);
    CHECK(e.FaultIsr.FaultEpoch==1 && e.FaultIsr.IsrEnterCount==1 && e.FaultIsr.IsrMaskCount==1);
    CHECK(e.FaultIsr.IsrProbeEnterCount==2 && e.FaultIsr.IsrProbeDoneCount==2);
    /* Top-half masked stall IRQ without mutating worker-owned registers or clearing evidence. */
    CHECK(gpu_regs[0x140/4]==0u && (lic_regs[20/4]&T214_GPU_LIC_STALL));
    CHECK(gpu_regs[0x204/4]==1u && gpu_regs[0x2630/4]==0u && gpu_regs[0x259c/4]==((1u<<2)|(1u<<5)));
    CHECK(TgGpuIsFaultLatched(&e.FaultIsr));
    /* A second entry while disarmed must not read PRI, overwrite the slot
     * or queue a second DPC. Preserve every neighboring FIR/IER bit. */
    {
        const LONG probed=e.FaultIsr.IsrProbeEnterCount;
        lic_regs[0]=2u;
        lic_regs[12/4]|=T214_GPU_LIC_NONSTALL;
        gpu_regs[0x144/4]=1u;
        CHECK(!TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk) && !e.FaultIsr.DisarmedMaskCount);
        CHECK(e.FaultIsr.NonstallMaskCount==2 && e.FaultIsr.UnclaimedCount==2 &&
              gpu_regs[0x144/4]==1u && lic_regs[12/4]==0x1234u);
        lic_regs[0]|=T214_GPU_LIC_STALL|T214_GPU_LIC_NONSTALL;
        lic_regs[12/4]|=T214_GPU_LIC_STALL|T214_GPU_LIC_NONSTALL;
        CHECK(TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk) && e.FaultIsr.DisarmedMaskCount==1);
        CHECK(lic_regs[0]==2u && lic_regs[12/4]==0x1234u &&
              e.FaultIsr.NonstallMaskCount==3 && e.FaultIsr.UnclaimedCount==2 &&
              gpu_regs[0x144/4]==1 && e.FaultIsr.IsrProbeEnterCount==probed);
        CHECK(!TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk));
        lic_regs[12/4]|=T214_GPU_LIC_STALL; /* enabled alone is not ownership of this IRQ */
        CHECK(!TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk) && e.FaultIsr.DisarmedMaskCount==2);
        lic_regs[0]=MAXULONG;
        CHECK(!TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk) && e.FaultIsr.DisarmedMaskCount==2);
        lic_regs[0]=0;
        CHECK(lic_regs[12/4]==0x1234u && e.FaultIsr.IsrProbeEnterCount==probed &&
              e.FaultIsr.IsrEnterCount==1 && e.FaultIsr.DpcPending==1 && e.FaultIsr.FaultEpoch==1);
    }

    /* B04: NotifyFence at DIRQL refuses to advance LastCompletedFence while faulted. */
    {
        TG_GPU_CONTEXT_WORK fake_work={.Engine=&e,.SubmissionFence=77,.CompletionFence=77,
            .CompletionReady=TRUE,.FaultEpoch=1};
        e.Notification=&fake_work;
        const UINT before_fence=e.LastCompletedFence,before_int=interrupts;
        CHECK(TgGpuSignalContextWork(&e,&fake_work,NULL)==STATUS_DEVICE_DATA_ERROR);
        CHECK(!fake_work.Notified && e.LastCompletedFence==before_fence && interrupts==before_int);
        CHECK(TgGpuCancelContextNotification(&e,&fake_work)==STATUS_SUCCESS);
    }

    /* Another processor owns both object locks. DPC must only notify WDDM
     * and signal resident storage, without taking either lock or doing ETW. */
    fault_workitem_fail=TRUE;
    CHECK(TgGpuCreateFaultWork(&e,(PDEVICE_OBJECT)1)==STATUS_INSUFFICIENT_RESOURCES && !e.FaultWorkItem);
    fault_workitem_fail=FALSE;
    CHECK(TgGpuCreateFaultWork(&e,(PDEVICE_OBJECT)1)==STATUS_SUCCESS);
    e.Lock=q.Lock=1;
    old=level;level=DISPATCH_LEVEL;
    TgGpuDdiDpcRoutine(&e);
    TgGpuDdiDpcRoutine(&e);
    level=old;
    CHECK(e.Lock==1 && q.Lock==1 && e.FaultWorkQueued==1 && e.FaultWorkRundown.Count==2 &&
          e.FaultIsr.DpcPending==1 && fault_isr_records==before_isr && recovery_records==before_rec);
    e.Lock=q.Lock=0;
    RunFaultWorkItem(&e);
    CHECK(!e.FaultWorkQueued && !e.FaultWorkRundown.Count);
    CHECK(!TgGpuServiceDeferredFault(&e));
    CHECK(e.FaultIsr.DpcPending==0 && e.FaultIsr.DpcCount==1);
    CHECK(fault_isr_records==before_isr+1 && recovery_records==before_rec+1);
    CHECK(fault_isr_record.Version==2u && fault_isr_record.Epoch==1u &&
          fault_isr_record.Phase==TgGpuFaultPhaseTopHalf &&
          fault_isr_record.McIntr0==(TG_GPU_MC_STALL_PFIFO|TG_GPU_MC_STALL_PRIV_RING) &&
          (fault_isr_record.Flags&TgGpuFaultFlagStallIrq) &&
          recovery_record.Source==TgGpuRecoveryIsr);

    /* Single PASSIVE recovery owner captures ALL set MMU fault IDs + PRIV_RING (B08). */
    struct tg_gpu_power_io pio={.context=gpu_regs,.read32=fault_test_read32};
    struct tg_gpu_power ppwr={.owned=true,.ready=true};
    TG_GPU_FAULT_ISR_EVENT details={0};
    CHECK(TgGpuCaptureFaultDetails(&e.FaultIsr,&pio,&ppwr,&details));
    CHECK(details.Phase==TgGpuFaultPhasePassiveCapture);
    CHECK((details.Flags&(TgGpuFaultFlagDetailsCaptured|TgGpuFaultFlagMultiMmu|
                          TgGpuFaultFlagPriTimeout|TgGpuFaultFlagFecsError))==
          (TgGpuFaultFlagDetailsCaptured|TgGpuFaultFlagMultiMmu|
           TgGpuFaultFlagPriTimeout|TgGpuFaultFlagFecsError));
    CHECK(details.MmuFaultCount==2u && details.FaultId==2u &&
          details.FaultAddrLo==0xdeadbee0u && details.FaultAddrHi==1u &&
          details.PriSave0==0x80123400u && details.PriFecs==0xbad00002u);
    CHECK(TgGpuGetCapturedMmuEntryCount(&e.FaultIsr,1)==2u);
    {
        TG_GPU_MMU_FAULT_ENTRY mmu1={0};
        ULONG priv_mask=0,sys_err[4]={0},gpc_err[4]={0};
        CHECK(TgGpuGetCapturedMmuEntry(&e.FaultIsr,1,1,&mmu1) &&
              mmu1.Id==5u && mmu1.Inst==0x80095000u &&
              mmu1.AddrLo==0xcafeb000u && mmu1.AddrHi==2u && mmu1.Info==0x800000ebu);
        CHECK(TgGpuGetCapturedPrivRing(&e.FaultIsr,1,&priv_mask,sys_err,gpc_err) &&
              priv_mask==3u &&
              sys_err[0]==0x11112222u && sys_err[1]==0x33334444u &&
              sys_err[2]==0x000000a5u && sys_err[3]==0xbad00101u &&
              gpc_err[0]==0x55556666u && gpc_err[1]==0x77778888u &&
              gpc_err[2]==0x0000005au && gpc_err[3]==0xbad00202u);
    }
    CHECK(TgGpuReadFaultIsr(&e.FaultIsr,&status) && status.fifo==0x10000000u &&
          status.mmu==((1u<<2)|(1u<<5)) && status.pbdma==0u && status.pbdma1==0u);

    /* N3 / T10: Registered DxgkDdiCollectDbgInfo writes the base and extended v3
     * trailer with CaptureCount restored and per-MMIO stages distinguishable! */
    {
        static TG_GPU_ADAPTER dbg_adapter;
        DRIVER_INITIALIZATION_DATA r_ddi={0};
        UCHAR buf256[sizeof(TG_GPU_DEBUG_REPORT)]={0};
        UCHAR extended[sizeof(TG_GPU_DEBUG_REPORT)+sizeof(TG_GPU_DIAG_BREADCRUMBS)]={0};
        TgGpuRegisterResetDdis(&r_ddi);
        CHECK(r_ddi.DxgkDdiCollectDbgInfo!=NULL);
        dbg_adapter.Engine=e;
        dbg_adapter.Engine.DiagRestartSite=TgGpuRestartEpochUnhealthy;
        dbg_adapter.Engine.DiagRestartStatus=STATUS_DEVICE_DATA_ERROR;
        dbg_adapter.Engine.DiagRestartCleanup=STATUS_IO_TIMEOUT;
        dbg_adapter.Engine.DiagRestartPmcSampled=TRUE;
        dbg_adapter.Engine.DiagRestartPmcIntr=TG_GPU_MC_STALL_PRIV_RING;
        dbg_adapter.Engine.DiagResetSite=TgGpuResetSiteVideoDispatch;
        dbg_adapter.Engine.DiagResetStatus=STATUS_DEVICE_BUSY;
        /* Pre-PDB (software permit acquired): */
        CHECK(TgGpuFaultIsrAcquireCommit(&dbg_adapter.Engine.FaultIsr,&dbg_adapter.Engine.Dxgk,0,
            &dbg_adapter.Engine.DiagCommitSeq,&dbg_adapter.Engine.DiagCommitPermitCount,
            &dbg_adapter.Engine.DiagCommitStep,&dbg_adapter.Engine.DiagLastMmioReg)==FALSE); /* faulted -> rejected! */
        InterlockedExchange(&dbg_adapter.Engine.FaultIsr.Faulted,0);
        InterlockedExchange(&dbg_adapter.Engine.FaultIsr.Epoch,0);
        CHECK(TgGpuFaultIsrAcquireCommit(&dbg_adapter.Engine.FaultIsr,&dbg_adapter.Engine.Dxgk,0,
            &dbg_adapter.Engine.DiagCommitSeq,&dbg_adapter.Engine.DiagCommitPermitCount,
            &dbg_adapter.Engine.DiagCommitStep,&dbg_adapter.Engine.DiagLastMmioReg)==TRUE);
        DXGKARG_COLLECTDBGINFO ca={.Reason=0x117,.pBuffer=buf256,.BufferSize=sizeof(buf256)};
        CHECK(r_ddi.DxgkDdiCollectDbgInfo(&dbg_adapter,&ca)==STATUS_SUCCESS);
        const TG_GPU_DEBUG_REPORT *r256=(const TG_GPU_DEBUG_REPORT *)buf256;
        CHECK(r256->ReportBytes==256u && r256->WrittenBytes==256u && !(r256->Flags&TgGpuDebugBreadcrumbsValid));

        ca.pBuffer=extended;ca.BufferSize=sizeof(extended);
        CHECK(r_ddi.DxgkDdiCollectDbgInfo(&dbg_adapter,&ca)==STATUS_SUCCESS);
        const TG_GPU_DEBUG_REPORT *rep=(const TG_GPU_DEBUG_REPORT *)extended;
        const TG_GPU_DIAG_BREADCRUMBS *out_bc=(const TG_GPU_DIAG_BREADCRUMBS *)(extended+sizeof(*rep));
        CHECK(rep->ReportBytes==344u && rep->WrittenBytes==344u && (rep->Flags&TgGpuDebugBreadcrumbsValid));
        CHECK(out_bc->Version==4u && out_bc->ResetSite==TgGpuResetSiteVideoDispatch &&
              out_bc->ResetStatus==(ULONG)STATUS_DEVICE_BUSY);
        /* A 336-byte buffer receives the v3 schema and nothing past it. */
        memset(extended,0xa5,sizeof(extended));ca.BufferSize=sizeof(extended)-8u;
        CHECK(r_ddi.DxgkDdiCollectDbgInfo(&dbg_adapter,&ca)==STATUS_SUCCESS);
        CHECK(rep->ReportBytes==336u && rep->WrittenBytes==336u && out_bc->Version==3u &&
              extended[336]==0xa5 && extended[343]==0xa5);
        ca.BufferSize=sizeof(extended);
        CHECK(out_bc->Version==3u && out_bc->RestartSite==TgGpuRestartEpochUnhealthy &&
              out_bc->RestartStatus==(ULONG)STATUS_DEVICE_DATA_ERROR &&
              out_bc->RestartCleanup==(ULONG)STATUS_IO_TIMEOUT && out_bc->RestartPmcIntr==TG_GPU_MC_STALL_PRIV_RING &&
              (out_bc->FaultState&TgGpuBreadcrumbRestartPmcSampled) && out_bc->CaptureCount==1u &&
              out_bc->CommitPermitCount==1u && out_bc->LastMmioReg==0u &&
              out_bc->MmioEnterCount==0u && out_bc->MmioDoneCount==0u &&
              ((out_bc->FaultState&TgGpuBreadcrumbCommitStepMask)>>TgGpuBreadcrumbCommitStepShift)==1u &&
              !(out_bc->FaultState&(TgGpuBreadcrumbMmioInFlight|TgGpuBreadcrumbCommitUncertain)));

        /* After PDB (0x57100cb8) returns, before TRIGGER (0x57100cbc): */
        ULONG dummy_mmio_writes=0;
        void (*saved_w32)(void *,UINT32,UINT32)=pio.write32;
        pio.write32=Write;pio.context=&hw;
        hw.root=0;
        TgGpuFaultIsrTrackedWrite32(&pio,0x57100cb8u,0x900000u,FALSE,
            &dbg_adapter.Engine.DiagCommitSeq,&dbg_adapter.Engine.DiagLastMmioReg,
            &dbg_adapter.Engine.DiagMmioEnterCount,&dbg_adapter.Engine.DiagMmioDoneCount,
            &dbg_adapter.Engine.DiagCommitStep);
        CHECK(r_ddi.DxgkDdiCollectDbgInfo(&dbg_adapter,&ca)==STATUS_SUCCESS);
        CHECK(out_bc->LastMmioReg==0x57100cb8u &&
              out_bc->MmioEnterCount==1u && out_bc->MmioDoneCount==1u &&
              ((out_bc->FaultState&TgGpuBreadcrumbCommitStepMask)>>TgGpuBreadcrumbCommitStepShift)==2u &&
              !(out_bc->FaultState&(TgGpuBreadcrumbMmioInFlight|TgGpuBreadcrumbCommitUncertain)));

        /* Simulate hung/in-flight TRIGGER (0x57100cbc) with even DiagCommitSeq: Enter=2, Done=1: */
        InterlockedExchange(&dbg_adapter.Engine.DiagLastMmioReg,(LONG)0x57100cbcu);
        (VOID)InterlockedIncrement(&dbg_adapter.Engine.DiagMmioEnterCount);
        CHECK(r_ddi.DxgkDdiCollectDbgInfo(&dbg_adapter,&ca)==STATUS_SUCCESS);
        CHECK(out_bc->LastMmioReg==0x57100cbcu &&
              out_bc->MmioEnterCount==2u && out_bc->MmioDoneCount==1u &&
              (out_bc->FaultState&TgGpuBreadcrumbMmioInFlight)!=0u &&
              !(out_bc->FaultState&TgGpuBreadcrumbCommitUncertain));

        /* N3 v6 counterexample: interrupted/torn transition (odd DiagCommitSeq or
         * mismatched {Enter=0, Done=1}) MUST set TgGpuBreadcrumbCommitUncertain
         * and NEVER falsely claim TgGpuBreadcrumbMmioInFlight! */
        InterlockedExchange(&dbg_adapter.Engine.DiagCommitSeq,5);
        CHECK(r_ddi.DxgkDdiCollectDbgInfo(&dbg_adapter,&ca)==STATUS_SUCCESS);
        CHECK((out_bc->FaultState&TgGpuBreadcrumbCommitUncertain)!=0u &&
              !(out_bc->FaultState&TgGpuBreadcrumbMmioInFlight));
        InterlockedExchange(&dbg_adapter.Engine.DiagCommitSeq,6);
        InterlockedExchange(&dbg_adapter.Engine.DiagMmioEnterCount,0);
        InterlockedExchange(&dbg_adapter.Engine.DiagMmioDoneCount,1);
        CHECK(r_ddi.DxgkDdiCollectDbgInfo(&dbg_adapter,&ca)==STATUS_SUCCESS);
        CHECK((out_bc->FaultState&TgGpuBreadcrumbCommitUncertain)!=0u &&
              !(out_bc->FaultState&TgGpuBreadcrumbMmioInFlight));
        (VOID)dummy_mmio_writes;
        pio.write32=saved_w32;pio.context=gpu_regs;
    }

    /* B05 + B09 (T4): Disarm failure on missing sync, 0x140=0xffffffff, or
     * LIC_IER mismatch retains pointers and saved masks for retry! */
    DXGKRNL_INTERFACE bad_dxgk=e.Dxgk;
    bad_dxgk.DxgkCbSynchronizeExecution=NULL;
    CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&bad_dxgk,TRUE)==STATUS_INVALID_DEVICE_STATE);
    CHECK(e.FaultIsr.GpuRegs==gpu_regs && e.FaultIsr.LicRegs==lic_regs);

    /* A dropped mask write must fail disarm and retain ownership for retry. */
    TgTestFaultLic(lic_regs,FALSE,TRUE);
    lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
    CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_UNSUCCESSFUL);
    CHECK(e.FaultIsr.LicSaved && e.FaultIsr.LicRegs==lic_regs);
    TgTestFaultLic(lic_regs,FALSE,FALSE);
    lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;

    /* B07/AB06 (T5): Disarm advances epoch & clears ActiveEpoch so retiring
     * window reports Healthy(epoch)==FALSE; stale DPC never pauses new queue;
     * token-bound RecoverySending is preserved if a newer sender owns it! */
    InterlockedExchange(&e.FaultIsr.DpcPending,1);
    BOOLEAN was_armed=TRUE,had_fault=FALSE;
    CHECK(TgGpuDisarmFaultIsrEx(&e.FaultIsr,&e.Dxgk,TRUE,&was_armed,&had_fault)==STATUS_SUCCESS);
    CHECK(!was_armed && !e.FaultIsr.GpuRegs && !e.FaultIsr.LicRegs && !e.FaultIsr.LicSaved);
    /* Clean disarm window (Faulted=0, ActiveEpoch=0): Healthy MUST be FALSE! */
    InterlockedExchange(&e.FaultIsr.Faulted,0);
    CHECK(!TgGpuFaultEpochHealthy(&e.FaultIsr,e.FaultIsr.Epoch) && !TgGpuFaultEpochHealthy(&e.FaultIsr,0));
    e.RecoveryPending=e.RecoveryNotified=e.RecoverySending=e.Resetting=FALSE;
    e.RecoveryActiveToken=0;
    q.Paused=FALSE;
    CHECK(TgGpuRequestEngineRecoveryForEpoch(&e,STATUS_DEVICE_DATA_ERROR,TgGpuRecoveryIsr,NULL,1)==STATUS_DEVICE_NOT_READY);
    CHECK(!q.Paused && !e.RecoveryPending && !e.RecoveryNotified);
    /* Simulate new sender owning token 99: stale epoch request must NOT touch RecoverySending! */
    e.RecoverySending=TRUE;e.RecoveryActiveToken=99u;
    CHECK(TgGpuRequestEngineRecoveryForEpoch(&e,STATUS_DEVICE_DATA_ERROR,TgGpuRecoveryIsr,NULL,1)==STATUS_DEVICE_NOT_READY);
    CHECK(e.RecoverySending && e.RecoveryActiveToken==99u);
    e.RecoverySending=FALSE;e.RecoveryActiveToken=0u;
    InterlockedExchange(&e.FaultIsr.DpcPending,1);
    const UINT before_stale=fault_isr_records;
    old=level;level=DISPATCH_LEVEL;
    TgGpuDdiDpcRoutine(&e);
    level=old;
    /* Stop drains the queued stale work before any queue reinitialization.
     * Further DPCs cannot acquire a reference until explicitly reopened. */
    TgGpuStopFaultWork(&e);
    CHECK(e.FaultWorkClosed && !e.FaultWorkQueued && e.FaultWorkRundown.Count==1);
    CHECK(fault_isr_records==before_stale && !q.Paused && !e.RecoveryPending);
    InterlockedExchange(&e.FaultIsr.DpcPending,1);
    old=level;level=DISPATCH_LEVEL;TgGpuDdiDpcRoutine(&e);level=old;
    CHECK(!e.FaultWorkQueued && e.FaultWorkRundown.Count==1);
    TgGpuStartFaultWork(&e);
    CHECK(!e.FaultWorkClosed && e.FaultWorkQueued && e.FaultWorkRundown.Count==2);
    RunFaultWorkItem(&e);
    CHECK(!q.Paused && !e.RecoveryPending && fault_isr_records==before_stale);
    TgGpuDestroyFaultWork(&e);CHECK(!e.FaultWorkItem);

    /* B08: Fresh epoch with 0xffffffff on PTIMER 0x9084 & SYS-only PRIV_RING bit8. */
    gpu_regs[0x100/4]=0u;
    gpu_regs[0x9084/4]=MAXULONG;
    gpu_regs[0x120058/4]=0x100u;
    gpu_regs[0x12005c/4]=0u; /* GPC0 bit0 clear -> ValidMask must be 1u, not 3u! */
    lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
    lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
    CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);
    const LONG ep_next=e.FaultIsr.Epoch;
    CHECK(TgGpuFaultEpochHealthy(&e.FaultIsr,ep_next));
    gpu_regs[0x100/4]=TG_GPU_MC_STALL_PBUS;
    old=level;level=3;in_sync=TRUE;
    CHECK(TgGpuServiceFaultIsr(&e.FaultIsr,&e.Dxgk));
    in_sync=FALSE;level=old;
    {
        TG_GPU_FAULT_ISR_EVENT bad_pri={0};
        ULONG pmask=0;
        CHECK(TgGpuCaptureFaultDetails(&e.FaultIsr,&pio,&ppwr,&bad_pri));
        CHECK(bad_pri.Epoch==(ULONG)ep_next && (bad_pri.Flags&TgGpuFaultFlagUnreachable) &&
              !(bad_pri.Flags&(TgGpuFaultFlagPriTimeout|TgGpuFaultFlagFecsError)));
        CHECK(TgGpuGetCapturedPrivRing(&e.FaultIsr,ep_next,&pmask,NULL,NULL) && pmask==1u);
    }
    CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);

    /* B09 v5 counterexample: unfinished arm_sync rollback (PendingRestore has
     * FIFO_EN | PMC_EN while SavedFifoEnable==0x40000001u) MUST write 0x40000001u
     * back on subsequent Disarm retry rather than merely writing 0x140=0! */
    e.FaultIsr.SavedFifoEnable=0x40000001u;
    e.FaultIsr.SavedPbdmaEnable=0x01000010u;
    e.FaultIsr.SavedPmcMask=0x00000040u;
    gpu_regs[0x140/4]=1u;
    e.FaultIsr.GpuSaved=TRUE;
    e.FaultIsr.GpuRegs=gpu_regs;
    e.FaultIsr.PendingRestore=0x04u|0x40u; /* TG_RESTORE_FIFO_EN | TG_RESTORE_PMC_DISABLE */
    gpu_regs[0x2140/4]=0x12345678u;
    CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);
    CHECK(!gpu_regs[0x140/4] && gpu_regs[0x2140/4]==0x40000001u && !e.FaultIsr.GpuSaved &&
          !e.FaultIsr.PendingRestore && !e.FaultIsr.GpuRegs);

    /* Retrying CLASS must leave the stall route masked and preserve all
     * neighboring IER bits even if firmware originally enabled bit 29. */
    e.FaultIsr.SavedLicClass=0x20000008u;
    e.FaultIsr.LicSaved=TRUE;
    e.FaultIsr.LicRegs=lic_regs;
    e.FaultIsr.PendingRestore=0x01u; /* TG_RESTORE_LIC_CLASS only */
    lic_regs[12/4]=0x20000004u;
    lic_regs[16/4]=0u;
    lic_regs[20/4]=0u;
    lic_regs[24/4]=0x00000008u;
    CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,FALSE)==STATUS_SUCCESS);
    CHECK(!lic_regs[16/4] && lic_regs[12/4]==4u &&
          lic_regs[24/4]==0x20000008u && !e.FaultIsr.LicSaved &&
          !e.FaultIsr.PendingRestore && !e.FaultIsr.LicRegs);

    /* AB06 v5 & v6 counterexamples via production TgGpuSetAdapterPowerState:
     * (1) Healthy busy PagingOnly suspend MUST return STATUS_DEVICE_BUSY with
     *     Epoch/ActiveEpoch/Armed untouched so in-flight work stays healthy!
     * (1b) Worker actively holding DispatchGate (SignalState==0) MUST return
     *     STATUS_DEVICE_BUSY immediately (zero infinite wait) and preserve Epoch!
     * (2) Pending fault DPC + LIC restore failure or held DispatchGate during D3
     *     MUST hand off to recovery immediately! */
    {
        static TG_GPU_ADAPTER pa;
        memset(&pa,0,sizeof(pa));
        TgGpuInitializeContextLifetime(&pa.Engine);
        CHECK(TgGpuInitializeContextEngine(&pa.Engine,dxgk,tables)==STATUS_SUCCESS);
        CHECK(TgGpuInitializeWorkQueue(&pa.Queue,&pa.Engine)==STATUS_SUCCESS);
        pa.EngineReady=TRUE;pa.QueueReady=TRUE;pa.State=TgGpuAdapterReady;
        pa.Engine.PagingOnly=TRUE;
        pa.Hardware.Engine=&pa.Engine;pa.Engine.HardwareOwner=&pa.Hardware;
        pa.Hardware.Power.owned=true;pa.Hardware.Power.ready=true;
        pa.Resources.Mapping[TgGpuRegisters]=gpu_regs;
        pa.Resources.Memory[TgGpuRegisters].u.Memory.Length=T214_GPU_REG_SIZE;
        pa.Resources.LicMapping=lic_regs;
        pa.Resources.Lic.u.Memory.Length=T214_GPU_LIC_SIZE;

        gpu_regs[0x100/4]=0u;
        gpu_regs[0x2140/4]=0x40000001u;
        gpu_regs[0x4010c/4]=0x01000010u;
        gpu_regs[0x640/4]=0x40u;
        gpu_regs[0x140/4]=0u;
        lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
        lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
        CHECK(TgGpuArmFaultIsr(&pa.Engine.FaultIsr,&pa.Engine.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);
        const LONG ep0=pa.Engine.FaultIsr.Epoch;
        CHECK(ep0>0 && pa.Engine.FaultIsr.ActiveEpoch==ep0 && pa.Engine.FaultIsr.Armed==1);

        /* (1) Simulate healthy in-flight paging packet in Queue.Current: */
        pa.Queue.Current.Engine=&pa.Engine;
        pa.Queue.Current.FaultEpoch=ep0;
        CHECK(TgGpuSetAdapterPowerState(&pa,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,PowerActionNone)==STATUS_DEVICE_BUSY);
        CHECK(pa.State==TgGpuAdapterReady && !pa.Queue.Paused &&
              pa.Engine.FaultIsr.Epoch==ep0 && pa.Engine.FaultIsr.ActiveEpoch==ep0 &&
              pa.Engine.FaultIsr.Armed==1 && !pa.Engine.FaultIsr.Faulted &&
              TgGpuFaultEpochHealthy(&pa.Engine.FaultIsr,ep0));
        pa.Queue.Current=(TG_GPU_CONTEXT_WORK){0};

        /* (1b) AB06 v6: DispatchGate held by Worker (SignalState==0, Servicing==0 window):
         * MUST return STATUS_DEVICE_BUSY immediately without blocking or altering Epoch! */
        pa.Queue.DispatchGate.Header.SignalState=0;
        CHECK(TgGpuSetAdapterPowerState(&pa,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,PowerActionNone)==STATUS_DEVICE_BUSY);
        CHECK(pa.Queue.DispatchGate.Header.SignalState==0 && !pa.Queue.Paused &&
              pa.Engine.FaultIsr.Epoch==ep0 && pa.Engine.FaultIsr.ActiveEpoch==ep0 &&
              TgGpuFaultEpochHealthy(&pa.Engine.FaultIsr,ep0));
        pa.Queue.DispatchGate.Header.SignalState=1;

        /* (1c) AB06 v7 (gate_soft): Software-only RecoveryPending==TRUE (via real
         * TgGpuRequestEngineRecoveryAt) with hardware Faulted==0, empty queue,
         * Servicing==FALSE, and DispatchGate held by another executor (SignalState==0):
         * PagingOnly D3 MUST probe DispatchGate with zero timeout (1 call), NEVER
         * issue timeout==NULL on the owned gate (0 calls), and return STATUS_DEVICE_BUSY! */
        CHECK(TgGpuRequestEngineRecoveryAt(&pa.Engine,STATUS_IO_TIMEOUT,TgGpuRecoveryWorker,NULL)==STATUS_SUCCESS);
        CHECK(pa.Engine.RecoveryPending && pa.Engine.RecoveryNotified &&
              !pa.Engine.FaultIsr.Faulted && !pa.Queue.Servicing && IsListEmpty(&pa.Queue.Pending));
        pa.Queue.DispatchGate.Header.SignalState=0;
        zero_timeout_gate_probes=0;
        null_timeout_on_owned_gate=0;
        CHECK(TgGpuSetAdapterPowerState(&pa,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,PowerActionNone)==STATUS_DEVICE_BUSY);
        CHECK(zero_timeout_gate_probes==1 && null_timeout_on_owned_gate==0 &&
              pa.Queue.DispatchGate.Header.SignalState==0 && pa.Queue.Paused &&
              pa.Engine.RecoveryPending && pa.Engine.RecoveryNotified);
        pa.Queue.DispatchGate.Header.SignalState=1;
        pa.Queue.Paused=FALSE;
        pa.Engine.RecoveryPending=FALSE;
        pa.Engine.RecoveryNotified=FALSE;
        pa.Engine.RecoveryStatus=STATUS_SUCCESS;
        CHECK(TgGpuArmFaultIsr(&pa.Engine.FaultIsr,&pa.Engine.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);

        /* (2) Latch fault ISR (Faulted=1, DpcPending=1) WHILE Worker still holds
         *     DispatchGate (SignalState==0) AND LIC_IER restore fails: D3 MUST
         *     hand off to recovery without blocking on DispatchGate! */
        pa.Queue.DispatchGate.Header.SignalState=0;
        gpu_regs[0x100/4]=TG_GPU_MC_STALL_PFIFO;
        old=level;level=3;in_sync=TRUE;
        CHECK(TgGpuServiceFaultIsr(&pa.Engine.FaultIsr,&pa.Engine.Dxgk));
        in_sync=FALSE;level=old;
        CHECK(pa.Engine.FaultIsr.Faulted==1 && pa.Engine.FaultIsr.DpcPending==1);
        TgTestFaultLic(lic_regs,FALSE,TRUE);
        lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL; /* stuck IER on disarm */
        const UINT rec_int_before=recovery_interrupts;
        CHECK(TgGpuSetAdapterPowerState(&pa,DISPLAY_ADAPTER_HW_ID,PowerDeviceD3,PowerActionNone)==STATUS_UNSUCCESSFUL);
        CHECK(pa.Queue.DispatchGate.Header.SignalState==0 &&
              pa.Engine.RecoveryPending && pa.Engine.RecoveryNotified &&
              pa.Queue.Paused && recovery_interrupts==rec_int_before+1 &&
              pa.Engine.FaultIsr.LicSaved && pa.Engine.FaultIsr.LicRegs==lic_regs);
        pa.Queue.DispatchGate.Header.SignalState=1;
        /* Running the queued DPC afterward must be a clean no-op with RecoveryPending still 1: */
        old=level;level=DISPATCH_LEVEL;
        TgGpuDdiDpcRoutine(&pa.Engine);
        level=old;
        CHECK(pa.Engine.RecoveryPending && pa.Engine.RecoveryNotified &&
              recovery_interrupts==rec_int_before+1);

        TgTestFaultLic(lic_regs,FALSE,FALSE);
        CHECK(TgGpuDisarmFaultIsr(&pa.Engine.FaultIsr,&pa.Engine.Dxgk,FALSE)==STATUS_SUCCESS);
        pa.Engine.HardwareOwner=NULL;pa.Hardware.Engine=NULL;
        CHECK(TgGpuStopWorkQueue(&pa.Queue)==STATUS_SUCCESS);
        CHECK(TgGpuStopContextEngine(&pa.Engine)==STATUS_SUCCESS);
    }

    /* A05 v6 #2: Real TgGpuDdiRemoveDevice with reset=0, clamp=0 MUST NOT
     * fabricate GpuIsolated=TRUE or send RELEASE_RAIL! */
    {
        PVOID raw_adapter=NULL;
        static ULONG fake_ap[TgGpuApertureCount][4];
        static ULONG fake_lic_ap[T214_GPU_LIC_SIZE/4];
        static const ULONG ap_bases[]={T214_GPU_REG_BASE,T214_GPU_BAR1_BASE,T214_GPU_AUX_BASE,
#define BASE(b,s) b,
            T214_GPU_EXTRA_RESOURCES(BASE)
#undef BASE
        };
        restart_driver.DeviceObject=&restart_owner_device;
        TgGpuSetPlatformDriverObject(&restart_driver);
        memset(&restart_fixture,0,sizeof(restart_fixture));
        restart_fixture.active=TRUE;
        restart_fixture.preflight_status=STATUS_SUCCESS;
        restart_fixture.enable=0x54;restart_fixture.voltage=0x46;
        CHECK(TgGpuDdiAddDevice((PDEVICE_OBJECT)1,&raw_adapter)==STATUS_SUCCESS && raw_adapter);
        TG_GPU_ADAPTER *ra=raw_adapter;
        for(UINT i=0;i<TgGpuApertureCount;++i) {
            memset(fake_ap[i],0,sizeof(fake_ap[i]));
            ra->Resources.Memory[i].Type=CmResourceTypeMemory;
            ra->Resources.Memory[i].u.Memory.Start.QuadPart=ap_bases[i];
            ra->Resources.Memory[i].u.Memory.Length=sizeof(fake_ap[i]);
            ra->Resources.Mapping[i]=fake_ap[i];
        }
        ra->Resources.LicMapping=fake_lic_ap;
        ra->Resources.Lic.u.Memory.Length=sizeof(fake_lic_ap);
        UCHAR r_addr=0;
        CHECK(TgGpuOpenPlatform(&ra->Platform,&ra->Resources)==STATUS_SUCCESS);
        CHECK(TgGpuPlatformPreflight(&ra->Platform,&r_addr)==STATUS_SUCCESS && r_addr==0x33);
        /* Leave reset=0, clamp=0 -> AbandonRail rejects with STATUS_DEVICE_BUSY: */
        CHECK(TgGpuPlatformAbandonRail(&ra->Platform,r_addr)==STATUS_DEVICE_BUSY);
        CHECK(restart_fixture.releases==0);
        CHECK(TgGpuClosePlatform(&ra->Platform)==STATUS_SUCCESS);
        CHECK(!ra->Platform.PreservedGpuIsolated);
        memset(&ra->Resources,0,sizeof(ra->Resources));
        /* Real TgGpuDdiRemoveDevice MUST pass PreservedGpuIsolated==FALSE -> 0 releases! */
        CHECK(TgGpuDdiRemoveDevice(ra)==STATUS_SUCCESS);
        BOOLEAN u_iso=TRUE;UCHAR u_addr=0;
        CHECK(restart_fixture.releases==0 &&
              TgGpuQueryUnresolvedRail(&u_iso,&u_addr,NULL,NULL) &&
              !u_iso && u_addr==0x33);
        /* Now test A05 v7 #1 (sticky): first fail release while CAR_RESET_X &
         * PMC_GPU_CLAMP ARE asserted (ledger_iso=1), then drop both to 0 on the
         * SAME ClaimEpoch before Close + real TgGpuDdiRemoveDevice -> latest 0
         * reading MUST revoke prior isolation proof (0 RELEASE_RAIL sent)! */
        CHECK(TgGpuDdiAddDevice((PDEVICE_OBJECT)1,&raw_adapter)==STATUS_SUCCESS && raw_adapter);
        ra=raw_adapter;
        for(UINT i=0;i<TgGpuApertureCount;++i) {
            ra->Resources.Memory[i].Type=CmResourceTypeMemory;
            ra->Resources.Memory[i].u.Memory.Start.QuadPart=ap_bases[i];
            ra->Resources.Memory[i].u.Memory.Length=sizeof(fake_ap[i]);
            ra->Resources.Mapping[i]=fake_ap[i];
            if(ap_bases[i]==0x60006280u)fake_ap[i][3]=1u<<24;
            if(ap_bases[i]==0x7000e6d4u)fake_ap[i][0]=1u;
        }
        ra->Resources.LicMapping=fake_lic_ap;
        ra->Resources.Lic.u.Memory.Length=sizeof(fake_lic_ap);
        CHECK(TgGpuOpenPlatform(&ra->Platform,&ra->Resources)==STATUS_SUCCESS);
        restart_fixture.release_status=STATUS_IO_DEVICE_ERROR;
        CHECK(TgGpuPlatformAbandonRail(&ra->Platform,0)==STATUS_IO_DEVICE_ERROR);
        CHECK(restart_fixture.releases==1 &&
              TgGpuQueryUnresolvedRail(&u_iso,&u_addr,NULL,NULL) && u_iso && u_addr==0x33);
        /* Drop CAR_RESET_X and PMC_GPU_CLAMP to 0 and re-enable provider release: */
        for(UINT i=0;i<TgGpuApertureCount;++i) {
            if(ap_bases[i]==0x60006280u)fake_ap[i][3]=0u;
            if(ap_bases[i]==0x7000e6d4u)fake_ap[i][0]=0u;
        }
        restart_fixture.release_status=STATUS_SUCCESS;
        restart_fixture.releases=0;
        CHECK(TgGpuClosePlatform(&ra->Platform)==STATUS_SUCCESS);
        CHECK(!ra->Platform.PreservedGpuIsolated);
        memset(&ra->Resources,0,sizeof(ra->Resources));
        CHECK(TgGpuDdiRemoveDevice(ra)==STATUS_SUCCESS);
        CHECK(restart_fixture.releases==0 &&
              TgGpuQueryUnresolvedRail(&u_iso,&u_addr,NULL,NULL) && !u_iso && u_addr==0x33);

        /* Finally restore proven hardware isolation on a fresh adapter & verify release succeeds: */
        CHECK(TgGpuDdiAddDevice((PDEVICE_OBJECT)1,&raw_adapter)==STATUS_SUCCESS && raw_adapter);
        ra=raw_adapter;
        for(UINT i=0;i<TgGpuApertureCount;++i) {
            ra->Resources.Memory[i].Type=CmResourceTypeMemory;
            ra->Resources.Memory[i].u.Memory.Start.QuadPart=ap_bases[i];
            ra->Resources.Memory[i].u.Memory.Length=sizeof(fake_ap[i]);
            ra->Resources.Mapping[i]=fake_ap[i];
            if(ap_bases[i]==0x60006280u)fake_ap[i][3]=1u<<24;
            if(ap_bases[i]==0x7000e6d4u)fake_ap[i][0]=1u;
        }
        ra->Resources.LicMapping=fake_lic_ap;
        ra->Resources.Lic.u.Memory.Length=sizeof(fake_lic_ap);
        CHECK(TgGpuOpenPlatform(&ra->Platform,&ra->Resources)==STATUS_SUCCESS);
        CHECK(TgGpuPlatformAbandonRail(&ra->Platform,0)==STATUS_SUCCESS);
        CHECK(restart_fixture.releases==1 && !TgGpuQueryUnresolvedRail(NULL,NULL,NULL,NULL));
        CHECK(TgGpuClosePlatform(&ra->Platform)==STATUS_SUCCESS);
        memset(&ra->Resources,0,sizeof(ra->Resources));
        CHECK(TgGpuDdiRemoveDevice(ra)==STATUS_SUCCESS);
        restart_fixture.active=FALSE;
        TgGpuSetPlatformDriverObject(NULL);
    }

    /* V5-01 + B04 + B11 end-to-end armed submit & TLB tests:
     * Read/Write enforce !in_sync (0 MMIO inside DIRQL sync!), and post-doorbell
     * / post-TRIGGER fault latches issue 0 post-fault BAR1/FB_MMU reads while
     * retaining context/channel references until TgGpuResetContextWork! */
    {
        DXGKARG_CREATEPROCESS proc={.hDxgkProcess=(HANDLE)100};
        DXGKARG_CREATEDEVICE dev={.hDevice=(HANDLE)101};
        DXGKARG_CREATECONTEXT ctx_a={.hContext=(HANDLE)102,.EngineAffinity=1,.Flags={.VirtualAddressing=1}};
        DXGKARG_SETROOTPAGETABLE rset={.Address={1,0,0},.NumEntries=2};
        DXGKARG_SUBMITCOMMANDVIRTUAL sub={.DmaBufferVirtualAddress=0x10000,.DmaBufferSize=40,.SubmissionFenceId=55};
        TG_GPU_CONTEXT_WORK w={0};
        struct tg_gpu_power pwr={.owned=true,.ready=true,.stage=TG_GPU_STAGE_READY,
            .pmic_address=0x33,.original_enable=0x40,.original_voltage=50};
        struct tg_gpu_clock clk={0};
        struct tg_gpu_power_io wio={.context=&hw,.read32=Read,.write32=Write,.delay_us=Delay,
            .read_pmic=ReadPmic,.write_pmic=WritePmic};

        TestGraphicsTemplate(&e);
        CHECK(TgGpuDdiCreateProcess(&e,&proc)==STATUS_SUCCESS);
        dev.hKmdProcess=proc.hKmdProcess;
        CHECK(TgGpuDdiCreateDevice(&e,&dev)==STATUS_SUCCESS);
        CHECK(TgGpuDdiCreateContext(dev.hDevice,&ctx_a)==STATUS_SUCCESS);
        TG_GPU_CONTEXT *tc=ctx_a.hContext;
        rset.hContext=tc;TgGpuDdiSetRootPageTable(&e,&rset);
        sub.hContext=tc;
        e.UserdBar1Offset=0x13000;e.UserdBar1Ready=TRUE;
        hw.cpu_fence=(UINT32 *)((UCHAR *)e.Commands.CpuAddress+TG_GPU_COMMAND_FENCE);
        hw.expected_root=0x900000;hw.mc=0x100;hw.pb=hw.map=hw.sched=1;
        hw.clamp=hw.reset=hw.inst=hw.ctrl=hw.preempt=hw.pbdma=hw.runlist=0;
        hw.doorbells=0;hw.reads_after_fault=0;

        /* Arm FaultIsr and inject real ServiceFaultIsr immediately after GP_PUT=2 write: */
        gpu_regs[0x100/4]=0u;
        gpu_regs[0x2140/4]=0x40000001u;
        gpu_regs[0x4010c/4]=0x01000010u;
        gpu_regs[0x640/4]=0x40u;
        gpu_regs[0x140/4]=0u;
        lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
        lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
        CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);

        /* Detach QueueOwner temporarily so direct Acquire/Submit exercises worker helper: */
        CHECK(TgGpuStopWorkQueue(&q)==STATUS_SUCCESS);
        CHECK(TgGpuAcquireContextWork(&e,&sub,&w)==STATUS_SUCCESS);
        CHECK(TgGpuPrepareContextWork(&e,&w)==STATUS_SUCCESS);
        hw.fault_after_doorbell_engine=&e;
        const UINT int_before=interrupts;
        CHECK(TgGpuSubmitContextWork(&e,&w,&wio,&pwr)==STATUS_DEVICE_DATA_ERROR);
        hw.fault_after_doorbell_engine=NULL;
        CHECK(hw.doorbells==1 && e.Channel.submitted && e.Channel.referenced &&
              tc->References==1 && hw.reads_after_fault==0 && interrupts==int_before);
        CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);
        InterlockedExchange(&e.FaultIsr.Faulted,0);
        CHECK(TgGpuResetContextWork(&e,&w,&wio,&pwr,&clk)==STATUS_SUCCESS);
        CHECK(!tc->References && !e.Channel.referenced);

        /* Also verify armed TLB TRIGGER post-write fault issues 0 post-fault FB_MMU reads: */
        pwr.owned=pwr.ready=true;e.UserdBar1Ready=TRUE;hw.mc=0x100;hw.pb=hw.map=hw.sched=1;
        hw.clamp=hw.reset=hw.inst=hw.ctrl=hw.preempt=hw.pbdma=hw.runlist=0;
        gpu_regs[0x100/4]=0u;
        lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
        lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
        CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);
        tc=RecreateContext((DRIVER_INITIALIZATION_DATA *)&(DRIVER_INITIALIZATION_DATA){
            .DxgkDdiDestroyContext=TgGpuDdiDestroyContext,
            .DxgkDdiCreateContext=TgGpuDdiCreateContext,
            .DxgkDdiSetRootPageTable=TgGpuDdiSetRootPageTable},dev.hDevice,&e,tc,&rset);
        sub.hContext=tc;sub.SubmissionFenceId=56;
        w=(TG_GPU_CONTEXT_WORK){0};
        CHECK(TgGpuAcquireContextWork(&e,&sub,&w)==STATUS_SUCCESS);
        CHECK(TgGpuPrepareContextWork(&e,&w)==STATUS_SUCCESS);
        hw.reads_after_fault=0;
        const UINT tlbs_before=hw.tlbs;
        hw.fault_after_tlb_engine=&e;
        CHECK(TgGpuSubmitContextWork(&e,&w,&wio,&pwr)==STATUS_DEVICE_DATA_ERROR);
        hw.fault_after_tlb_engine=NULL;
        CHECK(hw.tlbs==tlbs_before+1 && hw.reads_after_fault==0 && tc->References==1);
        CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);
        InterlockedExchange(&e.FaultIsr.Faulted,0);
        CHECK(TgGpuResetContextWork(&e,&w,&wio,&pwr,&clk)==STATUS_SUCCESS);
        CHECK(!tc->References && !e.Channel.referenced);

        /* B04 v6 counterexamples in TgGpuObserveContextWork:
         * Submit succeeds, then fault latches on first PFIFO poll read (0x2100) OR
         * right before lone ENGINE_EVENT W1C ack -> 0 post-latch reads & 0 W1C writes! */
        for(UINT obs_case=0;obs_case<2;++obs_case) {
            pwr.owned=pwr.ready=true;e.UserdBar1Ready=TRUE;hw.mc=0x100;hw.pb=hw.map=hw.sched=1;
            hw.clamp=hw.reset=hw.inst=hw.ctrl=hw.preempt=hw.pbdma=hw.runlist=0;
            hw.fifo_fault=0;hw.pbdma_intr=0;
            gpu_regs[0x100/4]=0u;
            lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
            lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
            CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);
            tc=RecreateContext((DRIVER_INITIALIZATION_DATA *)&(DRIVER_INITIALIZATION_DATA){
                .DxgkDdiDestroyContext=TgGpuDdiDestroyContext,
                .DxgkDdiCreateContext=TgGpuDdiCreateContext,
                .DxgkDdiSetRootPageTable=TgGpuDdiSetRootPageTable},dev.hDevice,&e,tc,&rset);
            sub.hContext=tc;sub.SubmissionFenceId=57+obs_case;
            w=(TG_GPU_CONTEXT_WORK){0};
            CHECK(TgGpuAcquireContextWork(&e,&sub,&w)==STATUS_SUCCESS);
            CHECK(TgGpuPrepareContextWork(&e,&w)==STATUS_SUCCESS);
            CHECK(TgGpuSubmitContextWork(&e,&w,&wio,&pwr)==STATUS_SUCCESS);
            hw.reads_after_fault=0;hw.writes_after_fault=0;
            if(obs_case==0) {
                hw.fault_on_pfifo_poll_engine=&e;
            } else {
                hw.fifo_fault=0x20000000u;hw.pbdma_intr=0x01000000u;
                hw.fault_before_engine_w1c_engine=&e;
            }
            CHECK(TgGpuObserveContextWork(&e,&w,&wio,&pwr)==STATUS_DEVICE_DATA_ERROR);
            hw.fault_on_pfifo_poll_engine=NULL;
            hw.fault_before_engine_w1c_engine=NULL;
            CHECK(hw.reads_after_fault==0 && hw.writes_after_fault==0);
            if(obs_case==1)CHECK(hw.pbdma_intr==0x01000000u);
            hw.fifo_fault=0;hw.pbdma_intr=0;
            CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);
            InterlockedExchange(&e.FaultIsr.Faulted,0);
            CHECK(TgGpuResetContextWork(&e,&w,&wio,&pwr,&clk)==STATUS_SUCCESS);
            CHECK(!tc->References && !e.Channel.referenced);
        }

        CHECK(TgGpuDdiDestroyContext(tc)==STATUS_SUCCESS);
        CHECK(TgGpuDdiDestroyDevice(dev.hDevice)==STATUS_SUCCESS);
        CHECK(TgGpuDdiDestroyProcess(&e,proc.hKmdProcess)==STATUS_SUCCESS);
        CHECK(TgGpuFreePrivateMemory(&e.Dxgk,&e.Graphics.Memory)==STATUS_SUCCESS);
        e.Graphics.ImageBytes=0;
        CHECK(TgGpuInitializeWorkQueue(&q,&e)==STATUS_SUCCESS);

        /* B11 v6 counterexample: Enqueue a real 72-byte valid paging UPDATE packet
         * on TgGpuServiceWorkQueue and trigger ServiceFaultIsr on the VERY FIRST
         * FB flush readback (0x57070000). Assert ZERO post-latch reads and ZERO
         * post-latch writes (0 second FB flush, 0 L2 writeback, 0 L2 invalidate),
         * PagingCursor==0, PTE unchanged, and LastCompletedFence unchanged! */
        {
            static _Alignas(8) UCHAR pbuf_mem[256];
            static TG_GPU_QUEUE_ENTRY pqe;
            UINT64 scratch_pte[4]={0};
            DXGK_PTE pte_in={.Valid=1,.PageAddress=0x80010000u>>PAGE_SHIFT};
            DXGKARG_BUILDPAGINGBUFFER bpb={
                .pDmaBuffer=pbuf_mem,.DmaSize=sizeof(pbuf_mem),
                .Operation=DXGK_OPERATION_UPDATE_PAGE_TABLE,
                .UpdatePageTable={
                    .UpdateMode=DXGK_PAGETABLEUPDATE_GPU_PHYSICAL,
                    .PageTableAddress={.GpuPhysical={.SegmentId=1,.SegmentOffset=0}},
                    .StartIndex=3,.NumPageTableEntries=1,.pPageTableEntries=&pte_in,
                },
            };
            TG_GPU_PAGING_BUILD pbuild={
                .Tables=tables,.TableBytes=TG_GPU_TABLE_BYTES,
                .Scratch=scratch_pte,.ScratchEntries=4,.GpuPagesUncached=TRUE,
            };
            UINT64 *target_pt=(UINT64 *)tables->Memory.CpuAddress;
            target_pt[3]=UINT64_C(0xdeadbeef00000000);
            CHECK(TgGpuBuildPagingBuffer(&bpb,&pbuild)==STATUS_SUCCESS);
            const UINT built=(UINT)((UCHAR *)bpb.pDmaBuffer-pbuf_mem);
            CHECK(built==72u);
            memset(&pqe,0,sizeof(pqe));
            pqe.Paging=(TG_GPU_PAGING_BUFFER){
                .Magic=TG_GPU_PAGING_BUFFER_MAGIC,.Engine=&e,
                .CpuAddress=pbuf_mem,.GpuAddress=0x80000000ULL,
                .Capacity=sizeof(pbuf_mem),.WriteOffset=0,.BuiltBytes=built,
            };
            DXGKARG_SUBMITCOMMANDVIRTUAL psub={
                .DmaBufferVirtualAddress=0x80000000ULL,.DmaBufferSize=built,
                .pDmaBufferPrivateData=&pqe,.DmaBufferPrivateDataSize=sizeof(pqe),
                .SubmissionFenceId=101,.Flags={.Paging=1},
            };
            pwr.owned=pwr.ready=true;e.UserdBar1Ready=TRUE;hw.mc=0x100;hw.pb=hw.map=hw.sched=1;
            hw.clamp=hw.reset=hw.inst=hw.ctrl=hw.preempt=hw.pbdma=hw.runlist=0;
            e.LastCompletedFence=100;
            gpu_regs[0x100/4]=0u;
            lic_regs[12/4]=0x00001234u|T214_GPU_LIC_STALL;
            lic_regs[24/4]=T214_GPU_LIC_STALL|0x8u;
            CHECK(TgGpuArmFaultIsr(&e.FaultIsr,&e.Dxgk,gpu_regs,lic_regs)==STATUS_SUCCESS);
            CHECK(TgGpuQueueSubmit(&q,&psub)==STATUS_SUCCESS);
            hw.reads_after_fault=0;hw.writes_after_fault=0;
            hw.fault_on_fb_flush_read_engine=&e;
            CHECK(TgGpuServiceWorkQueue(&q,&wio,&pwr)==STATUS_DEVICE_DATA_ERROR);
            hw.fault_on_fb_flush_read_engine=NULL;
            CHECK(hw.reads_after_fault==0 && hw.writes_after_fault==0);
            CHECK(q.Current.PagingCursor==0u &&
                  target_pt[3]==UINT64_C(0xdeadbeef00000000) &&
                  e.LastCompletedFence==100u);
            CHECK(TgGpuDisarmFaultIsr(&e.FaultIsr,&e.Dxgk,TRUE)==STATUS_SUCCESS);
            InterlockedExchange(&e.FaultIsr.Faulted,0);
            CHECK(TgGpuResetWorkQueue(&q,&wio,&pwr,&clk)==STATUS_SUCCESS);
        }
    }

    CHECK(NT_SUCCESS(TgGpuStopWorkQueue(&q)));
    CHECK(NT_SUCCESS(TgGpuStopContextEngine(&e)) && PoolsInUse()==pools);
}

void start(void)
{
    static TG_GPU_CONTEXT_ENGINE e,other;
    static TG_GPU_WORK_QUEUE queue;
    static TG_GPU_QUEUE_ENTRY entries[4];
    static _Alignas(PAGE_SIZE) UCHAR table[TG_GPU_TABLE_BYTES];
    static TG_GPU_TABLE_SEGMENT tables={.Memory={(HANDLE)4,table,{.QuadPart=0x90000000},sizeof(table)},.SegmentId=1};
    DXGKRNL_INTERFACE dxgk={0};DRIVER_INITIALIZATION_DATA ddi={0};
    DXGKARG_CREATEPROCESS process={.hDxgkProcess=(HANDLE)100},failed={0};
    DXGKARG_CREATEDEVICE device={.hDevice=(HANDLE)101};
    DXGKARG_CREATECONTEXT create={.hContext=(HANDLE)102,.EngineAffinity=1};
    DXGKARG_SETROOTPAGETABLE root={.Address={1,0,0},.NumEntries=2};
    DXGKARG_SUBMITCOMMANDVIRTUAL submit={.DmaBufferVirtualAddress=0x10000,.DmaBufferSize=40,.SubmissionFenceId=7};
    DXGKARG_QUERYCURRENTFENCE query={0};
    TG_GPU_CONTEXT *c,*c2; TG_GPU_CONTEXT_WORK work={0},blocked={0};
    const struct tg_gpu_command_info upload={.uploads_mme=true,.cb0_end=0x18800,
        .programs.end={[TG_GPU_PROGRAM_3D]=0x02000000},.compute_slm={0x10000,0x02040000},
        .texture_pool={[TG_GPU_PROGRAM_3D]={{0x02048000,0x02050000},{0x02050000,0x02060000}}}};
    const struct tg_gpu_command_info call={.requires_mme=true,.requires_cb0=true,
        .requires_program=1u << TG_GPU_PROGRAM_3D,.required_compute_slm_per_tpc=0x10000,
        .requires_texture_pool={[TG_GPU_PROGRAM_3D]={true,true}}};
    const struct tg_gpu_command_info scratch={.required_compute_slm_per_tpc=0x10000};
    struct tg_gpu_power power={.owned=true,.ready=true,.stage=TG_GPU_STAGE_READY,
        .pmic_address=0x33,.original_enable=0x40,.original_voltage=50};
    struct tg_gpu_clock clock={0};
    struct tg_gpu_power_io io={.context=&hw,.read32=Read,.write32=Write,.delay_us=Delay,
        .read_pmic=ReadPmic,.write_pmic=WritePmic};
    UINT32 *instance,*fence;UINT i,before;ULONG written;UINT64 pde;
    struct tg_gpu_channel rejected={0};
    static const char pass[]="PASS: WDK private GR images/mappings/reset epochs, adapter/LUID/512MiB ABI and ordered queue (controlled substitutes; no live WDDM or GPU pass)\r\n";
    TestCommandSnapshots();hw.fifo_fault=0x100;before=hw.writes;
    CHECK(tg_gpu_channel_submit(&io,&power,0x90000000,0x91004000,0x91003000,0x13000,&e,&rejected)==TG_GPU_CHANNEL_FAULT);
    CHECK(!rejected.referenced && hw.writes==before && rejected.fifo_interrupt==0x100);
    hw.fifo_fault=0;
    dxgk.Size=sizeof(dxgk);dxgk.Version=DXGKDDI_INTERFACE_VERSION_WDDM2_4;dxgk.DeviceHandle=(HANDLE)1;
    dxgk.DxgkCbAllocateContiguousMemory=Allocate;dxgk.DxgkCbFreeContiguousMemory=Free;
    dxgk.DxgkCbSynchronizeExecution=Synchronize;dxgk.DxgkCbNotifyInterrupt=Interrupt;
    dxgk.DxgkCbQueueDpc=Queue;dxgk.DxgkCbNotifyDpc=Dpc;
    dxgk.DxgkCbReserveGpuVirtualAddressRange=Reserve;
    dxgk.DxgkCbAcquireHandleData=AcquireHandle;dxgk.DxgkCbReleaseHandleData=ReleaseHandle;
    TgGpuInitializeContextLifetime(&e);
    CHECK(NT_SUCCESS(TgGpuInitializeContextEngine(&e,&dxgk,&tables)));
    TgGpuInitializeContextLifetime(&other);
    CHECK(NT_SUCCESS(TgGpuInitializeContextEngine(&other,&dxgk,&tables)));
    TestGraphicsTemplate(&e);
    TestRotatedGdiPresent(&dxgk);
    TgGpuRegisterContextDdis(&ddi);
    TestScanoutReservation(&e);
    TestAdapterQueries(&e,&ddi);
    fail_pool=TRUE;CHECK(ddi.DxgkDdiCreateProcess(&e,&failed)==STATUS_NO_MEMORY && !failed.hKmdProcess);fail_pool=FALSE;
    fail_reserve=TRUE;CHECK(ddi.DxgkDdiCreateProcess(&e,&process)==STATUS_INSUFFICIENT_RESOURCES);fail_reserve=FALSE;
    CHECK(NT_SUCCESS(ddi.DxgkDdiCreateProcess(&e,&process)));
    CHECK(((TG_GPU_PROCESS *)process.hKmdProcess)->Internal.Base==TG_GPU_INTERNAL_COVERAGE);
    {
        UINT64 *pt=((TG_GPU_PROCESS *)process.hKmdProcess)->Internal.Leaf.CpuAddress;
        CHECK(pt[0]==UINT64_C(0x100910007) && pt[1]==UINT64_C(0x100910015));
        CHECK(pt[2]==UINT64_C(0x100910023) && pt[3]==0 && pt[TG_GPU_TABLE_ENTRIES-1]==0);
        for(UINT i=TG_GPU_COMMAND_CAPTURE/PAGE_SIZE;i<TG_GPU_COMMAND_BYTES/PAGE_SIZE;i++) {
            const BOOLEAN qmd=i>=TG_GPU_COMMAND_QMD/PAGE_SIZE;
            CHECK((pt[i]&7)==(qmd?1:5)); /* USER data; only QMD pages allow writes. */
        }
    }
    device.hKmdProcess=process.hKmdProcess;
    CHECK(ddi.DxgkDdiCreateDevice(&other,&device)==STATUS_INVALID_PARAMETER);
    CHECK(NT_SUCCESS(ddi.DxgkDdiCreateDevice(&e,&device)));
    TestAllocations(&e,&other,&ddi,device.hDevice);
    TestMmioPresent(device.hDevice);
    TestGdiPresent(&e,device.hDevice,FALSE,FALSE,FALSE,0);
    TestGdiPresent(&e,device.hDevice,TRUE,FALSE,FALSE,0);
    TestGdiPresent(&e,device.hDevice,FALSE,TRUE,TRUE,0);
    TestGdiPresent(&e,device.hDevice,TRUE,TRUE,TRUE,0);
    TestGdiPresent(&e,device.hDevice,FALSE,TRUE,FALSE,0);
    TestGdiPresent(&e,device.hDevice,TRUE,FALSE,TRUE,0);
    CHECK(ddi.DxgkDdiDestroyProcess(&e,process.hKmdProcess)==STATUS_DEVICE_BUSY);
    create.Flags.VirtualAddressing=1;
    fail_allocate=TRUE;
    CHECK(ddi.DxgkDdiCreateContext(device.hDevice,&create)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(((TG_GPU_DEVICE *)device.hDevice)->Contexts==0);fail_allocate=FALSE;
    CHECK(NT_SUCCESS(ddi.DxgkDdiCreateContext(device.hDevice,&create)));c=create.hContext;
    /* Exercise packed GR address rebasing above 4 GiB before the first work.
     * Preparation will build the real reserved-base image because generation
     * is still zero. This is CPU format validation, never a GPU write.
     */
    CHECK(NT_SUCCESS(TgGpuBuildContextGraphics(&e.Graphics,&c->Instance,UINT64_C(0x140000000),1234)));
    instance=c->Instance.CpuAddress;
    CHECK(instance[132]==0x40100004 && instance[133]==1);
    CHECK(((UINT32 *)((UCHAR *)instance+TG_GPU_CONTEXT_GR_OFFSET))[0xa8/4]==1);
    CHECK(create.ContextInfo.Caps.NoPatchingRequired && !create.ContextInfo.Caps.DriverManagesResidency);
    CHECK(create.ContextInfo.DmaBufferPrivateDataSize==sizeof(TG_GPU_QUEUE_ENTRY)+
        sizeof(struct tg_gpu_submit_request)+sizeof(struct tg_gpu_submit_indirect)+TG_GPU_SUBMIT_MAX_BYTES);
    create.hContext=(HANDLE)103;CHECK(NT_SUCCESS(ddi.DxgkDdiCreateContext(device.hDevice,&create)));c2=create.hContext;
    CHECK(c!=c2 && ((TG_GPU_DEVICE *)device.hDevice)->Contexts==2);
    CHECK(ddi.DxgkDdiDestroyDevice(device.hDevice)==STATUS_DEVICE_BUSY);
    root.hContext=c;ddi.DxgkDdiSetRootPageTable(&e,&root);
    instance=c->Instance.CpuAddress;
    fence=(UINT32 *)((UCHAR *)e.Commands.CpuAddress+TG_GPU_COMMAND_FENCE);
    hw.cpu_fence=fence;
    CHECK(c->Root.Valid && instance[128]==0x90000804 && instance[130]==0x07fff000);
    submit.hContext=c;
    struct tg_gpu_command_va command_va;
    CHECK(TgGpuGetCommandVa(&e,c,&command_va)==STATUS_SUCCESS && command_va.limit==c->Root.VaLimit);
    CHECK(command_va.reserved_base==TG_GPU_INTERNAL_COVERAGE &&
          command_va.reserved_end==2*TG_GPU_INTERNAL_COVERAGE);
    struct tg_gpu_command_info access={.va_end=command_va.limit+1,.reserved_base=command_va.reserved_base};
    CHECK(TgGpuCaptureContextWork(&e,&submit,&access,&blocked)==STATUS_DEVICE_NOT_READY && !blocked.Context);
    access.va_end=command_va.limit;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&access,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&blocked)==STATUS_SUCCESS);
    before=hw.reads+hw.writes;
    CHECK(TgGpuActivateContextWork(&e,&blocked,&call)==STATUS_INVALID_PARAMETER && !blocked.Expected && !e.Active);
    CHECK(hw.reads+hw.writes==before && TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    CHECK(TgGpuCaptureContextWork(&e,&submit,&upload,&blocked)==STATUS_SUCCESS && blocked.UploadsMme);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS &&
          !c->MmeInitialized && !c->Cb0End && !c->Programs.end[TG_GPU_PROGRAM_3D] &&
          !c->ComputeSlm.va_end && !c->TexturePool[TG_GPU_PROGRAM_3D][TG_GPU_TEXTURE_HEADERS].end &&
          !c->References);
    CHECK(TgGpuCaptureContextWork(&e,&submit,&scratch,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&blocked,&scratch)==STATUS_INVALID_PARAMETER &&
          !blocked.Expected && !e.Active);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    CHECK(TgGpuCaptureContextWork(&e,&submit,&upload,&work)==STATUS_SUCCESS && work.UploadsMme);
    CHECK(TgGpuActivateContextWork(&e,&work,&upload)==STATUS_SUCCESS);
    CHECK(work.Root.Valid && c->References==1 && work.FencePhysicalAddress==0x91002048);
    CHECK(*fence==~work.Expected && instance[0x800/4]==0);
    CHECK(TgGpuSignalContextWork(&e,&work,&upload)==STATUS_DEVICE_NOT_READY && !c->MmeInitialized && !c->Cb0End);
    ((UINT64 *)table)[1]=0; /* VidMm made the reserved root entry invalid */
    prepare_probe_engine=&e;prepare_probe_work=&work;
    CHECK(NT_SUCCESS(TgGpuPrepareContextWork(&e,&work)));
    CHECK(prepare_probe_calls==1);prepare_probe_engine=NULL;prepare_probe_work=NULL;
    TestGraphicsImage(&e,c,&((TG_GPU_PROCESS *)process.hKmdProcess)->Internal);
    CHECK(tg_gpu_pde_small((UINT64)((TG_GPU_PROCESS *)process.hKmdProcess)->Internal.Leaf.SystemPhysicalAddress.QuadPart,&pde));
    CHECK(((UINT64 *)table)[1]==pde && ((UINT64 *)table)[0]==0);
    CHECK(work.Prepared && instance[128]==0x90000804 && instance[130]==0x07fff000);
    CHECK(TgGpuPrepareContextWork(&e,&work)==STATUS_INVALID_DEVICE_STATE);
    CHECK(TgGpuAcquireContextWork(&e,&submit,&blocked)==STATUS_DEVICE_BUSY && !blocked.Context);
    CHECK(ddi.DxgkDdiDestroyContext(c)==STATUS_DEVICE_BUSY);
    CHECK(TgGpuSignalContextWork(&e,&work,&upload)==STATUS_DEVICE_NOT_READY && !interrupts && !c->MmeInitialized);
    before=hw.reads+hw.writes;
    CHECK(TgGpuSubmitContextWork(&e,&work,&io,&power)==STATUS_DEVICE_NOT_READY);
    CHECK(!work.Attempted && !e.Channel.referenced && hw.reads+hw.writes==before);
    e.UserdBar1Offset=0x13000;e.UserdBar1Ready=TRUE; /* explicit cold-backend substitute */
    hw.fifo_fault=0x40000000; /* normal runlist event cannot reject the channel */
    CHECK(NT_SUCCESS(TgGpuSubmitContextWork(&e,&work,&io,&power)));
    hw.fifo_fault=0;
    CHECK(work.Submitted && e.Channel.referenced && !hw.sched && hw.runlist==2);
    CHECK(e.Channel.bound && e.Channel.submitted && hw.userd_put==2 && hw.doorbells==1);
    CHECK(hw.inst==((UINT32)((UINT64)c->Instance.SystemPhysicalAddress.QuadPart>>12)|0x80000000));
    before=hw.writes;
    CHECK(TgGpuSubmitContextWork(&e,&work,&io,&power)==STATUS_INVALID_DEVICE_STATE && hw.writes==before);
    CHECK(TgGpuContextWorkFinished(&e,&work)==STATUS_PENDING && interrupts==0);
    /* A busy root change invalidates future admission but does not rewrite
     * the queued snapshot or RAMIN while the hardware may still reference it.
     */
    root.NumEntries=3;ddi.DxgkDdiSetRootPageTable(&e,&root);
    CHECK(!c->Root.Valid && c->RootStatus==STATUS_GRAPHICS_ALLOCATION_BUSY);
    CHECK(work.Root.Entries==2 && instance[130]==0x07fff000);
    *fence=work.Expected; /* explicit simulated GPU write */
    CHECK(TgGpuContextWorkFinished(&e,&work)==STATUS_SUCCESS);
    CHECK(TgGpuSignalContextWork(&e,&work,&upload)==STATUS_DEVICE_NOT_READY);
    CHECK(TgGpuObserveContextWork(&e,&work,&io,&power)==STATUS_PENDING);
    *fence=~work.Expected;hw.gpu_fence=work.Expected;hw.delay_reference=TRUE;
    CHECK(TgGpuObserveContextWork(&e,&work,&io,&power)==STATUS_SUCCESS);
    CHECK(work.GpuCompleted && !work.CpuCompleted && *fence!=work.Expected);
    hw.fail_preempt=TRUE;
    CHECK(TgGpuQuiesceContextWork(&e,&work,&io,&power)==STATUS_IO_TIMEOUT);
    CHECK(e.Channel.referenced && hw.inst && hw.runlist && c->References==1 && !interrupts);
    CHECK(ddi.DxgkDdiDestroyContext(c)==STATUS_DEVICE_BUSY);
    hw.fail_preempt=FALSE;
    CHECK(NT_SUCCESS(TgGpuQuiesceContextWork(&e,&work,&io,&power)) && work.Retired && c->References==1);
    CHECK(!e.Channel.referenced && !hw.inst && !hw.runlist && hw.flushes==4 && hw.tlbs==2);
    CHECK(TgGpuSignalContextWork(&e,&work,&upload)==STATUS_DEVICE_NOT_READY && !interrupts);
    CHECK(TgGpuObserveContextWork(&e,&work,&io,&power)==STATUS_SUCCESS && work.CpuCompleted);
    CHECK(*fence==work.Expected && hw.flushes==6);hw.delay_reference=FALSE;
    fail_sync=TRUE;CHECK(TgGpuSignalContextWork(&e,&work,&upload)==STATUS_UNSUCCESSFUL && !work.Notified);
    CHECK(!interrupts && !c->References && !work.Context && e.Notification==&work);
    CHECK(c->MmeInitialized && c->Cb0End==upload.cb0_end && !c2->MmeInitialized && !c2->Cb0End);
    CHECK(c->Programs.end[TG_GPU_PROGRAM_3D]==upload.programs.end[TG_GPU_PROGRAM_3D] &&
          !c->Programs.end[TG_GPU_PROGRAM_COMPUTE] && !c2->Programs.end[TG_GPU_PROGRAM_3D]);
    CHECK(c->ComputeSlm.bytes_per_tpc==upload.compute_slm.bytes_per_tpc &&
          c->ComputeSlm.va_end==upload.compute_slm.va_end && !c2->ComputeSlm.va_end);
    CHECK(c->TexturePool[TG_GPU_PROGRAM_3D][TG_GPU_TEXTURE_HEADERS].end==0x02050000 &&
          c->TexturePool[TG_GPU_PROGRAM_3D][TG_GPU_TEXTURE_SAMPLERS].end==0x02060000 &&
          !c->TexturePool[TG_GPU_PROGRAM_COMPUTE][TG_GPU_TEXTURE_HEADERS].end &&
          !c2->TexturePool[TG_GPU_PROGRAM_3D][TG_GPU_TEXTURE_HEADERS].end);
    CHECK(TgGpuInitializeWorkQueue(&queue,&e)==STATUS_DEVICE_BUSY && !e.QueueOwner);
    CHECK(TgGpuCaptureContextWork(&e,&submit,NULL,&work)==STATUS_DEVICE_BUSY);
    fail_sync=FALSE;expected_fence=7;notify_context=c;notify_references=0;
    CHECK(NT_SUCCESS(TgGpuSignalContextWork(&e,&work,&upload)) && work.Notified);
    CHECK(interrupts==1 && queues==1 && !c->References && !e.Notification);
    CHECK(NT_SUCCESS(TgGpuSignalContextWork(&e,&work,&upload)) && interrupts==1);
    {KIRQL saved=level;level=DISPATCH_LEVEL;ddi.DxgkDdiDpcRoutine(&e);level=saved;}
    CHECK(dpcs==1);
    CHECK(NT_SUCCESS(ddi.DxgkDdiQueryCurrentFence(&e,&query)) && query.CurrentFence==7);
    CHECK(NT_SUCCESS(TgGpuRetireContextWork(&e,&work,&io,&power)) && !work.Context && !c->References);
    CHECK(!e.Channel.referenced && !hw.inst && !hw.runlist && hw.flushes==6 && hw.tlbs==2);
    CHECK(TgGpuAcquireContextWork(&e,&submit,&work)==STATUS_DEVICE_NOT_READY); /* lost root is internal state */
    ddi.DxgkDdiSetRootPageTable(&e,&root);CHECK(c->Root.Valid && instance[130]==0x0bfff000);
    const UINT64 saved_limit=c->Root.VaLimit;
    c->Root.VaLimit=upload.cb0_end-1;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&blocked,&call)==STATUS_DEVICE_NOT_READY && !blocked.Expected);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    c->Root.VaLimit=upload.programs.end[TG_GPU_PROGRAM_3D]-1;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&blocked,&call)==STATUS_DEVICE_NOT_READY && !blocked.Expected);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    c->Root.VaLimit=upload.compute_slm.va_end-1;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&blocked,&call)==STATUS_INVALID_PARAMETER && !blocked.Expected);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    c->Root.VaLimit=upload.texture_pool[TG_GPU_PROGRAM_3D][TG_GPU_TEXTURE_SAMPLERS].end-1;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&blocked,&call)==STATUS_INVALID_PARAMETER && !blocked.Expected);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    c->Root.VaLimit=saved_limit;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    root.Address.SegmentOffset=sizeof(table)-PAGE_SIZE;root.NumEntries=TG_GPU_TABLE_ENTRIES;
    ddi.DxgkDdiSetRootPageTable(&e,&root);CHECK(!c->Root.Valid);
    CHECK(TgGpuAcquireContextWork(&e,&submit,&work)==STATUS_DEVICE_NOT_READY);
    root.Address.SegmentOffset=0;root.NumEntries=2;ddi.DxgkDdiSetRootPageTable(&e,&root);
    submit.DmaBufferVirtualAddress=TG_GPU_INTERNAL_COVERAGE;
    CHECK(TgGpuAcquireContextWork(&e,&submit,&work)==STATUS_INVALID_PARAMETER); /* KMD-only range */
    submit.DmaBufferVirtualAddress=c->Root.VaLimit-4;
    CHECK(TgGpuAcquireContextWork(&e,&submit,&work)==STATUS_INVALID_PARAMETER);
    submit.DmaBufferVirtualAddress=0x10000;submit.SubmissionFenceId=8;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&work)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&work,&call)==STATUS_SUCCESS);
    CHECK(NT_SUCCESS(TgGpuPrepareContextWork(&e,&work)));
    CHECK(NT_SUCCESS(TgGpuSubmitContextWork(&e,&work,&io,&power)));
    CHECK(TgGpuContextWorkFinished(&e,&work)==STATUS_PENDING);
    hw.fail_reset=TRUE;
    CHECK(TgGpuResetContextWork(&e,&work,&io,&power,&clock)==STATUS_DEVICE_DATA_ERROR);
    /* Clamp already took effect. Backing stays owned for retry, but the
     * channel and clock registers are no longer accessible. */
    CHECK(e.Channel.referenced && c->References==1 && power.owned && !power.ready);
    CHECK(!work.Submitted && hw.clamp==1 && !hw.reset);
    hw.fail_reset=FALSE;
    CHECK(NT_SUCCESS(TgGpuResetContextWork(&e,&work,&io,&power,&clock)));
    CHECK(!e.Channel.referenced && !c->References && !work.Context && !power.owned && !e.UserdBar1Ready);
    CHECK(hw.enable==0x40 && hw.voltage==50 && (hw.reset&0x01000000));
    CHECK(e.LastCompletedFence==7 && interrupts==1);
    CHECK(c->GraphicsGeneration!=e.GraphicsGeneration);
    CHECK(TgGpuAcquireContextWork(&e,&submit,&work)==STATUS_DEVICE_NOT_READY);
    c=RecreateContext(&ddi,device.hDevice,&e,c,&root);submit.hContext=c;instance=c->Instance.CpuAddress;
    CHECK(TgGpuCaptureContextWork(&e,&submit,&call,&blocked)==STATUS_SUCCESS);
    CHECK(TgGpuActivateContextWork(&e,&blocked,&call)==STATUS_INVALID_PARAMETER && !blocked.Expected);
    CHECK(TgGpuCancelCapturedWork(&e,&blocked)==STATUS_SUCCESS && !c->References);
    /* Cancellation before any hardware attempt performs no MMIO and does not
     * manufacture a completed submission fence either.
     */
    before=hw.reads+hw.writes;
    CHECK(NT_SUCCESS(TgGpuAcquireContextWork(&e,&submit,&work)));
    CHECK(NT_SUCCESS(TgGpuRetireContextWork(&e,&work,NULL,NULL)));
    CHECK(hw.reads+hw.writes==before && e.LastCompletedFence==7);
    /* Start a fresh controlled cold GPU and submit multiple contexts before
     * any fence completes. Admission must not overwrite the active marker.
     */
    power.owned=power.ready=true;e.UserdBar1Ready=TRUE;hw.mc=0x100;hw.pb=hw.map=hw.sched=1;
    hw.clamp=hw.reset=hw.inst=hw.ctrl=hw.preempt=hw.pbdma=hw.runlist=0;
    hw.enable=0x41;hw.voltage=110;
    root.hContext=c2;root.Address.SegmentOffset=PAGE_SIZE;
    ddi.DxgkDdiSetRootPageTable(&e,&root);CHECK(c2->Root.Valid);
    CHECK(NT_SUCCESS(TgGpuInitializeWorkQueue(&queue,&e)));
    submit.DmaBufferPrivateDataSize=sizeof(entries[0]);submit.pDmaBufferPrivateData=&entries[0];
    submit.DmaBufferUmdPrivateDataSize=4;
    CHECK(TgGpuQueueSubmit(&queue,&submit)==STATUS_INVALID_PARAMETER && !c->References);
    submit.DmaBufferUmdPrivateDataSize=0;
    for(i=0;i<4;++i) {
        submit.hContext=(i&1) ? c2 : c;
        submit.pDmaBufferPrivateData=&entries[i];submit.SubmissionFenceId=10+i;
        memset(&entries[i],0xcc,sizeof(entries[i]));
        CHECK(NT_SUCCESS(TgGpuQueueSubmit(&queue,&submit)));
    }
    CHECK(c->References==2 && c2->References==2 && !e.Active);
    CHECK(TgGpuQueueSubmit(&queue,&submit)==STATUS_DEVICE_BUSY);
    CHECK(TgGpuAcquireContextWork(&e,&submit,&blocked)==STATUS_DEVICE_BUSY);
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_PENDING);
    CHECK(queue.Current.Context==c && queue.Current.SubmissionFence==10 && *fence==~queue.Current.Expected);
    ((UINT32 *)((UCHAR *)c->Instance.CpuAddress+TG_GPU_CONTEXT_GR_OFFSET))[0x100/4]=0x12345678; /* simulated saved state */
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_PENDING && interrupts==1);
    *fence=queue.Current.Expected; /* A CPU word alone must never complete work. */
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_PENDING && interrupts==1);
    *fence=~queue.Current.Expected;
    hw.gpu_fence=queue.Current.Expected;expected_fence=10;notify_context=c;notify_references=1;
    reuse_private=&entries[0];
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_SUCCESS && !reuse_private);
    CHECK(c->References==1 && c2->References==2 && e.LastCompletedFence==10 && !e.Active);
    CHECK(((UCHAR *)&entries[0])[sizeof(entries[0])-1]==0xa5);
    hw.expected_root=0x900010;
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_PENDING && queue.Current.Context==c2);
    {
        TG_GPU_INTERNAL_VA *v=&((TG_GPU_PROCESS *)process.hKmdProcess)->Internal;
        UINT64 owner=v->GraphicsPhysical;
        TgGpuUnmapContextGraphics(v,&c->Instance); /* preserve the other context's mapping */
        CHECK(v->GraphicsPhysical==owner && owner==(UINT64)c2->Instance.SystemPhysicalAddress.QuadPart+TG_GPU_CONTEXT_GR_OFFSET);
    }
    hw.gpu_fence=queue.Current.Expected;expected_fence=11;notify_context=c2;notify_references=1;
    reuse_private=&entries[1];
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_SUCCESS && !reuse_private);
    CHECK(c->References==1 && c2->References==1 && e.LastCompletedFence==11);
    hw.expected_root=0x900000;hw.fail_tlb=TRUE;
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_IO_TIMEOUT);
    CHECK(((UINT32 *)((UCHAR *)c->Instance.CpuAddress+TG_GPU_CONTEXT_GR_OFFSET))[0x100/4]==0x12345678);
    CHECK(queue.Failure==STATUS_IO_TIMEOUT && e.Channel.referenced && queue.Current.Context==c);
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_IO_TIMEOUT && c2->References==1);
    hw.fail_tlb=FALSE;hw.fail_reset=TRUE;
    CHECK(TgGpuResetWorkQueue(&queue,&io,&power,&clock)==STATUS_DEVICE_DATA_ERROR);
    CHECK(queue.Paused && c->References==1 && c2->References==1);
    hw.fail_reset=FALSE;
    CHECK(NT_SUCCESS(TgGpuResetWorkQueue(&queue,&io,&power,&clock)));
    CHECK(!c->References && !c2->References && !queue.Current.Context && IsListEmpty(&queue.Pending));
    CHECK(e.LastCompletedFence==11 && interrupts==3 && !e.Active && !e.Notification);
    submit.hContext=c;
    CHECK(TgGpuCaptureContextWork(&e,&submit,NULL,&blocked)==STATUS_DEVICE_NOT_READY && !blocked.Context);
    c=RecreateContext(&ddi,device.hDevice,&e,c,&root);submit.hContext=c;
    CHECK(TgGpuResumeWorkQueue(&queue,&power)==STATUS_DEVICE_NOT_READY);
    power.owned=power.ready=true;
    CHECK(!e.UserdBar1Ready && TgGpuResumeWorkQueue(&queue,&power)==STATUS_DEVICE_NOT_READY);
    /* Model the adapter's cold reinitialization, then fail only synchronized
     * notification. Hardware/context ownership is already retired: reset
     * cancels the engine-only notice without another register access.
     */
    power.owned=power.ready=true;e.UserdBar1Ready=TRUE;hw.mc=0x100;hw.pb=hw.map=hw.sched=1;
    hw.clamp=hw.reset=hw.inst=hw.ctrl=hw.preempt=hw.pbdma=hw.runlist=0;
    CHECK(NT_SUCCESS(TgGpuResumeWorkQueue(&queue,&power)));
    submit.hContext=c;submit.SubmissionFenceId=14;submit.pDmaBufferPrivateData=&entries[0];
    CHECK(NT_SUCCESS(TgGpuQueueSubmit(&queue,&submit)));
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_PENDING);
    hw.gpu_fence=queue.Current.Expected;fail_sync=TRUE;
    CHECK(TgGpuServiceWorkQueue(&queue,&io,&power)==STATUS_UNSUCCESSFUL);
    CHECK(!c->References && !queue.Current.Context && e.Notification==&queue.Current);
    fail_sync=FALSE;before=hw.reads+hw.writes;
    CHECK(NT_SUCCESS(TgGpuResetWorkQueue(&queue,&io,&power,&clock)));
    CHECK(hw.reads+hw.writes==before && !e.Notification && e.LastCompletedFence==11 && interrupts==3);
    CHECK(NT_SUCCESS(TgGpuStopWorkQueue(&queue)) && !e.QueueOwner);
    notify_context=NULL;
    before=frees;fail_free=TRUE;CHECK(ddi.DxgkDdiDestroyContext(c)==STATUS_UNSUCCESSFUL);
    CHECK(c->Instance.Handle && frees==before && !c->Closing);fail_free=FALSE;
    CHECK(!((TG_GPU_PROCESS *)process.hKmdProcess)->Internal.GraphicsPhysical);
    CHECK(NT_SUCCESS(ddi.DxgkDdiDestroyContext(c)));
    CHECK(TgGpuStopContextEngine(&e)==STATUS_DEVICE_BUSY);
    CHECK(ddi.DxgkDdiCreateProcess(&e,&failed)==STATUS_DEVICE_NOT_READY);
    CHECK(NT_SUCCESS(ddi.DxgkDdiDestroyContext(c2)));
    CHECK(NT_SUCCESS(ddi.DxgkDdiDestroyDevice(device.hDevice)));
    CHECK(NT_SUCCESS(ddi.DxgkDdiDestroyProcess(&e,process.hKmdProcess)));
    fail_memory_handle=e.Graphics.Memory.Handle;
    CHECK(TgGpuStopContextEngine(&e)==STATUS_UNSUCCESSFUL && !e.Commands.Handle && e.Graphics.Memory.Handle);
    fail_memory_handle=NULL;
    CHECK(NT_SUCCESS(TgGpuStopContextEngine(&e)));
    CHECK(NT_SUCCESS(TgGpuStopContextEngine(&other)));
    for(i=0;i<64;++i) CHECK(!pool_used[i] && !memory_used[i]);
    for(i=0;i<4;++i)CHECK(!graphics_used[i]);
    TestContextCacheReinitialize(&dxgk,&tables);
    TestT210Resource(&dxgk);
    TestAdapterLifecycle(&dxgk);
    TestAdapterResetFences();
    TestAdapterTerminalShutdown(&dxgk);
    TestAdapterRestartFromTimeout(&dxgk);
    TestSystemPagingReset(&dxgk);
    TestContextEvidence(&dxgk);
    TestPagingCompletionEvidence(&dxgk);
    TestPagingDispatch(&dxgk);
    TestPreemption(&dxgk);
    TestQueuedProgramState(&dxgk);
    TestFaultIsr(&dxgk,&tables);
    trace_engine=NULL;TestSubmitGateFailure(&dxgk);
    WriteFile(GetStdHandle((ULONG)-11),pass,sizeof(pass)-1,&written,NULL);ExitProcess(0);
}
