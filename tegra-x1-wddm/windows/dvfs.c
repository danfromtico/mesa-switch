/* SPDX-License-Identifier: MIT */
#include "dvfs.h"
#include "hardware.h"
#include "platform_io.h"
#include "work_queue.h"

#define TG_DVFS_POLL_INTERVAL_US     250000ULL
#define TG_DVFS_IDLE_HOLDOFF_US      200000ULL
#define TG_DVFS_BURST_WINDOW_US       60000ULL
#define TG_DVFS_HEAVY_SLICE_US         4000ULL
#define TG_DVFS_HEARTBEAT_US        1000000ULL
#define TG_DVFS_ROLLBACK_COOLDOWN_US 2000000ULL
#define TG_DVFS_THROTTLE_ENTER_C         80
#define TG_DVFS_THROTTLE_RELEASE_C       72
#define TG_DVFS_UNKNOWN_EMC_KHZ     3200000u

static ULONGLONG query_now_us(VOID)
{
    LARGE_INTEGER freq = {0};
    LARGE_INTEGER ticks = KeQueryPerformanceCounter(&freq);
    ULONGLONG f = (ULONGLONG)freq.QuadPart;
    ULONGLONG t = (ULONGLONG)ticks.QuadPart;
    if (!f) f = 19200000ULL;
    return (t / f) * 1000000ULL + ((t % f) * 1000000ULL) / f;
}

static UINT32 snap_min_opp(UINT32 khz)
{
    UINT32 i;
    if (!khz) khz = TG_GPU_HIOPT_IDLE_KHZ;
    for (i = 0; i < TG_GPU_HIOPT_OPP_COUNT; ++i)
        if (tg_gpu_clock_hiopt_freq_khz(i) >= khz) return i;
    return TG_GPU_HIOPT_OPP_COUNT - 1u;
}

static UINT32 snap_max_opp(UINT32 khz)
{
    UINT32 i, best = 0;
    if (!khz) khz = TG_GPU_HIOPT_SAFE_KHZ;
    for (i = 0; i < TG_GPU_HIOPT_OPP_COUNT; ++i)
        if (tg_gpu_clock_hiopt_freq_khz(i) <= khz) best = i;
    return best;
}

static BOOLEAN read_param_dword(HANDLE key, PCWSTR value_name, ULONG *out)
{
    UNICODE_STRING name;
    UCHAR buffer[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
    KEY_VALUE_PARTIAL_INFORMATION *info = (KEY_VALUE_PARTIAL_INFORMATION *)buffer;
    ULONG result_length = 0;
    USHORT chars = 0;
    while (value_name[chars]) ++chars;
    name.Length = (USHORT)(chars * sizeof(WCHAR));
    name.MaximumLength = (USHORT)((chars + 1u) * sizeof(WCHAR));
    name.Buffer = (PWSTR)value_name;
    if (!NT_SUCCESS(ZwQueryValueKey(key, &name, KeyValuePartialInformation,
                                    buffer, sizeof(buffer), &result_length)))
        return FALSE;
    if (info->Type != REG_DWORD || info->DataLength != sizeof(ULONG))
        return FALSE;
    RtlCopyMemory(out, info->Data, sizeof(ULONG));
    return TRUE;
}

static VOID load_registry_overrides(TG_GPU_DVFS *d)
{
    static WCHAR params_path[] =
        L"\\Registry\\Machine\\System\\CurrentControlSet\\Services\\tegragpurender\\Parameters";
    UNICODE_STRING path = { sizeof(params_path) - sizeof(WCHAR), sizeof(params_path), params_path };
    OBJECT_ATTRIBUTES attrs;
    HANDLE key = NULL;
    ULONG v = 0;
    d->PlatformEvents = TRUE;
    d->RegMode = TgGpuDvfsFixed;
    d->RegMinKhz = TG_GPU_HIOPT_IDLE_KHZ;
    d->RegMaxKhz = TG_GPU_HIOPT_SAFE_KHZ;
    InitializeObjectAttributes(&attrs, &path, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&key, KEY_QUERY_VALUE, &attrs)))
        return;
    if (read_param_dword(key, L"GpuPlatformEvents", &v))
        d->PlatformEvents = v != 0;
    if (read_param_dword(key, L"GpuDvfsMode", &v))
        d->RegMode = v ? TgGpuDvfsHighOpt : TgGpuDvfsFixed;
    if (read_param_dword(key, L"GpuDvfsMinKhz", &v) && v)
        d->RegMinKhz = v;
    if (read_param_dword(key, L"GpuDvfsMaxKhz", &v) && v)
        d->RegMaxKhz = v;
    (VOID)ZwClose(key);
}

static NTSTATUS dvfs_request(TG_GPU_DVFS *d, struct tg_gpu_pmic_request *op, ULONG *generation)
{
    if (d->EventDriven)
        return TgGpuPlatformTryEventRequest(d->Platform, op, d->EventBridgeEpoch, generation);
    return generation ? TgGpuPlatformTryVoteRequest(d->Platform, op, generation) :
                        TgGpuPlatformTryRequest(d->Platform, op);
}

static BOOLEAN send_report(TG_GPU_DVFS *d, UINT32 reg, UINT32 value)
{
    struct tg_gpu_pmic_request op = {0, reg, 1, value};
    return NT_SUCCESS(dvfs_request(d, &op, NULL));
}

static VOID report_abi(TG_GPU_DVFS *d)
{
    BOOLEAN ok = send_report(d, TG_GPU_PMIC_REPORT_ABI, TG_GPU_LIVE_COUNTER_ABI);
    if (d->EmcVoteSupported && !send_report(d, TG_GPU_PMIC_REPORT_EMC_ABI, TG_GPU_EMC_VOTE_ABI))
        ok = FALSE;
    d->AbiReported = ok;
}

static VOID sample_rail(TG_GPU_DVFS *d, const TG_GPU_HARDWARE *h)
{
    struct tg_gpu_pmic_request op = {h->Power.pmic_address, 0x23u, 0, 0};
    d->SampledUv = 0;
    if (op.address && NT_SUCCESS(dvfs_request(d, &op, NULL)) && op.value <= 0xffu)
        d->SampledUv = 250000u + op.value * 5000u;
}

static VOID report_value(TG_GPU_DVFS *d, UINT32 reg, UINT32 value, UINT32 *last, UINT32 bit)
{
    if ((!d->EventDriven || !(d->ReportValid & bit) || *last != value) && send_report(d, reg, value)) {
        *last = value;
        d->ReportValid |= bit;
    }
}

static VOID report_state(TG_GPU_DVFS *d, const TG_GPU_HARDWARE *h)
{
    UINT32 opp = tg_gpu_clock_hiopt_index(h->Clock.target_khz);
    UINT32 temp = d->TempValid ? (UINT8)d->TempC : 0xffu;
    UINT32 status = TG_GPU_DVFS_STATUS_PACK(
        d->Mode == TgGpuDvfsHighOpt && !InterlockedCompareExchange(&d->StablePowerRequested, 0, 0),
        d->ThermalThrottled, opp, temp, d->Transitions);
    report_value(d, TG_GPU_PMIC_REPORT_GPU_KHZ, h->Clock.measured_khz, &d->ReportedKhz, 1);
    report_value(d, TG_GPU_PMIC_REPORT_GPU_UV, d->SampledUv, &d->ReportedUv, 2);
    report_value(d, TG_GPU_PMIC_REPORT_GPU_STATUS, status, &d->ReportedStatus, 4);
}

static VOID legacy_report(TG_GPU_DVFS *d, const TG_GPU_HARDWARE *h, ULONGLONG now)
{
    if (d->Platform && d->PolicyBridgeSupported) {
        report_abi(d);
        sample_rail(d, h);
        report_state(d, h);
    }
    d->LastReportUs = now;
}

static VOID report_emc_failure(TG_GPU_DVFS *d)
{
    struct tg_gpu_pmic_request op = {0, TG_GPU_PMIC_REPORT_EMC_FAILURE, 1, d->EmcFailedWord};
    NTSTATUS status = dvfs_request(d, &op, &d->EmcProviderGeneration);
    d->EmcFailureReportPending = !NT_SUCCESS(status) && status != STATUS_NOT_SUPPORTED &&
        status != STATUS_INVALID_DEVICE_REQUEST && status != STATUS_INVALID_PARAMETER;
}

static NTSTATUS poll_platform_state(TG_GPU_DVFS *d, ULONGLONG now, BOOLEAN initial)
{
    struct tg_gpu_pmic_request op;
    NTSTATUS policy, vote;
    if (!d->Platform) return STATUS_DEVICE_NOT_READY;
    op = (struct tg_gpu_pmic_request){ 0, TG_GPU_PMIC_QUERY_DVFS_POLICY, 0, 0 };
    policy = dvfs_request(d, &op, NULL);
    if (d->EventDriven && !NT_SUCCESS(policy)) return policy;
    if (NT_SUCCESS(policy)) {
        UINT32 pmode = TG_GPU_DVFS_POLICY_MODE(op.value);
        UINT32 pmin = TG_GPU_DVFS_POLICY_MIN_KHZ(op.value);
        UINT32 pmax = TG_GPU_DVFS_POLICY_MAX_KHZ(op.value);
        UINT32 pseq = TG_GPU_DVFS_POLICY_SEQ(op.value);
        d->PolicyBridgeSupported = TRUE;
        if (pmode != 0 || pseq != 0 || d->PolicyOverrideActive) {
            d->PolicyOverrideActive = TRUE;
            d->PolicySeq = pseq;
            d->Mode = pmode == TgGpuDvfsHighOpt ? TgGpuDvfsHighOpt : TgGpuDvfsFixed;
            if (d->Mode == TgGpuDvfsHighOpt) {
                d->MinOpp = snap_min_opp(pmin ? pmin : TG_GPU_HIOPT_IDLE_KHZ);
                d->MaxOpp = snap_max_opp(pmax ? pmax : TG_GPU_HIOPT_SAFE_KHZ);
                if (d->MinOpp > d->MaxOpp) d->MinOpp = d->MaxOpp;
            }
        }
    }
    if (initial || d->Mode == TgGpuDvfsHighOpt) {
        op = (struct tg_gpu_pmic_request){ 0, TG_GPU_PMIC_QUERY_TEMP, 0, 0 };
        NTSTATUS temperature = dvfs_request(d, &op, NULL);
        if (NT_SUCCESS(temperature)) {
            INT32 t = (INT32)op.value;
            if (t >= -40 && t <= 120) {
                d->TempValid = TRUE;
                d->TempC = t;
                d->ThermalRange = tg_gpu_clock_thermal_range(t, d->ThermalRange);
                if (t >= TG_DVFS_THROTTLE_ENTER_C)
                    d->ThermalThrottled = TRUE;
                else if (d->ThermalThrottled && t <= TG_DVFS_THROTTLE_RELEASE_C)
                    d->ThermalThrottled = FALSE;
            } else {
                d->TempValid = FALSE;
                d->ThermalRange = 0;
            }
        } else {
            d->TempValid = FALSE;
            d->ThermalRange = 0;
            if (d->EventDriven) return temperature;
        }
        op = (struct tg_gpu_pmic_request){ 0, TG_GPU_PMIC_QUERY_EMC_KHZ, 0, 0 };
        if (NT_SUCCESS(dvfs_request(d, &op, NULL)) &&
            op.value >= 204000u && op.value <= 3200000u)
            d->EmcKhz = op.value;
        /* Retain the last confirmed EMC clock on a transient read failure.
         * Before the first sample, cover the characterized maximum instead
         * of assuming the old 1600 MHz boot profile is still active. */
    }
    op = (struct tg_gpu_pmic_request){0, TG_GPU_PMIC_QUERY_EMC_VOTE, 0, 0};
    ULONG generation;
    vote = dvfs_request(d, &op, &generation);
    if (NT_SUCCESS(vote)) {
        UINT32 floor = TG_GPU_EMC_VOTE_UV(op.value);
        if (generation != d->EmcProviderGeneration) {
            /* The new provider starts its sequence at one. A higher vote may
             * have reached the previous owner just before its removal. */
            if (d->EmcFloorUv > d->EmcRetainedFloorUv)
                d->EmcRetainedFloorUv = d->EmcFloorUv;
            d->EmcProviderGeneration = generation;
            d->EmcAckWord = d->EmcFailedWord = 0;
            d->EmcFailureReportPending = FALSE;
            d->EmcVoteWord = 0;
            d->EmcFloorUv = d->EmcRetainedFloorUv;
        }
        if (op.value && op.value == d->EmcFailedWord) {
            /* The provider validates the generation under its PMIC lock.
             * A status replay only records the earlier quiescent rejection. */
            if (d->EmcFailureReportPending)
                report_emc_failure(d);
        } else if (!floor || (floor >= 590000u && floor <= 760000u)) {
            d->EmcVoteSupported = TRUE;
            d->EmcFailedWord = 0;
            d->EmcFailureReportPending = FALSE;
            d->EmcVoteWord = op.value;
            /* A zero word is an empty mailbox. Releasing a floor uses a
             * nonzero sequence with a zero voltage code. */
            d->EmcFloorUv = op.value ? floor : d->EmcRetainedFloorUv;
        }
    }
    d->LastPollUs = now;
    return NT_SUCCESS(policy) ? vote : policy;
}

/* Worker thread, after DispatchGate is released: this is a platform request.
 * A PMIC read alone cannot replace NAPLL recalibration; call only after a
 * successful clock operation. */
static VOID acknowledge_emc(TG_GPU_DVFS *d, const TG_GPU_HARDWARE *h)
{
    struct tg_gpu_pmic_request op;
    if (!d->EmcVoteSupported || !d->EmcVoteWord || d->EmcVoteWord == d->EmcAckWord ||
        !h->Clock.running || h->Clock.rail_uv < d->EmcFloorUv) return;
    op = (struct tg_gpu_pmic_request){0, TG_GPU_PMIC_REPORT_EMC_ACK, 1, d->EmcVoteWord};
    if (NT_SUCCESS(dvfs_request(d, &op, &d->EmcProviderGeneration))) {
        d->EmcAckWord = d->EmcVoteWord;
        d->EmcRetainedFloorUv = d->EmcFloorUv;
    }
}

static VOID reject_emc(TG_GPU_DVFS *d)
{
    if (d->EmcVoteWord && d->EmcVoteWord != d->EmcAckWord) {
        d->EmcFailedWord=d->EmcVoteWord;
        /* No successful ack authorized an EMC increase. Keep the last
         * established vote and do not retry this failed generation forever. */
        d->EmcVoteWord=d->EmcAckWord;
        d->EmcFloorUv=d->EmcRetainedFloorUv;
        /* Initial delivery and retries publish the same settled vote state. */
        report_emc_failure(d);
    }
}

VOID TgGpuDvfsAttach(TG_GPU_HARDWARE *h, TG_GPU_PLATFORM *p, TG_GPU_WORK_QUEUE *q)
{
    TG_GPU_DVFS *d;
    ULONGLONG now;
    BOOLEAN locked = FALSE;
    PAGED_CODE();
    if (!h || !p || !h->Ready || !h->Clock.owned || !h->Clock.running || h->Clock.legacy)
        return;
    if (q && q->Engine) {
        if (TgGpuWaitForGate(&q->DispatchGate,&q->Stop) != STATUS_SUCCESS)
            return;
        locked = TRUE;
    }
    d = &h->Dvfs;
    /* StartHardware zeroed this generation before publishing Ready. A
     * second attach must preserve live policy, votes, waits and telemetry. */
    if (InterlockedCompareExchange(&d->Configured,0,0)) {
        if (locked) (VOID)KeReleaseMutex(&q->DispatchGate,FALSE);
        return;
    }
    d->Platform = p;
    d->BootKhz = h->Clock.target_khz;
    d->BootUv = h->Clock.rail_uv;
    d->SafeOpp = snap_max_opp(TG_GPU_HIOPT_SAFE_KHZ);
    d->EmcKhz = TG_DVFS_UNKNOWN_EMC_KHZ;
    d->ThermalRange = TG_GPU_THERMAL_RANGES;
    load_registry_overrides(d);
    d->Mode = d->RegMode;
    d->MinOpp = snap_min_opp(d->RegMinKhz);
    d->MaxOpp = snap_max_opp(d->RegMaxKhz);
    if (d->MinOpp > d->MaxOpp) d->MinOpp = d->MaxOpp;
    now = query_now_us();
    d->LastBusyUs = now;
    d->SampledUv = h->Clock.rail_uv;
    d->EventDriven = d->PlatformEvents;
    if (!d->EventDriven) {
        (VOID)poll_platform_state(d, now, TRUE);
        legacy_report(d, h, now);
    }
    (VOID)InterlockedExchange(&d->Configured, 1);
    if (locked) {
        (VOID)KeReleaseMutex(&q->DispatchGate, FALSE);
        (VOID)KeSetEvent(&q->Wake, IO_NO_INCREMENT, FALSE);
    }
}

static VOID use_legacy(TG_GPU_DVFS *d)
{
    d->EventDriven = FALSE;
    d->LegacyInitial = TRUE;
    d->ProviderDown = FALSE;
    d->WaitArmed = d->BusyWait = FALSE;
    d->PendingReasons = 0;
    d->HandshakeDueUs = d->ReconnectDueUs = d->LevelRetryDueUs = 0;
    d->TelemetryPeriodUs = d->RetryDueUs = 0;
}

static VOID event_window(const TG_GPU_DVFS *d, int32_t *lo, int32_t *hi)
{
    *lo = INT32_MIN;
    *hi = INT32_MAX;
    if (d->EvtSeq && !d->ProviderDown && d->TempValid && d->Mode == TgGpuDvfsHighOpt) {
        tg_gpu_clock_thermal_range_bounds(d->ThermalRange, lo, hi);
        if (d->ThermalThrottled && *lo <= TG_DVFS_THROTTLE_RELEASE_C)
            *lo = TG_DVFS_THROTTLE_RELEASE_C + 1;
        if (!d->ThermalThrottled && *hi >= TG_DVFS_THROTTLE_ENTER_C)
            *hi = TG_DVFS_THROTTLE_ENTER_C - 1;
    }
}

static VOID backoff_reconnect(TG_GPU_DVFS *d, ULONGLONG now)
{
    if (!d->ReconnectUs) d->ReconnectUs = 250000;
    else if (d->ReconnectUs < 2000000) d->ReconnectUs *= 2;
    d->ReconnectDueUs = now + d->ReconnectUs;
}

/* Sample the ready bit and the two identities under the same HandleLock.
 * Only the missing -> published edge can bypass a reconnect deadline. */
static VOID bind_event(TG_GPU_DVFS *d, PRKEVENT signal)
{
    ULONG epoch, generation;
    BOOLEAN ready;
    BOOLEAN capable = TgGpuPlatformEventBind(d->Platform, signal, &d->Configured, &epoch, &generation, &ready);
    d->WorkerSignal = signal;
    if (!d->BindingKnown || epoch != d->EventBridgeEpoch || generation != d->EventGeneration) {
        d->BindingKnown = TRUE;
        d->EventBridgeEpoch = epoch;
        d->EventGeneration = generation;
        d->EventDriven = TRUE;
        d->LegacyInitial = FALSE;
        d->ProviderDown = !ready;
        d->WaitArmed = d->BusyWait = d->LevelCompletion = FALSE;
        d->EvtSeq = d->EvtEpoch = d->EvtReasons = d->PendingReasons = 0;
        d->ReconnectUs = 0;
        d->HandshakeDueUs = d->ReconnectDueUs = d->LevelRetryDueUs = 0;
        d->RetryDueUs = d->TelemetryPeriodUs = 0;
    }
    if (ready && !d->BridgeReady) d->ReconnectDueUs = 0;
    d->BridgeReady = ready;
    if (!capable && d->EventDriven) use_legacy(d);
}

static VOID event_failure(TG_GPU_DVFS *d, NTSTATUS status, ULONGLONG now)
{
    if (TgGpuEventProtocolRejected(status) && TgGpuPlatformEventRetire(d->Platform,
        d->EventBridgeEpoch, d->EventGeneration, TgEventReject)) {
        use_legacy(d);
        return;
    }
    d->ProviderDown = TRUE;
    d->WaitArmed = d->BusyWait = d->LevelCompletion = FALSE;
    d->TempValid = FALSE;
    d->EvtSeq = d->EvtEpoch = d->EvtReasons = d->PendingReasons = 0;
    d->HandshakeDueUs = d->LevelRetryDueUs = d->TelemetryPeriodUs = d->RetryDueUs = 0;
    d->ClockRetryDueUs = now ? now : 1; /* run local control at the next idle boundary */
    backoff_reconnect(d, now);
}

/* Consume transport state while busy, but leave authoritative queries,
 * telemetry and the quiescent clock/ACK decision to the next idle step. */
static VOID take_event(TG_GPU_DVFS *d, ULONGLONG now)
{
    struct tg_gpu_platform_event out;
    NTSTATUS status = TgGpuPlatformEventTake(d->Platform, d->WorkerSignal, &out);
    if (status == STATUS_PENDING) {
        if (d->HandshakeDueUs && now >= d->HandshakeDueUs &&
            TgGpuPlatformEventRetire(d->Platform, d->EventBridgeEpoch, d->EventGeneration,
                                     TgEventHandshakeTimeout))
            use_legacy(d);
        return;
    }
    d->WaitArmed = d->BusyWait = FALSE;
    d->HandshakeDueUs = 0;
    if (status != STATUS_SUCCESS) {
        event_failure(d, status, now);
        return;
    }
    UINT32 reasons = out.reasons;
    if (!d->EvtSeq || d->EvtEpoch != out.epoch) {
        reasons |= TG_GPU_EVT_RESYNC;
        d->ReportValid = d->PendingReasons = 0;
    } else if (d->EvtSeq != out.seq && !reasons) {
        reasons = TG_GPU_EVT_RESYNC; /* another waiter consumed Reasons */
    } else if (d->EvtSeq == out.seq && (!reasons || reasons == TG_GPU_EVT_THERMAL)) {
        reasons = TG_GPU_EVT_THERMAL;
        d->LevelCompletion = TRUE;
    }
    d->EvtSeq = out.seq;
    d->EvtEpoch = out.epoch;
    d->EvtReasons = reasons;
    d->PendingReasons |= reasons;
    d->ProviderDown = !(out.flags & TG_GPU_EVT_FLAG_PROVIDER_D0);
    if (d->ProviderDown) {
        d->PendingReasons = TG_GPU_EVT_PROVIDER_DOWN;
        d->TempValid = FALSE;
        d->TelemetryPeriodUs = d->RetryDueUs = 0;
        backoff_reconnect(d, now);
        return;
    }
    ULONG ms = out.telemetry_ms;
    if (ms && ms < 100) ms = 100;
    if (ms > 60000) ms = 60000;
    ULONGLONG period = (ULONGLONG)ms * 1000;
    if (period != d->TelemetryPeriodUs) {
        d->TelemetryPeriodUs = period;
        d->TelemetryDueUs = now;
    }
}

VOID TgGpuDvfsArmPlatformEvent(TG_GPU_DVFS *d, PRKEVENT signal, BOOLEAN busy)
{
    if (!d->PlatformEvents) return;
    /* The 1 ms fence path normally only samples the notification bit. */
    if (busy && d->WaitArmed && !d->HandshakeDueUs && !KeReadStateEvent(signal)) return;
    bind_event(d, signal);
    ULONGLONG now = query_now_us();
    if ((busy && KeReadStateEvent(signal)) || (d->HandshakeDueUs && now >= d->HandshakeDueUs))
        take_event(d, now);
    if (!busy && (d->PendingReasons || d->LegacyInitial)) {
        /* A broad busy subscription kept the consumer live while processing
         * was deferred. Preserve a racing completion for Take; a later edge
         * during the pull is caught by the next arm with our consumed seq. */
        if (d->BusyWait && TgGpuPlatformEventRetire(d->Platform, d->EventBridgeEpoch,
            d->EventGeneration, TgEventRewindow)) d->WaitArmed = FALSE;
        d->BusyWait = FALSE;
        KeSetEvent(signal, IO_NO_INCREMENT, FALSE);
        return;
    }
    if (!d->EventDriven) return;
    if (d->WaitArmed) {
        if (d->ReconnectDueUs && now >= d->ReconnectDueUs) backoff_reconnect(d, now);
        return;
    }
    if ((d->ReconnectDueUs > now && !d->EvtSeq) || d->LevelRetryDueUs > now) return;
    if (busy && !d->BridgeReady) return; /* never run a CREATE on the fence path */
    d->LevelRetryDueUs = 0;
    struct tg_gpu_platform_event in = {.abi=TG_GPU_EVENT_ABI, .size=sizeof(in),
        .epoch=d->EvtEpoch, .seq=d->EvtSeq, .temp_lo_c=INT32_MIN, .temp_hi_c=INT32_MAX};
    BOOLEAN broad = busy && d->PendingReasons && !d->ProviderDown;
    if (!broad) event_window(d, &in.temp_lo_c, &in.temp_hi_c);
    NTSTATUS status = TgGpuPlatformEventArm(d->Platform, &in, signal, d->EventBridgeEpoch,
        d->EventGeneration, !busy && !d->BridgeReady);
    now = query_now_us(); /* the bounded open can consume most of an interval */
    if (status != STATUS_SUCCESS) {
        event_failure(d, status, now);
        KeSetEvent(signal, IO_NO_INCREMENT, FALSE);
        return;
    }
    d->WaitArmed = TRUE;
    d->BusyWait = broad;
    if (!in.seq) {
        d->HandshakeDueUs = now + 1000000;
        d->ReconnectDueUs = 0;
        d->ClockRetryDueUs = now ? now : 1; /* also covers a handshake issued while busy */
        if (!busy) KeSetEvent(signal, IO_NO_INCREMENT, FALSE);
    }
}

static ULONGLONG earlier_due(ULONGLONG due, ULONGLONG other)
{
    return !due || (other && other < due) ? other : due;
}

PLARGE_INTEGER TgGpuDvfsWaitTimeout(const TG_GPU_DVFS *d, LARGE_INTEGER *storage)
{
    if (!d || !storage || !InterlockedCompareExchange((volatile LONG *)&d->Configured, 0, 0))
        return NULL;
    if (d->EventDriven) {
        ULONGLONG due = earlier_due(d->ReconnectDueUs, d->HandshakeDueUs);
        due = earlier_due(due, d->LevelRetryDueUs);
        due = earlier_due(due, d->DecayDueUs);
        due = earlier_due(due, d->ClockRetryDueUs);
        if (!d->ProviderDown && d->EvtSeq) {
            due = earlier_due(due, d->RetryDueUs);
            due = earlier_due(due, d->TelemetryPeriodUs ? d->TelemetryDueUs : 0);
        }
        if (!due) return NULL;
        ULONGLONG now = query_now_us();
        storage->QuadPart = -(LONGLONG)(due > now ? due - now : 1) * 10;
        return storage;
    }
    if (d->Mode == TgGpuDvfsHighOpt) {
        /* 200 ms idle holdoff / policy poll while HighOPT DVFS is active. */
        storage->QuadPart = -2000000LL;
        return storage;
    }
    if (d->PolicyBridgeSupported) {
        /* Lightweight 500 ms policy check when SwitchFan supports Power Modes. */
        storage->QuadPart = -5000000LL;
        return storage;
    }
    return NULL;
}

VOID TgGpuDvfsNoteServiceBegin(TG_GPU_DVFS *d)
{
    if (!d || !InterlockedCompareExchange(&d->Configured, 0, 0)) return;
    d->LastServiceStartUs = query_now_us();
}

VOID TgGpuDvfsNoteServiceComplete(TG_GPU_DVFS *d)
{
    ULONGLONG now;
    if (!d || !InterlockedCompareExchange(&d->Configured, 0, 0)) return;
    now = query_now_us();
    if (d->LastServiceStartUs && now > d->LastServiceStartUs &&
        (now - d->LastServiceStartUs) >= TG_DVFS_HEAVY_SLICE_US && d->BusyStreak < 16u)
        d->BusyStreak += 2u;
    d->LastBusyUs = now;
    if (d->EventDriven && d->AboveFloor) d->DecayDueUs = now + TG_DVFS_IDLE_HOLDOFF_US;
}

VOID TgGpuDvfsSetStablePower(TG_GPU_DVFS *d, BOOLEAN enabled)
{
    if (!d) return;
    (VOID)InterlockedExchange(&d->StablePowerRequested, enabled ? 1 : 0);
}

/* The idle/ownership predicate for a PLL step. Evaluated once before the
 * rail is raised, so a transition that cannot run does no PMIC I/O, and
 * again under DispatchGate, where it is authoritative. */
static BOOLEAN clock_window(const TG_GPU_HARDWARE *h, TG_GPU_WORK_QUEUE *q,
                            TG_GPU_CONTEXT_ENGINE *e, BOOLEAN *pending_arrived)
{
    KIRQL q_irql, e_irql;
    BOOLEAN quiescent;
    KeAcquireSpinLock(&q->Lock, &q_irql);
    KeAcquireSpinLock(&e->Lock, &e_irql);
    *pending_arrived = !IsListEmpty(&q->Pending);
    quiescent = h->Ready && h->Power.owned && h->Power.ready &&
                h->Clock.owned && h->Clock.running &&
                q->Engine == e && !q->Paused && NT_SUCCESS(q->Failure) &&
                !q->Servicing && !q->Current.Engine &&
                !e->Stopping && !e->RecoveryPending && !e->Resetting &&
                !e->Active && !e->Notification && !e->Channel.referenced;
    KeReleaseSpinLock(&e->Lock, e_irql);
    KeReleaseSpinLock(&q->Lock, q_irql);
    return quiescent;
}

static BOOLEAN hold_clock(const TG_GPU_DVFS *d, const TG_GPU_HARDWARE *h, BOOLEAN quiescent,
                          BOOLEAN pending_arrived, UINT32 want_khz, BOOLEAN local_only)
{
    return !quiescent || (pending_arrived && want_khz < h->Clock.target_khz &&
                          !d->ThermalThrottled && d->Mode == TgGpuDvfsHighOpt &&
                          !(local_only && h->Clock.target_khz > tg_gpu_clock_hiopt_freq_khz(d->SafeOpp)));
}

/* Stop, reset, suspend or a recovery request has closed this generation:
 * make no further platform request from this step. The backend joins this
 * worker before it powers the rail down, and the restart that reattaches
 * DVFS starts a new EMC generation. */
static BOOLEAN clock_closing(TG_GPU_DVFS *d, TG_GPU_WORK_QUEUE *q, TG_GPU_CONTEXT_ENGINE *e)
{
    KIRQL q_irql, e_irql;
    BOOLEAN closing;
    if (!InterlockedCompareExchange(&d->Configured, 0, 0)) return TRUE;
    KeAcquireSpinLock(&q->Lock, &q_irql);
    KeAcquireSpinLock(&e->Lock, &e_irql);
    closing = q->Paused || !NT_SUCCESS(q->Failure) ||
              e->Stopping || e->RecoveryPending || e->Resetting;
    KeReleaseSpinLock(&e->Lock, e_irql);
    KeReleaseSpinLock(&q->Lock, q_irql);
    return closing;
}

/* Publish a rate attempt; a closing generation answers no EMC vote. */
static NTSTATUS clock_result(TG_GPU_DVFS *d, TG_GPU_HARDWARE *h, ULONGLONG now,
                             enum tg_gpu_clock_result res, BOOLEAN local_only,
                             BOOLEAN closing, UINT32 idle_floor_khz, BOOLEAN stable)
{
    d->AboveFloor = !stable && d->Mode == TgGpuDvfsHighOpt && h->Clock.target_khz > idle_floor_khz;
    h->Status.target_khz = h->Clock.target_khz;
    h->Status.measured_khz = h->Clock.measured_khz;
    h->Status.rail_uv = h->Clock.rail_uv;
    h->Status.clock_result = res;
    if (res == TG_GPU_CLOCK_OK) {
        ++d->Transitions;
        if (!local_only && !closing) acknowledge_emc(d, h);
    } else if (h->Clock.running) {
        if (!local_only && !closing) reject_emc(d);
        ++d->Rollbacks;
        d->CooldownUntilUs = now + TG_DVFS_ROLLBACK_COOLDOWN_US;
        d->ClockRetryDueUs = d->CooldownUntilUs;
    } else if (!local_only && !closing) reject_emc(d);
    if (!closing && !d->EventDriven && InterlockedCompareExchange(&d->Configured, 0, 0))
        legacy_report(d, h, now);
    return h->Clock.running ? STATUS_SUCCESS : STATUS_DEVICE_DATA_ERROR;
}

static NTSTATUS step_clock(TG_GPU_HARDWARE *h, TG_GPU_WORK_QUEUE *q, BOOLEAN woke_for_work,
                           ULONGLONG now, BOOLEAN emc_pending, BOOLEAN hud_due)
{
    TG_GPU_DVFS *d = &h->Dvfs;
    TG_GPU_CONTEXT_ENGINE *e = q->Engine;
    struct tg_gpu_clock_transition transition = {0};
    KIRQL q_irql;
    LIST_ENTRY *link;
    UINT32 pending_depth = 0, want_khz, want_uv, idle_floor_khz = d->BootKhz;
    BOOLEAN busy_now, quiescent, pending_arrived, unchanged;
    BOOLEAN stable = InterlockedCompareExchange(&d->StablePowerRequested, 0, 0) != 0;
    BOOLEAN local_only = d->EventDriven && (d->ProviderDown || !d->EvtSeq);
    enum tg_gpu_clock_result res;
    NTSTATUS wait;
    KeAcquireSpinLock(&q->Lock, &q_irql);
    for (link = q->Pending.Flink; link != &q->Pending && pending_depth < 4u; link = link->Flink)
        ++pending_depth;
    busy_now = q->Current.Engine != NULL || pending_depth > 0 || woke_for_work;
    KeReleaseSpinLock(&q->Lock, q_irql);

    if (busy_now) {
        UINT32 add = pending_depth >= 2u ? 2u : 1u;
        if (now >= d->LastBusyUs && (now - d->LastBusyUs) <= TG_DVFS_BURST_WINDOW_US)
            d->BusyStreak = d->BusyStreak + add <= 16u ? d->BusyStreak + add : 16u;
        else
            d->BusyStreak = pending_depth >= 2u ? 3u : 1u;
        d->LastBusyUs = now;
    } else if (now >= d->LastBusyUs && (now - d->LastBusyUs) >= TG_DVFS_IDLE_HOLDOFF_US) {
        d->BusyStreak = 0;
    }

    if (d->Mode == TgGpuDvfsFixed || stable) {
        want_khz = d->BootKhz;
        want_uv = d->BootUv;
    } else {
        UINT32 eff_max = d->MaxOpp;
        UINT32 eff_min, cur_opp, next_opp;
        if (!d->TempValid && eff_max > d->SafeOpp)
            eff_max = d->SafeOpp;
        while (eff_max && tg_gpu_clock_hiopt_uv(h->Clock.gpu_speedo,
               tg_gpu_clock_hiopt_freq_khz(eff_max), d->ThermalRange, d->EmcKhz) == UINT32_MAX)
            --eff_max;
        if (d->ThermalThrottled)
            eff_max = d->MinOpp <= eff_max ? d->MinOpp : eff_max;
        eff_min = d->MinOpp <= eff_max ? d->MinOpp : eff_max;
        idle_floor_khz = tg_gpu_clock_hiopt_freq_khz(eff_min);
        cur_opp = tg_gpu_clock_hiopt_index(h->Clock.target_khz);
        if (cur_opp == UINT32_MAX) cur_opp = d->SafeOpp;
        next_opp = cur_opp;
        if (d->ThermalThrottled) {
            next_opp = eff_min;
        } else if (busy_now) {
            UINT32 boost = d->SafeOpp < eff_max ? d->SafeOpp : eff_max;
            if (boost < eff_min) boost = eff_min;
            if (cur_opp < boost)
                next_opp = boost;
            else if (d->BusyStreak >= 3u && cur_opp < eff_max)
                next_opp = cur_opp + 2u <= eff_max ? cur_opp + 2u : eff_max;
        } else if (now >= d->LastBusyUs && (now - d->LastBusyUs) >= TG_DVFS_IDLE_HOLDOFF_US) {
            if (cur_opp > eff_min)
                next_opp = cur_opp > eff_min + 3u ? cur_opp - 3u : eff_min;
        }
        if (next_opp < eff_min) next_opp = eff_min;
        if (next_opp > eff_max) next_opp = eff_max;
        want_khz = tg_gpu_clock_hiopt_freq_khz(next_opp);
        want_uv = tg_gpu_clock_hiopt_uv(h->Clock.gpu_speedo, want_khz, d->ThermalRange, d->EmcKhz);
        if (want_uv == UINT32_MAX) {
            idle_floor_khz = d->BootKhz;
            want_khz = d->BootKhz;
            want_uv = d->BootUv;
        }
    }

    if (want_uv < d->EmcFloorUv) want_uv = d->EmcFloorUv;
    if (local_only) {
        /* Keep the confirmed rail (including retained EMC guards). At equal
         * voltage set_rate only programs/verifies the local PLL, even on
         * rollback. No frequency increase or provider access is permitted. */
        UINT32 safe_khz = tg_gpu_clock_hiopt_freq_khz(d->SafeOpp);
        if (want_khz > safe_khz) want_khz = safe_khz;
        if (want_khz > h->Clock.target_khz) want_khz = h->Clock.target_khz;
        want_uv = h->Clock.rail_uv;
    }
    unchanged = want_khz == h->Clock.target_khz && want_uv == h->Clock.rail_uv;
    d->AboveFloor = !stable && d->Mode == TgGpuDvfsHighOpt && h->Clock.target_khz > idle_floor_khz;
    d->ClockRetryDueUs = 0;
    if (unchanged && !emc_pending &&
        (d->EventDriven ? !hud_due : (now - d->LastReportUs) < TG_DVFS_HEARTBEAT_US))
        return STATUS_SUCCESS;
    if (!unchanged && !emc_pending && now < d->CooldownUntilUs && !d->ThermalThrottled && d->Mode == TgGpuDvfsHighOpt) {
        d->ClockRetryDueUs = d->CooldownUntilUs;
        return STATUS_SUCCESS;
    }

    /* No PMIC transaction runs under DispatchGate. Each may wait the
     * platform's one-second IRP budget, while submission, NVDEC stop and the
     * reset backend each give up on this gate after one second: a slow
     * regulator write here dropped a submission into recovery and then left
     * the reset BUSY. Raise the rail before the gate, program and verify the
     * PLL under it, then lower the rail and answer EMC after releasing it. */
    if (!unchanged) {
        BOOLEAN early_pending;
        BOOLEAN early_quiescent = clock_window(h, q, e, &early_pending);
        if (hold_clock(d, h, early_quiescent, early_pending, want_khz, local_only)) {
            if (!emc_pending) d->ClockRetryDueUs = now + TG_DVFS_IDLE_HOLDOFF_US;
            return STATUS_SUCCESS;
        }
        /* Reset closes admission before it pauses the queue. A platform
         * poll or policy calculation may have outlived the initial check. */
        if (!InterlockedCompareExchange(&d->Configured, 0, 0)) return STATUS_SUCCESS;
        res = tg_gpu_clock_begin_rate(&h->Io, &h->Power, want_khz, want_uv, &h->Clock, &transition);
        h->Status.rail_uv = h->Clock.rail_uv;
        if (res != TG_GPU_CLOCK_OK)
            return clock_result(d, h, now, res, local_only, clock_closing(d, q, e),
                                idle_floor_khz, stable);
    }

    wait = TgGpuWaitForGate(&q->DispatchGate,&q->Stop);
    if (wait != STATUS_SUCCESS) {
        /* Another bounded owner (an NVDEC frame, dock, admission) is not a
         * clock failure: retry as for a busy engine instead of ending the
         * worker and requesting recovery. A rail raised above stays at a
         * voltage safe for the unchanged PLL. Stop and a broken gate remain. */
        if (wait == STATUS_IO_TIMEOUT) {
            if (!unchanged && !emc_pending) d->ClockRetryDueUs = now + TG_DVFS_IDLE_HOLDOFF_US;
            return STATUS_SUCCESS;
        }
        return NT_SUCCESS(wait) ? STATUS_SUCCESS : wait;
    }
    if (!InterlockedCompareExchange(&d->Configured, 0, 0)) {
        (VOID)KeReleaseMutex(&q->DispatchGate, FALSE);
        return STATUS_SUCCESS;
    }

    quiescent = clock_window(h, q, e, &pending_arrived);
    if (hold_clock(d, h, quiescent, pending_arrived, want_khz, local_only)) {
        if (!unchanged && !emc_pending) d->ClockRetryDueUs = now + TG_DVFS_IDLE_HOLDOFF_US;
        (VOID)KeReleaseMutex(&q->DispatchGate, FALSE);
        return STATUS_SUCCESS;
    }

    if (unchanged) {
        /* GPCCLK measurement temporarily overrides slowdown. Do it only at
         * the same idle/ownership boundary as rate changes, never in flight.
         * A telemetry failure is unavailable data, not a new clock transition. */
        res = tg_gpu_clock_measure(&h->Io, &h->Clock);
        if (res != TG_GPU_CLOCK_OK) h->Clock.measured_khz = 0;
        h->Status.measured_khz = h->Clock.measured_khz;
        (VOID)KeReleaseMutex(&q->DispatchGate, FALSE);
        if (!clock_closing(d, q, e)) {
            if (res != TG_GPU_CLOCK_OK) reject_emc(d);
            else acknowledge_emc(d, h);
            if (!d->EventDriven && !clock_closing(d, q, e)) legacy_report(d, h, now);
        }
        return STATUS_SUCCESS;
    }

    res = tg_gpu_clock_program_rate(&h->Io, &h->Power, &h->Clock, &transition);
    (VOID)KeReleaseMutex(&q->DispatchGate, FALSE);
    /* A generation closed during the PLL step keeps the higher rail: it is
     * safe for the lower clock and the backend powers it down after joining
     * this worker. */
    BOOLEAN closing = clock_closing(d, q, e);
    if (res == TG_GPU_CLOCK_OK && !closing) {
        res = tg_gpu_clock_finish_rate(&h->Io, &h->Power, &h->Clock, &transition);
        /* V-down may have waited for a PMIC write and readback. Never use
         * the pre-I/O snapshot to start another request after teardown. */
        closing = clock_closing(d, q, e);
    }
    return clock_result(d, h, now, res, local_only, closing, idle_floor_khz, stable);
}

NTSTATUS TgGpuDvfsStep(TG_GPU_HARDWARE *h, TG_GPU_WORK_QUEUE *q, BOOLEAN woke_for_work)
{
    PAGED_CODE();
    if (!h || !q) return STATUS_INVALID_PARAMETER;
    TG_GPU_DVFS *d = &h->Dvfs;
    if (!InterlockedCompareExchange(&d->Configured, 0, 0)) {
        if (d->WorkerSignal) KeClearEvent(d->WorkerSignal);
        return STATUS_SUCCESS;
    }
    ULONGLONG now = query_now_us();
    UINT32 prior_vote = d->EmcVoteWord, prior_rail = h->Clock.rail_uv;
    if (d->WorkerSignal) {
        bind_event(d, d->WorkerSignal);
        take_event(d, now);
    }
    if (!q->Engine || !h->Ready) return STATUS_SUCCESS;
    if (!d->EventDriven) {
        if (d->LegacyInitial) {
            d->LegacyInitial = FALSE;
            (VOID)poll_platform_state(d, now, TRUE);
            legacy_report(d, h, now);
        }
        if (d->Mode == TgGpuDvfsFixed && !InterlockedCompareExchange(&d->StablePowerRequested, 0, 0) &&
            d->EmcVoteWord == d->EmcAckWord && h->Clock.target_khz == d->BootKhz &&
            h->Clock.rail_uv == d->BootUv &&
            (!d->PolicyBridgeSupported || (now - d->LastPollUs) < TG_DVFS_POLL_INTERVAL_US))
            return STATUS_SUCCESS;
        if (!d->LastPollUs || (now - d->LastPollUs) >= TG_DVFS_POLL_INTERVAL_US)
            (VOID)poll_platform_state(d, now, FALSE);
        return step_clock(h, q, woke_for_work, now, d->EmcVoteWord != d->EmcAckWord, FALSE);
    }
    UINT32 reasons = d->PendingReasons;
    d->PendingReasons = 0;
    if (reasons && !d->ProviderDown) {
        BOOLEAN initial = (reasons & (TG_GPU_EVT_RESYNC | TG_GPU_EVT_PROVIDER_UP)) != 0;
        int32_t old_lo, old_hi;
        event_window(d, &old_lo, &old_hi);
        NTSTATUS pulled = poll_platform_state(d, now, initial || (reasons & TG_GPU_EVT_THERMAL));
        if (!NT_SUCCESS(pulled)) {
            event_failure(d, pulled, query_now_us());
            if (!d->EventDriven) {
                KeSetEvent(d->WorkerSignal, IO_NO_INCREMENT, FALSE);
                return STATUS_SUCCESS;
            }
        } else {
            d->ReconnectUs = 0;
            d->ReconnectDueUs = 0;
            if (d->LevelCompletion) {
                int32_t lo, hi;
                event_window(d, &lo, &hi);
                /* Compare authoritative windows, not two samples from
                 * different instants. Pace repeated same-window completions. */
                if (lo == old_lo && hi == old_hi) d->LevelRetryDueUs = now + TG_DVFS_POLL_INTERVAL_US;
            }
            if (initial) d->AbiReported = FALSE;
            if (!d->AbiReported) report_abi(d);
        }
    }
    d->LevelCompletion = FALSE;
    BOOLEAN local_only = d->ProviderDown || !d->EvtSeq;
    if (local_only) {
        d->TempValid = FALSE;
        d->ThermalRange = 0;
    }
    BOOLEAN emc_pending = !local_only && d->EmcVoteWord != d->EmcAckWord;
    BOOLEAN new_vote = d->EmcVoteWord != prior_vote;
    BOOLEAN retry = d->RetryDueUs && now >= d->RetryDueUs;
    BOOLEAN hud_due = !local_only && d->TelemetryPeriodUs && now >= d->TelemetryDueUs;
    if (!local_only && !reasons && retry && d->EmcFailureReportPending) report_emc_failure(d);
    NTSTATUS status = step_clock(h, q, woke_for_work, now,
        emc_pending && (new_vote || !d->RetryDueUs || retry), hud_due);
    if (!InterlockedCompareExchange(&d->Configured, 0, 0)) return status;
    if (!d->AboveFloor) d->DecayDueUs = 0;
    else if (!d->DecayDueUs || d->DecayDueUs <= now || woke_for_work)
        d->DecayDueUs = now + TG_DVFS_IDLE_HOLDOFF_US;
    if (local_only) return status;

    if (d->EmcVoteWord != d->EmcAckWord || d->EmcFailureReportPending) {
        if (!d->RetryDueUs || new_vote || retry) {
            d->RetryUs = !d->RetryDueUs || new_vote ? 20000 :
                (d->RetryUs < 250000 ? d->RetryUs * 2 : 500000);
            d->RetryDueUs = now + d->RetryUs;
        }
    } else d->RetryDueUs = 0;
    if (hud_due) d->TelemetryDueUs = now + d->TelemetryPeriodUs;
    if (hud_due || (reasons & TG_GPU_EVT_RAIL) || prior_rail != h->Clock.rail_uv)
        sample_rail(d, h);
    report_state(d, h);
    return status;
}
