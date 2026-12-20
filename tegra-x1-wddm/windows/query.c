/* SPDX-License-Identifier: MIT */
#include "query.h"
#include "adapter.h"
#include "allocation.h"
#include "../platform/t214_resources.h"
#include "display_abi.h"
#include "memory_abi.h"
#include "diagnostic_events.h"
#include "work_queue.h"

/* QUERYSEGMENT4 validates through SegmentDescriptorStride before using these members. */
C_ASSERT(offsetof(DXGK_QUERYSEGMENTOUT4,NbSegment) < offsetof(DXGK_QUERYSEGMENTOUT4,SegmentDescriptorStride));
C_ASSERT(offsetof(DXGK_QUERYSEGMENTOUT4,pSegmentDescriptor) < offsetof(DXGK_QUERYSEGMENTOUT4,SegmentDescriptorStride));
C_ASSERT(offsetof(DXGK_QUERYSEGMENTOUT4,PagingBufferSegmentId) < offsetof(DXGK_QUERYSEGMENTOUT4,SegmentDescriptorStride));
C_ASSERT(offsetof(DXGK_QUERYSEGMENTOUT4,PagingBufferSize) < offsetof(DXGK_QUERYSEGMENTOUT4,SegmentDescriptorStride));
C_ASSERT(offsetof(DXGK_QUERYSEGMENTOUT4,PagingBufferPrivateDataSize) < offsetof(DXGK_QUERYSEGMENTOUT4,SegmentDescriptorStride));

/* The OS may supply exactly the WDDM 2.6 prefix. Check the full storage
 * of each field we populate, including the containing words of bitfields. */
#define TG_GPU_DRIVER_CAPS_BYTES RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS,MiscCaps)
#define TG_GPU_CAP_FITS(member) C_ASSERT(RTL_SIZEOF_THROUGH_FIELD(DXGK_DRIVERCAPS,member)<=TG_GPU_DRIVER_CAPS_BYTES)
TG_GPU_CAP_FITS(HighestAcceptableAddress);
TG_GPU_CAP_FITS(InterruptMessageNumber);
TG_GPU_CAP_FITS(WDDMVersion);
TG_GPU_CAP_FITS(MaxQueuedFlipOnVSync);
TG_GPU_CAP_FITS(FlipCaps);
TG_GPU_CAP_FITS(SupportNonVGA);
TG_GPU_CAP_FITS(SupportSmoothRotation);
TG_GPU_CAP_FITS(SupportDirectFlip);
TG_GPU_CAP_FITS(SupportMultiPlaneOverlay);
TG_GPU_CAP_FITS(MaxOverlayPlanes);
TG_GPU_CAP_FITS(MaxQueuedMultiPlaneOverlayFlipVSync);
TG_GPU_CAP_FITS(PresentationCaps);
TG_GPU_CAP_FITS(GpuEngineTopology);
TG_GPU_CAP_FITS(SchedulingCaps);
TG_GPU_CAP_FITS(MemoryManagementCaps);
TG_GPU_CAP_FITS(PreemptionCaps);
TG_GPU_CAP_FITS(SupportPerEngineTDR);
#undef TG_GPU_CAP_FITS

static const DXGK_WDDMVERSION wddm_version=DXGKDDI_WDDMv2_6;

/* TIME_1[28:0] and TIME_0[31:0], including the five fixed low bits. */
#define TG_PTIMER_PRECISION_BITS 61u
#define TG_PTIMER_HIGH_MASK (MAXULONG >> (64u-TG_PTIMER_PRECISION_BITS))

static ULONG vsync_power_save;
static ULONG flip_independent=1;
static ULONG max_queued_flip_on_vsync=1;
static ULONG hw_queue_packet_cap=1;

void TgGpuReadSchedulingPolicy(void)
{
    ULONG off=0, on=1;
    RTL_QUERY_REGISTRY_TABLE settings[]={
        {.Flags=RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK,
         .Name=L"VSyncPowerSaveAware",.EntryContext=&vsync_power_save,
         .DefaultType=(REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,
         .DefaultData=&off,.DefaultLength=sizeof(off)},
        {.Flags=RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK,
         .Name=L"FlipIndependent",.EntryContext=&flip_independent,
         .DefaultType=(REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,
         .DefaultData=&on,.DefaultLength=sizeof(on)},
        {.Flags=RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK,
         .Name=L"MaxQueuedFlipOnVSync",.EntryContext=&max_queued_flip_on_vsync,
         .DefaultType=(REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,
         .DefaultData=&on,.DefaultLength=sizeof(on)},
        {.Flags=RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK,
         .Name=L"HwQueuePacketCap",.EntryContext=&hw_queue_packet_cap,
         .DefaultType=(REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD,
         .DefaultData=&on,.DefaultLength=sizeof(on)}, {0}};
    (VOID)RtlQueryRegistryValues(RTL_REGISTRY_SERVICES,L"tegragpurender\\Parameters",
                                  settings,NULL,NULL);
}

/* RtlQueryRegistryValues expands REG_MULTI_SZ into individual REG_SZ
 * callbacks. Empty slots do not name a user-mode driver. */
static NTSTATUS NTAPI wow_slot(PWSTR name, ULONG type, PVOID data, ULONG bytes,
                               PVOID context, PVOID entry)
{
    UNREFERENCED_PARAMETER(name);
    UNREFERENCED_PARAMETER(entry);
    /* Only a well-formed empty slot establishes absence. Keep WOW eligible
     * if a registration has an unexpected type or string length. */
    if (type!=REG_SZ || !data || bytes<sizeof(WCHAR) || bytes%sizeof(WCHAR) ||
        *(const WCHAR *)data) *(BOOLEAN *)context=TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS query_64bit_caps(TG_GPU_ADAPTER *adapter, const DXGKARG_QUERYADAPTERINFO *a)
{
    HANDLE key;
    BOOLEAN has_wow=FALSE;
    RTL_QUERY_REGISTRY_TABLE slots[]={{.Name=L"UserModeDriverNameWow",.QueryRoutine=wow_slot},{0}};
    /* AddDevice sets the PDO before publishing the adapter to dxgkrnl. */
    if (!adapter->PhysicalDevice) return STATUS_DEVICE_NOT_READY;
    NTSTATUS status=IoOpenDeviceRegistryKey(adapter->PhysicalDevice,PLUGPLAY_REGKEY_DRIVER,KEY_QUERY_VALUE,&key);
    if (!NT_SUCCESS(status)) return status;
    status=RtlQueryRegistryValues(RTL_REGISTRY_HANDLE,(PCWSTR)key,slots,&has_wow,NULL);
    ZwClose(key);
    if (!NT_SUCCESS(status)) return status;
    DXGK_64_BIT_ONLY_CAPS caps={.SupportsOnly64Bit=!has_wow};
    RtlZeroMemory(a->pOutputData,a->OutputDataSize);
    RtlCopyMemory(a->pOutputData,&caps,sizeof(caps));
    return STATUS_SUCCESS;
}

static NTSTATUS buffers(const DXGKARG_QUERYADAPTERINFO *a, UINT input, UINT output)
{
    if (a->InputDataSize < input || a->OutputDataSize < output)
        return STATUS_BUFFER_TOO_SMALL;
    if ((input && !a->pInputData) || (output && !a->pOutputData))
        return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}

/* The registered DDI controls the reply size. The caller owns exactly
 * OutputDataSize bytes, even when its layout is newer than our WDK. */
static void write_caps(const DXGKARG_QUERYADAPTERINFO *a, const void *caps, UINT bytes)
{
    RtlZeroMemory(a->pOutputData,a->OutputDataSize);
    RtlCopyMemory(a->pOutputData,caps,bytes);
}

static NTSTATUS query_adapter_info(HANDLE adapter, const DXGKARG_QUERYADAPTERINFO *a, BOOLEAN display)
{
    TG_GPU_CONTEXT_ENGINE *e=adapter;
    DXGK_SEGMENTDESCRIPTOR3 table;
    NTSTATUS status;
    if (!e || !a) return STATUS_INVALID_PARAMETER;
    if (a->Flags.Value) return STATUS_NOT_SUPPORTED; /* no GPU virtualization */
    if (a->Type==DXGKQAITYPE_WDDMDEVICECAPS) {
        /* DxgKrnl asks before StartDevice has installed callbacks or tables. */
        const DXGK_WDDMDEVICECAPS caps={.WDDMVersion=wddm_version};
        /* The version reply is fixed; an output-only query needs no input. */
        const UINT bytes=RTL_SIZEOF_THROUGH_FIELD(DXGK_WDDMDEVICECAPS,WDDMVersion);
        status=buffers(a,a->InputDataSize ? sizeof(DXGK_WDDMDEVICECAPSIN) : 0,bytes);
        if (!NT_SUCCESS(status)) return status;
        write_caps(a,&caps,bytes);
        return STATUS_SUCCESS;
    }
    if (a->Type==DXGKQAITYPE_GPUVERSION) {
        /* GM20B is integrated and has no separate GPU VBIOS. */
        const DXGK_GPUVERSION version={.GpuArchitecture=L"Maxwell GM20B"};
        UINT index;
        status=buffers(a,sizeof(index),sizeof(version));
        if (!NT_SUCCESS(status)) return status;
        RtlCopyMemory(&index,a->pInputData,sizeof(index));
        if (index) return STATUS_INVALID_PARAMETER;
        RtlCopyMemory(a->pOutputData,&version,sizeof(version));
        return STATUS_SUCCESS;
    }
    switch (a->Type) {
    case DXGKQAITYPE_64BITONLYCAPS:
        status=buffers(a,0,RTL_SIZEOF_THROUGH_FIELD(DXGK_64_BIT_ONLY_CAPS,Value));
        return NT_SUCCESS(status) ? query_64bit_caps(adapter,a) : status;
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS caps={0};
        const UINT bytes=TG_GPU_DRIVER_CAPS_BYTES;
        status=buffers(a,0,bytes);
        if (!NT_SUCCESS(status)) return status;
        caps.HighestAcceptableAddress.QuadPart=T214_SYSTEM_LIMIT-1;
        caps.InterruptMessageNumber=0; /* line-based */
        caps.WDDMVersion=wddm_version;
        caps.MiscCaps.ComputeOnly=!display;
        caps.MaxQueuedFlipOnVSync = display && max_queued_flip_on_vsync!=0;
        caps.FlipCaps.FlipOnVSyncMmIo=display;
        caps.FlipCaps.FlipIndependent=display && flip_independent!=0;
        caps.SupportNonVGA=display; /* The panel DDIs release POST ownership. */
        caps.SupportSmoothRotation=display;
        /* Preserve ordinary primary DirectFlip and GDI copies, but do not
         * advertise hardware overlays. Older desktop UMD negotiation must
         * not be routed to an overlay callback it does not expose. */
        const BOOLEAN direct_flip=display && TgGpuScanoutSupportsDirectFlip(e->Tables);
        caps.SupportDirectFlip=direct_flip;
        caps.SupportMultiPlaneOverlay=FALSE;
        caps.MaxOverlayPlanes=0;
        caps.MaxQueuedMultiPlaneOverlayFlipVSync=0;
        /* QUERYSEGMENT4 exposes only a noncoherent paging aperture. */
        caps.PresentationCaps.NoCacheCoherentApertureMemory=display;
        /* The fixed-panel Present path copies between shadow and primary;
         * it does not implement copies within the same surface. */
        caps.PresentationCaps.NoScreenToScreenBlt=display;
        caps.PresentationCaps.NoOverlapScreenBlt=display;
        caps.GpuEngineTopology.NbAsymetricProcessingNodes=1;
        caps.SchedulingCaps.MultiEngineAware=1;
        caps.SchedulingCaps.PreemptionAware=1;
        caps.SchedulingCaps.LowIrqlPreemptCommand=1;
        /* SubmitCommandVirtual queues software work. Only Engine.Active can
         * own the GR/CE node until its fence retires. */
        caps.SchedulingCaps.HwQueuePacketCap=hw_queue_packet_cap!=0;
        caps.SchedulingCaps.VSyncPowerSaveAware=display && vsync_power_save==1;
        caps.MemoryManagementCaps.VirtualAddressingSupported=1;
        caps.MemoryManagementCaps.GpuMmuSupported=1;
        /* Linear system-memory resources support copy; no cross-adapter
         * texturing or scanout tier is declared. */
        caps.MemoryManagementCaps.CrossAdapterResource=1;
        caps.PreemptionCaps.GraphicsPreemptionGranularity=D3DKMDT_GRAPHICS_PREEMPTION_DMA_BUFFER_BOUNDARY;
        caps.PreemptionCaps.ComputePreemptionGranularity=D3DKMDT_COMPUTE_PREEMPTION_DMA_BUFFER_BOUNDARY;
        /* The single GR/CE runlist escalates active engine timeouts to the
         * adapter-wide reset rather than discarding unrelated state. */
        caps.SupportPerEngineTDR=TRUE;
        write_caps(a,&caps,bytes);
        const TG_GPU_DISPLAY_CAPS_EVENT reply={
            .AdapterLuid=e->AdapterLuid, .DisplayEntry=display,
            .WddmVersion=caps.WDDMVersion, .OutputBytes=a->OutputDataSize,
            .DirectFlip=caps.SupportDirectFlip, .MultiPlaneOverlay=caps.SupportMultiPlaneOverlay,
            .MaxOverlayPlanes=caps.MaxOverlayPlanes};
        TgGpuTraceDisplayCaps(&reply);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION: {
        if (!display) return STATUS_NOT_SUPPORTED;
        status=buffers(a,0,RTL_SIZEOF_THROUGH_FIELD(DXGK_DISPLAY_DRIVERCAPS_EXTENSION,Value));
        if (!NT_SUCCESS(status)) return status;
        RtlZeroMemory(a->pOutputData,a->OutputDataSize);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_UMDRIVERPRIVATE:
    case DXGKQAITYPE_QUERYSEGMENT4:
    case DXGKQAITYPE_GPUMMUCAPS:
    case DXGKQAITYPE_PAGETABLELEVELDESC:
    case DXGKQAITYPE_PHYSICALADAPTERCAPS:
    case DXGKQAITYPE_NUMPOWERCOMPONENTS:
    case DXGKQAITYPE_HISTORYBUFFERPRECISION:
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    /* Segment 1 backs page tables. Segment 2 gives VidMm a window into
     * system memory for its DMA pool. */
    if (e->Stopping || !e->Dxgk.DeviceHandle || !e->Tables || e->Tables->SegmentId!=1)
        return STATUS_DEVICE_NOT_READY;
    status=TgGpuDescribeTableSegment(e->Tables,&table);
    if (!NT_SUCCESS(status)) return status;

    switch (a->Type) {
    case DXGKQAITYPE_NUMPOWERCOMPONENTS: {
        const UINT components=0;
        status=buffers(a,0,sizeof(components));
        if (!NT_SUCCESS(status)) return status;
        RtlCopyMemory(a->pOutputData,&components,sizeof(components));
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_HISTORYBUFFERPRECISION: {
        /* PrecisionBits is the counter's wrap width, not ticks per second.
         * One entry for the GR/CE node of physical adapter zero. */
        const DXGK_QUERYHISTORYBUFFERPRECISIONIN *in=a->pInputData;
        const DXGKARG_HISTORYBUFFERPRECISION precision={.PrecisionBits=e->PagingOnly ? 0 : TG_PTIMER_PRECISION_BITS};
        status=buffers(a,a->InputDataSize ? sizeof(*in) : 0,sizeof(precision));
        if (!NT_SUCCESS(status)) return status;
        if (a->InputDataSize && in->PhysicalAdapterIndex) return STATUS_INVALID_PARAMETER;
        write_caps(a,&precision,sizeof(precision));
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_UMDRIVERPRIVATE: {
        if (e->GpuChipset!=0x12bu && e->GpuChipset!=0x12eu) return STATUS_DEVICE_NOT_READY;
        struct tg_gpu_adapter_info info={.version=TG_GPU_ADAPTER_ABI,.size=sizeof(info),
            .memory_budget_bytes=TG_GPU_MEMORY_BUDGET_BYTES,.vendor=0x10de,
            .chipset=e->GpuChipset,.sm=53,.gr_class=0xb197};
        /* The public KMT call can reach the miniport with output only. */
        status=buffers(a,a->InputDataSize?sizeof(info):0,sizeof(info));
        if(!NT_SUCCESS(status))return status;
        if(a->InputDataSize) {
            struct tg_gpu_adapter_query request;
            /* Snapshot a supplied header before writing a possibly aliased reply. */
            RtlCopyMemory(&request,a->pInputData,sizeof(request));
            if(request.version!=TG_GPU_ADAPTER_ABI || request.size!=sizeof(info))
                return STATUS_GRAPHICS_DRIVER_MISMATCH;
        }
        if(e->AdapterIdentityReady) {
            info.flags=TG_GPU_ADAPTER_LUID_VALID;
            info.luid_low=e->AdapterLuid.LowPart;info.luid_high=e->AdapterLuid.HighPart;
            if(!e->PagingOnly)info.flags|=TG_GPU_ADAPTER_NATIVE_SUBMIT;
        }
        RtlCopyMemory(a->pOutputData,&info,sizeof(info));
        if(a->OutputDataSize>=sizeof(struct tg_gpu_adapter_nvdec_info)) {
            struct tg_nvdec_resource_info nvdec=e->NvdecInfo;
            /* Older start/test paths do not populate the optional snapshot. */
            nvdec.version=TG_NVDEC_QUERY_ABI;nvdec.size=sizeof(nvdec);
            RtlCopyMemory((UCHAR *)a->pOutputData+sizeof(info),&nvdec,sizeof(nvdec));
        }
        if(a->OutputDataSize>=sizeof(struct tg_gpu_adapter_nvdec_clients_info)) {
            struct tg_nvdec_client_info clients=e->NvdecClients;
            clients.version=TG_NVDEC_CLIENT_QUERY_ABI;clients.size=sizeof(clients);
            RtlCopyMemory((UCHAR *)a->pOutputData+sizeof(struct tg_gpu_adapter_nvdec_info),
                          &clients,sizeof(clients));
        }
        if(a->OutputDataSize>=sizeof(struct tg_gpu_adapter_display_info)) {
            const struct tg_gpu_display_info output={TG_DISPLAY_QUERY_ABI,sizeof(output),
                e->DockScanout?TG_DISPLAY_QUERY_DP_SST:0,
                e->DockScanout?TG_DISPLAY_MODE_720P60|TG_DISPLAY_MODE_1080P60:0};
            RtlCopyMemory((UCHAR *)a->pOutputData+sizeof(struct tg_gpu_adapter_nvdec_clients_info),
                &output,sizeof(output));
        }
        if(a->OutputDataSize>=sizeof(struct tg_gpu_adapter_memory_info)) {
            /* The rule CreateAllocation applies, with a consistent charge. */
            struct tg_gpu_memory_info memory;KIRQL irql;
            KeAcquireSpinLock(&e->Lock,&irql);
            TgGpuDescribeOrdinaryMemory(e,&memory);
            KeReleaseSpinLock(&e->Lock,irql);
            RtlCopyMemory((UCHAR *)a->pOutputData+sizeof(struct tg_gpu_adapter_display_info),
                &memory,sizeof(memory));
        }
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_QUERYSEGMENT4: {
        const DXGK_QUERYSEGMENTIN4 *in=a->pInputData;
        DXGK_QUERYSEGMENTOUT4 *out=a->pOutputData;
        DXGK_SEGMENTDESCRIPTOR4 desc={0},aperture={0};
        const SIZE_T descriptor_bytes=RTL_SIZEOF_THROUGH_FIELD(DXGK_SEGMENTDESCRIPTOR4,NumUEFIFrameBufferRanges);
        status=buffers(a,sizeof(*in),RTL_SIZEOF_THROUGH_FIELD(DXGK_QUERYSEGMENTOUT4,SegmentDescriptorStride));
        if (!NT_SUCCESS(status)) return status;
        if (in->PhysicalAdapterIndex) return STATUS_INVALID_PARAMETER;
        const UINT segments=e->Tables->Scanout.Handle ? TG_GPU_SCANOUT_SEGMENT :
            TG_GPU_PAGING_APERTURE_SEGMENT;
        /* WDDM's first call permits accessing only NbSegment. The other
         * members are not valid inputs until the second call.
         */
        if (!out->NbSegment) { out->NbSegment=segments;return STATUS_SUCCESS; }
        if (out->NbSegment!=segments || !out->pSegmentDescriptor ||
            out->SegmentDescriptorStride<descriptor_bytes ||
            out->SegmentDescriptorStride>SIZE_MAX/segments) return STATUS_INVALID_PARAMETER;
        desc.Flags=table.Flags;
        desc.BaseAddress=table.BaseAddress;
        desc.Size=table.Size;
        desc.CommitLimit=table.CommitLimit;
        desc.SystemMemoryEndAddress=table.SystemMemoryEndAddress;
        desc.CpuTranslatedAddress=table.CpuTranslatedAddress;
        /* Only our known descriptor bytes belong to this WDDM 2.6 driver;
         * preserve a larger OS stride and its extension bytes.
         */
        RtlCopyMemory(out->pSegmentDescriptor,&desc,descriptor_bytes);
        aperture.Flags.Aperture=1;
        aperture.Size=aperture.CommitLimit=TG_GPU_PAGING_APERTURE_BYTES;
        RtlCopyMemory(out->pSegmentDescriptor+out->SegmentDescriptorStride,
                      &aperture,descriptor_bytes);
        if (segments==TG_GPU_SCANOUT_SEGMENT) {
            status=TgGpuDescribeScanoutSegment(e->Tables,&desc);
            if (!NT_SUCCESS(status)) return status;
            RtlCopyMemory(out->pSegmentDescriptor+2*out->SegmentDescriptorStride,
                          &desc,descriptor_bytes);
        }
        out->PagingBufferSegmentId=TG_GPU_PAGING_APERTURE_SEGMENT;
        out->PagingBufferSize=TG_GPU_DMA_BUFFER_BYTES;
        out->PagingBufferPrivateDataSize=TG_GPU_PAGING_PRIVATE_BYTES;
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_GPUMMUCAPS: {
        const DXGK_QUERYGPUMMUCAPSIN *in=a->pInputData;
        DXGK_GPUMMUCAPS caps={0};
        const UINT bytes=RTL_SIZEOF_THROUGH_FIELD(DXGK_GPUMMUCAPS,PageTableLevelCount);
        status=buffers(a,sizeof(*in),bytes);
        if (!NT_SUCCESS(status)) return status;
        if (in->PhysicalAdapterIndex) return STATUS_INVALID_PARAMETER;
        caps.ReadOnlyMemorySupported=1;
        caps.PageTableUpdateRequireAddressSpaceIdle=1;
        caps.PageTableUpdateMode=DXGK_PAGETABLEUPDATE_GPU_PHYSICAL;
        caps.VirtualAddressBitCount=TG_GPU_DIRECTORY_SHIFT+TG_GPU_TABLE_BITS;
        caps.PageTableLevelCount=2;
        /* No coherent, zero, NX, large or dual-PTE support. Initial CPU
         * updates remain a separate validated path in BuildPagingBuffer.
         */
        write_caps(a,&caps,bytes);
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_PAGETABLELEVELDESC: {
        const DXGK_QUERYPAGETABLELEVELDESCIN *in=a->pInputData;
        DXGK_PAGE_TABLE_LEVEL_DESC desc;
        status=buffers(a,sizeof(*in),sizeof(desc));
        if (!NT_SUCCESS(status)) return status;
        if (in->PhysicalAdapterIndex) return STATUS_INVALID_PARAMETER;
        status=TgGpuDescribePageTable(in->LevelIndex,e->Tables->SegmentId,&desc);
        if (!NT_SUCCESS(status)) return status;
        RtlCopyMemory(a->pOutputData,&desc,sizeof(desc));
        return STATUS_SUCCESS;
    }
    case DXGKQAITYPE_PHYSICALADAPTERCAPS: {
        const DXGK_QUERYPHYSICALADAPTERCAPSIN *in=a->pInputData;
        DXGK_PHYSICALADAPTERCAPS caps={0};
        const UINT bytes=RTL_SIZEOF_THROUGH_FIELD(DXGK_PHYSICALADAPTERCAPS,Flags);
        status=buffers(a,sizeof(*in),bytes);
        if (!NT_SUCCESS(status)) return status;
        if (in->PhysicalAdapterIndex) return STATUS_INVALID_PARAMETER;
        caps.NumExecutionNodes=1;
        caps.PagingNodeIndex=0; /* paging shares the ordered execution node */
        caps.DxgkPhysicalAdapterHandle=e->Dxgk.DeviceHandle;
        caps.Flags.GpuMmuSupported=1;
        write_caps(a,&caps,bytes);
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* DriverEntry selects the display entry together with the panel DDIs.
 * This decision is valid from AddDevice, before VidMm owns any segments. */
NTSTATUS APIENTRY TgGpuDdiQueryAdapterInfo(HANDLE adapter, const DXGKARG_QUERYADAPTERINFO *a)
{
    return query_adapter_info(adapter,a,FALSE);
}

NTSTATUS APIENTRY TgGpuDdiQueryDisplayAdapterInfo(HANDLE adapter, const DXGKARG_QUERYADAPTERINFO *a)
{
    return query_adapter_info(adapter,a,TRUE);
}

/* GM20B NV_PTIMER_TIME_0/1 are independent read-only 32-bit PRI words.
 * The Tegra 19.2 MHz timer advances its raw 61-bit timestamp in steps of 32
 * (deko3d dkTimestampToNs: 625/384 ns per raw unit). DVFS changes GR, not PTIMER. */
#define TG_PTIMER_TIME_0 (T214_GPU_REG_BASE + 0x009400u)
#define TG_PTIMER_TIME_1 (T214_GPU_REG_BASE + 0x009410u)

static BOOLEAN clock_healthy_locked(TG_GPU_CONTEXT_ENGINE *e)
{
    return !e->Stopping && !e->Resetting && !e->RecoveryPending &&
        !TgGpuIsFaultLatched(&e->FaultIsr) &&
        !InterlockedCompareExchange(&e->FaultIsr.GpuUnreachable,0,0);
}

static BOOLEAN clock_healthy(TG_GPU_CONTEXT_ENGINE *e,LONG epoch)
{
    KIRQL irql;
    KeAcquireSpinLock(&e->Lock,&irql);
    BOOLEAN healthy=clock_healthy_locked(e) && TgGpuFaultEpochHealthy(&e->FaultIsr,epoch) &&
        TgGpuCurrentFaultEpoch(&e->FaultIsr)==epoch;
    KeReleaseSpinLock(&e->Lock,irql);
    return healthy;
}

static NTSTATUS sample_ptimer(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_HARDWARE *h,LONG epoch,
                              DXGKARG_CALIBRATEGPUCLOCK *clock)
{
    const struct tg_gpu_power_io *io=&h->Io;
    for (UINT i=0;i<4;++i) {
        LARGE_INTEGER frequency;
        if (!clock_healthy(e,epoch)) return STATUS_DEVICE_NOT_READY;
        UINT32 high=io->read32(io->context,TG_PTIMER_TIME_1);
        if (high==MAXULONG) return STATUS_DEVICE_DATA_ERROR;
        LONGLONG before=KeQueryPerformanceCounter(&frequency).QuadPart;
        if (!clock_healthy(e,epoch)) return STATUS_DEVICE_NOT_READY;
        UINT32 low=io->read32(io->context,TG_PTIMER_TIME_0);
        LONGLONG after=KeQueryPerformanceCounter(NULL).QuadPart;
        if (low==MAXULONG || before<0 || after<before || frequency.QuadPart<=0)
            return STATUS_DEVICE_DATA_ERROR;
        if (!clock_healthy(e,epoch)) return STATUS_DEVICE_NOT_READY;
        UINT32 last=io->read32(io->context,TG_PTIMER_TIME_1);
        if (!clock_healthy(e,epoch)) return STATUS_DEVICE_NOT_READY;
        if (last==MAXULONG) return STATUS_DEVICE_DATA_ERROR;
        high &= TG_PTIMER_HIGH_MASK;
        if (high!=(last & TG_PTIMER_HIGH_MASK)) continue;
        UINT64 gpu=((UINT64)high<<32)|low;
        UINT64 cpu=(UINT64)(before+(after-before)/2);
        if (!gpu) return STATUS_DEVICE_DATA_ERROR;
        if (!tg_gpu_ptimer_observe(&h->Ptimer,(ULONG)epoch,gpu,cpu,(UINT64)frequency.QuadPart))
            return STATUS_NOT_SUPPORTED;
        *clock=(DXGKARG_CALIBRATEGPUCLOCK){.GpuFrequency=TG_PTIMER_HZ,
            .GpuClockCounter=gpu,.CpuClockCounter=cpu};
        return STATUS_SUCCESS;
    }
    return STATUS_DEVICE_DATA_ERROR;
}

static NTSTATUS APIENTRY calibrate_clock(HANDLE handle,UINT32 node,UINT32 engine,
                                         DXGKARG_CALIBRATEGPUCLOCK *clock)
{
    TG_GPU_CONTEXT_ENGINE *e=handle;
    if (!e || !clock || node || engine) return STATUS_INVALID_PARAMETER;
    if (KeGetCurrentIrql()>DISPATCH_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    /* The two platform TIME addresses resolve only to nonpaged GPU MMIO.
     * A timer DPC can interrupt a DispatchGate owner on the same thread;
     * avoid a recursive mutex acquisition. Rundown pins MMIO across reset. */
    KIRQL irql;
    KeAcquireSpinLock(&e->Lock,&irql);
    TG_GPU_WORK_QUEUE *q=e->QueueOwner;
    if (!q || !clock_healthy_locked(e) || KeReadStateEvent(&q->Stop) ||
        !ExAcquireRundownProtection(&q->ClockReaders)) {
        KeReleaseSpinLock(&e->Lock,irql);
        return STATUS_DEVICE_NOT_READY;
    }
    TG_GPU_HARDWARE *h=e->HardwareOwner;
    LONG epoch=TgGpuCurrentFaultEpoch(&e->FaultIsr);
    BOOLEAN ready=h && h->Ready && !h->Isolated && h->Power.owned && h->Power.ready && h->Io.read32;
    KeReleaseSpinLock(&e->Lock,irql);
    NTSTATUS status=STATUS_DEVICE_NOT_READY;
    if (ready) {
        if (InterlockedCompareExchange(&q->ClockSampling,1,0)) status=STATUS_DEVICE_BUSY;
        else {
            status=sample_ptimer(e,h,epoch,clock);
            if (status!=STATUS_SUCCESS && status!=STATUS_NOT_SUPPORTED)
                h->Ptimer=(struct tg_gpu_ptimer_calibration){0};
            InterlockedExchange(&q->ClockSampling,0);
        }
    }
    ExReleaseRundownProtection(&q->ClockReaders);
    return status;
}

void TgGpuRegisterQueryDdi(DRIVER_INITIALIZATION_DATA *d)
{
    d->DxgkDdiQueryAdapterInfo=TgGpuDdiQueryAdapterInfo;
    d->DxgkDdiCalibrateGpuClock=calibrate_clock;
}
