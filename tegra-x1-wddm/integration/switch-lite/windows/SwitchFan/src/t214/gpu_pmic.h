/* SPDX-License-Identifier: GPL-2.0-only */
#include "windows/pmic.h"

/* Reviewed DVFS bridge from WindowsDrivers 9adf15b89a5271960d14892e22f954596eb8309c.
 * Keep GPU PMIC transport in mesa; SwitchFan owns the CPU/power policy and SPB
 * connection. Every register transaction is serialized by its PmicLock.
 */
#define GPU_M1_ENABLE_REG 0x06u
#define GPU_M1_VOUT_REG   0x23u
#define GPU_M1_MIN_CODE   68u  /* 250 + 68*5  = 590 mV (T210B01 HighOPT Vmin) */
#define GPU_M1_MAX_CODE   160u /* 250 + 160*5 = 1050 mV (T210B01 rail ceiling) */

/* PmicLock held. These writes are used only after the GPU owner has proved
 * isolation; live NAPLL changes remain in the GPU worker. */
static NTSTATUS SwFanGpuWriteM1Locked(PSWFAN_DEVICE Dev, UCHAR Reg, UCHAR Value)
{
    WDF_REQUEST_SEND_OPTIONS options;
    WDF_MEMORY_DESCRIPTOR memory;
    UCHAR bytes[2] = {Reg, Value}, check = 0;
    ULONG_PTR count = 0;
    NTSTATUS status;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memory, bytes, sizeof(bytes));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    options.Timeout = WDF_REL_TIMEOUT_IN_MS(200);
    status = WdfIoTargetSendWriteSynchronously(Dev->Pmic, NULL, &memory, NULL, &options, &count);
    if (!NT_SUCCESS(status)) return status;
    if (count != sizeof(bytes)) return STATUS_DEVICE_PROTOCOL_ERROR;
    status = SwFanReadReg(Dev->Pmic, Reg, &check);
    return !NT_SUCCESS(status) ? status : check == Value ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
}

static NTSTATUS SwFanGpuApplyReleased(PSWFAN_DEVICE Dev)
{
    struct tg_emc_gpu_vote *vote = &Dev->EmcGpuVote;
    ULONG floor = vote->failed == vote->request ? vote->guard_uv : TG_GPU_EMC_VOTE_UV(vote->request);
    UCHAR enable, code = (UCHAR)vote->release_value;
    BOOLEAN on = (vote->release_value & 0x100u) != 0;
    LARGE_INTEGER delay;
    NTSTATUS status;
    if (!vote->release_valid) return STATUS_INVALID_DEVICE_STATE;
    if (floor < vote->guard_uv) floor = vote->guard_uv;
    if (floor) {
        ULONG floor_code = (floor - 250000u + 4999u) / 5000u;
        if (!on || code < floor_code) code = (UCHAR)floor_code;
        on = TRUE;
    }
    if (code > GPU_M1_MAX_CODE || (on && code < GPU_M1_MIN_CODE)) return STATUS_INVALID_DEVICE_STATE;
    status = SwFanReadReg(Dev->Pmic, GPU_M1_ENABLE_REG, &enable);
    if (!NT_SUCCESS(status)) return status;
    enable = (UCHAR)((enable & ~1u) | (on ? 1u : 0u));
    /* With no remaining consumer, disable M1 before restoring a low VOUT. */
    if (!on) {
        status = SwFanGpuWriteM1Locked(Dev, GPU_M1_ENABLE_REG, enable);
        if (!NT_SUCCESS(status)) return status;
    }
    status = SwFanGpuWriteM1Locked(Dev, GPU_M1_VOUT_REG, code);
    if (NT_SUCCESS(status) && on) status = SwFanGpuWriteM1Locked(Dev, GPU_M1_ENABLE_REG, enable);
    if (!NT_SUCCESS(status)) return status;
    delay.QuadPart = -50000; /* same 5 ms settling interval as GPU power-up */
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
    if (vote->request && vote->failed != vote->request &&
        !tg_emc_gpu_ack(vote, vote->request, 250000u + 5000u * code, on))
        return STATUS_INVALID_DEVICE_STATE;
    return STATUS_SUCCESS;
}

/* The companion driver supplies its kernel-WAIT liveness snapshot and ACK
 * event. These defaults also build against the original .36 device layout. */
#ifndef SWFAN_GPU_WAIT_LIVE
#ifdef SWFAN_HAVE_GPU_EVENTS
static BOOLEAN SwFanGpuWaitLive(PSWFAN_DEVICE Dev, ULONGLONG Now)
{
    BOOLEAN live;
    if (!Dev->GpuEvt.Lock) return FALSE;
    WdfSpinLockAcquire(Dev->GpuEvt.Lock);
    live = tg_emc_gpu_wait_live(Dev->GpuEvt.Accepting, Dev->GpuEvt.Parked,
                                Dev->GpuEvt.LastDeliverTime, Now);
    WdfSpinLockRelease(Dev->GpuEvt.Lock);
    return live;
}
#define SWFAN_GPU_WAIT_LIVE(dev,now) SwFanGpuWaitLive(dev,now)
#else
#define SWFAN_GPU_WAIT_LIVE(dev,now) FALSE
#endif
#endif
#ifndef SWFAN_GPU_ACK_NOTIFY
#ifdef SWFAN_HAVE_GPU_EVENTS
#define SWFAN_GPU_ACK_NOTIFY(dev) ((VOID)KeSetEvent(&(dev)->EmcGpuAckEvent,IO_NO_INCREMENT,FALSE))
#else
#define SWFAN_GPU_ACK_NOTIFY(dev) ((void)0)
#endif
#endif

static BOOLEAN SwFanGpuLiveCounter(PSWFAN_DEVICE Dev)
{
    const ULONGLONG now = KeQueryInterruptTime();
    return tg_emc_gpu_consumer_live(Dev->GpuAbiTime, now, 20000000ULL, SWFAN_GPU_WAIT_LIVE(Dev, now));
}

#define SWFAN_TEMP_MAX_AGE_100NS 50000000ULL /* 5 s thermal freshness bound */

static BOOLEAN SwFanGpuTempFreshLocked(PSWFAN_DEVICE Dev)
{
    const ULONGLONG now = KeQueryInterruptTime();
    /* A zero timestamp is treated as unsampled even if TempValid was set. */
    if (Dev->Stopping || !Dev->TempValid || !Dev->TempSampleTime)
        return FALSE;
    if (now < Dev->TempSampleTime || now - Dev->TempSampleTime > SWFAN_TEMP_MAX_AGE_100NS)
        return FALSE;
    return TRUE;
}

/* Lock order: SensorLock -> CpuLock -> PmicLock. Call before PmicLock. */
static NTSTATUS SwFanGpuQueryTemp(PSWFAN_DEVICE Dev, PULONG TempOut)
{
    BOOLEAN fresh;
    ULONG temp;
    SwFanCpuLock(Dev);
    fresh = SwFanGpuTempFreshLocked(Dev);
    temp = Dev->LastTemp;
    SwFanCpuUnlock(Dev);
    if (!fresh) {
#ifdef SWFAN_HAVE_SENSOR_SAMPLE
        NTSTATUS status = SwFanSampleTemp(Dev, &temp);
        if (!NT_SUCCESS(status)) return status;
#else
        return STATUS_DEVICE_NOT_READY;
#endif
    }
    *TempOut = temp;
    return STATUS_SUCCESS;
}

static NTSTATUS SwFanGpuPmic(PSWFAN_DEVICE Dev, WDFREQUEST Request, ULONG_PTR *Info)
{
    struct tg_gpu_pmic_request *In, *Out, Op;
    WDF_REQUEST_SEND_OPTIONS Options;
    WDF_MEMORY_DESCRIPTOR Memory;
    UCHAR Buffer[2], Readback = 0, EnCtrl = 0, M1Code = 0;
    ULONG_PTR Bytes;
    NTSTATUS Status;

    if (WdfRequestGetRequestorMode(Request) != KernelMode)
        return STATUS_ACCESS_DENIED;
    Status = WdfRequestRetrieveInputBuffer(Request, sizeof(Op), (PVOID *)&In, NULL);
    if (!NT_SUCCESS(Status)) return Status;
    Op = *In;
    Status = WdfRequestRetrieveOutputBuffer(Request, sizeof(Op), (PVOID *)&Out, NULL);
    if (!NT_SUCCESS(Status)) return Status;
    if (!Dev->IsLite || Dev->Stopping || !Dev->Pmic || !Dev->CpuConfigured)
        return STATUS_DEVICE_NOT_READY;

    if (!Op.write && Op.reg >= TG_GPU_PMIC_QUERY_ADDRESS) {
        if (Op.reg == TG_GPU_PMIC_QUERY_ADDRESS) {
            const BOOLEAN query_rail = (Op.address == TG_GPU_RAIL_QUERY_MAGIC);
            Op.value = Dev->Config.PmicAddress;
            if (query_rail) {
                SwFanPmicLock(Dev);
                const struct tg_emc_gpu_vote *v = &Dev->EmcGpuVote;
                Op.address = TG_GPU_RAIL_STATE_ACK |
                    (v->claimed ? TG_GPU_RAIL_STATE_CLAIMED : 0u) |
                    (v->handoff_active ? TG_GPU_RAIL_STATE_HANDOFF : 0u) |
                    (v->handoff_isolated ? TG_GPU_RAIL_STATE_ISOLATED : 0u);
                if (v->handoff_active && v->handoff_address)
                    Op.value = v->handoff_address;
                Op.write = ((v->claim_seq & 0xffffu) << 16) | (v->claim_token & 0xffffu);
                SwFanPmicUnlock(Dev);
            }
        } else if (Op.reg == TG_GPU_PMIC_QUERY_PLLP) {
            if (Dev->Car == NULL) return STATUS_DEVICE_NOT_READY;
            Op.value = SwCpuRead(Dev, 0xa0);
        } else if (Op.reg == TG_GPU_PMIC_QUERY_TEMP) {
            ULONG LiveTemp = 0;
            Status = SwFanGpuQueryTemp(Dev, &LiveTemp);
            if (!NT_SUCCESS(Status)) return Status;
            Op.value = LiveTemp;
        } else if (Op.reg == TG_GPU_PMIC_QUERY_EMC_KHZ) {
            SwFanCpuLock(Dev);
            Op.value = Dev->Emc.SampleTime &&
                KeQueryInterruptTime() - Dev->Emc.SampleTime <= 60000000ULL &&
                (Dev->Emc.Published.Flags & SWFAN_EMC_RATE_VALID) ? Dev->Emc.Published.ActualKhz : 0;
            SwFanCpuUnlock(Dev);
            if (!Op.value) return STATUS_DEVICE_NOT_READY;
        } else if (Op.reg == TG_GPU_PMIC_QUERY_DVFS_POLICY) {
            Dev->GpuBridgeSeen = TRUE;
            Op.value = (ULONG)InterlockedCompareExchange(&Dev->GpuDvfsPolicy, 0, 0);
        } else if (Op.reg == TG_GPU_PMIC_QUERY_EMC_VOTE || Op.reg == TG_GPU_PMIC_QUERY_EMC_GUARD) {
            SwFanPmicLock(Dev);
            Op.value = Op.reg == TG_GPU_PMIC_QUERY_EMC_VOTE ?
                (Dev->EmcGpuVote.failed == Dev->EmcGpuVote.request ?
                 Dev->EmcGpuVote.acknowledged : Dev->EmcGpuVote.request) : Dev->EmcGpuVote.guard_uv;
            SwFanPmicUnlock(Dev);
        } else {
            return STATUS_INVALID_PARAMETER;
        }
        *Out = Op;
        *Info = sizeof(Op);
        return STATUS_SUCCESS;
    }

    if (Op.write == 1 && Op.reg >= TG_GPU_PMIC_REPORT_GPU_KHZ) {
        if (Op.reg == TG_GPU_PMIC_REPORT_GPU_KHZ) {
            Dev->GpuBridgeSeen = TRUE;
            Dev->GpuReportedKhz = Op.value;
            Dev->GpuSampleTime = Op.value && SwFanGpuLiveCounter(Dev) ? KeQueryInterruptTime() : 0;
        } else if (Op.reg == TG_GPU_PMIC_REPORT_GPU_UV) {
            Dev->GpuBridgeSeen = TRUE;
            Dev->GpuReportedUv = Op.value;
        } else if (Op.reg == TG_GPU_PMIC_REPORT_GPU_STATUS) {
            if ((Op.address & TG_GPU_RAIL_HANDOFF_MASK) == TG_GPU_RAIL_HANDOFF_MAGIC) {
                const ULONG tok = (Op.value >> 16) & 0xffffu;
                const UCHAR addr = (UCHAR)(Op.address & 0xffu);
                const BOOLEAN active = (Op.value & TG_GPU_RAIL_STATE_HANDOFF) != 0u;
                const BOOLEAN iso = (Op.value & TG_GPU_RAIL_STATE_ISOLATED) != 0u;
                SwFanPmicLock(Dev);
                struct tg_emc_gpu_vote *v = &Dev->EmcGpuVote;
                if (v->claimed && (!v->claim_token || tok == v->claim_token)) {
                    v->handoff_active = active;
                    v->handoff_isolated = active ? iso : false;
                    v->handoff_token = v->claim_token ? v->claim_token : tok;
                    if (addr) v->handoff_address = addr;
                } else if (!active && (!tok || tok == v->handoff_token)) {
                    v->handoff_active = false;
                    v->handoff_isolated = false;
                }
                SwFanPmicUnlock(Dev);
            } else {
                Dev->GpuBridgeSeen = TRUE;
                Dev->GpuStatusWord = Op.value;
            }
        } else if (Op.reg == TG_GPU_PMIC_REPORT_ABI) {
            Dev->GpuAbiTime = Op.value == TG_GPU_LIVE_COUNTER_ABI ? KeQueryInterruptTime() : 0;
        } else if (Op.reg == TG_GPU_PMIC_REPORT_EMC_ABI) {
            SwFanPmicLock(Dev);
            Dev->EmcGpuAbiTime = Op.value == TG_GPU_EMC_VOTE_ABI ? KeQueryInterruptTime() : 0;
            SwFanPmicUnlock(Dev);
        } else if (Op.reg == TG_GPU_PMIC_REPORT_EMC_ACK) {
            SwFanPmicLock(Dev);
            Status = SwFanReadReg(Dev->Pmic, GPU_M1_ENABLE_REG, &EnCtrl);
            if (NT_SUCCESS(Status)) Status = SwFanReadReg(Dev->Pmic, GPU_M1_VOUT_REG, &M1Code);
            if (NT_SUCCESS(Status) && !tg_emc_gpu_ack(&Dev->EmcGpuVote, Op.value,
                250000u + 5000u * M1Code, (EnCtrl & 1u) != 0)) Status = STATUS_INVALID_DEVICE_STATE;
            SwFanPmicUnlock(Dev);
            if (!NT_SUCCESS(Status)) return Status;
            SWFAN_GPU_ACK_NOTIFY(Dev);
        } else if (Op.reg == TG_GPU_PMIC_CLAIM_RAIL) {
            if (Op.value != TG_GPU_EMC_VOTE_ABI || Op.address > 0xffffu)
                return STATUS_INVALID_PARAMETER;
            SwFanPmicLock(Dev);
            {
                struct tg_emc_gpu_vote *v = &Dev->EmcGpuVote;
                uint32_t next_seq = (v->claim_seq + 1u) & 0xffffu;
                if (!next_seq) next_seq = 1u;
                if (Op.address > next_seq && Op.address <= 0xffffu)
                    next_seq = Op.address;
                v->claim_seq = next_seq;
                v->claimed = true;
                v->released = false;
                v->handoff_active = false;
                v->handoff_isolated = false;
                v->handoff_address = Dev->Config.PmicAddress;
                if (Op.address != 0u) {
                    v->claim_token = next_seq;
                    Op.address = TG_GPU_RAIL_STATE_ACK | next_seq;
                } else {
                    v->claim_token = 0u;
                }
            }
            Dev->EmcGpuAbiTime = KeQueryInterruptTime();
            SwFanPmicUnlock(Dev);
        } else if (Op.reg == TG_GPU_PMIC_REPORT_EMC_FAILURE) {
            SwFanPmicLock(Dev);
            if (!Op.value || Op.value != Dev->EmcGpuVote.request || Op.value == Dev->EmcGpuVote.acknowledged)
                Status = STATUS_INVALID_DEVICE_STATE;
            else { Dev->EmcGpuVote.failed = Op.value; Status = STATUS_SUCCESS; }
            SwFanPmicUnlock(Dev);
            if (!NT_SUCCESS(Status)) return Status;
            SWFAN_GPU_ACK_NOTIFY(Dev);
        } else if (Op.reg == TG_GPU_PMIC_RELEASE_RAIL) {
            const ULONG req_token = (Op.value >> 16) & 0xffffu;
            const ULONG rel_value = Op.value & 0xffffu;
            if (Op.address != Dev->Config.PmicAddress ||
                (rel_value & 0xffu) > GPU_M1_MAX_CODE ||
                ((rel_value & 0x100u) && (rel_value & 0xffu) < GPU_M1_MIN_CODE))
                return STATUS_INVALID_PARAMETER;
            SwFanPmicLock(Dev);
            if ((Dev->EmcGpuVote.claim_token != 0u && req_token != Dev->EmcGpuVote.claim_token) ||
                (req_token != 0u && !Dev->EmcGpuVote.claimed)) {
                SwFanPmicUnlock(Dev);
                return STATUS_INVALID_DEVICE_STATE;
            }
            /* Retain the first pre-GPU state across adapter restarts. A later
             * snapshot may already contain a voltage retained for EMC. */
            if (!Dev->EmcGpuVote.release_valid) {
                Dev->EmcGpuVote.release_value = rel_value;
                Dev->EmcGpuVote.release_valid = true;
            }
            Status = SwFanGpuApplyReleased(Dev);
            if (NT_SUCCESS(Status)) {
                Dev->EmcGpuVote.released = true;
                Dev->EmcGpuVote.claimed = false;
                Dev->EmcGpuVote.claim_token = 0u;
                Dev->EmcGpuVote.handoff_active = false;
                Dev->EmcGpuVote.handoff_isolated = false;
            }
            SwFanPmicUnlock(Dev);
            if (!NT_SUCCESS(Status)) return Status;
        } else {
            return STATUS_INVALID_PARAMETER;
        }
        *Out = Op;
        *Info = sizeof(Op);
        return STATUS_SUCCESS;
    }

    if (Op.address != Dev->Config.PmicAddress || Op.write > 1 || Op.value > 255 ||
        (Op.reg != GPU_M1_ENABLE_REG && Op.reg != GPU_M1_VOUT_REG &&
         (Op.reg != CPU_M4_VOUT || Op.write)))
        return STATUS_INVALID_PARAMETER;

    BOOLEAN HoldCpuLock = FALSE;
    if (Op.write && Op.reg == GPU_M1_ENABLE_REG && (Op.value & 1u) != 0) {
        ULONG LiveTemp = 0;
        Status = SwFanGpuQueryTemp(Dev, &LiveTemp);
        if (!NT_SUCCESS(Status))
            return Status;
        if (LiveTemp >= 80)
            return STATUS_DEVICE_NOT_READY;
        SwFanCpuLock(Dev);
        HoldCpuLock = TRUE;
    }

    SwFanPmicLock(Dev);
    if (HoldCpuLock && (!SwFanGpuTempFreshLocked(Dev) || Dev->LastTemp >= 80)) {
        /* Freshness and threshold verified AFTER acquiring BOTH CpuLock and
         * PmicLock so waiting on PmicLock cannot silently cross the 5 s bound. */
        SwFanPmicUnlock(Dev);
        SwFanCpuUnlock(Dev);
        return STATUS_DEVICE_NOT_READY;
    }
    if (Op.write) {
        Buffer[0] = (UCHAR)Op.reg;
        Buffer[1] = (UCHAR)Op.value;
        if (Op.reg == GPU_M1_VOUT_REG) {
            if (250000u + 5000u * Op.value < Dev->EmcGpuVote.guard_uv) {
                SwFanPmicUnlock(Dev);
                if (HoldCpuLock) SwFanCpuUnlock(Dev);
                return STATUS_INVALID_DEVICE_STATE;
            }
            if (Op.value > GPU_M1_MAX_CODE) {
                SwFanPmicUnlock(Dev);
                if (HoldCpuLock) SwFanCpuUnlock(Dev);
                return STATUS_INVALID_PARAMETER;
            }
            if (Op.value < GPU_M1_MIN_CODE) {
                Status = SwFanReadReg(Dev->Pmic, GPU_M1_ENABLE_REG, &EnCtrl);
                if (!NT_SUCCESS(Status)) {
                    SwFanPmicUnlock(Dev);
                    if (HoldCpuLock) SwFanCpuUnlock(Dev);
                    return Status;
                }
                /* Never allow undervolting M1 below 590 mV while enabled;
                 * restoring original_voltage after M1 disable remains valid. */
                if ((EnCtrl & 1u) != 0) {
                    SwFanPmicUnlock(Dev);
                    if (HoldCpuLock) SwFanCpuUnlock(Dev);
                    return STATUS_INVALID_PARAMETER;
                }
            }
        } else if (Op.reg == GPU_M1_ENABLE_REG) {
            if (!(Op.value & 1u) && Dev->EmcGpuVote.guard_uv) {
                SwFanPmicUnlock(Dev);
                if (HoldCpuLock) SwFanCpuUnlock(Dev);
                return STATUS_INVALID_DEVICE_STATE;
            }
            if ((Op.value & 1u) != 0) {
                Status = SwFanReadReg(Dev->Pmic, GPU_M1_VOUT_REG, &M1Code);
                if (!NT_SUCCESS(Status)) {
                    SwFanPmicUnlock(Dev);
                    if (HoldCpuLock) SwFanCpuUnlock(Dev);
                    return Status;
                }
                if (M1Code < GPU_M1_MIN_CODE || M1Code > GPU_M1_MAX_CODE) {
                    SwFanPmicUnlock(Dev);
                    if (HoldCpuLock) SwFanCpuUnlock(Dev);
                    return STATUS_INVALID_DEVICE_STATE;
                }
            }
            Status = SwFanReadReg(Dev->Pmic, GPU_M1_ENABLE_REG, &Readback);
            if (!NT_SUCCESS(Status)) {
                SwFanPmicUnlock(Dev);
                if (HoldCpuLock) SwFanCpuUnlock(Dev);
                return Status;
            }
            Buffer[1] = (UCHAR)((Readback & ~1u) | (Op.value & 1u));
        }
        /* Re-verify thermal freshness immediately before dispatching the M1
         * enable write so synchronous pre-reads cannot cross the 5 s bound (A03). */
        if (HoldCpuLock && (!SwFanGpuTempFreshLocked(Dev) || Dev->LastTemp >= 80)) {
            SwFanPmicUnlock(Dev);
            SwFanCpuUnlock(Dev);
            return STATUS_DEVICE_NOT_READY;
        }
        WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&Memory, Buffer, sizeof(Buffer));
        WDF_REQUEST_SEND_OPTIONS_INIT(&Options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
        Options.Timeout = WDF_REL_TIMEOUT_IN_MS(200);
        Bytes = 0;
        Status = WdfIoTargetSendWriteSynchronously(Dev->Pmic, NULL, &Memory, NULL, &Options, &Bytes);
        if (!NT_SUCCESS(Status)) {
            SwFanPmicUnlock(Dev);
            if (HoldCpuLock) SwFanCpuUnlock(Dev);
            return Status;
        }
        if (Bytes != sizeof(Buffer)) {
            SwFanPmicUnlock(Dev);
            if (HoldCpuLock) SwFanCpuUnlock(Dev);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
    }
    Status = SwFanReadReg(Dev->Pmic, (UCHAR)Op.reg, &Readback);
    SwFanPmicUnlock(Dev);
    if (HoldCpuLock) SwFanCpuUnlock(Dev);
    if (!NT_SUCCESS(Status)) return Status;
    if (Op.write && Readback != Buffer[1]) return STATUS_DEVICE_DATA_ERROR;
    if (Op.write && Op.reg == GPU_M1_VOUT_REG)
        Dev->GpuReportedUv = (250u + (ULONG)Readback * 5u) * 1000u;
    Op.value = Readback;
    *Out = Op;
    *Info = sizeof(Op);
    return STATUS_SUCCESS;
}
