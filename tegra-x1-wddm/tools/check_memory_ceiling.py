#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Derive the GM20B KMD ordinary-allocation ceiling from source and compare NVK's reports with it.

contract  Check the source statements that define the KMD admission ceiling and NVK's heap
          reports, then print the derived ceilings for each scanout reservation.
replay    Replay page-rounded allocation requests from one new process against the NVK
          per-device counter and the KMD's adapter-wide admission rule.
probe     Interpret the text printed by nvk-windows-memory-check.exe: identify the scanout
          segment from the segment statistics and compare VidMm and NVK values with the ceiling.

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
SCANOUT_CONFIGURATIONS = ("direct-flip", "fallback", "none")

FILES = {
    "abi": "src/nouveau/vulkan/nvkmd/windows/adapter_abi.h",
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
    adapter_ceiling: int
    direct_flip_segment: int
    fallback_segment: int
    table_segment: int
    paging_aperture: int
    no_video_memory: int
    checks: tuple

    def scanout_bytes(self, configuration):
        return {"direct-flip": self.direct_flip_segment, "fallback": self.fallback_segment,
                "none": 0}[configuration]

    def ordinary_ceiling(self, scanout_bytes):
        # allocation.c: limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes
        return self.adapter_ceiling - scanout_bytes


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

    # KMD admission: one adapter-wide counter, the scanout segment deducted, primaries excluded.
    a = s["allocation"]
    body = a.function("TgGpuDdiCreateAllocation")
    a.require("kmd.adapter_wide_charge", "TG_GPU_CONTEXT_ENGINE *e=adapter;", body)
    i = a.require("kmd.ordinary_limit", "limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes;", body)
    record("kmd.ordinary_limit", "allocation", i,
           "Ordinary allocations are limited to the adapter ceiling minus the scanout segment")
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
    charge = a.require("kmd.adapter_wide_charge",
                       "if(e->AllocationBytes>limit || bytes>limit-e->AllocationBytes) {", body, batch)
    a.require("kmd.adapter_wide_charge", "e->AllocationBytes+=bytes;", body, charge)
    record("kmd.adapter_wide_charge", "allocation", charge,
           "The charge is one adapter-wide counter shared by all devices and processes")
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
    c = s["adapter_c"]
    c.require("kmd.table_segment", "TgGpuCreateTableSegment(&a->Engine.Dxgk,TG_GPU_EXPLICIT_TABLE_SEGMENT, "
              "TG_GPU_ADAPTER_TABLE_BYTES,&a->Tables);")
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
    record("abi.adapter_ceiling", "query", i, "The adapter query reports the raw ceiling, not the ordinary limit")

    # NVK: per-device counter, shared sections on the same charge, heap size and budget.
    k = s["kmt_c"]
    i = k.require("nvk.device_counter", "dev->budget = info->memory_budget_bytes;", k.function("tg_kmt_open_device"))
    record("nvk.device_counter", "kmt_c", i, "NVK's per-device counter uses the raw adapter ceiling")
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
    i = p.require("nvk.heap_size", "heap_size = MIN2(heap_size, adapter->memory_budget_bytes);", after=i)
    record("nvk.heap_size", "pdev", i, "The Windows heap size is capped at the raw adapter ceiling")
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
    b = s["budget_h"]
    i = b.require("nvk.measured_budget", ".budget = measured->budget < ceiling ? measured->budget : ceiling,",
                  b.function("tg_gpu_heap_budget"))
    record("nvk.measured_budget", "budget_h", i, "A measured VidMm Budget is clamped only to the given ceiling")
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

    return SourceFacts(adapter_ceiling, direct_flip, fallback, table_segment, paging_aperture,
                       no_video_memory, tuple(checks))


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


def nvk_heap_size(facts, total_ram, percent):
    # ROUND_DOWN_TO((uint64_t)(memory * percent), 1 << 20), then MIN2 with the adapter ceiling.
    return min(mib_floor(int(f32(f32(float(total_ram)) * percent))), facts.adapter_ceiling)


def nvk_default_budget(free_ram, used, heap_size, percent):
    """NVK's default heapBudget: vk_physical_device_heap_budget over free system RAM."""
    available = mib_floor(max(free_ram, 0))
    scale = f32(f32(0.9) * percent)
    budget = int(f32(f32(float(available)) * scale)) + used
    return mib_floor(min(heap_size, budget))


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


def contract_report(facts, total_ram):
    percent = heap_memory_percent(total_ram)
    heap = nvk_heap_size(facts, total_ram, percent)
    configurations = []
    for name in SCANOUT_CONFIGURATIONS:
        scanout = facts.scanout_bytes(name)
        ceiling = facts.ordinary_ceiling(scanout)
        configurations.append({
            "scanout": name, "scanout_segment_bytes": scanout,
            "kmd_ordinary_ceiling_bytes": ceiling,
            "nvk_heap_size_bytes": heap,
            "nvk_budget_above_ceiling_bytes": max(heap - ceiling, 0),
        })
    return {
        "schema": 1, "mode": "contract",
        "constants": {
            "adapter_ceiling_bytes": facts.adapter_ceiling,
            "direct_flip_segment_bytes": facts.direct_flip_segment,
            "fallback_scanout_segment_bytes": facts.fallback_segment,
            "table_segment_bytes": facts.table_segment,
            "paging_aperture_bytes": facts.paging_aperture,
            "no_video_memory_status": f"0x{facts.no_video_memory:08x}",
        },
        "nvk": {
            "total_ram_bytes": total_ram, "heap_memory_percent": percent,
            "heap_size_bytes": heap,
            "default_budget_reaches_heap_size_at_free_ram_bytes": budget_saturation(heap, percent),
        },
        "configurations": configurations,
        "checks": list(facts.checks),
        "scope": ("Source-derived. The scanout size obtained on a given boot and the bytes "
                  "already charged by other processes are not determined by source."),
    }


def replay(facts, scanout, others, requests, free_ram, total_ram, percent=0.0, max_requests=256):
    """One new process allocating `requests` (cycled) until the first rejection.

    `others` is the adapter-wide charge already held by other processes (for example DWM);
    `free_ram` is free physical memory before this process allocates.
    """
    if scanout not in SCANOUT_CONFIGURATIONS:
        raise ValueError(f"unknown scanout configuration {scanout}")
    if others < 0 or free_ram < 0 or total_ram <= 0 or max_requests <= 0 or \
            not requests or any(r <= 0 for r in requests):
        raise ValueError("sizes must be positive and others/free RAM non-negative")
    ceiling = facts.ordinary_ceiling(facts.scanout_bytes(scanout))
    heap_percent = heap_memory_percent(total_ram, percent)
    heap = nvk_heap_size(facts, total_ram, heap_percent)
    if not heap:
        raise ValueError("NVK reports no heap for this total RAM")
    charged, device, used = page_round(others), 0, 0
    accepted, rejection = [], None
    for index in range(max_requests):
        size = page_round(requests[index % len(requests)])
        budget = nvk_default_budget(free_ram - used, used, heap, heap_percent)
        if size > facts.adapter_ceiling - device:
            reason = "nvk-device-counter"
        elif charged > ceiling or size > ceiling - charged:
            reason = "kmd-ordinary-ceiling"
        else:
            charged += size
            device += size
            used += size
            accepted.append(size)
            continue
        rejection = {
            "request_index": index, "request_bytes": size, "reason": reason,
            "status": f"0x{facts.no_video_memory:08x}", "vk_result": "VK_ERROR_OUT_OF_DEVICE_MEMORY",
            "process_usage_bytes": used, "adapter_charged_bytes": charged,
            "kmd_headroom_bytes": max(ceiling - charged, 0),
            "nvk_heap_budget_bytes": budget, "nvk_heap_usage_bytes": used,
            "nvk_advertised_headroom_bytes": max(budget - used, 0),
        }
        break
    return {
        "schema": 1, "mode": "replay",
        "inputs": {"scanout": scanout, "others_bytes": others, "requests_bytes": list(requests),
                   "free_ram_bytes": free_ram, "total_ram_bytes": total_ram,
                   "heap_memory_percent_option": percent, "max_requests": max_requests},
        "kmd_ordinary_ceiling_bytes": ceiling, "nvk_heap_size_bytes": heap,
        "accepted": {"count": len(accepted), "bytes": sum(accepted)},
        "rejection": rejection,
        "assumptions": [
            "Each request is one allocation in its own KMD batch.",
            "Other processes neither allocate nor free during the replay.",
            "Free RAM falls by this process's accepted bytes and already reflects other processes.",
            "NVK reports its default estimate; NVK_WINDOWS_BUDGET_GROUP is unset.",
            "Both rejection reasons return the same NTSTATUS and Vulkan result to the application.",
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
    if table["aperture"] or table["commit_limit"] != facts.table_segment:
        raise ProbeError("segment 0 is not the page-table segment declared by the KMD")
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


def analyze_probe(facts, text):
    segments, end, groups, statuses = {}, None, {}, []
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
    if adapter is None:
        raise ProbeError("no GM20B adapter line; the probe did not reach segment statistics")
    rows = [segments[i] for i in sorted(segments)]
    if [row["index"] for row in rows] != list(range(len(rows))):
        raise ProbeError("segment rows are not contiguous from 0")
    if end is None or end["index"] != len(rows):
        raise ProbeError("the segment list has no terminating status after its last row")
    configuration, scanout = identify_scanout(facts, rows)
    ceiling = facts.ordinary_ceiling(scanout)
    findings = []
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
                             "possible_sources": ["nvk-device-counter", "kmd-ordinary-ceiling"]})
    return {
        "schema": 1, "mode": "probe", "adapter": adapter, "segments": rows, "segment_end": end,
        "scanout": {"configuration": configuration, "segment_bytes": scanout},
        "kmd_ordinary_ceiling_bytes": ceiling, "vidmm": groups, "measured": measured,
        "statuses": statuses, "findings": findings,
        "scope": ("The adapter-wide charge held by other processes is not printed by the probe; "
                  "a new process can obtain at most the ceiling minus that charge."),
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=ROOT, help="engine checkout (default: this tree)")
    sub = parser.add_subparsers(dest="mode", required=True)
    contract = sub.add_parser("contract", help="check source statements and print derived ceilings")
    contract.add_argument("--total-ram-mib", type=int, default=4096)
    rep = sub.add_parser("replay", help="replay one process's allocations against the KMD rule")
    rep.add_argument("--scanout", choices=SCANOUT_CONFIGURATIONS, required=True)
    rep.add_argument("--others-mib", type=int, default=0, help="charge already held by other processes")
    rep.add_argument("--chunk-mib", type=int, action="append", required=True,
                     help="request size; repeat to cycle several sizes")
    rep.add_argument("--free-ram-mib", type=int, required=True)
    rep.add_argument("--total-ram-mib", type=int, default=4096)
    rep.add_argument("--heap-memory-percent", type=float, default=0.0, help="drirc value; 0 selects the heuristic")
    rep.add_argument("--max-requests", type=int, default=256)
    probe = sub.add_parser("probe", help="interpret nvk-windows-memory-check.exe output")
    probe.add_argument("log", type=Path)
    args = parser.parse_args(argv)
    try:
        facts = check_sources(args.root)
    except ContractError as error:
        print(f"source contract changed: {error}", file=sys.stderr)
        return 4
    if args.mode == "contract":
        report = contract_report(facts, args.total_ram_mib * MIB)
    elif args.mode == "replay":
        if not 0.0 <= args.heap_memory_percent <= 1.0:
            parser.error("--heap-memory-percent must be within [0, 1]")
        try:
            report = replay(facts, args.scanout, args.others_mib * MIB, [c * MIB for c in args.chunk_mib],
                            args.free_ram_mib * MIB, args.total_ram_mib * MIB, args.heap_memory_percent,
                            args.max_requests)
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
