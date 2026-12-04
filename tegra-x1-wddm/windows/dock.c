/* SPDX-License-Identifier: GPL-2.0-only
 * Passive coordinator for the source-backed DCB/SOR1/AUX1 cores. One source
 * chooses either the inherited panel or this SST target. No clone/extended
 * desktop, borrowed I2C controller, guessed EDID, or synthetic flip receipt.
 */
#include <ntifs.h>
#include "adapter.h"

static NTSTATUS lock(KMUTEX *gate){return TgGpuWaitForGate(gate,NULL);}
static VOID unlock(KMUTEX *gate){KeReleaseMutex(gate,FALSE);}
static uint64_t now_us(void *p){UNREFERENCED_PARAMETER(p);return KeQueryInterruptTime()/10;}
static void delay_us(void *p,uint32_t us)
{
    UNREFERENCED_PARAMETER(p);
    if(us<=50)KeStallExecutionProcessor(us);
    else {LARGE_INTEGER t={.QuadPart=-(LONGLONG)us*10};KeDelayExecutionThread(KernelMode,FALSE,&t);}
}
static bool cancelled(void *p)
{TG_GPU_DOCK *d=p;return !d->Retiring&&InterlockedCompareExchange(&d->Stopping,0,0)!=0;}
static BOOLEAN owned(const TG_GPU_DOCK *d)
{return d->Request||d->ClaimUncertain||d->Token||d->Clock.owned||d->Aux.owned||d->Sor.owned||d->Link.owned||d->Video.owned;}

VOID TgGpuDockInitialize(TG_GPU_ADAPTER *a)
{
    TG_GPU_DOCK *d=&a->Dock;
    KeInitializeMutex(&d->Gate,0);KeInitializeMutex(&d->LifeGate,0);
    KeInitializeSpinLock(&d->CacheLock);KeInitializeEvent(&d->Wake,SynchronizationEvent,FALSE);
    d->Adapter=a;d->Stopping=TRUE;d->Initialized=TRUE;
}

/* Consume a terminal result before any subsequent request. Cancellation and
 * a one-second caller timeout do not prove the provider did not execute it.
 * Keep the exact File object and expected claim sequence until reconciled. */
static NTSTATUS complete_request(TG_GPU_DOCK *d,ULONG ms)
{
    if(!d->Request)return STATUS_SUCCESS;
    UCHAR reply[sizeof(TG_DOCK_STATUS)]={0};
    const ULONG bytes=d->RequestIoctl==TG_DOCK_STATUS_IOCTL?sizeof(TG_DOCK_STATUS):sizeof(d->Reply);
    NTSTATUS s=TgDockRequestWait(d->Request,ms,reply,bytes);
    if(!TgDockRequestCompleted(d->Request))return STATUS_IO_TIMEOUT;
    /* Cancellation may have completed the IRP during Wait's timeout path. */
    s=TgDockRequestWait(d->Request,0,reply,bytes);
    const BOOLEAN submitted=TgDockRequestSubmitted(d->Request);
    if(d->RequestIoctl==TG_DOCK_STATUS_IOCTL) {
        if(s==STATUS_SUCCESS)RtlCopyMemory(&d->BatteryReply,reply,bytes);
    } else {
        if(s==STATUS_SUCCESS)RtlCopyMemory(&d->Reply,reply,bytes);
        switch(d->RequestInput.reg) {
        case TG_GPU_PMIC_DP_CLAIM:
            if(s==STATUS_SUCCESS&&d->Reply.address==(TG_GPU_RAIL_STATE_ACK|d->ExpectedToken)) {
                d->Token=d->ExpectedToken;d->Sequence=d->ExpectedToken;d->ClaimUncertain=FALSE;
            } else if(submitted) {
                d->ClaimUncertain=TRUE;
                if(s==STATUS_SUCCESS)s=STATUS_DEVICE_PROTOCOL_ERROR;
            }
            break;
        case TG_GPU_PMIC_DP_RELEASE:
            if(s==STATUS_SUCCESS)d->Token=0;
            break;
        case TG_GPU_PMIC_DP_QUERY:
            if(d->RecoverQuery&&s==STATUS_SUCCESS) {
                if(!(d->Reply.address&TG_GPU_RAIL_STATE_ACK)||
                   (d->Reply.value>>16)!=d->Adapter->Resources.DockBoard) s=STATUS_DEVICE_PROTOCOL_ERROR;
                else if(!(d->Reply.address&TG_GPU_RAIL_STATE_CLAIMED))d->ClaimUncertain=FALSE;
                else if((d->Reply.write&0xffff)==d->ExpectedToken&&
                        (d->Reply.write>>16)==d->ExpectedToken) {
                    d->Token=d->ExpectedToken;d->ClaimUncertain=FALSE;
                } else s=STATUS_DEVICE_BUSY; /* never release another owner */
            }
            d->RecoverQuery=FALSE;
            break;
        default:break;
        }
    }
    NTSTATUS release=TgDockRequestRelease(&d->Request);
    return release==STATUS_SUCCESS?s:release;
}
static NTSTATUS request(TG_GPU_DOCK *d,PFILE_OBJECT file,ULONG ioctl,const VOID *in,ULONG bytes)
{
    if(d->Request)return STATUS_DEVICE_BUSY;
    if(cancelled(d))return STATUS_CANCELLED;
    d->RequestIoctl=ioctl;
    if(ioctl==TG_GPU_IOCTL_PMIC)d->RequestInput=*(const struct tg_gpu_pmic_request *)in;
    NTSTATUS s=TgDockRequestBegin(file,d->Owner,ioctl,in,bytes,bytes,&d->Request);
    if(s!=STATUS_SUCCESS)return s;
    return complete_request(d,1000);
}
static NTSTATUS pmic(TG_GPU_DOCK *d,ULONG op,ULONG address,ULONG write,ULONG value)
{
    const struct tg_gpu_pmic_request r={address,op,write,value};
    return request(d,d->Provider,TG_GPU_IOCTL_PMIC,&r,sizeof(r));
}
static bool physical_read(TG_GPU_DOCK *d,ULONG address,uint32_t *value)
{
    if(address>=0x60006000&&address<0x60006100) {
        if(pmic(d,TG_GPU_PMIC_DP_SHARED_READ,address,d->Token,0)!=STATUS_SUCCESS)return false;
        *value=d->Reply.value;return *value!=MAXULONG;
    }
    PULONG reg=TgGpuDockRegister(&d->Adapter->Resources,address,FALSE);
    if(!reg)return false;*value=READ_REGISTER_ULONG(reg);return *value!=MAXULONG;
}
static bool physical_write(TG_GPU_DOCK *d,ULONG address,uint32_t value)
{
    if(address==0x600060f8)
        return pmic(d,TG_GPU_PMIC_DP_SHARED_LEVEL2,address,d->Token,value&4u)==STATUS_SUCCESS;
    PULONG reg=TgGpuDockRegister(&d->Adapter->Resources,address,TRUE);
    if(!reg)return false;WRITE_REGISTER_ULONG(reg,value);return true;
}
static bool clock_read(void *p,enum tg_dock_block block,uint32_t offset,uint32_t *value)
{
    static const ULONG base[]={0x60006000,0x7000e400,0x70019000};
    return (unsigned)block<3&&physical_read(p,base[block]+offset,value);
}
static bool clock_write(void *p,enum tg_dock_block block,uint32_t offset,uint32_t value)
{
    static const ULONG base[]={0x60006000,0x7000e400,0x70019000};
    return (unsigned)block<3&&physical_write(p,base[block]+offset,value);
}
static bool aux_read(void *p,uint32_t word,uint32_t *v)
{return word<0x10000&&physical_read(p,0x54040000+word*4,v);}
static bool aux_write(void *p,uint32_t word,uint32_t v)
{return word<0x10000&&physical_write(p,0x54040000+word*4,v);}
static bool sor_read(void *p,uint32_t word,uint32_t *v)
{return word<0x10000&&physical_read(p,0x54580000+word*4,v);}
static bool sor_write(void *p,uint32_t word,uint32_t v)
{return word<0x10000&&physical_write(p,0x54580000+word*4,v);}
static bool video_read(void *p,bool sor,uint32_t word,uint32_t *v)
{return word<0x10000&&physical_read(p,(sor?0x54580000:0x54240000)+word*4,v);}
static bool video_write(void *p,bool sor,uint32_t word,uint32_t v)
{return word<0x10000&&physical_write(p,(sor?0x54580000:0x54240000)+word*4,v);}
static bool clock_operation(TG_GPU_DOCK *d,unsigned op,bool enable)
{
    KMUTEX *gate=&d->Adapter->Queue.DispatchGate;
    if(lock(gate)!=STATUS_SUCCESS)return false;
    bool ok=op==0?tg_dock_clock_pad(&d->Clock,enable):
        op==1?tg_dock_clock_spread(&d->Clock,enable):tg_dock_clock_macro(&d->Clock,enable);
    unlock(gate);return ok;
}
static bool pad(void *p,bool enable){return clock_operation(p,0,enable);}
static bool spread(void *p,bool enable){return clock_operation(p,1,enable);}
static bool macro(void *p,bool enable){return clock_operation(p,2,enable);}
static bool link_config(void *p,unsigned r,unsigned n,bool e,bool s)
{return tg_sor_configure(&((TG_GPU_DOCK *)p)->Sor,r,n,e,s);}
static bool link_pattern(void *p,unsigned pattern,unsigned lanes)
{return tg_sor_pattern(&((TG_GPU_DOCK *)p)->Sor,pattern,lanes);}
static bool link_drive(void *p,const struct tg_dp_drive *drive,unsigned lanes)
{return tg_sor_drive(&((TG_GPU_DOCK *)p)->Sor,drive,lanes);}

static VOID cache_disconnected(TG_GPU_DOCK *d)
{
    d->DisconnectPending=TRUE;
    /* Hot-unplug notifications allow VidMm to retire the old primary. Keep
     * that connection receipt until the actual window fetch has stopped. */
    if(d->Video.owned)return;
    KIRQL irql;KeAcquireSpinLock(&d->CacheLock,&irql);
    d->Connected=FALSE;d->ModeMask=d->EdidBytes=0;
    KeReleaseSpinLock(&d->CacheLock,irql);
}
typedef struct {TG_GPU_DOCK *Dock;NTSTATUS Status;} DOCK_INTERRUPT_ACTION;
static BOOLEAN unpublish(PVOID context)
{
    DOCK_INTERRUPT_ACTION *x=context;TG_GPU_DOCK *d=x->Dock;
    x->Status=STATUS_IO_DEVICE_ERROR;
    if(d->Video.owned&&!tg_dp_video_vblank(&d->Video,false))return TRUE;
    InterlockedExchange(&d->Published,FALSE);
    d->Adapter->Panel.DockRate = (TG_GPU_VBLANK_RATE){0};
    x->Status=STATUS_SUCCESS;
    return TRUE;
}
static NTSTATUS stop_video(TG_GPU_DOCK *d)
{
    DOCK_INTERRUPT_ACTION x={d,STATUS_UNSUCCESSFUL};
    NTSTATUS s=TgGpuPanelSynchronize(d->Adapter,unpublish,&x);
    if(s!=STATUS_SUCCESS)return s;
    if(x.Status!=STATUS_SUCCESS)return x.Status;
    if(d->Video.owned&&tg_dp_video_stop(&d->Video)!=TG_DP_VIDEO_OK)return STATUS_IO_TIMEOUT;
    d->Pending=(TG_DOCK_FLIP){0};d->Displayed=(TG_DOCK_FLIP){0};d->ActiveMode=0;
    if(d->Link.owned&&tg_dp_link_stop(&d->Link)!=TG_DP_OK)return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}
/* Reverse acquisition order. No later stage is released across an unfinished
 * hardware/IRP operation. A failed Stop therefore keeps the adapter mappings. */
static NTSTATUS retire(TG_GPU_DOCK *d)
{
    d->Retiring=TRUE;
    NTSTATUS s=complete_request(d,0);
    if(d->Request)goto done;
    s=stop_video(d);if(s!=STATUS_SUCCESS)goto done;
    if(d->Sor.owned&&tg_sor_close(&d->Sor)!=TG_SOR_OK){s=STATUS_IO_DEVICE_ERROR;goto done;}
    if(d->PowerSaved) {
        bool hpd=false;
        if(tg_dpaux_quiesce(&d->Aux)!=TG_AUX_OK||tg_dpaux_hpd(&d->Aux,&hpd)!=TG_AUX_OK) {
            s=STATUS_IO_DEVICE_ERROR;goto done;
        }
        if(hpd&&tg_dpaux_retire_write(&d->Aux,0x600,&d->SinkPower,1)!=TG_AUX_OK) {
            s=STATUS_IO_DEVICE_ERROR;goto done;
        }
        d->PowerSaved=FALSE;
    }
    if(d->Aux.owned&&tg_dpaux_close(&d->Aux)!=TG_AUX_OK){s=STATUS_IO_DEVICE_ERROR;goto done;}
    if(d->Clock.owned) {
        s=lock(&d->Adapter->Queue.DispatchGate);if(s!=STATUS_SUCCESS)goto done;
        enum tg_dock_clock_result r=tg_dock_clock_stop(&d->Clock);
        unlock(&d->Adapter->Queue.DispatchGate);
        if(r!=TG_DOCK_CLOCK_OK){s=STATUS_IO_DEVICE_ERROR;goto done;}
    }
    if(d->ClaimUncertain) {
        d->RecoverQuery=TRUE;
        s=pmic(d,TG_GPU_PMIC_DP_QUERY,TG_GPU_DP_MAGIC,0,0);
        if(s!=STATUS_SUCCESS||d->ClaimUncertain)goto done;
    }
    if(d->Token)s=pmic(d,TG_GPU_PMIC_DP_RELEASE,0x3c,1,d->Token<<16);
    else s=STATUS_SUCCESS;
done:
    if(d->DisconnectPending&&!d->Video.owned)cache_disconnected(d);
    d->Retiring=FALSE;return s;
}
static VOID close_files(TG_GPU_DOCK *d)
{
    if(d->Battery){ObfDereferenceObject(d->Battery);d->Battery=NULL;}
    if(d->Provider){ObfDereferenceObject(d->Provider);d->Provider=NULL;}
    if(d->Owner){ObfDereferenceObject(d->Owner);d->Owner=NULL;}
}
static NTSTATUS files(TG_GPU_DOCK *d)
{
    NTSTATUS s=STATUS_SUCCESS;
    if(!d->Provider)s=TgGpuReferencePlatformBridge(&d->Adapter->Platform,&d->Provider,&d->Owner);
    if(s!=STATUS_SUCCESS)return s;
    if(!d->Battery) {
        UNICODE_STRING name;PDEVICE_OBJECT target;
        RtlInitUnicodeString(&name,L"\\Device\\SwitchBattery");
        s=IoGetDeviceObjectPointer(&name,FILE_READ_DATA,&d->Battery,&target);
    }
    return s;
}
static NTSTATUS open_port(TG_GPU_DOCK *d)
{
    NTSTATUS s=pmic(d,TG_GPU_PMIC_DP_QUERY,TG_GPU_DP_MAGIC,0,0);
    if(s!=STATUS_SUCCESS)return s;
    const ULONG required=TG_GPU_RAIL_STATE_ACK|TG_GPU_DP_SHARED_IO|TG_GPU_RAIL_STATE_ISOLATED;
    if((d->Reply.address&required)!=required||(d->Reply.address&TG_GPU_RAIL_STATE_CLAIMED)||
       (d->Reply.value>>16)!=d->Adapter->Resources.DockBoard)return STATUS_DEVICE_NOT_READY;
    d->Sequence=d->Reply.write>>16;d->ExpectedToken=(d->Sequence+1)&0xffff;
    if(!d->ExpectedToken)d->ExpectedToken=1;
    s=pmic(d,TG_GPU_PMIC_DP_CLAIM,d->ExpectedToken,1,TG_GPU_DP_ABI);if(s!=STATUS_SUCCESS)return s;
    /* Read the actual firmware HPD and DMA handoff, not a board-name guess. */
    s=pmic(d,TG_GPU_PMIC_DP_SHARED_READ,0x7000319c,d->Token,0);
    if(s!=STATUS_SUCCESS)return s;
    if((d->Reply.value&0x45f)!=0x50)return STATUS_DEVICE_CONFIGURATION_ERROR;
    s=pmic(d,TG_GPU_PMIC_DP_SHARED_READ,0x6000d700,d->Token,0);
    if(s!=STATUS_SUCCESS)return s;
    if(d->Reply.value&2)return STATUS_DEVICE_CONFIGURATION_ERROR;
    uint32_t smmu,asid;
    if(!physical_read(d,0x70019010,&smmu)||!physical_read(d,0x70019244,&asid))return STATUS_IO_DEVICE_ERROR;
    if((smmu&1)&&(asid&0x80000000))return STATUS_DEVICE_CONFIGURATION_ERROR;
    s=pmic(d,TG_GPU_PMIC_DP_ENABLE,0x3c,1,d->Token<<16);if(s!=STATUS_SUCCESS)return s;
    const struct tg_dock_clock_io clock={d,clock_read,clock_write,now_us,delay_us,cancelled};
    s=lock(&d->Adapter->Queue.DispatchGate);if(s!=STATUS_SUCCESS)return s;
    enum tg_dock_clock_result cr=tg_dock_clock_start(&d->Clock,&clock,d->Adapter->Resources.DockBoard);
    unlock(&d->Adapter->Queue.DispatchGate);if(cr!=TG_DOCK_CLOCK_OK)return STATUS_IO_DEVICE_ERROR;
    const struct tg_dpaux_io aux={d,aux_read,aux_write,now_us,delay_us,cancelled};
    return tg_dpaux_open(&d->Aux,&aux,d->Adapter->Resources.DockBoard!=TG_DP_ICOSA)==TG_AUX_OK?
        STATUS_SUCCESS:STATUS_IO_DEVICE_ERROR;
}
static NTSTATUS discover(TG_GPU_DOCK *d)
{
    UCHAR edid[TG_DOCK_EDID_BYTES],caps[16];unsigned bytes,mask;
    if(tg_dpaux_read(&d->Aux,0,caps,sizeof(caps))!=TG_AUX_OK)return STATUS_IO_DEVICE_ERROR;
    if(caps[14]&0x80)if(tg_dpaux_read(&d->Aux,0x2200,caps,sizeof(caps))!=TG_AUX_OK)return STATUS_IO_DEVICE_ERROR;
    unsigned lanes=caps[2]&31,rate=caps[1]>20?20:caps[1];
    if(caps[0]<0x10||(lanes!=1&&lanes!=2&&lanes!=4)||
       (caps[1]!=6&&caps[1]!=10&&caps[1]!=20&&caps[1]!=30)||(caps[14]&0x40))return STATUS_DEVICE_PROTOCOL_ERROR;
    if(lanes>d->Lanes)lanes=d->Lanes;
    if(caps[0]>=0x11&&!d->PowerSaved) {
        if(tg_dpaux_read(&d->Aux,0x600,&d->SinkPower,1)!=TG_AUX_OK||!(d->SinkPower&3))return STATUS_IO_DEVICE_ERROR;
        d->PowerSaved=TRUE; /* even an interrupted D0 write requires retirement */
        UCHAR power=(UCHAR)((d->SinkPower&~3u)|1);
        if(tg_dpaux_write(&d->Aux,0x600,&power,1)!=TG_AUX_OK)return STATUS_IO_DEVICE_ERROR;
        delay_us(d,1000);
    }
    if(tg_dpaux_edid_block(&d->Aux,0,edid)!=TG_AUX_OK)return STATUS_IO_DEVICE_ERROR;
    bytes=((unsigned)edid[126]+1)*128;
    if(bytes>sizeof(edid))return STATUS_NOT_SUPPORTED;
    for(unsigned i=1;i<bytes/128;++i)
        if(tg_dpaux_edid_block(&d->Aux,i,edid+i*128)!=TG_AUX_OK)return STATUS_IO_DEVICE_ERROR;
    mask=tg_dp_edid_modes(edid,bytes);
    for(unsigned id=1;id<=2;++id) {
        struct tg_dp_tu tu;
        if(!tg_dp_tu_config(tg_dp_mode(id),rate,lanes,(caps[2]&0x80)!=0,&tu))mask&=~id;
    }
    if(!mask)return STATUS_NOT_SUPPORTED;
    KIRQL irql;KeAcquireSpinLock(&d->CacheLock,&irql);
    RtlCopyMemory(d->Edid,edid,bytes);d->EdidBytes=bytes;d->ModeMask=mask;d->Connected=TRUE;
    d->DisconnectPending=FALSE;
    KeReleaseSpinLock(&d->CacheLock,irql);return STATUS_SUCCESS;
}
static VOID notify(TG_GPU_DOCK *d)
{
    if(!InterlockedCompareExchange(&d->NotifyReady,0,0)||cancelled(d))return;
    BOOLEAN connected=TgGpuDockConnected(d->Adapter);
    if(connected==d->Notified)return;
    DXGK_CHILD_STATUS child={.Type=StatusConnection,.ChildUid=d->Target,.HotPlug={.Connected=connected}};
    const DXGKRNL_INTERFACE *dxgk=&d->Adapter->Engine.Dxgk;
    /* WDK permits PASSIVE through DISPATCH. Do this without Gate/CacheLock;
     * the joined worker supplies callback lifetime without another DPC owner. */
    NTSTATUS s=dxgk->DxgkCbIndicateChildStatus(dxgk->DeviceHandle,&child);
    if(s==STATUS_SUCCESS)d->Notified=connected;
}
static VOID poll_port(TG_GPU_DOCK *d)
{
    if(d->Request) {
        d->LastStatus=complete_request(d,0);
        if(d->Request)return;
        /* A timed-out operation never resumes ordinary setup. */
        cache_disconnected(d);d->FailedEpoch=TRUE;d->BlockedEpoch=d->Epoch;
    }
    if(d->FailedEpoch&&owned(d)) {
        d->LastStatus=retire(d);if(owned(d))return;
    }
    d->LastStatus=files(d);if(d->LastStatus!=STATUS_SUCCESS)return;
    TG_DOCK_STATUS in={.Version=1};
    d->LastStatus=request(d,d->Battery,TG_DOCK_STATUS_IOCTL,&in,sizeof(in));
    if(d->Request)return;
    const TG_DOCK_STATUS *b=&d->BatteryReply;
    BOOLEAN valid=d->LastStatus==STATUS_SUCCESS&&b->Version==1&&b->Board==d->Adapter->Resources.DockBoard&&
        !b->Reserved&&(b->Flags&3)==3&&b->SampleAgeMs<=2000&&
        (b->Lanes==1||b->Lanes==2||(b->Lanes==4&&b->Board==TG_DP_AULA));
    if(!valid||b->Epoch!=d->Epoch||b->Lanes!=d->Lanes) {
        cache_disconnected(d);d->LastStatus=retire(d);if(owned(d))return;
        if(!valid) {
            d->FailedEpoch=FALSE;
            if(d->Battery){ObfDereferenceObject(d->Battery);d->Battery=NULL;}
            return;
        }
        d->Epoch=b->Epoch;d->Lanes=b->Lanes;d->FailedEpoch=FALSE;
    }
    if(d->FailedEpoch&&d->BlockedEpoch==d->Epoch)return;
    if(!d->Aux.ready) {
        d->LastStatus=open_port(d);if(d->LastStatus!=STATUS_SUCCESS)goto failed;
    }
    bool hpd=false;
    if(tg_dpaux_hpd(&d->Aux,&hpd)!=TG_AUX_OK){d->LastStatus=STATUS_IO_DEVICE_ERROR;goto failed;}
    if(!hpd) {
        if(TgGpuDockConnected(d->Adapter)) {
            cache_disconnected(d);d->LastStatus=retire(d);
        }
        return;
    }
    if(!TgGpuDockConnected(d->Adapter)) {
        d->LastStatus=discover(d);if(d->LastStatus!=STATUS_SUCCESS)goto failed;
    }
    if(d->Link.trained&&tg_dp_link_step(&d->Link)!=TG_DP_OK) {
        d->LastStatus=STATUS_IO_DEVICE_ERROR;goto failed;
    }
    return;
failed:
    cache_disconnected(d);d->FailedEpoch=TRUE;d->BlockedEpoch=d->Epoch;
    (VOID)retire(d);
}
static VOID NTAPI dock_thread(PVOID context)
{
    TG_GPU_DOCK *d=context;
    /* A completed suspend/reset retired the old link. If Windows had seen it
     * connected, report the retired state before rediscovery/reconfiguration. */
    notify(d);
    for(;;) {
        NTSTATUS s=lock(&d->Gate);BOOLEAN done=FALSE;
        if(s==STATUS_SUCCESS) {
            if(InterlockedCompareExchange(&d->Stopping,0,0)) {
                cache_disconnected(d);d->LastStatus=retire(d);
                done=!owned(d);
                if(done)close_files(d);
            } else poll_port(d);
            unlock(&d->Gate);
        }
        if(done)break;
        notify(d);
        LARGE_INTEGER interval={.QuadPart=-2500000};
        (VOID)KeWaitForSingleObject(&d->Wake,Executive,KernelMode,FALSE,&interval);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}
NTSTATUS TgGpuDockStart(TG_GPU_ADAPTER *a)
{
    TG_GPU_DOCK *d=&a->Dock;
    if(!d->Initialized||!a->Resources.DockAvailable||!a->Panel.Dc.owned||
       !a->Engine.Dxgk.DxgkCbIndicateChildStatus)return STATUS_NOT_SUPPORTED;
    NTSTATUS s=lock(&d->LifeGate);if(s!=STATUS_SUCCESS)return s;
    if(d->Thread) {s=STATUS_DEVICE_BUSY;goto done;}
    if(owned(d)){s=STATUS_INVALID_DEVICE_STATE;goto done;}
    d->Target=a->Panel.Boot.TargetId==0?1:0;d->FailedEpoch=FALSE;
    d->Reported=TRUE;InterlockedExchange(&d->Stopping,FALSE);
    OBJECT_ATTRIBUTES oa;InitializeObjectAttributes(&oa,NULL,OBJ_KERNEL_HANDLE,NULL,NULL);
    s=PsCreateSystemThread(&d->Thread,THREAD_ALL_ACCESS,&oa,NULL,NULL,dock_thread,d);
    if(s!=STATUS_SUCCESS){d->Thread=NULL;InterlockedExchange(&d->Stopping,TRUE);}
done:unlock(&d->LifeGate);return s;
}
NTSTATUS TgGpuDockStop(TG_GPU_ADAPTER *a)
{
    TG_GPU_DOCK *d=&a->Dock;if(!d->Initialized)return STATUS_SUCCESS;
    InterlockedExchange(&d->Stopping,TRUE);
    KeSetEvent(&d->Wake,IO_NO_INCREMENT,FALSE);
    NTSTATUS s=lock(&d->LifeGate);if(s!=STATUS_SUCCESS)return s;
    if(d->Thread) {
        LARGE_INTEGER timeout={.QuadPart=-10000000};
        s=ZwWaitForSingleObject(d->Thread,FALSE,&timeout);
        if(s==STATUS_SUCCESS){s=ZwClose(d->Thread);if(s==STATUS_SUCCESS)d->Thread=NULL;}
        else if(s==STATUS_TIMEOUT)s=STATUS_IO_TIMEOUT;
    } else s=owned(d)?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
    if(s==STATUS_SUCCESS)InterlockedExchange(&d->Selected,FALSE);
    unlock(&d->LifeGate);return s;
}
BOOLEAN TgGpuDockTarget(const TG_GPU_ADAPTER *a,ULONG uid)
{return a->Dock.Reported&&uid==a->Dock.Target;}
ULONG TgGpuDockModes(TG_GPU_ADAPTER *a)
{
    TG_GPU_DOCK *d=&a->Dock;if(!d->Initialized)return 0;
    KIRQL irql;KeAcquireSpinLock(&d->CacheLock,&irql);ULONG mask=d->Connected?d->ModeMask:0;
    KeReleaseSpinLock(&d->CacheLock,irql);return mask;
}
BOOLEAN TgGpuDockConnected(TG_GPU_ADAPTER *a)
{return TgGpuDockModes(a)!=0;}
NTSTATUS TgGpuDockDescriptor(TG_GPU_ADAPTER *a,PDXGK_DEVICE_DESCRIPTOR descriptor)
{
    TG_GPU_DOCK *d=&a->Dock;KIRQL irql;
    if(!descriptor||!descriptor->DescriptorBuffer)return STATUS_INVALID_PARAMETER;
    KeAcquireSpinLock(&d->CacheLock,&irql);
    NTSTATUS s=STATUS_MONITOR_NO_DESCRIPTOR;
    if(d->Connected) {
        if(descriptor->DescriptorOffset>=d->EdidBytes)s=STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
        else if(descriptor->DescriptorLength>d->EdidBytes-descriptor->DescriptorOffset)s=STATUS_BUFFER_TOO_SMALL;
        else {RtlCopyMemory(descriptor->DescriptorBuffer,d->Edid+descriptor->DescriptorOffset,descriptor->DescriptorLength);s=STATUS_SUCCESS;}
    }
    KeReleaseSpinLock(&d->CacheLock,irql);return s;
}

static BOOLEAN publish(PVOID context)
{
    DOCK_INTERRUPT_ACTION *x=context;TG_GPU_DOCK *d=x->Dock;
    d->Pending=(TG_DOCK_FLIP){0};d->Displayed=(TG_DOCK_FLIP){0};
    /* Retain ISR access even if a partial enable cannot yet be undone. */
    InterlockedExchange(&d->Published,TRUE);
    x->Status=STATUS_IO_DEVICE_ERROR;
    if(!tg_dp_video_vblank(&d->Video,!d->Stopping&&!d->Adapter->Panel.DockRate.Masked&&
        (d->Adapter->Panel.NotifyVBlank||d->Adapter->Panel.NotifyMpoVBlank)))return TRUE;
    tg_t214_dc_set_vblank(&d->Adapter->Panel.Dc,false);
    d->Adapter->Panel.PanelRate.LastVblankQpc=0;
    d->Adapter->Panel.DockRate.LastVblankQpc=0;
    InterlockedExchange(&d->Selected,TRUE);x->Status=STATUS_SUCCESS;return TRUE;
}
static BOOLEAN select_panel(PVOID context)
{
    TG_GPU_DOCK *d=context;InterlockedExchange(&d->Selected,FALSE);
    TG_GPU_PANEL *panel=&d->Adapter->Panel;
    tg_t214_dc_set_vblank(&panel->Dc,!panel->Stopping&&!panel->PanelRate.Masked&&
        (panel->NotifyVBlank||panel->NotifyMpoVBlank));
    return TRUE;
}
NTSTATUS TgGpuDockSetTarget(TG_GPU_ADAPTER *a,ULONG target,ULONG mode,BOOLEAN active)
{
    TG_GPU_DOCK *d=&a->Dock;
    BOOLEAN external=TgGpuDockTarget(a,target);
    if(!external&&target!=a->Panel.Boot.TargetId)return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    if(!d->Reported)return external?STATUS_DEVICE_NOT_READY:TgGpuPanelSetTargetActive(a,active);
    NTSTATUS s=lock(&d->Gate);if(s!=STATUS_SUCCESS)return s;
    if(!active&&external!=(d->Selected!=FALSE)) {
        s=external?STATUS_SUCCESS:TgGpuPanelSetTargetActive(a,FALSE);goto done;
    }
    if(!external||!active) {
        d->Retiring=TRUE;s=stop_video(d);d->Retiring=FALSE;
        if(s==STATUS_SUCCESS) {
            if(external)InterlockedExchange(&d->Selected,TRUE);
            else s=TgGpuPanelSynchronize(a,select_panel,d);
            if(s==STATUS_SUCCESS)s=TgGpuPanelSetTargetActive(a,!external&&active);
        }
        goto done;
    }
    if(cancelled(d)||d->DisconnectPending||d->FailedEpoch||!TgGpuDockConnected(a)||
       !(TgGpuDockModes(a)&mode)||!tg_dp_mode(mode)) {
        s=STATUS_DEVICE_NOT_READY;goto done;
    }
    if(d->Published&&d->ActiveMode==mode){s=STATUS_SUCCESS;goto done;}
    d->Retiring=TRUE;s=stop_video(d);d->Retiring=FALSE;if(s!=STATUS_SUCCESS)goto done;
    s=TgGpuPanelPark(a);if(s!=STATUS_SUCCESS)goto done;
    const struct tg_sor_io sor={d,sor_read,sor_write,pad,spread,macro,now_us,delay_us,cancelled};
    if(!d->Sor.ready&&tg_sor_open(&d->Sor,&sor,a->Resources.DockBoard)!=TG_SOR_OK) {
        s=STATUS_IO_DEVICE_ERROR;goto failed;
    }
    const struct tg_dp_link_io link={d,link_config,link_pattern,link_drive,now_us,delay_us,cancelled};
    enum tg_dp_link_result r=tg_dp_link_begin(&d->Link,&d->Aux,&link,a->Resources.DockBoard,d->Lanes,tg_dp_mode(mode)->pixel_khz);
    while(r==TG_DP_WAIT) {
        uint64_t now=now_us(d);
        if(d->Link.due>now)delay_us(d,(ULONG)(d->Link.due-now));
        r=tg_dp_link_step(&d->Link);
    }
    if(r!=TG_DP_OK){s=STATUS_IO_DEVICE_ERROR;goto failed;}
    const struct tg_dp_video_io video={d,video_read,video_write,now_us,delay_us,cancelled};
    if(tg_dp_video_start(&d->Video,&video,mode,d->Link.rate,d->Link.lanes,d->Link.enhanced)!=TG_DP_VIDEO_OK) {
        s=STATUS_IO_DEVICE_ERROR;goto failed;
    }
    d->ActiveMode=mode;DOCK_INTERRUPT_ACTION publication={d,STATUS_UNSUCCESSFUL};
    s=TgGpuPanelSynchronize(a,publish,&publication);
    if(s==STATUS_SUCCESS)s=publication.Status;
    if(s!=STATUS_SUCCESS)goto failed;
    d->DesiredMode=mode;
    goto done;
failed:
    cache_disconnected(d);d->FailedEpoch=TRUE;d->BlockedEpoch=d->Epoch;
    (VOID)retire(d);KeSetEvent(&d->Wake,IO_NO_INCREMENT,FALSE);
done:d->LastStatus=s;unlock(&d->Gate);return s;
}

static BOOLEAN latched(TG_GPU_DOCK *d)
{
    uint64_t address;unsigned pitch;bool visible;
    if(!tg_dp_video_latched(&d->Video,&address,&pitch,&visible))return FALSE;
    if(d->Pending.Address==address&&d->Pending.Pitch==pitch&&d->Pending.Visible==(BOOLEAN)visible) {
        d->Displayed=d->Pending;
        if(d->Pending.Submission>d->CompletedSubmission)d->CompletedSubmission=d->Pending.Submission;
        d->Pending=(TG_DOCK_FLIP){0};
    } else if(d->Displayed.Address!=address||d->Displayed.Pitch!=pitch||d->Displayed.Visible!=(BOOLEAN)visible)
        d->Displayed=(TG_DOCK_FLIP){.Address=address,.Pitch=pitch,.Visible=visible};
    return TRUE;
}
typedef struct {
    TG_GPU_DOCK *Dock;
    TG_DOCK_FLIP Flip,Previous;
    NTSTATUS Status;
    BOOLEAN Confirm,Restoring,Completed;
} DOCK_FLIP_ACTION;
static BOOLEAN flip_action(PVOID context)
{
    DOCK_FLIP_ACTION *x=context;TG_GPU_DOCK *d=x->Dock;
    if(!d->Published||!d->Selected||d->Stopping){x->Status=STATUS_DEVICE_NOT_READY;return TRUE;}
    BOOLEAN active=latched(d);
    if(x->Confirm) {
        x->Status=d->CompletedSubmission>=x->Flip.Submission?STATUS_SUCCESS:STATUS_PENDING;
        return TRUE;
    }
    if(d->Pending.Address){x->Status=STATUS_DEVICE_BUSY;return TRUE;}
    if(x->Flip.SharedPrimaryTransition && (!active || !d->Displayed.Submission ||
       !x->Flip.Address || x->Flip.Format==D3DDDIFMT_UNKNOWN || x->Flip.Format!=d->Displayed.Format ||
       x->Flip.Pitch!=d->Displayed.Pitch)) {x->Status=STATUS_INVALID_PARAMETER;return TRUE;}
    if(!x->Flip.Address) {
        if(x->Flip.Visible){x->Status=STATUS_INVALID_PARAMETER;return TRUE;}
        if(!active||!d->Displayed.Address){x->Status=STATUS_SUCCESS;return TRUE;}
        x->Flip.Address=d->Displayed.Address;x->Flip.Pitch=d->Displayed.Pitch;
        x->Flip.Format=d->Displayed.Format;
    }
    x->Flip.Visible=x->Flip.Visible&&d->Adapter->Panel.SourceVisible;
    enum tg_dp_video_result r=tg_dp_video_queue(&d->Video,x->Flip.Address,x->Flip.Pitch,x->Flip.Visible!=FALSE);
    x->Status=r==TG_DP_VIDEO_OK?STATUS_SUCCESS:r==TG_DP_VIDEO_BUSY?STATUS_DEVICE_BUSY:STATUS_IO_DEVICE_ERROR;
    if(r==TG_DP_VIDEO_OK) {
        x->Previous=active?d->Displayed:(TG_DOCK_FLIP){0};
        x->Flip.Submission=++d->NextSubmission;
        d->Pending=x->Flip;
    }
    return TRUE;
}
static BOOLEAN restore_flip_action(PVOID context)
{
    DOCK_FLIP_ACTION *x=context;TG_GPU_DOCK *d=x->Dock;
    if(!d->Published||!d->Selected||d->Stopping){x->Status=STATUS_DEVICE_NOT_READY;return TRUE;}
    const BOOLEAN active=latched(d);x->Status=STATUS_PENDING;
    if(x->Restoring) {
        if(active&&!d->Pending.Address&&d->Displayed.Address==x->Previous.Address&&
           d->Displayed.Pitch==x->Previous.Pitch&&d->Displayed.Visible==x->Previous.Visible)
            x->Status=STATUS_SUCCESS;
        return TRUE;
    }
    if(d->CompletedSubmission>=x->Flip.Submission){x->Completed=TRUE;x->Status=STATUS_SUCCESS;return TRUE;}
    if(d->Pending.Submission!=x->Flip.Submission){x->Status=STATUS_DEVICE_NOT_READY;return TRUE;}
    if(!x->Previous.Address) {
        /* The first primary has no old allocation. Confirm Window A fetch
         * disabled before returning failure. UNKNOWN format deliberately
         * prevents a later visibility request from reviving this address. */
        x->Previous=(TG_DOCK_FLIP){.Address=x->Flip.Address,.Pitch=x->Flip.Pitch};
    }
    x->Previous.Visible=x->Previous.Visible&&d->Adapter->Panel.SourceVisible;
    if(tg_dp_video_restore(&d->Video,x->Previous.Address,x->Previous.Pitch,x->Previous.Visible!=FALSE)!=TG_DP_VIDEO_OK){
        x->Status=STATUS_IO_DEVICE_ERROR;return TRUE;
    }
    d->Pending=x->Previous;x->Restoring=TRUE;return TRUE;
}
NTSTATUS TgGpuDockFlip(TG_GPU_ADAPTER *a,const TG_DOCK_FLIP *flip,BOOLEAN wait)
{
    if(wait&&KeGetCurrentIrql()!=PASSIVE_LEVEL)return STATUS_INVALID_PARAMETER;
    DOCK_FLIP_ACTION x={.Dock=&a->Dock,.Flip=*flip,.Status=STATUS_UNSUCCESSFUL};
    if(KeGetCurrentIrql()>DISPATCH_LEVEL){(VOID)flip_action(&x);return x.Status;}
    const ULONGLONG deadline=KeQueryInterruptTime()+500000;
    for(;;) {
        NTSTATUS s=TgGpuPanelSynchronize(a,flip_action,&x);if(s!=STATUS_SUCCESS)return s;
        if(!wait)return x.Status;
        if(x.Confirm&&x.Status==STATUS_SUCCESS)return STATUS_SUCCESS;
        if(!x.Confirm&&x.Status==STATUS_SUCCESS) {
            if(!x.Flip.Address)return STATUS_SUCCESS;
            x.Confirm=TRUE;
        } else if(x.Status!=STATUS_DEVICE_BUSY&&x.Status!=STATUS_PENDING)return x.Status;
        if(KeQueryInterruptTime()>=deadline)break;
        delay_us(&a->Dock,1000);
    }
    if(x.Confirm) {
        const ULONGLONG recovery=KeQueryInterruptTime()+500000;
        do {
            NTSTATUS s=TgGpuPanelSynchronize(a,restore_flip_action,&x);if(s!=STATUS_SUCCESS)return s;
            if(x.Status==STATUS_SUCCESS)return x.Completed?STATUS_SUCCESS:STATUS_IO_TIMEOUT;
            if(x.Status!=STATUS_PENDING)return x.Status;
            delay_us(&a->Dock,1000);
        }while(KeQueryInterruptTime()<recovery);
    }
    return STATUS_IO_TIMEOUT;
}
typedef struct {TG_GPU_DOCK *Dock;BOOLEAN Visible;TG_DOCK_FLIP Flip;BOOLEAN Have;} DOCK_VISIBILITY;
static BOOLEAN visibility(PVOID p)
{
    DOCK_VISIBILITY *x=p;TG_GPU_DOCK *d=x->Dock;
    d->Adapter->Panel.SourceVisible=x->Visible;
    x->Have=d->Published&&latched(d)&&!d->Pending.Address&&d->Displayed.Address&&
        d->Displayed.Format!=D3DDDIFMT_UNKNOWN;
    if(x->Have){x->Flip=d->Displayed;x->Flip.Visible=x->Visible;}
    return TRUE;
}
NTSTATUS TgGpuDockSetVisibility(TG_GPU_ADAPTER *a,BOOLEAN visible)
{
    TG_GPU_DOCK *d=&a->Dock;if(!d->Reported)return TgGpuPanelSetVisibility(a,visible);
    NTSTATUS s=lock(&d->Gate);if(s!=STATUS_SUCCESS)return s;
    if(!d->Selected){s=TgGpuPanelSetVisibility(a,visible);unlock(&d->Gate);return s;}
    DOCK_VISIBILITY x={.Dock=d,.Visible=visible};
    const ULONGLONG deadline=KeQueryInterruptTime()+500000;
    do {
        s=TgGpuPanelSynchronize(a,visibility,&x);if(s!=STATUS_SUCCESS||x.Have||!d->Published)break;
        if(!d->Pending.Address)break;
        delay_us(d,1000);
    }while(KeQueryInterruptTime()<deadline);
    if(s==STATUS_SUCCESS&&x.Have)s=TgGpuDockFlip(a,&x.Flip,TRUE);
    else if(s==STATUS_SUCCESS&&d->Pending.Address)s=STATUS_IO_TIMEOUT;
    unlock(&d->Gate);return s;
}
NTSTATUS TgGpuDockControlVblank(TG_GPU_ADAPTER *a)
{
    TG_GPU_DOCK *d=&a->Dock;
    if (!d->Selected) return STATUS_SUCCESS;
    if(d->Published&&!tg_dp_video_vblank(&d->Video,!d->Stopping&&!a->Panel.DockRate.Masked&&
        (a->Panel.NotifyVBlank||a->Panel.NotifyMpoVBlank)))return STATUS_IO_DEVICE_ERROR;
    return STATUS_SUCCESS;
}
BOOLEAN TgGpuDockInterrupt(TG_GPU_ADAPTER *a)
{
    TG_GPU_DOCK *d=&a->Dock;
    if(!d->Published||!tg_dp_video_ack_vblank(&d->Video))return FALSE;
    TG_GPU_VBLANK_RATE *rate = &a->Panel.DockRate;
    if (rate->Masked || TgGpuVblankStorm(rate)) {
        if (!rate->Masked)
            (VOID)InterlockedIncrement(&a->Engine.FaultIsr.DockStormCount);
        TgGpuMaskVblank(&a->Panel,rate);
        /* A partial disable retains Video.irq and Published for the next
         * delivery/stop retry. Never synthesize a flip on this path. */
        (VOID)tg_dp_video_vblank(&d->Video, false);
        return TRUE;
    }
    (VOID)latched(d);
    if(!d->Selected||d->Stopping)return TRUE;
    rate->LastVblankQpc=KeQueryPerformanceCounter(NULL).QuadPart;
    const DXGKRNL_INTERFACE *dxgk=&a->Engine.Dxgk;
    const BOOLEAN mpo=a->Panel.NotifyMpoVBlank ||
        (a->Panel.NotifyVBlank&&(d->Pending.PresentId||d->Displayed.PresentId)&&
         TgGpuScanoutSupportsDirectFlip(&a->Tables));
    if(mpo) {
        DXGK_MULTIPLANE_OVERLAY_VSYNC_INFO2 plane={.PresentId=d->Displayed.PresentId};
        DXGKARGCB_NOTIFY_INTERRUPT_DATA data={.InterruptType=DXGK_INTERRUPT_CRTC_VSYNC_WITH_MULTIPLANE_OVERLAY2,
            .CrtcVsyncWithMultiPlaneOverlay2={.VidPnTargetId=d->Target,.PhysicalAdapterMask=1,
                .MultiPlaneOverlayVsyncInfoCount=plane.PresentId?1:0,.pMultiPlaneOverlayVsyncInfo=plane.PresentId?&plane:NULL},
            .Flags={.ValidPhysicalAdapterMask=1}};
        dxgk->DxgkCbNotifyInterrupt(dxgk->DeviceHandle,&data);
    }
    else if(a->Panel.NotifyVBlank) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA data={.InterruptType=DXGK_INTERRUPT_CRTC_VSYNC,
            .CrtcVsync={.VidPnTargetId=d->Target,.PhysicalAddress={.QuadPart=(LONGLONG)d->Displayed.Address}}};
        dxgk->DxgkCbNotifyInterrupt(dxgk->DeviceHandle,&data);
    }
    if(a->Panel.NotifyVBlank||a->Panel.NotifyMpoVBlank)(VOID)dxgk->DxgkCbQueueDpc(dxgk->DeviceHandle);
    return TRUE;
}
