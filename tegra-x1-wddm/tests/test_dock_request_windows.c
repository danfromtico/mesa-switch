/* Actual WDK IRP/event layouts; explicit CPU substitutes, no kernel execution. */
#include "../windows/dock_request.h"
#include <ntimage.h>
__declspec(dllimport) __declspec(noreturn) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) int __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
static ULONG_PTR cookie=0x2b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={.Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&cookie};
#define CHECK(x) do{if(!(x))ExitProcess(__LINE__);}while(0)
void *memset(void *p,int v,size_t n){UCHAR*d=p;while(n--)*d++=(UCHAR)v;return p;}
void *memcpy(void *p,const void*s,size_t n){UCHAR*d=p;const UCHAR*b=s;while(n--)*d++=*b++;return p;}
KUSER_SHARED_DATA ki_user_shared_data;
static DRIVER_OBJECT driver;
static DEVICE_OBJECT owner={.DriverObject=&driver,.StackSize=1},target={.StackSize=1};
static FILE_OBJECT file={.DeviceObject=&target};
__declspec(align(16)) static UCHAR pool[512],irpbuf[512],workbuf[64];
static LONG pools,irps,works,refs,owner_refs;
static unsigned fail,calls,cancels;
static BOOLEAN defer_work,defer_irp,cancel_completes,bad_size;
static PIO_WORKITEM_ROUTINE work_routine;static PVOID work_context;
static PIO_COMPLETION_ROUTINE completion;static PVOID completion_context;static PIRP pending;
static NTSTATUS terminal=STATUS_SUCCESS;
static VOID finish(void){
 CHECK(pending&&completion&&owner_refs>0);PIRP irp=pending;pending=NULL;
 PIO_COMPLETION_ROUTINE cb=completion;PVOID ctx=completion_context;completion=NULL;
 PIO_STACK_LOCATION stack=IoGetNextIrpStackLocation(irp);
 irp->IoStatus.Status=terminal;irp->IoStatus.Information=bad_size?1:stack->Parameters.DeviceIoControl.OutputBufferLength;
 if(terminal==STATUS_SUCCESS)((ULONG*)irp->AssociatedIrp.SystemBuffer)[0]=0x80000007;
 CHECK(cb(&target,irp,ctx)==STATUS_MORE_PROCESSING_REQUIRED);--owner_refs;
}
static PVOID NTAPI alloc(POOL_FLAGS f,SIZE_T n,ULONG tag){CHECK(f==POOL_FLAG_NON_PAGED&&n<=512&&tag==0x72444754&&!pools);if(fail==1)return NULL;++pools;memset(pool,0,512);return pool;}
static VOID NTAPI free_pool(PVOID p,ULONG tag){CHECK(p==pool&&pools==1&&tag==0x72444754);--pools;memset(pool,0xdd,512);}
static PIRP NTAPI alloc_irp(CCHAR count,BOOLEAN quota){CHECK(count==1&&!quota&&!irps);if(fail==2)return NULL;memset(irpbuf,0,512);PIRP r=(PIRP)irpbuf;r->Type=IO_TYPE_IRP;r->Size=512;r->StackCount=1;r->CurrentLocation=2;r->Tail.Overlay.CurrentStackLocation=(PIO_STACK_LOCATION)(r+1)+1;++irps;return r;}
static VOID NTAPI free_irp(PIRP r){CHECK((PVOID)r==irpbuf&&irps==1&&!pending);--irps;memset(irpbuf,0xee,512);}
static LONG_PTR FASTCALL ref(PVOID p){CHECK(p==&file||p==&owner);return p==&file?++refs:++owner_refs;}
static LONG_PTR FASTCALL unref(PVOID p){CHECK(p==&file||p==&owner);if(p==&file){CHECK(refs>0);return --refs;}CHECK(owner_refs>0);return --owner_refs;}
static PDEVICE_OBJECT NTAPI related(PFILE_OBJECT p){CHECK(p==&file);return &target;}
static PIO_WORKITEM NTAPI alloc_work(PDEVICE_OBJECT p){CHECK(p==&owner&&!works);if(fail==3)return NULL;++works;++owner_refs;return (PIO_WORKITEM)workbuf;}
static VOID NTAPI free_work(PIO_WORKITEM p){CHECK((PVOID)p==workbuf&&works==1&&!work_routine);--works;--owner_refs;}
static VOID NTAPI queue(PIO_WORKITEM p,PIO_WORKITEM_ROUTINE fn,WORK_QUEUE_TYPE type,PVOID ctx){CHECK((PVOID)p==workbuf&&fn&&type==DelayedWorkQueue&&!work_routine);if(defer_work){work_routine=fn;work_context=ctx;}else fn(&owner,ctx);}
static VOID run_work(void){CHECK(work_routine);PIO_WORKITEM_ROUTINE fn=work_routine;PVOID ctx=work_context;work_routine=NULL;fn(&owner,ctx);}
static NTSTATUS NTAPI register_completion(PDEVICE_OBJECT p,PIRP r,PIO_COMPLETION_ROUTINE fn,PVOID ctx,BOOLEAN s,BOOLEAN e,BOOLEAN c){CHECK(p==&owner&&(PVOID)r==irpbuf&&fn&&s&&e&&c&&!completion);if(fail==4)return STATUS_INSUFFICIENT_RESOURCES;completion=fn;completion_context=ctx;++owner_refs;return STATUS_SUCCESS;}
static NTSTATUS FASTCALL call(PDEVICE_OBJECT p,PIRP r){CHECK(p==&target&&(PVOID)r==irpbuf&&refs>0&&r->RequestorMode==KernelMode&&!pending);PIO_STACK_LOCATION stack=IoGetNextIrpStackLocation(r);CHECK(stack->MajorFunction==IRP_MJ_DEVICE_CONTROL&&stack->FileObject==&file&&stack->Parameters.DeviceIoControl.OutputBufferLength<=64);++calls;pending=r;if(!defer_irp)finish();return defer_irp?STATUS_PENDING:terminal;}
static BOOLEAN NTAPI cancel_irp(PIRP r){CHECK((PVOID)r==irpbuf&&irps);++cancels;if(cancel_completes&&pending){terminal=STATUS_CANCELLED;finish();}return TRUE;}
static VOID NTAPI event_init(PRKEVENT e,EVENT_TYPE t,BOOLEAN signalled){CHECK(t==NotificationEvent);e->Header.SignalState=signalled;}
static LONG NTAPI event_set(PRKEVENT e,KPRIORITY inc,BOOLEAN wait){CHECK(!inc&&!wait);e->Header.SignalState=1;return 0;}
static NTSTATUS NTAPI wait(PVOID p,KWAIT_REASON why,KPROCESSOR_MODE mode,BOOLEAN alert,PLARGE_INTEGER due){CHECK(why==Executive&&mode==KernelMode&&!alert&&due&&due->QuadPart<=0&&due->QuadPart>=-10000000);if(((PKEVENT)p)->Header.SignalState)return STATUS_SUCCESS;*(volatile ULONGLONG*)&ki_user_shared_data.InterruptTime-=(ULONGLONG)due->QuadPart;return STATUS_TIMEOUT;}
PVOID (NTAPI *const __imp_ExAllocatePool2)(POOL_FLAGS,SIZE_T,ULONG)=alloc;
VOID (NTAPI *const __imp_ExFreePoolWithTag)(PVOID,ULONG)=free_pool;
PIRP (NTAPI *const __imp_IoAllocateIrp)(CCHAR,BOOLEAN)=alloc_irp;
VOID (NTAPI *const __imp_IoFreeIrp)(PIRP)=free_irp;
LONG_PTR (FASTCALL *const __imp_ObfReferenceObject)(PVOID)=ref;
LONG_PTR (FASTCALL *const __imp_ObfDereferenceObject)(PVOID)=unref;
PDEVICE_OBJECT (NTAPI *const __imp_IoGetRelatedDeviceObject)(PFILE_OBJECT)=related;
PIO_WORKITEM (NTAPI *const __imp_IoAllocateWorkItem)(PDEVICE_OBJECT)=alloc_work;
VOID (NTAPI *const __imp_IoFreeWorkItem)(PIO_WORKITEM)=free_work;
VOID (NTAPI *const __imp_IoQueueWorkItem)(PIO_WORKITEM,PIO_WORKITEM_ROUTINE,WORK_QUEUE_TYPE,PVOID)=queue;
NTSTATUS (NTAPI *const __imp_IoSetCompletionRoutineEx)(PDEVICE_OBJECT,PIRP,PIO_COMPLETION_ROUTINE,PVOID,BOOLEAN,BOOLEAN,BOOLEAN)=register_completion;
NTSTATUS (FASTCALL *const __imp_IofCallDriver)(PDEVICE_OBJECT,PIRP)=call;
BOOLEAN (NTAPI *const __imp_IoCancelIrp)(PIRP)=cancel_irp;
VOID (NTAPI *const __imp_KeInitializeEvent)(PRKEVENT,EVENT_TYPE,BOOLEAN)=event_init;
LONG (NTAPI *const __imp_KeSetEvent)(PRKEVENT,KPRIORITY,BOOLEAN)=event_set;
NTSTATUS (NTAPI *const __imp_KeWaitForSingleObject)(PVOID,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER)=wait;
static VOID clean(void){CHECK(!pools&&!irps&&!works&&!refs&&!owner_refs&&!pending&&!completion&&!work_routine);}
static VOID reset(void){clean();fail=calls=cancels=0;defer_work=defer_irp=cancel_completes=bad_size=FALSE;terminal=STATUS_SUCCESS;}
void start(void){
 TG_DOCK_REQUEST *r=NULL;ULONG in[4]={1,0x111,1,0x10001},out[16]={0};
 CHECK(TgDockRequestBegin(&file,&owner,0x222413,in,16,16,&r)==STATUS_INVALID_PARAMETER);clean();
 for(unsigned f=1;f<=4;++f){reset();fail=f;NTSTATUS s=TgDockRequestBegin(&file,&owner,0x222410,in,16,16,&r);
  if(f<4)CHECK(s==STATUS_NO_MEMORY&&!r);else{CHECK(s==STATUS_SUCCESS&&r&&TgDockRequestCompleted(r)&&!TgDockRequestSubmitted(r));CHECK(TgDockRequestWait(r,0,out,16)==STATUS_INSUFFICIENT_RESOURCES);CHECK(TgDockRequestRelease(&r)==STATUS_SUCCESS);}clean();}
 reset();CHECK(TgDockRequestBegin(&file,&owner,0x222410,in,16,16,&r)==STATUS_SUCCESS);CHECK(TgDockRequestWait(r,1000,out,16)==STATUS_SUCCESS&&out[0]==0x80000007&&TgDockRequestSubmitted(r));CHECK(TgDockRequestRelease(&r)==STATUS_SUCCESS);clean();
 reset();defer_work=TRUE;CHECK(TgDockRequestBegin(&file,&owner,0x222410,in,16,16,&r)==STATUS_SUCCESS);CHECK(TgDockRequestWait(r,1000,out,16)==STATUS_IO_TIMEOUT&&!TgDockRequestCompleted(r));CHECK(TgDockRequestRelease(&r)==STATUS_DEVICE_BUSY);run_work();CHECK(!calls&&!TgDockRequestSubmitted(r)&&TgDockRequestWait(r,0,out,16)==STATUS_CANCELLED);CHECK(TgDockRequestRelease(&r)==STATUS_SUCCESS);clean();
 reset();defer_irp=TRUE;CHECK(TgDockRequestBegin(&file,&owner,0x222410,in,16,16,&r)==STATUS_SUCCESS);CHECK(TgDockRequestWait(r,1000,out,16)==STATUS_IO_TIMEOUT&&cancels==1&&TgDockRequestSubmitted(r));CHECK(TgDockRequestRelease(&r)==STATUS_DEVICE_BUSY&&pools&&irps&&refs);finish();CHECK(TgDockRequestWait(r,0,out,16)==STATUS_SUCCESS&&out[0]==0x80000007);CHECK(TgDockRequestRelease(&r)==STATUS_SUCCESS);clean();
 reset();defer_irp=cancel_completes=TRUE;CHECK(TgDockRequestBegin(&file,&owner,0x222410,in,16,16,&r)==STATUS_SUCCESS);CHECK(TgDockRequestWait(r,1000,out,16)==STATUS_IO_TIMEOUT&&TgDockRequestCompleted(r));CHECK(TgDockRequestWait(r,0,out,16)==STATUS_CANCELLED);CHECK(TgDockRequestRelease(&r)==STATUS_SUCCESS);clean();
 reset();bad_size=TRUE;CHECK(TgDockRequestBegin(&file,&owner,0x222410,in,16,16,&r)==STATUS_SUCCESS);CHECK(TgDockRequestWait(r,0,out,16)==STATUS_DEVICE_PROTOCOL_ERROR);CHECK(TgDockRequestRelease(&r)==STATUS_SUCCESS);clean();
 reset();CHECK(TgDockRequestBegin(&file,&owner,0x226064,NULL,0,48,&r)==STATUS_SUCCESS);CHECK(TgDockRequestWait(r,0,out,16)==STATUS_INVALID_PARAMETER);CHECK(TgDockRequestWait(r,0,out,48)==STATUS_SUCCESS);CHECK(TgDockRequestRelease(&r)==STATUS_SUCCESS);clean();
 const char text[]="PASS: actual WDK dock IRP receipt, allocation/registration failure, queued timeout suppression, late token after cancel, pending retention, malformed reply, battery query and unload-safe object lifetimes (CPU model)\r\n";
 ULONG n;WriteFile(GetStdHandle((ULONG)-11),text,sizeof(text)-1,&n,NULL);ExitProcess(0);
}
