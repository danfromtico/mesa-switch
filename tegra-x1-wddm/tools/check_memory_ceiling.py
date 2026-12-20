#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Derive the GM20B KMD ordinary-allocation ceiling from source and compare NVK's reports with it.

contract  Check the source statements that define the KMD admission rule (working set from
          RAM, page-table pool, low-memory floor) and NVK's heap reports, then print the
          derived ceilings for each scanout reservation, with an older KMD for comparison.
replay    Replay page-rounded allocation requests from one new process against the NVK
          per-device counter and the KMD's adapter-wide admission rule.
probe     Interpret the text printed by nvk-windows-memory-check.exe: identify the scanout
          segment from the segment statistics, check the KMD's memory trailer against the
          source rule and compare VidMm and NVK values with the ceiling.

The tool reads the checked-out source tree only. It does not open a device, submit work or
change any configuration. Values that the source does not determine are explicit inputs.
Exit status: 0 report printed, 2 usage error, 3 probe text not recognized, 4 source contract changed.
"""
import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
MIB = 1 << 20
PAGE = 4096
U64_MAX = (1 << 64) - 1
SCANOUT_CONFIGURATIONS = ("direct-flip", "fallback", "none")

FILES = {
    "abi": "src/nouveau/vulkan/nvkmd/windows/adapter_abi.h",
    "memory_abi": "src/nouveau/vulkan/nvkmd/windows/memory_abi.h",
    "policy_h": "tegra-x1-wddm/windows/memory_policy.h",
    "segment_h": "tegra-x1-wddm/windows/table_segment.h",
    "segment_c": "tegra-x1-wddm/windows/table_segment.c",
    "allocation": "tegra-x1-wddm/windows/allocation.c",
    "allocation_h": "tegra-x1-wddm/windows/allocation.h",
    "query": "tegra-x1-wddm/windows/query.c",
    "adapter_c": "tegra-x1-wddm/windows/adapter.c",
    "adapter_h": "tegra-x1-wddm/windows/adapter.h",
    "mmu_h": "tegra-x1-wddm/core/gm20b_mmu.h",
    "kmt_h": "src/nouveau/vulkan/nvkmd/windows/kmt_native.h",
    "kmt_c": "src/nouveau/vulkan/nvkmd/windows/kmt_native.c",
    "nvkmd_c": "src/nouveau/vulkan/nvkmd/windows/nvkmd_windows.c",
    "budget_h": "src/nouveau/vulkan/nvkmd/windows/memory_budget.h",
    "pdev": "src/nouveau/vulkan/nvk_physical_device.c",
    "vk_pdev_h": "src/vulkan/runtime/vk_physical_device.h",
    "os_misc": "src/util/os_misc.h",
}


class ContractError(ValueError):
    """A source statement that the derived values depend on is missing or changed."""


class ProbeError(ValueError):
    """The probe text cannot be interpreted without guessing."""


def _ident(c):
    return c.isalnum() or c == "_"


def normalize(text, name="<needle>"):
    """Drop comments, whitespace and literal contents, keeping one space between identifiers.

    Returns the normalized code and, for each retained character, its offset in `text`.
    """
    out, offsets = [], []
    i, n, gap = 0, len(text), False
    while i < n:
        if text.startswith("/*", i):
            end = text.find("*/", i + 2)
            if end < 0:
                raise ContractError(f"{name}: unterminated comment")
            i, gap = end + 2, True
            continue
        if text.startswith("//", i):
            end = text.find("\n", i)
            i, gap = (n if end < 0 else end), True
            continue
        c = text[i]
        if c.isspace():
            i, gap = i + 1, True
            continue
        if gap and out and _ident(out[-1]) and _ident(c):
            out.append(" ")
            offsets.append(i)
        gap = False
        if c in "\"'":
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            if j >= n or text[j] != c:
                raise ContractError(f"{name}: unterminated literal at offset {i}")
            # Keep the delimiters only, so braces and quotes inside literals never match.
            out += [c, c]
            offsets += [i, j]
            i = j + 1
            continue
        out.append(c)
        offsets.append(i)
        i += 1
    return "".join(out), offsets


class Source:
    def __init__(self, rel, text):
        self.rel = rel
        self.text = text
        self.code, self.offsets = normalize(text, rel)

    def line(self, index):
        return self.text.count("\n", 0, self.offsets[index]) + 1

    def _match(self, index, opening, closing):
        depth = 0
        for k in range(index, len(self.code)):
            if self.code[k] == opening:
                depth += 1
            elif self.code[k] == closing:
                depth -= 1
                if not depth:
                    return k
        raise ContractError(f"{self.rel}: unbalanced {opening}{closing} at line {self.line(index)}")

    def function(self, name):
        """Code span [start, end) of the braces of the C function definition `name`."""
        position = 0
        while True:
            index = self.code.find(name + "(", position)
            if index < 0:
                raise ContractError(f"{self.rel}: definition of {name} not found")
            position = index + 1
            if index and _ident(self.code[index - 1]):
                continue
            close = self._match(index + len(name), "(", ")")
            if self.code[close + 1:close + 2] == "{":
                return close + 1, self._match(close + 1, "{", "}") + 1

    def require(self, check, needle, span=None, after=None):
        """Index of the normalized `needle`, optionally inside a span and after an index."""
        code = normalize(needle)[0]
        start, end = span or (0, len(self.code))
        if after is not None:
            start = max(start, after)
        index = self.code.find(code, start, end)
        if index < 0:
            where = "" if span is None else f" inside lines {self.line(span[0])}-{self.line(span[1] - 1)}"
            raise ContractError(f"{check}: {self.rel}{where} no longer contains `{code}`")
        return index


def _define(source, check, name, pattern):
    match = re.search(r"#define " + re.escape(name) + pattern, source.code)
    if not match:
        raise ContractError(f"{check}: {source.rel} no longer defines {name} in the expected form")
    return match


@dataclass(frozen=True)
class SourceFacts:
    adapter_ceiling: int      # TG_GPU_MEMORY_BUDGET_BYTES: base reply, legacy working set
    working_set_max: int      # TG_GPU_WORKING_SET_MAX_BYTES
    granule: int              # one leaf page table's VA: 1 << TG_GPU_DIRECTORY_SHIFT
    table_bytes: int          # one page table
    base_tables: int
    growth_tables: int
    direct_flip_segment: int
    fallback_segment: int
    table_segment: int        # the legacy pool, TG_GPU_ADAPTER_TABLE_BYTES
    paging_aperture: int
    no_video_memory: int
    checks: tuple

    def scanout_bytes(self, configuration):
        return {"direct-flip": self.direct_flip_segment, "fallback": self.fallback_segment,
                "none": 0}[configuration]

    # Mirrors of memory_policy.h and adapter.c reserve_tables, checked below.
    @property
    def max_table_bytes(self):
        steps = (self.working_set_max - self.adapter_ceiling) // self.granule
        return (self.base_tables + self.growth_tables * steps) * self.table_bytes

    def working_set(self, physical):
        share = physical // 2
        share = share - self.max_table_bytes if share > self.max_table_bytes else 0
        share -= share % self.granule
        if share <= self.adapter_ceiling:
            return self.adapter_ceiling
        return min(share, self.working_set_max)

    def start_working_set(self, physical, event=True, pool=True):
        """Growth needs the low-memory event and the larger contiguous table pool."""
        working_set = self.working_set(physical)
        return working_set if event and pool else self.adapter_ceiling

    def table_pool(self, working_set):
        tables = self.base_tables
        working_set = min(working_set, self.working_set_max)
        if working_set > self.adapter_ceiling:
            tables += self.growth_tables * ((working_set - self.adapter_ceiling + self.granule - 1)
                                            // self.granule)
        return tables * self.table_bytes

    def table_pool_sizes(self):
        steps = (self.working_set_max - self.adapter_ceiling) // self.granule
        return tuple((self.base_tables + self.growth_tables * k) * self.table_bytes for k in range(steps + 1))

    def ordinary_floor(self, scanout_bytes):
        """The legacy rule: an older KMD, a legacy start, or any start under low memory."""
        return self.adapter_ceiling - scanout_bytes if scanout_bytes < self.adapter_ceiling else 0

    def ordinary_ceiling(self, scanout_bytes, working_set=None):
        floor = self.ordinary_floor(scanout_bytes)
        if working_set is None:
            return floor
        working_set = min(working_set, self.working_set_max)
        grown = working_set - scanout_bytes if working_set > scanout_bytes else 0
        return max(grown, floor)

    def ordinary_limit(self, scanout_bytes, working_set, low_memory):
        return self.ordinary_floor(scanout_bytes) if low_memory else \
            self.ordinary_ceiling(scanout_bytes, working_set)


def load_sources(root):
    sources = {}
    for key, rel in FILES.items():
        path = Path(root) / rel
        try:
            sources[key] = Source(rel, path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            raise ContractError(f"source file missing: {rel}") from None
    return sources


def check_sources(root=ROOT):
    s = load_sources(root)
    checks = []

    def record(check, key, index, description):
        checks.append({"id": check, "file": s[key].rel, "line": s[key].line(index),
                       "fact": description})

    # Constants. The expressions are parsed, never assumed.
    m = _define(s["abi"], "abi.adapter_ceiling", "TG_GPU_MEMORY_BUDGET_BYTES",
                r"\(UINT64_C\((\d+)\)\*1024\*1024\)")
    adapter_ceiling = int(m.group(1)) * MIB
    record("abi.adapter_ceiling", "abi", m.start(),
           "Adapter budget ceiling shared by the KMD and NVK")
    mib_define = r"\((\d+)u\*1024u\*1024u\)"
    m = _define(s["segment_h"], "kmd.scanout_sizes", "TG_GPU_DIRECT_FLIP_SEGMENT_BYTES", mib_define)
    direct_flip = int(m.group(1)) * MIB
    m = _define(s["segment_h"], "kmd.scanout_sizes", "TG_GPU_SCANOUT_SEGMENT_BYTES", mib_define)
    fallback = int(m.group(1)) * MIB
    record("kmd.scanout_sizes", "segment_h", m.start(),
           "Scanout segment sizes: DirectFlip-capable reservation and row-scan fallback")
    m = _define(s["segment_h"], "kmd.segment_layout", "TG_GPU_PAGING_APERTURE_BYTES",
                r"\((\d+)u\*1024u\)")
    paging_aperture = int(m.group(1)) * 1024
    m = _define(s["mmu_h"], "kmd.table_segment", "TG_GPU_TABLE_BYTES", r" (\d+)u")
    table_bytes = int(m.group(1))
    m = _define(s["adapter_h"], "kmd.table_segment", "TG_GPU_ADAPTER_TABLE_BYTES",
                r"\((\d+)u\*TG_GPU_TABLE_BYTES\)")
    table_segment = int(m.group(1)) * table_bytes
    m = _define(s["memory_abi"], "kmd.working_set", "TG_GPU_WORKING_SET_MAX_BYTES",
                r"\(UINT64_C\((\d+)\)\*1024\*1024\)")
    working_set_max = int(m.group(1)) * MIB
    record("kmd.working_set", "memory_abi", m.start(), "Largest working set a KMD may derive from RAM")
    m = _define(s["mmu_h"], "kmd.working_set", "TG_GPU_DIRECTORY_SHIFT", r" (\d+)u")
    granule = 1 << int(m.group(1))
    _define(s["policy_h"], "kmd.working_set", "TG_GPU_WORKING_SET_GRANULE",
            r"\(UINT64_C\(1\)<<TG_GPU_DIRECTORY_SHIFT\)")
    m = _define(s["policy_h"], "kmd.table_segment", "TG_GPU_BASE_TABLE_COUNT", r" (\d+)u")
    base_tables = int(m.group(1))
    m = _define(s["policy_h"], "kmd.table_segment", "TG_GPU_GROWTH_TABLES", r" (\d+)u")
    growth_tables = int(m.group(1))
    if base_tables * table_bytes != table_segment:
        raise ContractError("kmd.table_segment: the legacy pool is no longer TG_GPU_BASE_TABLE_COUNT tables")
    if working_set_max < adapter_ceiling or working_set_max % granule or adapter_ceiling % granule:
        raise ContractError("kmd.working_set: the working-set bounds are not whole page-table granules")
    m = _define(s["kmt_h"], "nvk.status", "TG_KMT_NO_VIDEO_MEMORY", r"\(\(LONG\)0x([0-9a-fA-F]{8})\)")
    no_video_memory = int(m.group(1), 16)
    for name, value in (("TG_GPU_PAGING_APERTURE_SEGMENT", 2), ("TG_GPU_SCANOUT_SEGMENT", 3)):
        m = _define(s["segment_h"], "kmd.segment_layout", name, r" (\d+)u")
        if int(m.group(1)) != value:
            raise ContractError(f"kmd.segment_layout: {name} is {m.group(1)}, expected {value}")
    m = _define(s["allocation_h"], "kmd.segment_layout", "TG_GPU_EXPLICIT_TABLE_SEGMENT", r" (\d+)u")
    if int(m.group(1)) != 1:
        raise ContractError("kmd.segment_layout: the page-table segment is no longer segment 1")
    for name, value in (("direct-flip", direct_flip), ("fallback", fallback)):
        if not 0 < value <= adapter_ceiling:
            raise ContractError(f"kmd.scanout_sizes: {name} segment {value} is outside the adapter ceiling")

    # The working set and its page tables (memory_policy.h), mirrored by SourceFacts.
    h = s["policy_h"]
    body = h.function("tg_gpu_working_set_bytes")
    first = h.require("kmd.working_set", "uint64_t share = physical_bytes / 2u;", body)
    i = h.require("kmd.working_set", "share = share > TG_GPU_MAX_TABLE_BYTES ? share - TG_GPU_MAX_TABLE_BYTES : 0;",
                  body, first)
    i = h.require("kmd.working_set", "share -= share % TG_GPU_WORKING_SET_GRANULE;", body, i)
    i = h.require("kmd.working_set", "if (share <= TG_GPU_MEMORY_BUDGET_BYTES) return TG_GPU_MEMORY_BUDGET_BYTES;",
                  body, i)
    h.require("kmd.working_set", "return share < TG_GPU_WORKING_SET_MAX_BYTES ? share : TG_GPU_WORKING_SET_MAX_BYTES;",
              body, i)
    record("kmd.working_set", "policy_h", first,
           "Working set: half of RAM less the largest table pool, in 64 MiB steps, within [512 MiB, max]")
    # The continuation backslash is part of the normalized define.
    h.require("kmd.working_set", "#define TG_GPU_MAX_TABLE_COUNT (TG_GPU_BASE_TABLE_COUNT + TG_GPU_GROWTH_TABLES * \\"
              "(uint32_t)((TG_GPU_WORKING_SET_MAX_BYTES - TG_GPU_MEMORY_BUDGET_BYTES) / TG_GPU_WORKING_SET_GRANULE))")
    h.require("kmd.working_set", "#define TG_GPU_MAX_TABLE_BYTES ((uint64_t)TG_GPU_MAX_TABLE_COUNT * TG_GPU_TABLE_BYTES)")
    body = h.function("tg_gpu_table_pool_bytes")
    first = h.require("kmd.table_segment", "uint64_t tables = TG_GPU_BASE_TABLE_COUNT;", body)
    i = h.require("kmd.table_segment", "if (working_set > TG_GPU_WORKING_SET_MAX_BYTES) "
                  "working_set = TG_GPU_WORKING_SET_MAX_BYTES;", body, first)
    i = h.require("kmd.table_segment", "if (working_set > TG_GPU_MEMORY_BUDGET_BYTES) tables += TG_GPU_GROWTH_TABLES * "
                  "((working_set - TG_GPU_MEMORY_BUDGET_BYTES + TG_GPU_WORKING_SET_GRANULE - 1) / "
                  "TG_GPU_WORKING_SET_GRANULE);", body, i)
    h.require("kmd.table_segment", "return tables * TG_GPU_TABLE_BYTES;", body, i)
    record("kmd.table_segment", "policy_h", first,
           "Page-table pool: 128 tables plus two per 64 MiB of working-set growth")
    i = h.require("kmd.ordinary_limit", "return scanout_bytes < TG_GPU_MEMORY_BUDGET_BYTES ? "
                  "TG_GPU_MEMORY_BUDGET_BYTES - scanout_bytes : 0;", h.function("tg_gpu_ordinary_floor"))
    record("kmd.ordinary_limit", "policy_h", i, "Floor: the legacy 512 MiB minus the scanout segment")
    body = h.function("tg_gpu_ordinary_ceiling")
    i = h.require("kmd.ordinary_limit", "const uint64_t floor = tg_gpu_ordinary_floor(scanout_bytes);", body)
    i = h.require("kmd.ordinary_limit", "if (working_set > TG_GPU_WORKING_SET_MAX_BYTES) "
                  "working_set = TG_GPU_WORKING_SET_MAX_BYTES;", body, i)
    i = h.require("kmd.ordinary_limit", "const uint64_t grown = working_set > scanout_bytes ? "
                  "working_set - scanout_bytes : 0;", body, i)
    h.require("kmd.ordinary_limit", "return grown > floor ? grown : floor;", body, i)
    h.require("kmd.low_memory", "return low_memory ? tg_gpu_ordinary_floor(scanout_bytes) : "
              "tg_gpu_ordinary_ceiling(working_set, scanout_bytes);", h.function("tg_gpu_ordinary_limit"))
    fits = h.require("kmd.adapter_wide_charge", "return charged <= limit && bytes <= limit - charged;",
                     h.function("tg_gpu_ordinary_fits"))

    # Start: RAM, the low-memory event and the table pool with its legacy fallback.
    c = s["adapter_c"]
    c.require("kmd.working_set", "ranges=MmGetPhysicalMemoryRanges();", c.function("physical_memory"))
    body = c.function("open_low_memory")
    i = c.require("kmd.low_memory", "event=IoCreateNotificationEvent(&name,&handle);", body)
    if r'L"\\KernelObjects\\LowMemoryCondition"' not in c.text[c.offsets[body[0]]:c.offsets[body[1] - 1]]:
        raise ContractError(f"kmd.low_memory: {c.rel} no longer opens \\KernelObjects\\LowMemoryCondition")
    i = c.require("kmd.low_memory", "ObfReferenceObject(event);", body, i)
    c.require("kmd.low_memory", "(VOID)ZwClose(handle);", body, i)
    body = c.function("reserve_tables")
    i = c.require("kmd.working_set", "UINT64 w=tg_gpu_working_set_bytes(physical);", body)
    i = c.require("kmd.low_memory", "if(w>TG_GPU_MEMORY_BUDGET_BYTES && !(event=open_low_memory())) "
                  "w=TG_GPU_MEMORY_BUDGET_BYTES;", body, i)
    record("kmd.low_memory", "adapter_c", i, "Growth needs the referenced \\KernelObjects\\LowMemoryCondition event")
    i = c.require("kmd.table_segment", "status=TgGpuCreateTableSegment(&a->Engine.Dxgk,TG_GPU_EXPLICIT_TABLE_SEGMENT, "
                  "(SIZE_T)tg_gpu_table_pool_bytes(w),&a->Tables);", body, i)
    record("kmd.table_segment", "adapter_c", i, "The start reserves the pool for its working set")
    i = c.require("kmd.table_segment", "if(w>TG_GPU_MEMORY_BUDGET_BYTES && !a->Tables.Memory.Handle && "
                  "(status==STATUS_NO_MEMORY || status==STATUS_INSUFFICIENT_RESOURCES)) { w=TG_GPU_MEMORY_BUDGET_BYTES; "
                  "status=TgGpuCreateTableSegment(&a->Engine.Dxgk,TG_GPU_EXPLICIT_TABLE_SEGMENT, "
                  "TG_GPU_ADAPTER_TABLE_BYTES,&a->Tables); }", body, i)
    record("kmd.table_segment", "adapter_c", i,
           "If the larger pool is unavailable the legacy pool and working set are used")
    body = c.function("TgGpuDdiStartDevice")
    i = c.require("kmd.working_set", "physical=physical_memory();", body)
    i = c.require("kmd.working_set", "status=reserve_tables(a,physical,&working_set,&low);", body, i)
    c.require("kmd.working_set", "publish_memory_policy(&a->Engine,physical,working_set,low);", body, i)

    # KMD admission: one adapter-wide counter, the scanout segment deducted, primaries excluded.
    a = s["allocation"]
    a.require("kmd.low_memory", "return e->LowMemory ? e->WorkingSetBytes : TG_GPU_MEMORY_BUDGET_BYTES;",
              a.function("ordinary_working_set"))
    a.require("kmd.low_memory", "return event && KeReadStateEvent(event)!=0;", a.function("low_memory"))
    body = a.function("TgGpuDdiCreateAllocation")
    a.require("kmd.adapter_wide_charge", "TG_GPU_CONTEXT_ENGINE *e=adapter;", body)
    i = a.require("kmd.ordinary_limit", "limit=tg_gpu_ordinary_ceiling(ordinary_working_set(e),"
                  "e->Tables->Scanout.Bytes);", body)
    record("kmd.ordinary_limit", "allocation", i,
           "A batch must fit the working set minus the scanout segment, never below the floor")
    a.require("kmd.page_rounding", "const UINT64 size=allocation_size(desc.Buffer.bytes);", body, i)
    primary = a.require("kmd.primary_excluded",
                        "if(desc.Buffer.flags&TG_GPU_ALLOCATION_DISPLAY_PRIMARY) {", body, i)
    primary_end = a._match(primary + len(normalize("if(desc.Buffer.flags&TG_GPU_ALLOCATION_DISPLAY_PRIMARY)")[0]),
                           "{", "}")
    a.require("kmd.primary_excluded", "continue;", (primary, primary_end))
    batch = a.require("kmd.primary_excluded",
                      "if(size>limit-bytes) return STATUS_GRAPHICS_NO_VIDEO_MEMORY;", body, primary_end)
    record("kmd.primary_excluded", "allocation", primary,
           "Display primaries skip the charge; every other allocation is charged")
    a.require("kmd.adapter_wide_charge", "bytes+=size;", body, batch)
    locked = a.require("kmd.adapter_wide_charge", "KeAcquireSpinLock(&e->Lock,&irql);", body, batch)
    i = a.require("kmd.low_memory", "limit=tg_gpu_ordinary_limit(ordinary_working_set(e),e->Tables->Scanout.Bytes,"
                  "low_memory(e));", body, locked)
    record("kmd.low_memory", "allocation", i, "Under the lock, low memory holds a new charge at the floor")
    charge = a.require("kmd.adapter_wide_charge", "if(bytes && !tg_gpu_ordinary_fits(e->AllocationBytes,bytes,limit)) {",
                       body, i)
    a.require("kmd.adapter_wide_charge", "e->AllocationBytes+=bytes;", body, charge)
    record("kmd.adapter_wide_charge", "allocation", charge,
           "The charge is one adapter-wide counter shared by all devices and processes")
    record("kmd.adapter_wide_charge", "policy_h", fits, "Admission is overflow-safe and inclusive")
    body = a.function("TgGpuDescribeOrdinaryMemory")
    a.require("abi.memory_trailer", ".limit_bytes=tg_gpu_ordinary_limit(working_set,scanout,low),", body)
    a.require("abi.memory_trailer", ".ceiling_bytes=tg_gpu_ordinary_ceiling(working_set,scanout),", body)
    a.require("abi.memory_trailer", ".charged_bytes=e->AllocationBytes", body)
    rounding = a.require("kmd.page_rounding", "return (bytes+PAGE_SIZE-1)&~(UINT64)(PAGE_SIZE-1);",
                         a.function("allocation_size"))
    record("kmd.page_rounding", "allocation", rounding, "Charges are rounded up to 4 KiB pages")
    release = a.require("kmd.release", "if(!(allocation->Desc.Buffer.flags&TG_GPU_ALLOCATION_DISPLAY_PRIMARY))"
                        " e->AllocationBytes-=allocation->Bytes;", a.function("TgGpuDdiDestroyAllocation"))
    record("kmd.release", "allocation", release, "Destroying a non-primary allocation returns its charge")

    # Scanout reservation order and the DirectFlip threshold.
    t = s["segment_c"]
    body = t.function("TgGpuCreateScanoutSegment")
    first = t.require("kmd.scanout_order", "NTSTATUS status = allocate_segment(Dxgk, "
                      "TG_GPU_DIRECT_FLIP_SEGMENT_BYTES, &Segment->Scanout);", body)
    t.require("kmd.scanout_order", "if ((status == STATUS_INSUFFICIENT_RESOURCES || status == STATUS_NO_MEMORY) "
              "&& !Segment->Scanout.Handle) status = allocate_segment(Dxgk, TG_GPU_SCANOUT_SEGMENT_BYTES, "
              "&Segment->Scanout);", body, first)
    record("kmd.scanout_order", "segment_c", first,
           "The DirectFlip-capable segment is reserved first; the fallback is used only after OOM")
    i = t.require("kmd.direct_flip_threshold", "Segment->Scanout.Bytes >= TG_GPU_DIRECT_FLIP_SEGMENT_BYTES",
                  t.function("TgGpuScanoutSupportsDirectFlip"))
    record("kmd.direct_flip_threshold", "segment_c", i,
           "DirectFlip is advertised only with the full-size scanout segment")
    i = t.require("kmd.segment_layout", "Description->Size = Description->CommitLimit = Segment->Scanout.Bytes;",
                  t.function("TgGpuDescribeScanoutSegment"))
    record("kmd.segment_layout", "segment_c", i, "VidMm receives the scanout size as the segment CommitLimit")
    t.require("kmd.segment_layout", "Description->Size = Description->CommitLimit = Segment->Memory.Bytes;",
              t.function("TgGpuDescribeTableSegment"))
    q = s["query"]
    body = q.function("query_adapter_info")
    i = q.require("kmd.segment_layout", "const UINT segments=e->Tables->Scanout.Handle ? TG_GPU_SCANOUT_SEGMENT : "
                  "TG_GPU_PAGING_APERTURE_SEGMENT;", body)
    j = q.require("kmd.segment_layout", "RtlCopyMemory(out->pSegmentDescriptor,&desc,descriptor_bytes);", body, i)
    j = q.require("kmd.segment_layout", "aperture.Flags.Aperture=1;", body, j)
    j = q.require("kmd.segment_layout", "RtlCopyMemory(out->pSegmentDescriptor+out->SegmentDescriptorStride, "
                  "&aperture,descriptor_bytes);", body, j)
    j = q.require("kmd.segment_layout", "status=TgGpuDescribeScanoutSegment(e->Tables,&desc);", body, j)
    q.require("kmd.segment_layout", "RtlCopyMemory(out->pSegmentDescriptor+2*out->SegmentDescriptorStride, "
              "&desc,descriptor_bytes);", body, j)
    record("kmd.segment_layout", "query", i,
           "Segments are reported as page tables, paging aperture, then the optional scanout segment")
    i = q.require("abi.adapter_ceiling", ".memory_budget_bytes=TG_GPU_MEMORY_BUDGET_BYTES", body)
    record("abi.adapter_ceiling", "query", i, "The base reply keeps the legacy 512 MiB for older UMDs")
    i = q.require("abi.memory_trailer", "if(a->OutputDataSize>=sizeof(struct tg_gpu_adapter_memory_info)) {", body, i)
    i = q.require("abi.memory_trailer", "KeAcquireSpinLock(&e->Lock,&irql); TgGpuDescribeOrdinaryMemory(e,&memory); "
                  "KeReleaseSpinLock(&e->Lock,irql);", body, i)
    record("abi.memory_trailer", "query", i,
           "Callers that ask for 240 bytes get the KMD's rule and charge, read under the admission lock")
    m = s["memory_abi"]
    i = m.require("abi.memory_trailer", "return m && tg_gpu_memory_info_valid(m) ? m->ceiling_bytes : legacy;",
                  m.function("tg_gpu_memory_ceiling"))
    record("abi.memory_trailer", "memory_abi", i, "NVK uses the trailer's ceiling only when it validates")
    m.require("nvk.kmd_headroom", "return m->charged_bytes < m->limit_bytes ? m->limit_bytes - m->charged_bytes : 0;",
              m.function("tg_gpu_memory_headroom"))

    # NVK: per-device counter, shared sections on the same charge, heap size and budget.
    k = s["kmt_c"]
    i = k.require("nvk.device_counter", "dev->budget = info->memory_budget_bytes;", k.function("tg_kmt_open_device"))
    record("nvk.device_counter", "kmt_c", i, "NVK's per-device counter uses the adapter info it is given")
    w = s["nvkmd_c"]
    body = w.function("nvk_enumerate_windows_physical_devices")
    i = w.require("nvk.device_counter", "pdev->memory_trailer = tg_kmt_query_memory(&pdev->adapter, &memory) >= 0 && "
                  "tg_gpu_memory_info_valid(&memory);", body)
    w.require("nvk.device_counter", "pdev->memory_ceiling = tg_gpu_memory_ceiling(pdev->adapter.memory_budget_bytes, "
              "pdev->memory_trailer ? &memory : NULL);", body, i)
    body = w.function("win_create_device")
    i = w.require("nvk.device_counter", "adapter.memory_budget_bytes = nvkmd_windows_memory_ceiling(pdev);", body)
    w.require("nvk.device_counter", "LONG status = tg_kmt_open_device(&dev->kmt, &adapter);", body, i)
    record("nvk.device_counter", "nvkmd_c", i,
           "Each device's counter is the KMD's ordinary ceiling, or 512 MiB without a valid trailer")
    w.require("nvk.device_counter", "return container_of(pdev, const struct nvkmd_windows_pdev, base)->memory_ceiling;",
              w.function("nvkmd_windows_memory_ceiling"))
    body = w.function("nvkmd_windows_memory_headroom")
    i = w.require("nvk.kmd_headroom", "if (!pdev->memory_trailer) return false;", body)
    i = w.require("nvk.kmd_headroom", "const LONG status = tg_kmt_query_memory(&pdev->adapter, &memory);", body, i)
    i = w.require("nvk.kmd_headroom", "if (status < 0 || !tg_gpu_memory_info_valid(&memory)) {", body, i)
    w.require("nvk.kmd_headroom", "*headroom = tg_gpu_memory_headroom(&memory);", body, i)
    k.require("nvk.device_counter", "const bool fits = dev->allocated <= dev->budget && "
              "size <= dev->budget - dev->allocated;", k.function("charge_memory"))
    body = k.function("allocate_memory")
    i = k.require("nvk.device_counter", "size = (size + TG_KMT_PAGE_SIZE - 1) & ~(TG_KMT_PAGE_SIZE - 1);", body)
    i = k.require("nvk.device_counter", "if (!charge_memory(dev, size)) return TG_KMT_NO_VIDEO_MEMORY;", body, i)
    i = k.require("nvk.shared_section_charged", "if (shared && cpu_visible) {", body, i)
    k.require("nvk.shared_section_charged", "CreateFileMappingW(", body, i)
    record("nvk.shared_section_charged", "kmt_c", i,
           "Section-backed shared CPU-visible memory is charged before its section is created")
    p = s["pdev"]
    i = p.require("nvk.heap_size", "os_get_gpu_heap_size(instance->drirc.misc.heap_memory_percent, "
                  "&instance->drirc.misc.heap_memory_percent);")
    i = p.require("nvk.heap_size", "heap_size = MIN2(heap_size, nvkmd_windows_memory_ceiling(nvkmd));", after=i)
    record("nvk.heap_size", "pdev", i, "The Windows heap size is capped at the KMD's ordinary ceiling")
    p.require("nvk.heap_size", ".size = heap_size, .flags = 0, .available = nvk_get_sysmem_heap_available,",
              after=i)
    p.require("nvk.default_budget", "return ROUND_DOWN_TO(sysmem_size_B, 1 << 20);",
              p.function("nvk_get_sysmem_heap_available"))
    body = p.function("nvk_GetPhysicalDeviceMemoryProperties2")
    i = p.require("nvk.default_budget", "float percent = 0.9f;", body)
    i = p.require("nvk.default_budget", "percent *= instance->drirc.misc.heap_memory_percent;", body, i)
    i = p.require("nvk.default_budget", "p->heapBudget[i] = vk_physical_device_heap_budget(available, percent, "
                  "heap->size, used);", body, i)
    record("nvk.default_budget", "pdev", i, "The default heapBudget scales free system RAM, bounded by the heap size")
    i = p.require("nvk.measured_budget", "tg_gpu_heap_budget(heap->size, measured ? &vidmm : NULL, "
                  "p->heapBudget[i], used);", body, i)
    record("nvk.measured_budget", "pdev", i, "The opt-in VidMm budget is also bounded by the heap size")
    i = p.require("nvk.kmd_headroom", "if (nvkmd_windows_memory_headroom(pdev->nvkmd, &pdev->vk.base, &headroom)) "
                  "budget.budget = tg_gpu_bound_heap_budget(budget.budget, budget.usage, headroom);", body, i)
    record("nvk.kmd_headroom", "pdev", i,
           "Either budget is bounded by usage plus what the KMD can still admit for all processes")
    p.require("nvk.kmd_headroom", "p->heapBudget[i] = budget.budget;", body, i)
    b = s["budget_h"]
    i = b.require("nvk.measured_budget", ".budget = measured->budget < ceiling ? measured->budget : ceiling,",
                  b.function("tg_gpu_heap_budget"))
    record("nvk.measured_budget", "budget_h", i, "A measured VidMm Budget is clamped only to the given ceiling")
    body = b.function("tg_gpu_bound_heap_budget")
    i = b.require("nvk.kmd_headroom", "const uint64_t bound = usage > UINT64_MAX - headroom ? UINT64_MAX : "
                  "usage + headroom;", body)
    i = b.require("nvk.kmd_headroom", "const uint64_t result = budget < bound ? budget : bound;", body, i)
    i = b.require("nvk.kmd_headroom", "const uint64_t minimum = budget < (UINT64_C(1) << 20) ? budget : "
                  "UINT64_C(1) << 20;", body, i)
    b.require("nvk.kmd_headroom", "return result > minimum ? result : minimum;", body, i)
    v = s["vk_pdev_h"]
    body = v.function("vk_physical_device_heap_budget")
    i = v.require("nvk.default_budget", "available_memory *= available_percent;", body)
    i = v.require("nvk.default_budget", "available_memory += used;", body, i)
    i = v.require("nvk.default_budget", "available_memory = MIN2(heap_size, available_memory);", body, i)
    v.require("nvk.default_budget", "return ROUND_DOWN_TO(available_memory, 1 << 20);", body, i)
    o = s["os_misc"]
    body = o.function("os_gpu_heap_size_calculate")
    i = o.require("os.heap_percent", "if (memory <= 1ull * 1024ull * 1024ull * 1024ull) percent = 0.25f; "
                  "else if (memory <= 4ull * 1024ull * 1024ull * 1024ull) percent = 0.5f; "
                  "else percent = 0.75f;", body)
    o.require("os.heap_percent", "return ROUND_DOWN_TO((uint64_t)(memory * percent), 1 << 20);", body, i)
    record("os.heap_percent", "os_misc", i, "Heuristic heap percentage by total physical memory")

    return SourceFacts(adapter_ceiling, working_set_max, granule, table_bytes, base_tables, growth_tables,
                       direct_flip, fallback, table_segment, paging_aperture, no_video_memory, tuple(checks))


# Arithmetic mirrors of the C expressions checked above.
def f32(value):
    return struct.unpack("<f", struct.pack("<f", value))[0]


def page_round(value):
    return (value + PAGE - 1) // PAGE * PAGE


def mib_floor(value):
    return value // MIB * MIB


def heap_memory_percent(total_ram, percent=0.0):
    """os_gpu_heap_size_calculate's percentage; 0 selects the heuristic."""
    if percent == 0.0:
        percent = 0.25 if total_ram <= 1 << 30 else 0.5 if total_ram <= 4 << 30 else 0.75
    return f32(percent)


def os_heap_size(total_ram, percent):
    """os_gpu_heap_size_calculate: ROUND_DOWN_TO((uint64_t)(memory * percent), 1 << 20)."""
    return mib_floor(int(f32(f32(float(total_ram)) * percent)))


def nvk_heap_size(total_ram, percent, ceiling):
    """NVK's Windows heap: the OS heuristic, capped at the KMD ordinary ceiling NVK uses."""
    return min(os_heap_size(total_ram, percent), ceiling)


def nvk_default_budget(free_ram, used, heap_size, percent):
    """NVK's default heapBudget: vk_physical_device_heap_budget over free system RAM."""
    available = mib_floor(max(free_ram, 0))
    scale = f32(f32(0.9) * percent)
    budget = int(f32(f32(float(available)) * scale)) + used
    return mib_floor(min(heap_size, budget))


def bound_heap_budget(budget, usage, headroom):
    """memory_budget.h tg_gpu_bound_heap_budget."""
    bound = U64_MAX if usage > U64_MAX - headroom else usage + headroom
    result = min(budget, bound)
    return max(result, min(budget, MIB))


def budget_saturation(heap_size, percent):
    """Smallest free RAM (MiB granularity) at which the default budget equals the heap size."""
    low, high = 0, 1 << 20
    if nvk_default_budget(high * MIB, 0, heap_size, percent) < heap_size:
        return None
    while low < high:
        middle = (low + high) // 2
        if nvk_default_budget(middle * MIB, 0, heap_size, percent) >= heap_size:
            high = middle
        else:
            low = middle + 1
    return low * MIB


KMD_VERSIONS = ("current", "older")


@dataclass(frozen=True)
class Admission:
    """What one start of a KMD admits and what NVK derives from it."""
    kmd: str
    working_set: int
    ceiling: int
    floor: int
    device_counter: int
    trailer: bool

    def limit(self, low_memory):
        # An older KMD has no low-memory rule; its ceiling already is the floor.
        return self.floor if low_memory and self.trailer else self.ceiling


def admission(facts, scanout_bytes, physical, kmd="current", legacy_start=False):
    floor = facts.ordinary_floor(scanout_bytes)
    if kmd == "older":
        # The base reply's 512 MiB for NVK; the KMD charges against the floor.
        return Admission(kmd, facts.adapter_ceiling, floor, floor, facts.adapter_ceiling, False)
    if kmd != "current":
        raise ValueError(f"unknown KMD version {kmd}")
    working_set = facts.start_working_set(physical, event=not legacy_start, pool=not legacy_start)
    ceiling = facts.ordinary_ceiling(scanout_bytes, working_set)
    return Admission(kmd, working_set, ceiling, floor, ceiling, True)


def contract_report(facts, total_ram, physical=None):
    physical = total_ram if physical is None else physical
    percent = heap_memory_percent(total_ram)
    os_heap = os_heap_size(total_ram, percent)
    working_set = facts.working_set(physical)
    configurations = []
    for name in SCANOUT_CONFIGURATIONS:
        scanout = facts.scanout_bytes(name)
        rows = {}
        for kmd in KMD_VERSIONS:
            rule = admission(facts, scanout, physical, kmd)
            heap = nvk_heap_size(total_ram, percent, rule.device_counter)
            rows[kmd] = {
                "kmd_ordinary_ceiling_bytes": rule.ceiling,
                "kmd_low_memory_limit_bytes": rule.limit(True),
                "nvk_device_counter_bytes": rule.device_counter,
                "nvk_heap_size_bytes": heap,
                "nvk_budget_above_ceiling_bytes": max(heap - rule.ceiling, 0),
            }
        configurations.append({"scanout": name, "scanout_segment_bytes": scanout,
                               "kmd_ordinary_floor_bytes": facts.ordinary_floor(scanout),
                               **rows["current"], "older_kmd": rows["older"]})
    return {
        "schema": 2, "mode": "contract",
        "constants": {
            "adapter_ceiling_bytes": facts.adapter_ceiling,
            "working_set_max_bytes": facts.working_set_max,
            "direct_flip_segment_bytes": facts.direct_flip_segment,
            "fallback_scanout_segment_bytes": facts.fallback_segment,
            "table_segment_bytes": facts.table_segment,
            "max_table_segment_bytes": facts.max_table_bytes,
            "paging_aperture_bytes": facts.paging_aperture,
            "no_video_memory_status": f"0x{facts.no_video_memory:08x}",
        },
        "start": {
            "physical_ram_bytes": physical, "working_set_bytes": working_set,
            "table_segment_bytes": facts.table_pool(working_set),
            "legacy_start": {"working_set_bytes": facts.adapter_ceiling,
                             "table_segment_bytes": facts.table_segment,
                             "when": "the low-memory event cannot be opened or the larger pool cannot be reserved"},
        },
        "nvk": {
            "total_ram_bytes": total_ram, "heap_memory_percent": percent,
            "os_heap_size_bytes": os_heap,
            "default_budget_reaches_os_heap_size_at_free_ram_bytes": budget_saturation(os_heap, percent),
        },
        "configurations": configurations,
        "checks": list(facts.checks),
        "scope": ("Source-derived. The scanout size obtained on a given boot, the RAM the memory manager "
                  "reports, whether the start used the larger pool, the OS low-memory condition and the "
                  "bytes already charged by other processes are not determined by source."),
    }


def replay(facts, scanout, others, requests, free_ram, total_ram, percent=0.0, max_requests=256,
           physical=None, kmd="current", legacy_start=False, low_memory_below=None):
    """One new process allocating `requests` (cycled) until the first rejection.

    `others` is the adapter-wide charge already held by other processes (for example DWM);
    `free_ram` is free physical memory before this process allocates. The OS signals its
    low-memory condition while free RAM is below `low_memory_below` (None: never).
    """
    if scanout not in SCANOUT_CONFIGURATIONS:
        raise ValueError(f"unknown scanout configuration {scanout}")
    if others < 0 or free_ram < 0 or total_ram <= 0 or max_requests <= 0 or \
            not requests or any(r <= 0 for r in requests) or (physical is not None and physical < 0) or \
            (low_memory_below is not None and low_memory_below < 0):
        raise ValueError("sizes must be positive and others/free RAM/thresholds non-negative")
    physical = total_ram if physical is None else physical
    rule = admission(facts, facts.scanout_bytes(scanout), physical, kmd, legacy_start)
    heap_percent = heap_memory_percent(total_ram, percent)
    heap = nvk_heap_size(total_ram, heap_percent, rule.device_counter)
    if not heap:
        raise ValueError("NVK reports no heap for this total RAM")
    charged, device, used = page_round(others), 0, 0
    accepted, rejection = [], None
    for index in range(max_requests):
        size = page_round(requests[index % len(requests)])
        low = low_memory_below is not None and free_ram - used < low_memory_below
        limit = rule.limit(low)
        budget = nvk_default_budget(free_ram - used, used, heap, heap_percent)
        if rule.trailer:
            budget = bound_heap_budget(budget, used, max(limit - charged, 0))
        if size > rule.device_counter - device:
            reason = "nvk-device-counter"
        elif charged > limit or size > limit - charged:
            reason = "kmd-ordinary-limit"
        else:
            charged += size
            device += size
            used += size
            accepted.append(size)
            continue
        rejection = {
            "request_index": index, "request_bytes": size, "reason": reason, "low_memory": low,
            "status": f"0x{facts.no_video_memory:08x}", "vk_result": "VK_ERROR_OUT_OF_DEVICE_MEMORY",
            "process_usage_bytes": used, "adapter_charged_bytes": charged,
            "kmd_limit_bytes": limit, "kmd_headroom_bytes": max(limit - charged, 0),
            "nvk_heap_budget_bytes": budget, "nvk_heap_usage_bytes": used,
            "nvk_advertised_headroom_bytes": max(budget - used, 0),
        }
        break
    return {
        "schema": 2, "mode": "replay",
        "inputs": {"scanout": scanout, "others_bytes": others, "requests_bytes": list(requests),
                   "free_ram_bytes": free_ram, "total_ram_bytes": total_ram, "physical_ram_bytes": physical,
                   "kmd": kmd, "legacy_start": legacy_start, "low_memory_below_bytes": low_memory_below,
                   "heap_memory_percent_option": percent, "max_requests": max_requests},
        "kmd_working_set_bytes": rule.working_set,
        "kmd_ordinary_ceiling_bytes": rule.ceiling, "kmd_ordinary_floor_bytes": rule.floor,
        "nvk_device_counter_bytes": rule.device_counter, "nvk_heap_size_bytes": heap,
        "accepted": {"count": len(accepted), "bytes": sum(accepted)},
        "rejection": rejection,
        "assumptions": [
            "Each request is one allocation in its own KMD batch.",
            "Other processes neither allocate nor free during the replay.",
            "Free RAM falls by this process's accepted bytes and already reflects other processes.",
            "NVK reports its default estimate; NVK_WINDOWS_BUDGET_GROUP is unset.",
            "Both rejection reasons return the same NTSTATUS and Vulkan result to the application.",
            "VidMm residency, paging and commit limits are not modelled.",
        ],
    }


PROBE_SEGMENT = re.compile(r"segment (\d+): CommitLimit=(\d+) BytesCommitted=(\d+) BytesResident=(\d+) "
                           r"Aperture=(\d+) SegmentProperties=0x([0-9a-fA-F]{16})")
PROBE_SEGMENT_END = re.compile(r"segment (\d+): D3DKMTQueryStatistics status=0x([0-9a-fA-F]{8})")
PROBE_GROUP = re.compile(r"(before device|device open|allocation resident|allocation freed): "
                         r"group=(local|non-local) Budget=(\d+) CurrentUsage=(\d+) "
                         r"CurrentReservation=(\d+) AvailableForReservation=(\d+)")
PROBE_ADAPTER = re.compile(r"GM20B luid=([0-9a-fA-F]{16}) ceiling=(\d+) allocation=(\d+)")
PROBE_STATUS = re.compile(r"(scan|tg_kmt_open_device|tg_kmt_allocate|tg_kmt_free|tg_kmt_close_device) "
                          r"status=0x([0-9a-fA-F]{8})")
PROBE_TRAILER = re.compile(r"(before device|allocation resident|allocation freed): memory trailer valid=([01]) "
                           r"version=0x([0-9a-fA-F]{8}) flags=0x([0-9a-fA-F]{8}) limit=(\d+) ceiling=(\d+) "
                           r"floor=(\d+) charged=(\d+) scanout=(\d+) tables=(\d+) physical=(\d+)")
PROBE_TRAILER_STATUS = re.compile(r"(before device|allocation resident|allocation freed): memory trailer "
                                  r"status=0x([0-9a-fA-F]{8})")
PROBE_MEASURED = re.compile(r"MEASURED: ordinary allocations are charged to the (local|non-local) group; "
                            r"with NVK_WINDOWS_BUDGET_GROUP=(local|non-local) the heap would report "
                            r"heapBudget=(\d+) heapUsage=(\d+)")


def decode_text(data):
    """Probe captures may be UTF-8 (with or without BOM) or PowerShell UTF-16."""
    if data.startswith(b"\xff\xfe") or data.startswith(b"\xfe\xff"):
        return data.decode("utf-16")
    return data.decode("utf-8-sig")


def identify_scanout(facts, segments):
    """Map VidMm segment rows to the KMD layout, or raise ProbeError.

    The KMD reports page tables, the paging aperture and an optional scanout segment in
    that order; VidMm may append its implicit system-memory segment. Rows that do not fit
    this layout are reported unchanged rather than guessed.
    """
    if len(segments) < 2:
        raise ProbeError("fewer than two segment rows")
    table, aperture = segments[0], segments[1]
    if table["aperture"] or table["commit_limit"] not in facts.table_pool_sizes():
        raise ProbeError("segment 0 is not a page-table segment the KMD can reserve")
    if not aperture["aperture"]:
        raise ProbeError("segment 1 is not an aperture segment")
    rest = segments[2:]
    scanout = None
    if rest and not rest[0]["aperture"]:
        if rest[0]["commit_limit"] not in (facts.direct_flip_segment, facts.fallback_segment):
            raise ProbeError("segment 2 is neither scanout size nor an aperture segment")
        scanout, rest = rest[0], rest[1:]
    if len(rest) > 1 or any(not row["aperture"] for row in rest):
        raise ProbeError("unexpected segments after the KMD layout")
    if scanout is None:
        return "none", 0
    size = scanout["commit_limit"]
    return ("direct-flip" if size == facts.direct_flip_segment else "fallback"), size


def check_trailer(facts, trailer, scanout, tables):
    """Findings for a valid trailer that disagrees with the segments or the source rule."""
    findings = []
    if trailer["scanout_bytes"] != scanout:
        findings.append({"id": "trailer-scanout-differs-from-segments", "trailer": trailer["scanout_bytes"],
                         "segments": scanout})
    if trailer["table_bytes"] != tables:
        findings.append({"id": "trailer-tables-differ-from-segment", "trailer": trailer["table_bytes"],
                         "segment": tables})
    grown = facts.working_set(trailer["physical_bytes"])
    if tables == facts.table_pool(grown):
        expected, start = facts.ordinary_ceiling(trailer["scanout_bytes"], grown), "grown"
    elif tables == facts.table_segment:
        expected, start = facts.ordinary_floor(trailer["scanout_bytes"]), "legacy"
    else:
        findings.append({"id": "trailer-tables-not-from-source-rule", "table_bytes": tables,
                         "physical_bytes": trailer["physical_bytes"]})
        return findings, None
    if trailer["ceiling_bytes"] != expected:
        findings.append({"id": "trailer-ceiling-differs-from-source-rule", "start": start,
                         "trailer": trailer["ceiling_bytes"], "source": expected})
    return findings, start


def analyze_probe(facts, text):
    segments, end, groups, statuses, trailers, trailer_status = {}, None, {}, [], {}, {}
    adapter = measured = None
    for raw in text.splitlines():
        line = raw.strip()
        if m := PROBE_SEGMENT.fullmatch(line):
            index = int(m.group(1))
            if index in segments:
                raise ProbeError(f"segment {index} appears twice")
            segments[index] = {"index": index, "commit_limit": int(m.group(2)), "committed": int(m.group(3)),
                               "resident": int(m.group(4)), "aperture": int(m.group(5)),
                               "properties": "0x" + m.group(6).lower()}
        elif m := PROBE_SEGMENT_END.fullmatch(line):
            if end is not None:
                raise ProbeError("two segment terminators")
            end = {"index": int(m.group(1)), "status": "0x" + m.group(2).lower()}
        elif m := PROBE_GROUP.fullmatch(line):
            groups.setdefault(m.group(1), {})[m.group(2)] = {
                "budget": int(m.group(3)), "usage": int(m.group(4)),
                "reservation": int(m.group(5)), "available_for_reservation": int(m.group(6))}
        elif m := PROBE_ADAPTER.fullmatch(line):
            adapter = {"luid": m.group(1).lower(), "ceiling_bytes": int(m.group(2)),
                       "allocation_bytes": int(m.group(3))}
        elif m := PROBE_STATUS.fullmatch(line):
            statuses.append({"operation": m.group(1), "status": "0x" + m.group(2).lower()})
        elif m := PROBE_MEASURED.fullmatch(line):
            measured = {"group": m.group(1), "heap_budget": int(m.group(3)), "heap_usage": int(m.group(4))}
        elif m := PROBE_TRAILER.fullmatch(line):
            if m.group(1) in trailers or m.group(1) in trailer_status:
                raise ProbeError(f"two memory trailers for {m.group(1)}")
            names = ("limit_bytes", "ceiling_bytes", "floor_bytes", "charged_bytes", "scanout_bytes",
                     "table_bytes", "physical_bytes")
            trailers[m.group(1)] = {"valid": m.group(2) == "1", "version": "0x" + m.group(3).lower(),
                                    "flags": int(m.group(4), 16),
                                    **{k: int(v) for k, v in zip(names, m.groups()[4:])}}
        elif m := PROBE_TRAILER_STATUS.fullmatch(line):
            if m.group(1) in trailers or m.group(1) in trailer_status:
                raise ProbeError(f"two memory trailers for {m.group(1)}")
            trailer_status[m.group(1)] = "0x" + m.group(2).lower()
    if adapter is None:
        raise ProbeError("no GM20B adapter line; the probe did not reach segment statistics")
    rows = [segments[i] for i in sorted(segments)]
    if [row["index"] for row in rows] != list(range(len(rows))):
        raise ProbeError("segment rows are not contiguous from 0")
    if end is None or end["index"] != len(rows):
        raise ProbeError("the segment list has no terminating status after its last row")
    configuration, scanout = identify_scanout(facts, rows)
    findings = []
    first = trailers.get("before device")
    if first and first["valid"]:
        kmd = "current"
        ceiling, headroom = first["ceiling_bytes"], max(first["limit_bytes"] - first["charged_bytes"], 0)
        trailer_findings, start = check_trailer(facts, first, scanout, rows[0]["commit_limit"])
        findings += trailer_findings
        if first["flags"] & 1:
            findings.append({"id": "low-memory-condition", "phase": "before device",
                             "limit_bytes": first["limit_bytes"]})
    else:
        # No trailer: an older KMD charging against the legacy rule.
        kmd, start, headroom = "older", "legacy", None
        ceiling = facts.ordinary_floor(scanout)
        findings.append({"id": "no-memory-trailer", "trailer_status": trailer_status.get("before device"),
                         "trailer_valid": None if first is None else first["valid"]})
        if rows[0]["commit_limit"] != facts.table_segment:
            findings.append({"id": "table-segment-without-trailer", "segment": rows[0]["commit_limit"]})
    if adapter["ceiling_bytes"] != facts.adapter_ceiling:
        findings.append({"id": "adapter-ceiling-differs-from-source",
                         "reported": adapter["ceiling_bytes"], "source": facts.adapter_ceiling})
    for phase in sorted(groups):
        for group, values in sorted(groups[phase].items()):
            if values["budget"] > ceiling:
                findings.append({"id": "vidmm-budget-above-kmd-ceiling", "phase": phase, "group": group,
                                 "budget_bytes": values["budget"], "kmd_ordinary_ceiling_bytes": ceiling})
    if measured and measured["heap_budget"] > ceiling:
        findings.append({"id": "measured-heap-budget-above-kmd-ceiling", "group": measured["group"],
                         "heap_budget_bytes": measured["heap_budget"], "kmd_ordinary_ceiling_bytes": ceiling})
    for record in statuses:
        if int(record["status"], 16) == facts.no_video_memory:
            findings.append({"id": "allocation-rejected-no-video-memory", **record,
                             "possible_sources": ["nvk-device-counter", "kmd-ordinary-limit"]})
    return {
        "schema": 2, "mode": "probe", "adapter": adapter, "segments": rows, "segment_end": end,
        "scanout": {"configuration": configuration, "segment_bytes": scanout},
        "kmd": kmd, "start": start, "kmd_ordinary_ceiling_bytes": ceiling,
        "kmd_headroom_before_device_bytes": headroom, "memory_trailers": trailers,
        "memory_trailer_status": trailer_status, "vidmm": groups, "measured": measured,
        "statuses": statuses, "findings": findings,
        "scope": ("With a trailer, the headroom is what every process together could still charge when the "
                  "probe started; without one, the charge held by other processes is not printed."),
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=ROOT, help="engine checkout (default: this tree)")
    sub = parser.add_subparsers(dest="mode", required=True)
    contract = sub.add_parser("contract", help="check source statements and print derived ceilings")
    contract.add_argument("--total-ram-mib", type=int, default=4096)
    contract.add_argument("--physical-mib", type=int, help="RAM the KMD sees (default: --total-ram-mib)")
    rep = sub.add_parser("replay", help="replay one process's allocations against the KMD rule")
    rep.add_argument("--scanout", choices=SCANOUT_CONFIGURATIONS, required=True)
    rep.add_argument("--others-mib", type=int, default=0, help="charge already held by other processes")
    rep.add_argument("--chunk-mib", type=int, action="append", required=True,
                     help="request size; repeat to cycle several sizes")
    rep.add_argument("--free-ram-mib", type=int, required=True)
    rep.add_argument("--total-ram-mib", type=int, default=4096)
    rep.add_argument("--heap-memory-percent", type=float, default=0.0, help="drirc value; 0 selects the heuristic")
    rep.add_argument("--max-requests", type=int, default=256)
    rep.add_argument("--physical-mib", type=int, help="RAM the KMD sees (default: --total-ram-mib)")
    rep.add_argument("--kmd", choices=KMD_VERSIONS, default="current")
    rep.add_argument("--legacy-start", action="store_true",
                     help="the start kept the legacy working set (no low-memory event or table pool)")
    rep.add_argument("--low-memory-below-mib", type=int,
                     help="free RAM below which the OS signals its low-memory condition (default: never)")
    probe = sub.add_parser("probe", help="interpret nvk-windows-memory-check.exe output")
    probe.add_argument("log", type=Path)
    args = parser.parse_args(argv)
    try:
        facts = check_sources(args.root)
    except ContractError as error:
        print(f"source contract changed: {error}", file=sys.stderr)
        return 4
    if args.mode == "contract":
        if args.total_ram_mib <= 0 or (args.physical_mib is not None and args.physical_mib < 0):
            parser.error("RAM sizes must be positive")
        report = contract_report(facts, args.total_ram_mib * MIB,
                                 None if args.physical_mib is None else args.physical_mib * MIB)
    elif args.mode == "replay":
        if not 0.0 <= args.heap_memory_percent <= 1.0:
            parser.error("--heap-memory-percent must be within [0, 1]")
        try:
            report = replay(facts, args.scanout, args.others_mib * MIB, [c * MIB for c in args.chunk_mib],
                            args.free_ram_mib * MIB, args.total_ram_mib * MIB, args.heap_memory_percent,
                            args.max_requests,
                            None if args.physical_mib is None else args.physical_mib * MIB, args.kmd,
                            args.legacy_start,
                            None if args.low_memory_below_mib is None else args.low_memory_below_mib * MIB)
        except ValueError as error:
            parser.error(str(error))
    else:
        try:
            report = analyze_probe(facts, decode_text(args.log.read_bytes()))
        except (ProbeError, UnicodeDecodeError) as error:
            print(f"probe output not recognized: {error}", file=sys.stderr)
            return 3
    print(json.dumps(report, indent=1, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
