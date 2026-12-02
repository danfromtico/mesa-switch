/* SPDX-License-Identifier: MIT */
#include "adapter.h"
#include "dispatch_wait.h"

typedef struct {
    TG_GPU_ADAPTER *Adapter;
    ULONG Word,Mask,Value;
    BOOLEAN Write,Update,Invoked;
} BRIGHT_DC;
static BOOLEAN dc_access(PVOID context)
{
    BRIGHT_DC *c=context;
    if(!c->Adapter->Panel.Dc.owned || !c->Adapter->Resources.DisplayRegisters)return TRUE;
    const struct tg_t214_dc_io *io=&c->Adapter->Panel.Dc.io;
    if(!io->read32||!io->write32)return TRUE;
    if(c->Write){
        ULONG value=c->Value;
        if(c->Update){ULONG old=io->read32(io->context,c->Word);if(old==MAXULONG)return TRUE;value=(old&~c->Mask)|(value&c->Mask);}
        io->write32(io->context,c->Word,value);
    }else c->Value=io->read32(io->context,c->Word);
    c->Invoked=TRUE;
    return TRUE;
}
static uint32_t dc_read(void *context,uint32_t word)
{
    BRIGHT_DC c={.Adapter=context,.Word=word,.Value=MAXULONG};
    return NT_SUCCESS(TgGpuPanelSynchronize(context,dc_access,&c))&&c.Invoked?c.Value:MAXULONG;
}
static bool dc_write(void *context,uint32_t word,uint32_t value)
{
    BRIGHT_DC c={.Adapter=context,.Word=word,.Value=value,.Write=TRUE};
    return NT_SUCCESS(TgGpuPanelSynchronize(context,dc_access,&c))&&c.Invoked;
}
static bool dc_update(void *context,uint32_t word,uint32_t mask,uint32_t value)
{
    BRIGHT_DC c={.Adapter=context,.Word=word,.Mask=mask,.Value=value,.Write=TRUE,.Update=TRUE};
    return NT_SUCCESS(TgGpuPanelSynchronize(context,dc_access,&c))&&c.Invoked;
}
static uint32_t dsi_read(void *context,uint32_t word)
{
    TG_GPU_ADAPTER *a=context;
    return a->Resources.DsiRegisters?READ_REGISTER_ULONG((PULONG)a->Resources.DsiRegisters+word):MAXULONG;
}
static bool dsi_write(void *context,uint32_t word,uint32_t value)
{
    TG_GPU_ADAPTER *a=context;
    if(!a->Resources.DsiRegisters)return false;
    WRITE_REGISTER_ULONG((PULONG)a->Resources.DsiRegisters+word,value);
    return true;
}
static uint64_t time_us(void *context){UNREFERENCED_PARAMETER(context);return KeQueryInterruptTime()/10;}
static void delay_us(void *context,uint32_t us)
{
    UNREFERENCED_PARAMETER(context);
    if(us<1000)KeStallExecutionProcessor(us);
    else {LARGE_INTEGER interval={.QuadPart=-(LONGLONG)us*10};(VOID)KeDelayExecutionThread(KernelMode,FALSE,&interval);}
}
static NTSTATUS result_status(enum tg_aula_dsi_result result)
{
    switch(result){
    case TG_AULA_DSI_OK:return STATUS_SUCCESS;
    case TG_AULA_DSI_INVALID:return STATUS_NOT_SUPPORTED;
    case TG_AULA_DSI_BUSY:return STATUS_DEVICE_BUSY;
    case TG_AULA_DSI_TIMEOUT:return STATUS_IO_TIMEOUT;
    default:return STATUS_DEVICE_HARDWARE_ERROR;
    }
}
static NTSTATUS lock(TG_GPU_ADAPTER *a){return TgGpuWaitForGate(&a->Brightness.Gate,NULL);}
static void unlock(TG_GPU_ADAPTER *a){(VOID)KeReleaseMutex(&a->Brightness.Gate,FALSE);}

NTSTATUS TgGpuBrightnessStart(TG_GPU_ADAPTER *a)
{
    PAGED_CODE();
    if(!a)return STATUS_INVALID_PARAMETER;
    if(!a->Resources.AulaBrightness)return STATUS_SUCCESS;
    NTSTATUS status=lock(a);if(!NT_SUCCESS(status))return status;
    const struct tg_aula_dsi_io io={a,dsi_read,dsi_write,dc_read,dc_write,dc_update,time_us,delay_us};
    status=result_status(tg_aula_dsi_acquire(&a->Brightness.Dsi,&io));
    if(NT_SUCCESS(status)){
        a->Brightness.Stopping=FALSE;a->Brightness.Available=TRUE;
        if(!a->Brightness.RequestedValid){
            a->Brightness.Requested=(UCHAR)((a->Brightness.Dsi.boot_duty*100u+127u)/255u);
            a->Brightness.RequestedValid=TRUE;
        }else status=result_status(tg_aula_dsi_set(&a->Brightness.Dsi,
                    (a->Brightness.Requested*255u+50u)/100u));
    }
    unlock(a);return status;
}

NTSTATUS TgGpuBrightnessStop(TG_GPU_ADAPTER *a)
{
    PAGED_CODE();
    if(!a)return STATUS_INVALID_PARAMETER;
    if(!a->Brightness.Available && !a->Brightness.Dsi.valid && !a->Brightness.Dsi.dirty)return STATUS_SUCCESS;
    NTSTATUS status=lock(a);if(!NT_SUCCESS(status))return status;
    a->Brightness.Stopping=TRUE;
    status=result_status(tg_aula_dsi_release(&a->Brightness.Dsi));
    if(NT_SUCCESS(status))a->Brightness.Available=FALSE;
    unlock(a);return status;
}

NTSTATUS TgGpuBrightnessPower(TG_GPU_ADAPTER *a,BOOLEAN active)
{
    PAGED_CODE();
    if(!a)return STATUS_INVALID_PARAMETER;
    if(!a->Brightness.Available)return STATUS_SUCCESS;
    NTSTATUS status=lock(a);if(!NT_SUCCESS(status))return status;
    status=a->Brightness.Stopping?STATUS_DEVICE_NOT_READY:
        result_status(tg_aula_dsi_set(&a->Brightness.Dsi,
            active?(a->Brightness.Requested*255u+50u)/100u:0));
    unlock(a);return status;
}

static VOID reference(PVOID context){TG_GPU_ADAPTER*a=context;InterlockedIncrement(&a->Brightness.References);}
static VOID dereference(PVOID context){TG_GPU_ADAPTER*a=context;InterlockedDecrement(&a->Brightness.References);}
static NTSTATUS possible(PVOID context,ULONG size,PUCHAR count,PUCHAR levels)
{
    TG_GPU_ADAPTER *a=context;
    PAGED_CODE();
    if(!a||!count)return STATUS_INVALID_PARAMETER;
    if(size<101){*count=101;return STATUS_BUFFER_TOO_SMALL;}
    if(!levels)return STATUS_INVALID_PARAMETER;
    NTSTATUS status=lock(a);if(!NT_SUCCESS(status))return status;
    if(!a->Brightness.Available||a->Brightness.Stopping)status=STATUS_DEVICE_NOT_READY;
    else {for(UINT i=0;i<=100;++i)levels[i]=(UCHAR)i;*count=101;}
    unlock(a);return status;
}
static NTSTATUS get(PVOID context,PUCHAR value)
{
    TG_GPU_ADAPTER *a=context;
    PAGED_CODE();
    if(!a||!value)return STATUS_INVALID_PARAMETER;
    NTSTATUS status=lock(a);if(!NT_SUCCESS(status))return status;
    if(!a->Brightness.Available||a->Brightness.Stopping)status=STATUS_DEVICE_NOT_READY;
    else if(!a->Panel.TargetActive)*value=a->Brightness.Requested;
    else if(!a->Brightness.Dsi.applied_valid)status=STATUS_DEVICE_HARDWARE_ERROR;
    else *value=(UCHAR)((a->Brightness.Dsi.applied_duty*100u+127u)/255u);
    unlock(a);return status;
}
static NTSTATUS set(PVOID context,UCHAR value)
{
    TG_GPU_ADAPTER *a=context;
    PAGED_CODE();
    if(!a||value>100)return STATUS_INVALID_PARAMETER;
    NTSTATUS status=lock(a);if(!NT_SUCCESS(status))return status;
    if(!a->Brightness.Available||a->Brightness.Stopping)status=STATUS_DEVICE_NOT_READY;
    else if(a->Panel.TargetActive)status=result_status(tg_aula_dsi_set(&a->Brightness.Dsi,(value*255u+50u)/100u));
    if(NT_SUCCESS(status)){a->Brightness.Requested=value;a->Brightness.RequestedValid=TRUE;}
    unlock(a);return status;
}

NTSTATUS TgGpuBrightnessQuery(TG_GPU_ADAPTER *a,PQUERY_INTERFACE query)
{
    // Standard percent interface only. Nits/HDR/CABC would require measured
    // calibration and capabilities that the inherited link does not provide.
    static const GUID id={0xfde5bba4,0xb3f9,0x46fb,{0xbd,0xaa,0x07,0x28,0xce,0x31,0x00,0xb4}};
    PAGED_CODE();
    if(!a||!query||!query->InterfaceType)return STATUS_INVALID_PARAMETER;
    if(RtlCompareMemory(query->InterfaceType,&id,sizeof(id))!=sizeof(id) ||
       query->Version!=DXGK_BRIGHTNESS_INTERFACE_VERSION_1)return STATUS_NOT_SUPPORTED;
    if(query->Size<sizeof(DXGK_BRIGHTNESS_INTERFACE))return STATUS_BUFFER_TOO_SMALL;
    if(!query->Interface)return STATUS_INVALID_PARAMETER;
    if(!a->Resources.AulaBrightness || !a->Panel.ChildReported ||
       (query->DeviceUid!=a->Panel.Boot.TargetId && query->DeviceUid!=DISPLAY_ADAPTER_HW_ID))
        return STATUS_NOT_SUPPORTED;
    NTSTATUS status=lock(a);if(!NT_SUCCESS(status))return status;
    if(!a->Brightness.Available||a->Brightness.Stopping)status=STATUS_DEVICE_NOT_READY;
    else {
        DXGK_BRIGHTNESS_INTERFACE value={.Size=sizeof(value),.Version=DXGK_BRIGHTNESS_INTERFACE_VERSION_1,
            .Context=a,.InterfaceReference=reference,.InterfaceDereference=dereference,
            .GetPossibleBrightness=possible,.SetBrightness=set,.GetBrightness=get};
        reference(a);RtlCopyMemory(query->Interface,&value,sizeof(value));
    }
    unlock(a);return status;
}
