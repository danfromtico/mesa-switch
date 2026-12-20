/* SPDX-License-Identifier: MIT */
/* Host control for the KMD's ordinary-allocation admission and NVK's view of
 * it; see test_memory_admission.py. Production code arrives as fragments of
 * allocation.c, query.c, adapter.c and NVK's kmt_native.c. Everything defined
 * here is a substitute for a WDK/SDK type or kernel routine, or scaffolding.
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef TG_EXPECT_BASELINE
#define TG_EXPECT_BASELINE 0
#endif

static unsigned failures;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
    ++failures; } } while (0)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FATAL %s:%d: %s\n", __FILE__, __LINE__, #x); \
    exit(1); } } while (0)
#define MIB (UINT64_C(1) << 20)

/* ---- NT substitutes ---- */
typedef void VOID;
typedef void *PVOID, *HANDLE;
typedef uint8_t UCHAR, BOOLEAN, KIRQL;
typedef uint32_t UINT, ULONG;
typedef int32_t LONG, NTSTATUS;
typedef uint64_t UINT64;
typedef size_t SIZE_T;
#define APIENTRY
#define TRUE 1
#define FALSE 0
#define C_ASSERT(e) _Static_assert(e, #e)
#define NT_SUCCESS(s) ((NTSTATUS)(s) >= 0)
#define PAGE_SIZE 4096u
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011u)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000Du)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xC0000001u)
#define STATUS_NO_MEMORY ((NTSTATUS)0xC0000017u)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009Au)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xC0000184u)
#define STATUS_BUFFER_TOO_SMALL ((NTSTATUS)0xC0000023u)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xC00000A3u)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBu)
#define STATUS_GRAPHICS_DRIVER_MISMATCH ((NTSTATUS)0xC01E0009u)
#define STATUS_GRAPHICS_NO_VIDEO_MEMORY ((NTSTATUS)0xC01E0100u)
#define POOL_FLAG_NON_PAGED UINT64_C(0x40)
#define RtlZeroMemory(d, n) memset((d), 0, (n))
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))

typedef struct { pthread_mutex_t mutex; atomic_int held; } KSPIN_LOCK;
typedef struct { atomic_int signaled; } KEVENT, *PKEVENT, *PRKEVENT;
typedef struct { ULONG LowPart; LONG HighPart; } LUID;
typedef union { struct { ULONG LowPart; LONG HighPart; }; int64_t QuadPart; } LARGE_INTEGER, PHYSICAL_ADDRESS;
typedef struct { PHYSICAL_ADDRESS BaseAddress; LARGE_INTEGER NumberOfBytes; }
    PHYSICAL_MEMORY_RANGE, *PPHYSICAL_MEMORY_RANGE;
typedef wchar_t WCHAR;
typedef struct { uint16_t Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING, *PUNICODE_STRING;
typedef struct { int unused; } DXGKRNL_INTERFACE;
#define PAGED_CODE() ((void)0)

/* ---- the production ABI and policy headers ---- */
#include "allocation_abi.h"
#include "adapter_abi.h"
#include "nvdec_abi.h"
#include "display_abi.h"
#include "t214_dc.h"
#include "t214_resources.h"
#include "../core/gm20b_mmu.h"
#include "segment_constants.h"
#if !TG_EXPECT_BASELINE
#include "memory_abi.h"
#include "memory_budget.h"
#include "memory_policy.h"
#endif

/* ---- WDK display types: only the members the fragments touch ---- */
typedef enum {
    D3DDDIFMT_UNKNOWN = 0, D3DDDIFMT_A8R8G8B8 = 21, D3DDDIFMT_X8R8G8B8 = 22,
    D3DDDIFMT_A2B10G10R10 = 31, D3DDDIFMT_A8B8G8R8 = 32, D3DDDIFMT_X8B8G8R8 = 33,
    D3DDDIFMT_A2R10G10B10 = 35, D3DDDIFMT_A16B16G16R16F = 113,
} D3DDDIFORMAT;
enum { D3DDDI_ROTATION_IDENTITY = 1, D3DDDI_ROTATION_90, D3DDDI_ROTATION_180, D3DDDI_ROTATION_270 };
#define D3DDDI_ALLOCATIONPRIORITY_NORMAL 0x28000000u
typedef union {
    struct { UINT SegmentId0 : 5, Direction0 : 1, Rest : 26; };
    UINT Value;
} DXGK_SEGMENTPREFERENCE;
typedef union {
    struct {
        UINT CpuVisible : 1, PermanentSysMem : 1, Cached : 1, Protected : 1, ExistingSysMem : 1,
            ExistingKernelSysMem : 1, FromEndOfSegment : 1, DisableLargePageMapping : 1,
            Overlay : 1, Capture : 1, CreateInVpr : 1, Reserved00 : 1, DriverManagedAlignment : 1,
            CpuVisibleOnDemand : 1, MapApertureCpuVisible : 1, AccessedPhysically : 1, Rest : 16;
    };
    UINT Value;
} DXGK_ALLOCATIONINFOFLAGS_WDDM2_0;
typedef struct {
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize, Alignment;
    SIZE_T Size;
    DXGK_SEGMENTPREFERENCE PreferredSegment;
    UINT SupportedReadSegmentSet, SupportedWriteSegmentSet;
    HANDLE hAllocation;
    DXGK_ALLOCATIONINFOFLAGS_WDDM2_0 FlagsWddm2;
    UINT AllocationPriority;
} DXGK_ALLOCATIONINFO;
typedef struct { UINT Resource : 1, Reserved : 31; } DXGK_CREATEALLOCATIONFLAGS;
typedef struct {
    const VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize, NumAllocations;
    DXGK_ALLOCATIONINFO *pAllocationInfo;
    HANDLE hResource;
    DXGK_CREATEALLOCATIONFLAGS Flags;
} DXGKARG_CREATEALLOCATION;
typedef struct { UINT DestroyResource : 1, Reserved : 31; } DXGK_DESTROYALLOCATIONFLAGS;
typedef struct {
    UINT NumAllocations;
    const HANDLE *pAllocationList;
    HANDLE hResource;
    DXGK_DESTROYALLOCATIONFLAGS Flags;
} DXGKARG_DESTROYALLOCATION;
typedef enum { DXGKQAITYPE_UMDRIVERPRIVATE = 0, DXGKQAITYPE_OTHER = 1 } DXGK_QUERYADAPTERINFOTYPE;
typedef struct {
    DXGK_QUERYADAPTERINFOTYPE Type;
    VOID *pInputData;
    UINT InputDataSize;
    VOID *pOutputData;
    UINT OutputDataSize;
} DXGKARG_QUERYADAPTERINFO;

/* ---- the KMD objects the fragments use ---- */
typedef struct _TG_GPU_DEVICE TG_GPU_DEVICE;
typedef struct tg_gpu_primary_allocation_request TG_GPU_PRIMARY_ALLOCATION_REQUEST;
typedef struct tg_gpu_linear_allocation_request TG_GPU_LINEAR_ALLOCATION_REQUEST;
typedef struct { HANDLE Handle; PVOID CpuAddress; UINT64 SystemPhysicalAddress; SIZE_T Bytes; } TG_GPU_PRIVATE_MEMORY;
typedef struct { TG_GPU_PRIVATE_MEMORY Memory, Scanout; UINT SegmentId; } TG_GPU_TABLE_SEGMENT;
typedef struct _TG_GPU_CONTEXT_ENGINE {
    KSPIN_LOCK Lock;
    BOOLEAN Stopping;
    TG_GPU_TABLE_SEGMENT *Tables;
    BOOLEAN DockScanout;
    UINT Creating, AllocationCount, ResourceCount;
    UINT64 AllocationBytes;
    UINT64 WorkingSetBytes, PhysicalMemoryBytes;
    PKEVENT LowMemory;
    LUID AdapterLuid;
    ULONG GpuChipset;
    BOOLEAN AdapterIdentityReady, PagingOnly;
    struct tg_nvdec_resource_info NvdecInfo;
    struct tg_nvdec_client_info NvdecClients;
} TG_GPU_CONTEXT_ENGINE;

/* StartDevice's view: the adapter owns the table segment the engine uses. */
typedef struct { struct { DXGKRNL_INTERFACE Dxgk; } Engine; TG_GPU_TABLE_SEGMENT Tables; } TG_GPU_ADAPTER;
static TG_GPU_ADAPTER start;
static TG_GPU_CONTEXT_ENGINE engine = { .Lock = { PTHREAD_MUTEX_INITIALIZER, 0 } };
static KEVENT low_event;

/* Lock observation: every engine-lock hold that grew the charge is checked
 * against the ceiling and, if it read a signaled low-memory event, the floor. */
static struct {
    bool armed;
    UINT64 ceiling, floor, charge_at_acquire;
    int low_read; /* -1: no read during this hold */
    unsigned reads, over_ceiling, over_floor;
} watch;

static void KeAcquireSpinLock(KSPIN_LOCK *lock, KIRQL *irql)
{
    pthread_mutex_lock(&lock->mutex);
    REQUIRE(!atomic_exchange(&lock->held, 1));
    *irql = 2;
    if (lock == &engine.Lock) {
        watch.charge_at_acquire = engine.AllocationBytes;
        watch.low_read = -1;
    }
}
static void KeReleaseSpinLock(KSPIN_LOCK *lock, KIRQL irql)
{
    REQUIRE(irql == 2 && atomic_load(&lock->held));
    if (lock == &engine.Lock && watch.armed && engine.AllocationBytes > watch.charge_at_acquire) {
        if (engine.AllocationBytes > watch.ceiling)
            ++watch.over_ceiling;
        if (watch.low_read == 1 && engine.AllocationBytes > watch.floor)
            ++watch.over_floor;
    }
    atomic_store(&lock->held, 0);
    pthread_mutex_unlock(&lock->mutex);
}
__attribute__((unused)) static LONG KeReadStateEvent(PRKEVENT event)
{
    /* Only under the engine lock: admission and its trailer snapshot. */
    REQUIRE(event && atomic_load(&engine.Lock.held));
    const int value = atomic_load(&event->signaled);
    watch.low_read = value;
    ++watch.reads;
    return value;
}

/* Pool with deterministic and random failure injection. */
static atomic_long pool_live;
static atomic_int pool_fail_in = -1;   /* fail the Nth next call (1 = next) */
static _Thread_local unsigned pool_random_fail; /* 0 off, else 1 in N per call */
static _Thread_local uint32_t rng = 0x9e3779b9u;
static uint32_t next_random(void)
{
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng;
}
static PVOID ExAllocatePool2(UINT64 flags, SIZE_T bytes, ULONG tag)
{
    REQUIRE(flags == POOL_FLAG_NON_PAGED && tag == 0x41674754u && bytes);
    int countdown = atomic_load(&pool_fail_in);
    while (countdown > 0 && !atomic_compare_exchange_weak(&pool_fail_in, &countdown, countdown - 1))
        ;
    if (countdown == 1)
        return NULL;
    if (pool_random_fail && next_random() % pool_random_fail == 0)
        return NULL;
    PVOID p = calloc(1, bytes);
    REQUIRE(p);
    atomic_fetch_add(&pool_live, 1);
    return p;
}
static VOID ExFreePoolWithTag(PVOID p, ULONG tag)
{
    REQUIRE(p && tag == 0x41674754u);
    free(p);
    REQUIRE(atomic_fetch_sub(&pool_live, 1) > 0);
}

#if !TG_EXPECT_BASELINE
/* ---- the kernel side of StartDevice's memory policy ---- */
/* A routine production stops calling must fail a check, not the build. */
#define UNUSED_OK __attribute__((unused))
static struct {
    PHYSICAL_MEMORY_RANGE ranges[4]; /* zero-terminated */
    bool no_ranges, event_fails;
    PPHYSICAL_MEMORY_RANGE live;
    unsigned range_calls, range_frees, event_opens, handles, creates;
    long refs; /* references on low_event, the handle's included */
    NTSTATUS create_fail[2];
    SIZE_T create_bytes[2];
} kernel;
static void kernel_reset(UINT64 physical, bool event_fails)
{
    REQUIRE(!kernel.live && !kernel.refs && !kernel.handles);
    memset(&kernel, 0, sizeof(kernel));
    kernel.event_fails = event_fails;
    kernel.no_ranges = !physical;
    /* Two ranges, as with RAM below and above 4 GiB. */
    kernel.ranges[0] = (PHYSICAL_MEMORY_RANGE){ { .QuadPart = 0x80000000 }, { .QuadPart = (int64_t)(physical / 2) } };
    kernel.ranges[1] = (PHYSICAL_MEMORY_RANGE){ { .QuadPart = 0x100000000 },
                                                { .QuadPart = (int64_t)(physical - physical / 2) } };
}
UNUSED_OK static PPHYSICAL_MEMORY_RANGE MmGetPhysicalMemoryRanges(void)
{
    ++kernel.range_calls;
    if (kernel.no_ranges)
        return NULL;
    REQUIRE(!kernel.live && (kernel.live = calloc(5, sizeof(PHYSICAL_MEMORY_RANGE))));
    memcpy(kernel.live, kernel.ranges, sizeof(kernel.ranges));
    return kernel.live;
}
UNUSED_OK static void ExFreePool(PVOID p)
{
    REQUIRE(p && p == kernel.live);
    free(p);
    kernel.live = NULL;
    ++kernel.range_frees;
}
UNUSED_OK static void RtlInitUnicodeString(UNICODE_STRING *s, const WCHAR *source)
{
    s->Buffer = (WCHAR *)source;
    s->Length = (uint16_t)(wcslen(source) * sizeof(WCHAR));
    s->MaximumLength = (uint16_t)(s->Length + sizeof(WCHAR));
}
#define LOW_MEMORY_HANDLE ((HANDLE)(uintptr_t)0x80000124u)
UNUSED_OK static PKEVENT IoCreateNotificationEvent(PUNICODE_STRING name, HANDLE *handle)
{
    REQUIRE(name && handle && !wcscmp(name->Buffer, L"\\KernelObjects\\LowMemoryCondition") &&
            name->Length == wcslen(name->Buffer) * sizeof(WCHAR));
    ++kernel.event_opens;
    if (kernel.event_fails)
        return NULL;
    /* The handle holds the only reference; the pointer is not referenced. */
    REQUIRE(!kernel.handles++);
    ++kernel.refs;
    *handle = LOW_MEMORY_HANDLE;
    return &low_event;
}
UNUSED_OK static intptr_t ObfReferenceObject(PVOID object)
{
    REQUIRE(object == &low_event && kernel.refs > 0);
    return ++kernel.refs;
}
UNUSED_OK static intptr_t ObfDereferenceObject(PVOID object)
{
    REQUIRE(object == &low_event && kernel.refs > 0);
    return --kernel.refs;
}
UNUSED_OK static NTSTATUS ZwClose(HANDLE handle)
{
    REQUIRE(handle == LOW_MEMORY_HANDLE && kernel.handles == 1 && kernel.refs > 0);
    --kernel.handles;
    --kernel.refs;
    return STATUS_SUCCESS;
}
static NTSTATUS TgGpuCreateTableSegment(const DXGKRNL_INTERFACE *dxgk, UINT segment, SIZE_T bytes,
                                        TG_GPU_TABLE_SEGMENT *tables)
{
    REQUIRE(dxgk == &start.Engine.Dxgk && tables == &start.Tables && kernel.creates < 2);
    /* table_segment.c's own argument and state checks. */
    if (!segment || segment > 31 || !bytes || bytes % TG_GPU_TABLE_BYTES)
        return STATUS_INVALID_PARAMETER;
    if (tables->Memory.Handle || tables->SegmentId)
        return STATUS_INVALID_DEVICE_STATE;
    kernel.create_bytes[kernel.creates] = bytes;
    const NTSTATUS fail = kernel.create_fail[kernel.creates++];
    if (fail)
        return fail;
    tables->Memory = (TG_GPU_PRIVATE_MEMORY){ (HANDLE)0x100, NULL, 0x92000000, bytes };
    tables->SegmentId = segment;
    return STATUS_SUCCESS;
}
#include TG_ADAPTER_POLICY_FRAGMENT
#endif

/* ---- production fragments ---- */
#include TG_ALLOCATION_FRAGMENT
#include TG_DESTROY_FRAGMENT
#include TG_BUFFERS_FRAGMENT

static NTSTATUS
kmd_private(TG_GPU_CONTEXT_ENGINE *e, const DXGKARG_QUERYADAPTERINFO *a)
{
    NTSTATUS status;
    switch (a->Type) {
#include TG_QUERY_CASE_FRAGMENT
    default:
        return STATUS_NOT_SUPPORTED;
    }
}
#ifdef TG_LEGACY_QUERY_CASE_FRAGMENT
static NTSTATUS
legacy_kmd_private(TG_GPU_CONTEXT_ENGINE *e, const DXGKARG_QUERYADAPTERINFO *a)
{
    NTSTATUS status;
    switch (a->Type) {
#include TG_LEGACY_QUERY_CASE_FRAGMENT
    default:
        return STATUS_NOT_SUPPORTED;
    }
}
#endif

/* ---- scaffolding ---- */
#define DIRECT_FLIP ((UINT64)TG_GPU_DIRECT_FLIP_SEGMENT_BYTES)
#define FALLBACK ((UINT64)TG_GPU_SCANOUT_SEGMENT_BYTES)
#define GIB (UINT64_C(1) << 30)
#if TG_EXPECT_BASELINE
#define EXPECT(fixed, baseline) (baseline)
static UINT64 legacy_limit(UINT64 scanout) { return TG_GPU_MEMORY_BUDGET_BYTES - scanout; }
#else
#define EXPECT(fixed, baseline) (fixed)
static UINT64 legacy_limit(UINT64 scanout) { return tg_gpu_ordinary_floor(scanout); }
#endif

/* What StopDevice does to the memory policy and the table segment. */
static void stop_device(void)
{
#if !TG_EXPECT_BASELINE
    close_memory_policy(&engine);
    REQUIRE(!engine.LowMemory && !engine.WorkingSetBytes && !kernel.refs && !kernel.handles);
#endif
    memset(&start.Tables, 0, sizeof(start.Tables));
}

/* The state StartDevice publishes for this RAM, then the panel's scanout.
 * `guard` is whether the low-memory event opens. The old start path always
 * reserved 128 tables and published nothing else. */
static void arrange(UINT64 scanout, UINT64 physical, bool guard)
{
    REQUIRE(!engine.AllocationBytes && !engine.AllocationCount && !engine.Creating &&
            !atomic_load(&pool_live));
    stop_device();
#if TG_EXPECT_BASELINE
    (void)physical;
    (void)guard;
    start.Tables.Memory = (TG_GPU_PRIVATE_MEMORY){ (HANDLE)0x100, NULL, 0x92000000, TG_GPU_ADAPTER_TABLE_BYTES };
    start.Tables.SegmentId = TG_GPU_EXPLICIT_TABLE_SEGMENT;
#else
    UINT64 working_set;
    PKEVENT low;
    kernel_reset(physical, !guard);
    const UINT64 seen = physical_memory();
    REQUIRE(seen == physical);
    REQUIRE(reserve_tables(&start, seen, &working_set, &low) == STATUS_SUCCESS);
    publish_memory_policy(&engine, seen, working_set, low);
#endif
    start.Tables.Scanout = (TG_GPU_PRIVATE_MEMORY){ scanout ? (HANDLE)0x200 : NULL, NULL, 0x9a000000,
                                                    (SIZE_T)scanout };
    engine.Tables = &start.Tables;
    engine.Stopping = FALSE;
    engine.DockScanout = FALSE;
    atomic_store(&low_event.signaled, 0);
    engine.GpuChipset = 0x12e;
    engine.AdapterIdentityReady = TRUE;
    engine.AdapterLuid = (LUID){ 0x89abcdef, 0x1234 };
    engine.PagingOnly = FALSE;
    engine.NvdecInfo = (struct tg_nvdec_resource_info){ .version = TG_NVDEC_QUERY_ABI, .size = 64,
        .flags = 7, .resource_mask = 0x1ff };
    engine.NvdecClients = (struct tg_nvdec_client_info){ .version = TG_NVDEC_CLIENT_QUERY_ABI,
        .size = 40, .mc_flush = 0x100 };
}

static NTSTATUS
create(const UINT64 *sizes, UINT count, HANDLE *out)
{
    struct tg_gpu_allocation_request request[8];
    DXGK_ALLOCATIONINFO info[8];
    REQUIRE(count && count <= 8);
    memset(info, 0, sizeof(info));
    for (UINT i = 0; i < count; ++i) {
        request[i] = (struct tg_gpu_allocation_request){ TG_GPU_ALLOCATION_ABI,
            TG_GPU_ALLOCATION_CPU_VISIBLE, sizes[i] };
        info[i].pPrivateDriverData = &request[i];
        info[i].PrivateDriverDataSize = sizeof(request[i]);
    }
    DXGKARG_CREATEALLOCATION args = { .NumAllocations = count, .pAllocationInfo = info };
    const NTSTATUS status = TgGpuDdiCreateAllocation(&engine, &args);
    for (UINT i = 0; i < count; ++i) {
        out[i] = info[i].hAllocation;
        if (NT_SUCCESS(status))
            REQUIRE(out[i] && info[i].Size == ((sizes[i] + 4095) & ~UINT64_C(4095)) &&
                    info[i].PreferredSegment.SegmentId0 == TG_GPU_PAGING_APERTURE_SEGMENT &&
                    !info[i].FlagsWddm2.AccessedPhysically);
        else
            REQUIRE(!out[i]);
    }
    return status;
}
static NTSTATUS create_one(UINT64 bytes, HANDLE *out) { return create(&bytes, 1, out); }
static void destroy(HANDLE *handles, UINT count)
{
    DXGKARG_DESTROYALLOCATION args = { .NumAllocations = count, .pAllocationList = handles };
    REQUIRE(TgGpuDdiDestroyAllocation(&engine, &args) == STATUS_SUCCESS);
    memset(handles, 0, count * sizeof(*handles));
}

/* Allocate `chunk` until the first rejection; return how many fitted. */
static unsigned fill(UINT64 chunk, HANDLE *held, unsigned capacity, NTSTATUS *rejected)
{
    unsigned n = 0;
    for (; n < capacity; ++n) {
        const NTSTATUS status = create_one(chunk, &held[n]);
        if (!NT_SUCCESS(status)) {
            *rejected = status;
            return n;
        }
    }
    *rejected = STATUS_SUCCESS;
    return n;
}

/* ---- old against new: the same requests, the same published state ---- */
static void test_capacity(void)
{
    static HANDLE held[160];
    HANDLE dwm = NULL, big = NULL;
    NTSTATUS rejected;
    const UINT64 ram = 4 * GIB;
    /* DirectFlip scanout, 4 GiB of RAM, 160 MiB already charged by DWM and
     * the shell (an input, not a measurement). */
    arrange(DIRECT_FLIP, ram, true);
    REQUIRE(create_one(160 * MIB, &dwm) == STATUS_SUCCESS);
    const NTSTATUS large = create_one(400 * MIB, &big);
    CHECK(large == EXPECT(STATUS_SUCCESS, STATUS_GRAPHICS_NO_VIDEO_MEMORY));
    CHECK(engine.AllocationBytes == EXPECT(560, 160) * MIB);
    const unsigned chunks = fill(32 * MIB, held, 160, &rejected);
    CHECK(rejected == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    CHECK(chunks == EXPECT(38u, 4u));
    printf("%s: DirectFlip, 4 GiB RAM, 160 MiB held: 400 MiB %s, then %u x 32 MiB, "
           "charge %llu MiB, limit %llu MiB\n", TG_EXPECT_BASELINE ? "baseline" : "fixed",
           NT_SUCCESS(large) ? "admitted" : "rejected", chunks,
           (unsigned long long)(engine.AllocationBytes / MIB),
           (unsigned long long)(EXPECT(1784, 312)));
#if !TG_EXPECT_BASELINE
    /* Low memory: nothing new above the floor; existing charges stay. */
    HANDLE extra = NULL;
    atomic_store(&low_event.signaled, 1);
    CHECK(create_one(PAGE_SIZE, &extra) == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    CHECK(engine.AllocationBytes == (560 + 38 * 32) * MIB);
    destroy(held, chunks);
    destroy(&big, 1);
    CHECK(engine.AllocationBytes == 160 * MIB);
    const unsigned low_chunks = fill(32 * MIB, held, 160, &rejected);
    CHECK(low_chunks == 4 && rejected == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    printf("fixed: low-memory signal: %u x 32 MiB within the 312 MiB floor\n", low_chunks);
    destroy(held, low_chunks);
    atomic_store(&low_event.signaled, 0);
    CHECK(fill(32 * MIB, held, 160, &rejected) == (1784 - 160) / 32);
    destroy(held, (1784 - 160) / 32);
#else
    destroy(held, chunks);
#endif
    destroy(&dwm, 1);
    CHECK(!engine.AllocationBytes && !engine.AllocationCount);

    /* Without the low-memory event, a large working set is never used. */
    struct { UINT64 scanout, ram; bool guard; UINT64 fixed, baseline; const char *name; } cases[] = {
        { DIRECT_FLIP, ram, false, 312 * MIB, 312 * MIB, "no low-memory event" },
        { FALLBACK, ram, true, (1984 - 16) * MIB, 496 * MIB, "fallback scanout" },
        { 0, ram, true, 1984 * MIB, 512 * MIB, "render-only, no scanout" },
        { DIRECT_FLIP, GIB, true, 312 * MIB, 312 * MIB, "1 GiB RAM" },
        { DIRECT_FLIP, 8 * GIB, true, (2048 - 200) * MIB, 312 * MIB, "8 GiB RAM, clamped" },
    };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        arrange(cases[c].scanout, cases[c].ram, cases[c].guard);
        const UINT64 expected = EXPECT(cases[c].fixed, cases[c].baseline);
        const unsigned n = fill(16 * MIB, held, 160, &rejected);
        CHECK(n == expected / (16 * MIB) && rejected == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
        /* The remainder below one chunk still fits; one more byte does not. */
        HANDLE tail = NULL, over = NULL;
        const UINT64 rest = expected - (UINT64)n * 16 * MIB;
        if (rest)
            CHECK(create_one(rest, &tail) == STATUS_SUCCESS);
        CHECK(engine.AllocationBytes == expected);
        CHECK(create_one(1, &over) == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
        if (tail)
            destroy(&tail, 1);
        printf("%s: %s: ordinary limit %llu MiB\n", TG_EXPECT_BASELINE ? "baseline" : "fixed",
               cases[c].name, (unsigned long long)(expected / MIB));
        destroy(held, n);
    }
#if !TG_EXPECT_BASELINE
    /* A working set published without its event is not used. */
    arrange(DIRECT_FLIP, ram, true);
    engine.LowMemory = NULL;
    CHECK(fill(16 * MIB, held, 160, &rejected) == 312 / 16 && rejected == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    destroy(held, 312 / 16);
    engine.LowMemory = &low_event;
#endif
    /* A single allocation larger than the old adapter budget. */
    arrange(0, ram, true);
    CHECK(create_one(TG_GPU_MEMORY_BUDGET_BYTES + PAGE_SIZE, &big) ==
          EXPECT(STATUS_SUCCESS, STATUS_GRAPHICS_NO_VIDEO_MEMORY));
    if (big)
        destroy(&big, 1);
}

/* ---- boundaries, batches, rollback ---- */
static void test_boundaries(void)
{
    HANDLE h[8] = { 0 };
    arrange(DIRECT_FLIP, 4 * GIB, true);
    const UINT64 limit = EXPECT(1784, 312) * MIB;
    /* Exact fit, then one page over, then a byte over (page rounding). */
    CHECK(create_one(limit, &h[0]) == STATUS_SUCCESS && engine.AllocationBytes == limit);
    CHECK(create_one(PAGE_SIZE, &h[1]) == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    destroy(&h[0], 1);
    CHECK(create_one(limit + 1, &h[0]) == STATUS_GRAPHICS_NO_VIDEO_MEMORY && !engine.AllocationBytes);
    /* A batch is admitted whole or not at all. */
    UINT64 batch[3] = { limit / 2, limit / 2, PAGE_SIZE };
    CHECK(create(batch, 3, h) == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    CHECK(!engine.AllocationBytes && !engine.AllocationCount && !atomic_load(&pool_live));
    CHECK(create(batch, 2, h) == STATUS_SUCCESS && engine.AllocationBytes == limit);
    destroy(h, 2);
    /* Pool failure after the charge: the charge and objects roll back. */
    for (int at = 1; at <= 2; ++at) {
        atomic_store(&pool_fail_in, at);
        CHECK(create(batch, 2, h) == STATUS_NO_MEMORY);
        CHECK(!engine.AllocationBytes && !engine.AllocationCount && !engine.Creating &&
              !atomic_load(&pool_live));
        atomic_store(&pool_fail_in, -1);
    }
    /* Display primaries stay outside the charge. */
    struct tg_gpu_allocation_request primary = { TG_GPU_ALLOCATION_ABI,
        TG_GPU_ALLOCATION_CPU_VISIBLE | TG_GPU_ALLOCATION_DISPLAY_PRIMARY, T214_GPU_POST_FB_SIZE };
    DXGK_ALLOCATIONINFO info = { .pPrivateDriverData = &primary, .PrivateDriverDataSize = sizeof(primary) };
    DXGKARG_CREATEALLOCATION args = { .NumAllocations = 1, .pAllocationInfo = &info };
    CHECK(TgGpuDdiCreateAllocation(&engine, &args) == STATUS_SUCCESS);
    CHECK(!engine.AllocationBytes && engine.AllocationCount == 1 &&
          info.PreferredSegment.SegmentId0 == TG_GPU_SCANOUT_SEGMENT);
    h[0] = info.hAllocation;
    destroy(h, 1);
#if !TG_EXPECT_BASELINE
    /* Low memory clamps new ordinary charges, not the scanout reservation.
     * A mixed batch still fails atomically, without charging the primary. */
    CHECK(create_one(400 * MIB, &h[0]) == STATUS_SUCCESS);
    atomic_store(&low_event.signaled, 1);
    struct tg_gpu_allocation_request ordinary = { TG_GPU_ALLOCATION_ABI, 0, PAGE_SIZE };
    DXGK_ALLOCATIONINFO mixed[] = {
        { .pPrivateDriverData = &primary, .PrivateDriverDataSize = sizeof(primary) },
        { .pPrivateDriverData = &ordinary, .PrivateDriverDataSize = sizeof(ordinary) },
    };
    args.pAllocationInfo = mixed;
    args.NumAllocations = 2;
    CHECK(TgGpuDdiCreateAllocation(&engine, &args) == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    CHECK(!mixed[0].hAllocation && !mixed[1].hAllocation && engine.AllocationCount == 1);
    args.NumAllocations = 1;
    REQUIRE(TgGpuDdiCreateAllocation(&engine, &args) == STATUS_SUCCESS);
    CHECK(mixed[0].PreferredSegment.SegmentId0 == TG_GPU_SCANOUT_SEGMENT);
    CHECK(engine.AllocationBytes == 400 * MIB && engine.AllocationCount == 2);
    CHECK(create_one(PAGE_SIZE, &h[1]) == STATUS_GRAPHICS_NO_VIDEO_MEMORY);
    destroy(&mixed[0].hAllocation, 1);
    CHECK(engine.AllocationBytes == 400 * MIB);
    destroy(h, 1);
    atomic_store(&low_event.signaled, 0);
#endif
    /* Malformed sizes fail before any charge. */
    const UINT64 bad[] = { 0, TG_GPU_VA_LIMIT + 1, UINT64_MAX, UINT64_MAX - 4094 };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        CHECK(create_one(bad[i], &h[0]) == STATUS_INVALID_PARAMETER && !engine.AllocationBytes);
    engine.Stopping = TRUE;
    CHECK(create_one(PAGE_SIZE, &h[0]) == STATUS_DEVICE_NOT_READY && !engine.AllocationBytes);
    engine.Stopping = FALSE;
    printf("%s: exact fit, page/byte over, whole batches, %d pool-failure rollbacks, primaries, "
           "malformed sizes and stop checked\n", TG_EXPECT_BASELINE ? "baseline" : "fixed", 2);
}

/* ---- concurrency: real threads on the production admission ---- */
#define WORKERS 4
static atomic_bool stop_toggle;
static void *toggle_low_memory(void *unused)
{
    (void)unused;
    while (!atomic_load(&stop_toggle)) {
        atomic_store(&low_event.signaled, (int)(next_random() & 1));
        for (volatile int spin = 0; spin < 200; ++spin)
            ;
    }
    atomic_store(&low_event.signaled, 0);
    return NULL;
}
static void *worker(void *arg)
{
    const unsigned id = (unsigned)(uintptr_t)arg;
    static const UINT64 sizes[] = { 4096, 12345, 1 * MIB, 7 * MIB, 32 * MIB, 64 * MIB, 200 * MIB };
    HANDLE held[16][3];
    unsigned counts[16], live = 0;
    rng = 0x1234567u * (id + 1);
    pool_random_fail = 40;
    for (unsigned round = 0; round < 3000; ++round) {
        if (live == 16 || (live && next_random() % 3 == 0)) {
            const unsigned victim = next_random() % live;
            destroy(held[victim], counts[victim]);
            --live;
            memcpy(held[victim], held[live], sizeof(held[victim]));
            counts[victim] = counts[live];
            continue;
        }
        UINT64 batch[3];
        const unsigned count = 1 + next_random() % 3;
        for (unsigned i = 0; i < count; ++i)
            batch[i] = sizes[next_random() % (sizeof(sizes) / sizeof(sizes[0]))];
        const NTSTATUS status = create(batch, count, held[live]);
        if (NT_SUCCESS(status))
            counts[live++] = count;
        else
            REQUIRE(status == STATUS_GRAPHICS_NO_VIDEO_MEMORY || status == STATUS_NO_MEMORY);
    }
    pool_random_fail = 0;
    while (live) {
        --live;
        destroy(held[live], counts[live]);
    }
    return NULL;
}
static void test_concurrency(void)
{
    pthread_t threads[WORKERS], toggler;
    arrange(DIRECT_FLIP, 4 * GIB, true);
    watch = (__typeof__(watch)){ .armed = true, .ceiling = EXPECT(1784, 312) * MIB,
                             .floor = legacy_limit(DIRECT_FLIP) };
    atomic_store(&stop_toggle, false);
    REQUIRE(!pthread_create(&toggler, NULL, toggle_low_memory, NULL));
    for (uintptr_t i = 0; i < WORKERS; ++i)
        REQUIRE(!pthread_create(&threads[i], NULL, worker, (void *)i));
    for (unsigned i = 0; i < WORKERS; ++i)
        REQUIRE(!pthread_join(threads[i], NULL));
    atomic_store(&stop_toggle, true);
    REQUIRE(!pthread_join(toggler, NULL));
    CHECK(!engine.AllocationBytes && !engine.AllocationCount && !engine.Creating &&
          !atomic_load(&pool_live));
    CHECK(!watch.over_ceiling && !watch.over_floor);
    CHECK(TG_EXPECT_BASELINE ? !watch.reads : watch.reads > 1000);
    printf("%s: %d threads x 3000 create/destroy rounds with pool failures%s: charge returned "
           "to 0, %u holds above the ceiling, %u above the floor after a low-memory read "
           "(%u reads)\n", TG_EXPECT_BASELINE ? "baseline" : "fixed", WORKERS,
           TG_EXPECT_BASELINE ? "" : " and a toggling low-memory event",
           watch.over_ceiling, watch.over_floor, watch.reads);
    watch.armed = false;
}

/* ---- UMDRIVERPRIVATE: existing reply sizes and the new trailer ---- */
static NTSTATUS
query(NTSTATUS (*kmd)(TG_GPU_CONTEXT_ENGINE *, const DXGKARG_QUERYADAPTERINFO *),
      void *buffer, UINT bytes, int form)
{
    /* form 0: dxgkrnl forwards one buffer as input and output; 1: output only. */
    static const struct tg_gpu_adapter_query header = { TG_GPU_ADAPTER_ABI,
        sizeof(struct tg_gpu_adapter_info) };
    memcpy(buffer, &header, sizeof(header));
    DXGKARG_QUERYADAPTERINFO args = {
        .Type = DXGKQAITYPE_UMDRIVERPRIVATE,
        .pInputData = form ? NULL : buffer, .InputDataSize = form ? 0 : bytes,
        .pOutputData = buffer, .OutputDataSize = bytes,
    };
    return kmd(&engine, &args);
}

static void test_reply(void)
{
    static const UINT sizes[] = { 48, 111, 112, 151, 152, 167, 168, 239, 240, 256 };
    UCHAR reply[512], legacy[512];
    HANDLE held = NULL;
    arrange(DIRECT_FLIP, 4 * GIB, true);
    REQUIRE(create_one(100 * MIB, &held) == STATUS_SUCCESS);
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        for (int form = 0; form < 2; ++form) {
            memset(reply, 0xa5, sizeof(reply));
            CHECK(query(kmd_private, reply, sizes[s], form) == STATUS_SUCCESS);
            const struct tg_gpu_adapter_info *base = (const void *)reply;
            CHECK(base->version == TG_GPU_ADAPTER_ABI && base->size == 48 &&
                  base->memory_budget_bytes == TG_GPU_MEMORY_BUDGET_BYTES);
            UINT written = 48;
            if (sizes[s] >= 112) written = 112;
            if (sizes[s] >= 152) written = 152;
            if (sizes[s] >= 168) written = 168;
#if !TG_EXPECT_BASELINE
            if (sizes[s] >= 240) written = 240;
#endif
            for (UINT i = written; i < sizeof(reply); ++i)
                if (reply[i] != 0xa5) { CHECK(!"byte beyond the reply changed"); break; }
#ifdef TG_LEGACY_QUERY_CASE_FRAGMENT
            /* Every pre-existing reply size is byte-identical to the older KMD. */
            memset(legacy, 0xa5, sizeof(legacy));
            CHECK(query(legacy_kmd_private, legacy, sizes[s], form) == STATUS_SUCCESS);
            CHECK(!memcmp(reply, legacy, sizes[s] < 168 ? sizes[s] : 168));
            if (sizes[s] >= 240)
                for (UINT i = 168; i < 240; ++i)
                    if (legacy[i] != 0xa5) { CHECK(!"older KMD wrote the trailer"); break; }
#else
            (void)legacy;
#endif
        }
    }
    memset(reply, 0, sizeof(reply));
    CHECK(query(kmd_private, reply, 47, 1) == STATUS_BUFFER_TOO_SMALL);
#if !TG_EXPECT_BASELINE
    struct tg_gpu_adapter_memory_info full;
    memset(&full, 0xa5, sizeof(full));
    CHECK(query(kmd_private, &full, sizeof(full), 0) == STATUS_SUCCESS);
    const struct tg_gpu_memory_info *m = &full.memory;
    CHECK(tg_gpu_memory_info_valid(m));
    CHECK(m->limit_bytes == 1784 * MIB && m->ceiling_bytes == 1784 * MIB &&
          m->floor_bytes == 312 * MIB && m->charged_bytes == 100 * MIB &&
          m->scanout_bytes == DIRECT_FLIP && m->physical_bytes == 4 * GIB &&
          m->table_bytes == tg_gpu_table_pool_bytes(1984 * MIB) && !m->flags);
    atomic_store(&low_event.signaled, 1);
    CHECK(query(kmd_private, &full, sizeof(full), 1) == STATUS_SUCCESS);
    CHECK(tg_gpu_memory_info_valid(m) && m->flags == TG_MEMORY_QUERY_LOW_MEMORY &&
          m->limit_bytes == 312 * MIB && m->ceiling_bytes == 1784 * MIB);
    atomic_store(&low_event.signaled, 0);
    printf("fixed: replies of 48..239 bytes byte-identical%s; 240-byte trailer limit=%llu "
           "ceiling=%llu floor=%llu charged=%llu MiB\n",
#ifdef TG_LEGACY_QUERY_CASE_FRAGMENT
           " to the older KMD",
#else
           "",
#endif
           (unsigned long long)(1784), (unsigned long long)(1784), (unsigned long long)312,
           (unsigned long long)100);
#else
    printf("baseline: replies of 48..256 bytes end at the 168-byte display trailer\n");
#endif
    destroy(&held, 1);
}

#if !TG_EXPECT_BASELINE
/* ---- StartDevice's memory policy: RAM, event, page tables, fallback ---- */
static void test_start(void)
{
    const NTSTATUS NOMEM = STATUS_NO_MEMORY, NORES = STATUS_INSUFFICIENT_RESOURCES;
    const struct {
        const char *name;
        UINT64 physical;
        bool event_fails;
        NTSTATUS fail[2], status;
        UINT64 working_set;
        unsigned creates, opens;
        UINT tables[2];
    } cases[] = {
        { "4 GiB", 4 * GIB, false, { 0, 0 }, STATUS_SUCCESS, 1984 * MIB, 1, 1, { 174, 0 } },
        { "2 GiB", 2 * GIB, false, { 0, 0 }, STATUS_SUCCESS, 960 * MIB, 1, 1, { 142, 0 } },
        { "no RAM ranges", 0, false, { 0, 0 }, STATUS_SUCCESS, 512 * MIB, 1, 0, { 128, 0 } },
        { "1 GiB", GIB, false, { 0, 0 }, STATUS_SUCCESS, 512 * MIB, 1, 0, { 128, 0 } },
        { "event unavailable", 4 * GIB, true, { 0, 0 }, STATUS_SUCCESS, 512 * MIB, 1, 1, { 128, 0 } },
        { "larger pool NO_MEMORY", 4 * GIB, false, { NOMEM, 0 }, STATUS_SUCCESS, 512 * MIB, 2, 1, { 174, 128 } },
        { "larger pool INSUFFICIENT_RESOURCES", 4 * GIB, false, { NORES, 0 }, STATUS_SUCCESS, 512 * MIB, 2, 1,
          { 174, 128 } },
        { "larger pool other failure", 4 * GIB, false, { STATUS_UNSUCCESSFUL, 0 }, STATUS_UNSUCCESSFUL, 0, 1, 1,
          { 174, 0 } },
        { "both pools NO_MEMORY", 4 * GIB, false, { NOMEM, NOMEM }, STATUS_NO_MEMORY, 0, 2, 1, { 174, 128 } },
        { "legacy pool NO_MEMORY", GIB, false, { NOMEM, 0 }, STATUS_NO_MEMORY, 0, 1, 0, { 128, 0 } },
    };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        UINT64 working_set = 1;
        PKEVENT low = (PKEVENT)1;
        stop_device();
        kernel_reset(cases[c].physical, cases[c].event_fails);
        kernel.create_fail[0] = cases[c].fail[0];
        kernel.create_fail[1] = cases[c].fail[1];
        const UINT64 physical = physical_memory();
        CHECK(physical == cases[c].physical && kernel.range_calls == 1 &&
              kernel.range_frees == (cases[c].physical ? 1u : 0u));
        const NTSTATUS status = reserve_tables(&start, physical, &working_set, &low);
        CHECK(status == cases[c].status && working_set == cases[c].working_set);
        CHECK(kernel.creates == cases[c].creates && kernel.event_opens == cases[c].opens && !kernel.handles);
        for (unsigned i = 0; i < kernel.creates; ++i)
            CHECK(kernel.create_bytes[i] == (SIZE_T)cases[c].tables[i] * TG_GPU_TABLE_BYTES);
        /* The event stays referenced exactly while it can be used. */
        const bool grown = NT_SUCCESS(status) && working_set > TG_GPU_MEMORY_BUDGET_BYTES;
        CHECK(low == (grown ? &low_event : NULL) && kernel.refs == (grown ? 1 : 0));
        if (NT_SUCCESS(status)) {
            const UINT tables = cases[c].tables[cases[c].creates - 1];
            CHECK(start.Tables.Memory.Handle && start.Tables.Memory.Bytes == (SIZE_T)tables * TG_GPU_TABLE_BYTES);
            CHECK(tables == tg_gpu_table_pool_bytes(working_set) / TG_GPU_TABLE_BYTES);
            publish_memory_policy(&engine, physical, working_set, low);
            CHECK(engine.PhysicalMemoryBytes == physical && engine.WorkingSetBytes == working_set &&
                  engine.LowMemory == low);
            close_memory_policy(&engine);
            close_memory_policy(&engine);
            CHECK(!engine.LowMemory && !engine.WorkingSetBytes && !kernel.refs);
        } else {
            CHECK(!start.Tables.Memory.Handle && !start.Tables.SegmentId);
        }
        printf("fixed: start %s: %s, working set %llu MiB, page-table requests %u/%u, event %s\n",
               cases[c].name, NT_SUCCESS(status) ? "started" : "failed",
               (unsigned long long)(working_set / MIB), cases[c].tables[0], cases[c].tables[1],
               grown ? "held" : "released");
    }
    /* Range sizes saturate instead of wrapping. */
    stop_device();
    kernel_reset(4 * GIB, false);
    for (unsigned i = 0; i < 3; ++i)
        kernel.ranges[i] = (PHYSICAL_MEMORY_RANGE){ { .QuadPart = (int64_t)(i + 1) << 40 }, { .QuadPart = INT64_MAX } };
    CHECK(physical_memory() == UINT64_MAX && kernel.range_frees == 1);
    CHECK(tg_gpu_working_set_bytes(UINT64_MAX) == TG_GPU_WORKING_SET_MAX_BYTES);
    stop_device();
}

/* ---- the policy arithmetic ---- */
static void test_policy(void)
{
    struct { UINT64 ram, working_set; } table[] = {
        { 0, 512 * MIB }, { GIB, 512 * MIB }, { 1194 * MIB, 512 * MIB }, { 1196 * MIB, 576 * MIB },
        { 2 * GIB, 960 * MIB }, { 3840 * MIB, 1856 * MIB }, { 4 * GIB, 1984 * MIB },
        { 6 * GIB, 2048 * MIB }, { 16 * GIB, 2048 * MIB }, { UINT64_MAX, 2048 * MIB },
    };
    for (unsigned i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        const UINT64 w = tg_gpu_working_set_bytes(table[i].ram);
        CHECK(w == table[i].working_set);
        const UINT64 pool = tg_gpu_table_pool_bytes(w);
        /* Working set and its tables stay within half of RAM once grown. */
        CHECK(w == TG_GPU_MEMORY_BUDGET_BYTES || w + pool <= table[i].ram / 2);
        CHECK(pool % TG_GPU_TABLE_BYTES == 0 && pool <= TG_GPU_MAX_TABLE_BYTES);
        char ram[32];
        if (table[i].ram == UINT64_MAX)
            snprintf(ram, sizeof(ram), "UINT64_MAX");
        else
            snprintf(ram, sizeof(ram), "%llu MiB", (unsigned long long)(table[i].ram / MIB));
        printf("fixed: RAM %s -> working set %llu MiB, %llu page tables, ordinary limit "
               "%llu MiB (DirectFlip) / %llu MiB (fallback)\n", ram,
               (unsigned long long)(w / MIB), (unsigned long long)(pool / TG_GPU_TABLE_BYTES),
               (unsigned long long)(tg_gpu_ordinary_ceiling(w, DIRECT_FLIP) / MIB),
               (unsigned long long)(tg_gpu_ordinary_ceiling(w, FALLBACK) / MIB));
    }
    CHECK(tg_gpu_table_pool_bytes(TG_GPU_MEMORY_BUDGET_BYTES) == TG_GPU_ADAPTER_TABLE_BYTES);
    CHECK(tg_gpu_table_pool_bytes(0) == TG_GPU_ADAPTER_TABLE_BYTES);
    CHECK(tg_gpu_table_pool_bytes(UINT64_MAX) == TG_GPU_MAX_TABLE_BYTES);
    CHECK(tg_gpu_table_pool_bytes(576 * MIB) == TG_GPU_ADAPTER_TABLE_BYTES + 2 * TG_GPU_TABLE_BYTES);
    CHECK(tg_gpu_table_pool_bytes(577 * MIB) == TG_GPU_ADAPTER_TABLE_BYTES + 4 * TG_GPU_TABLE_BYTES);
    CHECK(TG_GPU_MAX_TABLE_COUNT == 176);
    CHECK(tg_gpu_ordinary_floor(0) == 512 * MIB && tg_gpu_ordinary_floor(DIRECT_FLIP) == 312 * MIB &&
          tg_gpu_ordinary_floor(512 * MIB) == 0 && tg_gpu_ordinary_floor(UINT64_MAX) == 0);
    CHECK(tg_gpu_ordinary_ceiling(0, DIRECT_FLIP) == 312 * MIB);
    CHECK(tg_gpu_ordinary_ceiling(UINT64_MAX, DIRECT_FLIP) == (2048 - 200) * MIB);
    CHECK(tg_gpu_ordinary_ceiling(1984 * MIB, UINT64_MAX) == 0);
    CHECK(tg_gpu_ordinary_limit(1984 * MIB, FALLBACK, true) == 496 * MIB);
    CHECK(tg_gpu_ordinary_fits(0, 1, 1) && !tg_gpu_ordinary_fits(1, 1, 1) &&
          !tg_gpu_ordinary_fits(2, 0, 1) && !tg_gpu_ordinary_fits(1, UINT64_MAX, UINT64_MAX) &&
          tg_gpu_ordinary_fits(UINT64_MAX - 1, 1, UINT64_MAX));
}

/* ---- NVK: the trailer query, its validation and the device counter ---- */
typedef UINT D3DKMT_HANDLE;
typedef struct { LUID AdapterLuid; D3DKMT_HANDLE hAdapter; } D3DKMT_OPENADAPTERFROMLUID;
typedef enum { KMTQAITYPE_UMDRIVERPRIVATE = 0 } KMTQUERYADAPTERINFOTYPE;
typedef struct {
    D3DKMT_HANDLE hAdapter;
    KMTQUERYADAPTERINFOTYPE Type;
    VOID *pPrivateDriverData;
    UINT PrivateDriverDataSize;
} D3DKMT_QUERYADAPTERINFO;
typedef struct { D3DKMT_HANDLE hAdapter; } D3DKMT_CLOSEADAPTER;
static struct {
    NTSTATUS (*kmd)(TG_GPU_CONTEXT_ENGINE *, const DXGKARG_QUERYADAPTERINFO *);
    int form;
    LONG open_status, close_status;
    unsigned opens, closes, queries;
} kmt;
static LONG D3DKMTOpenAdapterFromLuid(D3DKMT_OPENADAPTERFROMLUID *open)
{
    REQUIRE(open->AdapterLuid.LowPart == 0x89abcdef && open->AdapterLuid.HighPart == 0x1234 &&
            !open->hAdapter);
    if (kmt.open_status < 0)
        return kmt.open_status;
    REQUIRE(kmt.opens++ == kmt.closes);
    open->hAdapter = 0x40000040;
    return 0;
}
static LONG D3DKMTQueryAdapterInfo(const D3DKMT_QUERYADAPTERINFO *q)
{
    REQUIRE(kmt.opens == kmt.closes + 1 && q->hAdapter == 0x40000040 &&
            q->Type == KMTQAITYPE_UMDRIVERPRIVATE && q->pPrivateDriverData);
    ++kmt.queries;
    /* The caller's own header, then a zero remainder (memory_abi.h). */
    const struct tg_gpu_adapter_query *header = q->pPrivateDriverData;
    REQUIRE(header->version == TG_GPU_ADAPTER_ABI && header->size == sizeof(struct tg_gpu_adapter_info));
    for (UINT i = sizeof(*header); i < q->PrivateDriverDataSize; ++i)
        REQUIRE(!((const UCHAR *)q->pPrivateDriverData)[i]);
    DXGKARG_QUERYADAPTERINFO args = {
        .Type = DXGKQAITYPE_UMDRIVERPRIVATE,
        .pInputData = kmt.form ? NULL : q->pPrivateDriverData,
        .InputDataSize = kmt.form ? 0 : q->PrivateDriverDataSize,
        .pOutputData = q->pPrivateDriverData, .OutputDataSize = q->PrivateDriverDataSize,
    };
    return kmt.kmd(&engine, &args);
}
static LONG D3DKMTCloseAdapter(const D3DKMT_CLOSEADAPTER *c)
{
    REQUIRE(kmt.opens == kmt.closes + 1 && c->hAdapter == 0x40000040);
    ++kmt.closes;
    return kmt.close_status;
}
typedef struct { pthread_mutex_t mutex; } SRWLOCK;
static void AcquireSRWLockExclusive(SRWLOCK *l) { pthread_mutex_lock(&l->mutex); }
static void ReleaseSRWLockExclusive(SRWLOCK *l) { pthread_mutex_unlock(&l->mutex); }
struct tg_kmt_device {
    uint32_t adapter, handle, paging_queue;
    SRWLOCK memory_lock;
    uint64_t budget, allocated;
};
#include TG_KMT_QUERY_FRAGMENT
#include TG_KMT_CHARGE_FRAGMENT

static const struct tg_gpu_adapter_info nvk_adapter = {
    .version = TG_GPU_ADAPTER_ABI, .size = 48, .flags = 3,
    .memory_budget_bytes = TG_GPU_MEMORY_BUDGET_BYTES, .vendor = 0x10de, .chipset = 0x12e,
    .sm = 53, .gr_class = 0xb197, .luid_low = 0x89abcdef, .luid_high = 0x1234,
};

static void test_nvk(void)
{
    struct tg_gpu_memory_info memory;
    HANDLE dwm = NULL, mine = NULL;
    arrange(DIRECT_FLIP, 4 * GIB, true);
    REQUIRE(create_one(160 * MIB, &dwm) == STATUS_SUCCESS);
    REQUIRE(create_one(100 * MIB, &mine) == STATUS_SUCCESS);
    for (int form = 0; form < 2; ++form) {
        kmt = (__typeof__(kmt)){ .kmd = kmd_private, .form = form };
        CHECK(tg_kmt_query_memory(&nvk_adapter, &memory) == 0 && kmt.closes == 1 && kmt.queries == 1);
        CHECK(tg_gpu_memory_info_valid(&memory) && memory.charged_bytes == 260 * MIB);
        CHECK(tg_gpu_memory_ceiling(TG_GPU_MEMORY_BUDGET_BYTES, &memory) == 1784 * MIB);
        CHECK(tg_gpu_memory_headroom(&memory) == (1784 - 260) * MIB);
    }
    /* NVK's heap and device counter follow the KMD's ceiling. */
    const uint64_t os_heap = 4 * GIB / 2; /* os_gpu_heap_size: 50% at <= 4 GiB */
    const uint64_t ceiling = tg_gpu_memory_ceiling(nvk_adapter.memory_budget_bytes, &memory);
    const uint64_t heap = os_heap < ceiling ? os_heap : ceiling;
    CHECK(heap == 1784 * MIB);
    struct tg_kmt_device dev = { .memory_lock = { PTHREAD_MUTEX_INITIALIZER }, .budget = ceiling };
    struct tg_kmt_device legacy_dev = { .memory_lock = { PTHREAD_MUTEX_INITIALIZER },
                                        .budget = nvk_adapter.memory_budget_bytes };
    CHECK(charge_memory(&dev, GIB) && !charge_memory(&legacy_dev, GIB));
    CHECK(!charge_memory(&dev, heap - GIB + PAGE_SIZE) && charge_memory(&dev, heap - GIB));
    CHECK(!charge_memory(&dev, PAGE_SIZE) && dev.allocated == heap);
    HANDLE gib = NULL;
    CHECK(create_one(GIB, &gib) == STATUS_SUCCESS);
    /* The budget is bounded by what the KMD can still admit. */
    kmt = (__typeof__(kmt)){ .kmd = kmd_private };
    CHECK(tg_kmt_query_memory(&nvk_adapter, &memory) == 0 && tg_gpu_memory_info_valid(&memory));
    const uint64_t headroom = tg_gpu_memory_headroom(&memory);
    CHECK(headroom == (1784 - 260 - 1024) * MIB);
    CHECK(tg_gpu_bound_heap_budget(heap, 1124 * MIB, headroom) == 1624 * MIB);
    CHECK(tg_gpu_bound_heap_budget(300 * MIB, 1124 * MIB, headroom) == 300 * MIB);
    destroy(&gib, 1);
    /* An older KMD writes nothing past the display trailer: legacy ceiling. */
#ifdef TG_LEGACY_QUERY_CASE_FRAGMENT
    kmt = (__typeof__(kmt)){ .kmd = legacy_kmd_private };
    CHECK(tg_kmt_query_memory(&nvk_adapter, &memory) == 0 && kmt.closes == 1);
    const struct tg_gpu_memory_info zero = { 0 };
    CHECK(!memcmp(&memory, &zero, sizeof(zero)) && !tg_gpu_memory_info_valid(&memory));
    CHECK(tg_gpu_memory_ceiling(nvk_adapter.memory_budget_bytes, &memory) == TG_GPU_MEMORY_BUDGET_BYTES);
    printf("fixed: NVK on the older KMD keeps the 512 MiB heap and device counter\n");
#endif
    /* Failures leave the output zero and close exactly what was opened. */
    kmt = (__typeof__(kmt)){ .kmd = kmd_private, .open_status = (LONG)0xc0000022u };
    memset(&memory, 0xa5, sizeof(memory));
    CHECK(tg_kmt_query_memory(&nvk_adapter, &memory) == (LONG)0xc0000022u && !kmt.closes && !memory.version);
    kmt = (__typeof__(kmt)){ .kmd = kmd_private };
    engine.GpuChipset = 0;
    CHECK(tg_kmt_query_memory(&nvk_adapter, &memory) == STATUS_DEVICE_NOT_READY && kmt.closes == 1 &&
          !memory.version);
    engine.GpuChipset = 0x12e;
    kmt = (__typeof__(kmt)){ .kmd = kmd_private, .close_status = (LONG)0xc0000008u };
    CHECK(tg_kmt_query_memory(&nvk_adapter, &memory) == (LONG)0xc0000008u && kmt.closes == 1 &&
          !memory.version);
    /* Validation rejects every inconsistent trailer. */
    kmt = (__typeof__(kmt)){ .kmd = kmd_private };
    REQUIRE(tg_kmt_query_memory(&nvk_adapter, &memory) == 0);
    const struct tg_gpu_memory_info good = memory;
    struct tg_gpu_memory_info bad;
#define MUTATE(statement) do { bad = good; statement; CHECK(!tg_gpu_memory_info_valid(&bad)); \
    CHECK(tg_gpu_memory_ceiling(TG_GPU_MEMORY_BUDGET_BYTES, &bad) == TG_GPU_MEMORY_BUDGET_BYTES); } while (0)
    MUTATE(bad.version = TG_MEMORY_QUERY_ABI + 1);
    MUTATE(bad.size = 64);
    MUTATE(bad.reserved = 1);
    MUTATE(bad.flags = 2);
    MUTATE(bad.flags = TG_MEMORY_QUERY_LOW_MEMORY);
    MUTATE(bad.limit_bytes = bad.floor_bytes);
    MUTATE(bad.floor_bytes += PAGE_SIZE);
    MUTATE(bad.scanout_bytes = TG_GPU_MEMORY_BUDGET_BYTES);
    MUTATE((bad.ceiling_bytes = bad.limit_bytes = bad.floor_bytes - PAGE_SIZE));
    MUTATE((bad.ceiling_bytes = bad.limit_bytes = TG_GPU_WORKING_SET_MAX_BYTES - bad.scanout_bytes + PAGE_SIZE));
    MUTATE((bad.ceiling_bytes = bad.limit_bytes = bad.ceiling_bytes + 1));
#undef MUTATE
    bad = good;
    bad.flags = TG_MEMORY_QUERY_LOW_MEMORY;
    bad.limit_bytes = bad.floor_bytes;
    bad.charged_bytes = bad.ceiling_bytes; /* charged above the floor while low */
    CHECK(tg_gpu_memory_info_valid(&bad) && !tg_gpu_memory_headroom(&bad));
    CHECK(tg_gpu_bound_heap_budget(heap, 0, 0) == MIB && tg_gpu_bound_heap_budget(4096, 0, 0) == 4096);
    CHECK(tg_gpu_bound_heap_budget(UINT64_MAX, UINT64_MAX, UINT64_MAX) == UINT64_MAX);
    destroy(&mine, 1);
    destroy(&dwm, 1);
    printf("fixed: NVK heap %llu MiB = KMD ceiling; device counter admits 1 GiB (legacy 512 MiB "
           "does not); budget bounded by usage + KMD headroom\n", (unsigned long long)(heap / MIB));
}
#endif

int main(void)
{
#if !TG_EXPECT_BASELINE
    test_policy();
    test_start();
#endif
    test_capacity();
    test_boundaries();
    test_concurrency();
    test_reply();
#if !TG_EXPECT_BASELINE
    test_nvk();
#endif
    stop_device();
    CHECK(!atomic_load(&pool_live));
    if (failures) {
        fprintf(stderr, "%u check(s) failed\n", failures);
        return 1;
    }
    printf("PASS memory admission (%s)\n", TG_EXPECT_BASELINE ? "baseline expectations" : "fixed tree");
    return 0;
}
