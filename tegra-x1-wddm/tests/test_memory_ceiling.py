# SPDX-License-Identifier: MIT
"""Controls for tools/check_memory_ceiling.py. Host-only; no device or network access."""
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(__file__).resolve().parents[1] / "tools/check_memory_ceiling.py"
spec = importlib.util.spec_from_file_location("check_memory_ceiling", TOOL)
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

MIB = 1 << 20
FACTS = tool.check_sources()


class SourceTree:
    """A copy of only the files the tool reads, for drift controls."""

    def __init__(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        for rel in tool.FILES.values():
            target = self.root / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(tool.ROOT / rel, target)

    def edit(self, key, old, new):
        path = self.root / tool.FILES[key]
        text = path.read_text(encoding="utf-8")
        if old not in text:
            raise AssertionError(f"control text no longer present in {tool.FILES[key]}: {old!r}")
        path.write_text(text.replace(old, new, 1), encoding="utf-8")

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.directory.cleanup()


class SourceContract(unittest.TestCase):
    def test_current_tree(self):
        self.assertEqual(FACTS.adapter_ceiling, 512 * MIB)
        self.assertEqual(FACTS.working_set_max, 2048 * MIB)
        self.assertEqual(FACTS.granule, 64 * MIB)
        self.assertEqual((FACTS.base_tables, FACTS.growth_tables, FACTS.table_bytes), (128, 2, 128 * 1024))
        self.assertEqual(FACTS.direct_flip_segment, 200 * MIB)
        self.assertEqual(FACTS.fallback_segment, 16 * MIB)
        self.assertEqual(FACTS.table_segment, 16 * MIB)
        self.assertEqual(FACTS.max_table_bytes, 22 * MIB)
        self.assertEqual(FACTS.paging_aperture, MIB)
        self.assertEqual(FACTS.no_video_memory, 0xC01E0100)
        scanouts = [FACTS.scanout_bytes(c) for c in tool.SCANOUT_CONFIGURATIONS]
        self.assertEqual([FACTS.ordinary_ceiling(s) for s in scanouts], [312 * MIB, 496 * MIB, 512 * MIB])
        grown = FACTS.working_set(4096 * MIB)
        self.assertEqual([FACTS.ordinary_ceiling(s, grown) for s in scanouts], [1784 * MIB, 1968 * MIB, 1984 * MIB])
        self.assertEqual([FACTS.ordinary_limit(s, grown, True) for s in scanouts], [312 * MIB, 496 * MIB, 512 * MIB])

    def test_recorded_lines_point_at_the_statements(self):
        expected = {
            "kmd.ordinary_limit": "limit=tg_gpu_ordinary_ceiling(ordinary_working_set(e),e->Tables->Scanout.Bytes);",
            "kmd.low_memory": "if(w>TG_GPU_MEMORY_BUDGET_BYTES && !(event=open_low_memory()))",
            "kmd.working_set": "#define TG_GPU_WORKING_SET_MAX_BYTES",
            "kmd.table_segment": "uint64_t tables = TG_GPU_BASE_TABLE_COUNT;",
            "kmd.primary_excluded": "TG_GPU_ALLOCATION_DISPLAY_PRIMARY) {",
            "kmd.adapter_wide_charge": "if(bytes && !tg_gpu_ordinary_fits(e->AllocationBytes,bytes,limit)) {",
            "kmd.scanout_order": "TG_GPU_DIRECT_FLIP_SEGMENT_BYTES, &Segment->Scanout",
            "abi.memory_trailer": "KeAcquireSpinLock(&e->Lock,&irql);",
            "nvk.heap_size": "heap_size = MIN2(heap_size, nvkmd_windows_memory_ceiling(nvkmd));",
            "nvk.device_counter": "dev->budget = info->memory_budget_bytes;",
            "nvk.kmd_headroom": "if (nvkmd_windows_memory_headroom(pdev->nvkmd, &pdev->vk.base, &headroom))",
        }
        lines = {}
        for check in FACTS.checks:
            text = (tool.ROOT / check["file"]).read_text(encoding="utf-8").splitlines()[check["line"] - 1]
            lines.setdefault(check["id"], []).append(text)
        for check_id, text in expected.items():
            # Some record of the check points at the statement itself.
            self.assertTrue(any(text in line for line in lines[check_id]), (check_id, lines[check_id]))

    def assertDrift(self, key, old, new, check_id):
        with SourceTree() as tree:
            tree.edit(key, old, new)
            with self.assertRaises(tool.ContractError) as caught:
                tool.check_sources(tree.root)
            self.assertIn(check_id, str(caught.exception))

    def test_limit_without_scanout_deduction(self):
        self.assertDrift("policy_h", "const uint64_t grown = working_set > scanout_bytes ? working_set - scanout_bytes : 0;",
                         "const uint64_t grown = working_set;", "kmd.ordinary_limit")

    def test_precheck_returns_to_the_fixed_budget(self):
        self.assertDrift("allocation",
                         "limit=tg_gpu_ordinary_ceiling(ordinary_working_set(e),e->Tables->Scanout.Bytes);",
                         "limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes;", "kmd.ordinary_limit")

    def test_commented_statement_is_not_source(self):
        self.assertDrift("allocation",
                         "limit=tg_gpu_ordinary_limit(ordinary_working_set(e),e->Tables->Scanout.Bytes,low_memory(e));",
                         "/* limit=tg_gpu_ordinary_limit(ordinary_working_set(e),e->Tables->Scanout.Bytes,"
                         "low_memory(e)); */ limit=TG_GPU_MEMORY_BUDGET_BYTES;", "kmd.low_memory")

    def test_low_memory_ignored(self):
        self.assertDrift("allocation", "e->Tables->Scanout.Bytes,low_memory(e));", "e->Tables->Scanout.Bytes,FALSE);",
                         "kmd.low_memory")

    def test_growth_without_the_event(self):
        self.assertDrift("adapter_c", "if(w>TG_GPU_MEMORY_BUDGET_BYTES && !(event=open_low_memory()))\n"
                         "        w=TG_GPU_MEMORY_BUDGET_BYTES;", "event=open_low_memory();", "kmd.low_memory")
        self.assertDrift("adapter_c", 'L"\\\\KernelObjects\\\\LowMemoryCondition"',
                         'L"\\\\KernelObjects\\\\HighMemoryCondition"', "kmd.low_memory")

    def test_table_pool_fallback_removed(self):
        self.assertDrift("adapter_c", "(status==STATUS_NO_MEMORY || status==STATUS_INSUFFICIENT_RESOURCES)) {",
                         "(status==STATUS_NO_MEMORY)) {", "kmd.table_segment")
        self.assertDrift("policy_h", "uint64_t tables = TG_GPU_BASE_TABLE_COUNT;", "uint64_t tables = 0;",
                         "kmd.table_segment")

    def test_trailer_read_without_the_lock(self):
        self.assertDrift("query", "            KeAcquireSpinLock(&e->Lock,&irql);\n            "
                         "TgGpuDescribeOrdinaryMemory(e,&memory);", "            "
                         "TgGpuDescribeOrdinaryMemory(e,&memory);", "abi.memory_trailer")
        self.assertDrift("memory_abi", "return m && tg_gpu_memory_info_valid(m) ? m->ceiling_bytes : legacy;",
                         "return m ? m->ceiling_bytes : legacy;", "abi.memory_trailer")

    def test_primaries_charged(self):
        self.assertDrift("allocation", "return STATUS_INVALID_PARAMETER;\n            continue;\n        }",
                         "return STATUS_INVALID_PARAMETER;\n        }", "kmd.primary_excluded")

    def test_charge_no_longer_adapter_wide(self):
        self.assertDrift("allocation", "e->AllocationBytes+=bytes;", "d->AllocationBytes+=bytes;",
                         "kmd.adapter_wide_charge")

    def test_fallback_first(self):
        self.assertDrift("segment_c", "allocate_segment(Dxgk, TG_GPU_DIRECT_FLIP_SEGMENT_BYTES, &Segment->Scanout);",
                         "allocate_segment(Dxgk, TG_GPU_SCANOUT_SEGMENT_BYTES, &Segment->Scanout);",
                         "kmd.scanout_order")

    def test_heap_not_capped(self):
        self.assertDrift("pdev", "heap_size = MIN2(heap_size, nvkmd_windows_memory_ceiling(nvkmd));", "",
                         "nvk.heap_size")

    def test_device_counter_at_the_base_value(self):
        self.assertDrift("nvkmd_c", "   adapter.memory_budget_bytes = nvkmd_windows_memory_ceiling(pdev);\n", "",
                         "nvk.device_counter")

    def test_budget_not_bounded_by_the_kmd(self):
        self.assertDrift("pdev", "budget.budget = tg_gpu_bound_heap_budget(budget.budget, budget.usage, headroom);",
                         "(void)headroom;", "nvk.kmd_headroom")
        self.assertDrift("budget_h", "return result > minimum ? result : minimum;", "return result;",
                         "nvk.kmd_headroom")

    def test_measured_budget_rule_changed(self):
        self.assertDrift("budget_h", ".budget = measured->budget < ceiling ? measured->budget : ceiling,",
                         ".budget = measured->budget,", "nvk.measured_budget")

    def test_user_counter_removed(self):
        self.assertDrift("kmt_c", "   if (!charge_memory(dev, size))\n      return TG_KMT_NO_VIDEO_MEMORY;\n", "",
                         "nvk.device_counter")

    def test_missing_file_and_bad_comment(self):
        with SourceTree() as tree:
            (tree.root / tool.FILES["query"]).unlink()
            with self.assertRaisesRegex(tool.ContractError, "source file missing"):
                tool.check_sources(tree.root)
        with SourceTree() as tree:
            # The opened comment runs to the next terminator and hides the definition.
            tree.edit("abi", "#define TG_GPU_MEMORY_BUDGET_BYTES", "/* #define TG_GPU_MEMORY_BUDGET_BYTES")
            with self.assertRaisesRegex(tool.ContractError, "abi.adapter_ceiling"):
                tool.check_sources(tree.root)
        with SourceTree() as tree:
            path = tree.root / tool.FILES["abi"]
            path.write_text(path.read_text(encoding="utf-8") + "/* unterminated\n", encoding="utf-8")
            with self.assertRaisesRegex(tool.ContractError, "unterminated comment"):
                tool.check_sources(tree.root)

    def test_values_follow_source(self):
        with SourceTree() as tree:
            tree.edit("segment_h", "(200u * 1024u * 1024u)", "(256u * 1024u * 1024u)")
            tree.edit("abi", "(UINT64_C(512)*1024*1024)", "(UINT64_C(1024)*1024*1024)")
            facts = tool.check_sources(tree.root)
            report = tool.contract_report(facts, 4096 * MIB)
            # 160 tables at most (20 MiB): 2048 - 20 rounds down to 1984 MiB.
            self.assertEqual(report["start"]["working_set_bytes"], 1984 * MIB)
            self.assertEqual([c["kmd_ordinary_ceiling_bytes"] for c in report["configurations"]],
                             [1728 * MIB, 1968 * MIB, 1984 * MIB])
            self.assertEqual([c["older_kmd"]["kmd_ordinary_ceiling_bytes"] for c in report["configurations"]],
                             [768 * MIB, 1008 * MIB, 1024 * MIB])
            self.assertEqual(report["configurations"][2]["nvk_heap_size_bytes"], 1984 * MIB)
        with SourceTree() as tree:
            tree.edit("policy_h", "#define TG_GPU_GROWTH_TABLES 2u", "#define TG_GPU_GROWTH_TABLES 4u")
            facts = tool.check_sources(tree.root)
            self.assertEqual(facts.max_table_bytes, 28 * MIB)
            self.assertEqual(facts.working_set(4096 * MIB), 1984 * MIB)
            self.assertEqual(facts.table_pool(1984 * MIB), (128 + 4 * 23) * 128 * 1024)

    def test_scanout_above_ceiling(self):
        with SourceTree() as tree:
            tree.edit("segment_h", "(200u * 1024u * 1024u)", "(600u * 1024u * 1024u)")
            with self.assertRaisesRegex(tool.ContractError, "kmd.scanout_sizes"):
                tool.check_sources(tree.root)


class Arithmetic(unittest.TestCase):
    def test_heap_percent_and_size(self):
        self.assertEqual(tool.heap_memory_percent(1 << 30), 0.25)
        self.assertEqual(tool.heap_memory_percent((1 << 30) + 1), 0.5)
        self.assertEqual(tool.heap_memory_percent(4 << 30), 0.5)
        self.assertEqual(tool.heap_memory_percent((4 << 30) + 1), 0.75)
        self.assertEqual(tool.heap_memory_percent(4 << 30, 0.3), tool.f32(0.3))
        self.assertEqual(tool.nvk_heap_size(1 << 30, 0.25, 512 * MIB), 256 * MIB)
        self.assertEqual(tool.nvk_heap_size(1536 * MIB, 0.5, 512 * MIB), 512 * MIB)
        self.assertEqual(tool.nvk_heap_size(4096 * MIB, 0.5, 1784 * MIB), 1784 * MIB)

    def test_working_set_and_tables_match_the_c_control(self):
        # The same table as tests/test_memory_admission.c test_policy.
        table = {0: 512, 1024: 512, 1194: 512, 1196: 576, 2048: 960, 3840: 1856, 4096: 1984, 6144: 2048,
                 16384: 2048}
        for ram, working_set in table.items():
            self.assertEqual(FACTS.working_set(ram * MIB), working_set * MIB, ram)
        self.assertEqual(FACTS.working_set(tool.U64_MAX), 2048 * MIB)
        pools = {512: 128, 576: 130, 577: 132, 960: 142, 1856: 170, 1984: 174, 2048: 176, 1 << 40: 176, 0: 128}
        for working_set, tables in pools.items():
            self.assertEqual(FACTS.table_pool(working_set * MIB), tables * 128 * 1024, working_set)
        self.assertEqual(len(FACTS.table_pool_sizes()), 25)
        self.assertEqual(FACTS.start_working_set(4096 * MIB, event=False), 512 * MIB)
        self.assertEqual(FACTS.start_working_set(4096 * MIB, pool=False), 512 * MIB)
        self.assertEqual(FACTS.ordinary_floor(1 << 40), 0)
        self.assertEqual(FACTS.ordinary_ceiling(200 * MIB, 1 << 40), 1848 * MIB)

    def test_bound_heap_budget(self):
        self.assertEqual(tool.bound_heap_budget(1784 * MIB, 1124 * MIB, 500 * MIB), 1624 * MIB)
        self.assertEqual(tool.bound_heap_budget(300 * MIB, 1124 * MIB, 500 * MIB), 300 * MIB)
        self.assertEqual(tool.bound_heap_budget(1784 * MIB, 0, 0), MIB)
        self.assertEqual(tool.bound_heap_budget(4096, 0, 0), 4096)
        self.assertEqual(tool.bound_heap_budget(tool.U64_MAX, tool.U64_MAX, tool.U64_MAX), tool.U64_MAX)

    def test_default_budget_matches_float_arithmetic(self):
        heap = 512 * MIB
        # 0.9f * 0.5f = 15099494 * 2^-25; 512 MiB * that = 241591904 exactly; MiB floor 230.
        self.assertEqual(tool.nvk_default_budget(512 * MIB, 0, heap, 0.5), 230 * MIB)
        # 224 MiB * scale = 105696458, rounded to float 105696456; + 288 MiB used; floor 388 MiB.
        self.assertEqual(tool.nvk_default_budget(224 * MIB, 288 * MIB, heap, 0.5), 388 * MIB)
        self.assertEqual(tool.nvk_default_budget(1137 * MIB, 0, heap, 0.5), 511 * MIB)
        self.assertEqual(tool.nvk_default_budget(1138 * MIB, 0, heap, 0.5), heap)
        self.assertEqual(tool.budget_saturation(heap, 0.5), 1138 * MIB)
        self.assertEqual(tool.nvk_default_budget(-1, 5 * MIB, heap, 0.5), 5 * MIB)

    def test_page_round(self):
        self.assertEqual([tool.page_round(v) for v in (1, 4096, 4097)], [4096, 4096, 8192])


class Replay(unittest.TestCase):
    def run_replay(self, scanout, others, requests, free=2048 * MIB, **kwargs):
        return tool.replay(FACTS, scanout, others, requests, free, 4096 * MIB, **kwargs)

    def test_older_kmd_rejects_low_process_usage_with_direct_flip(self):
        result = self.run_replay("direct-flip", 160 * MIB, [32 * MIB], kmd="older")
        self.assertEqual(result["accepted"], {"count": 4, "bytes": 128 * MIB})
        rejection = result["rejection"]
        self.assertEqual((rejection["reason"], rejection["request_bytes"]), ("kmd-ordinary-limit", 32 * MIB))
        self.assertEqual(rejection["kmd_headroom_bytes"], 24 * MIB)
        # NVK advertised far more than the KMD would admit: the reported mismatch.
        self.assertEqual(rejection["nvk_heap_budget_bytes"], 512 * MIB)
        self.assertEqual(rejection["nvk_advertised_headroom_bytes"], 384 * MIB)
        self.assertEqual(rejection["status"], "0xc01e0100")

    def test_current_kmd_admits_the_same_requests(self):
        result = self.run_replay("direct-flip", 160 * MIB, [32 * MIB])
        self.assertEqual(result["kmd_ordinary_ceiling_bytes"], 1784 * MIB)
        self.assertEqual(result["accepted"], {"count": 50, "bytes": 1600 * MIB})
        rejection = result["rejection"]
        self.assertEqual(rejection["reason"], "kmd-ordinary-limit")
        self.assertEqual(rejection["kmd_headroom_bytes"], 24 * MIB)
        # The budget now carries the KMD's headroom, other processes included.
        self.assertEqual(rejection["nvk_advertised_headroom_bytes"], 24 * MIB)

    def test_legacy_start_keeps_the_old_limit(self):
        result = self.run_replay("direct-flip", 160 * MIB, [32 * MIB], legacy_start=True)
        self.assertEqual(result["accepted"], {"count": 4, "bytes": 128 * MIB})
        self.assertEqual(result["nvk_device_counter_bytes"], 312 * MIB)
        self.assertEqual(result["rejection"]["nvk_advertised_headroom_bytes"], 24 * MIB)
        result = self.run_replay("direct-flip", 160 * MIB, [32 * MIB], physical=GIB)
        self.assertEqual(result["accepted"]["count"], 4)

    def test_low_memory_protects_the_system(self):
        result = self.run_replay("direct-flip", 160 * MIB, [32 * MIB], free=512 * MIB, low_memory_below=64 * MIB)
        rejection = result["rejection"]
        # Admitted beyond the floor while RAM lasts, then held at the floor.
        self.assertEqual(result["accepted"], {"count": 15, "bytes": 480 * MIB})
        self.assertTrue(rejection["low_memory"])
        self.assertEqual((rejection["kmd_limit_bytes"], rejection["kmd_headroom_bytes"]), (312 * MIB, 0))
        always = self.run_replay("direct-flip", 160 * MIB, [32 * MIB], low_memory_below=1 << 62)
        self.assertEqual(always["accepted"]["count"], 4)
        # An older KMD has no low-memory rule; its limit already is the floor.
        older = self.run_replay("direct-flip", 160 * MIB, [32 * MIB], kmd="older", low_memory_below=1 << 62)
        self.assertEqual(older["accepted"]["count"], 4)

    def test_fallback_cycle(self):
        result = self.run_replay("fallback", 160 * MIB, [32 * MIB, 64 * MIB], kmd="older")
        self.assertEqual(result["accepted"], {"count": 7, "bytes": 320 * MIB})
        self.assertEqual(result["rejection"]["request_bytes"], 64 * MIB)
        self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 16 * MIB)
        result = self.run_replay("fallback", 160 * MIB, [32 * MIB, 64 * MIB])
        self.assertEqual(result["accepted"], {"count": 37, "bytes": 1760 * MIB})
        self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 48 * MIB)

    def test_exact_boundary_and_rounding(self):
        for kmd, ceiling in (("older", 312 * MIB), ("current", 1784 * MIB)):
            result = self.run_replay("direct-flip", ceiling - 32 * MIB, [32 * MIB], kmd=kmd)
            self.assertEqual(result["accepted"]["count"], 1)
            self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 0)
            result = self.run_replay("direct-flip", ceiling - 32 * MIB + 1, [32 * MIB], kmd=kmd)
            self.assertEqual(result["accepted"]["count"], 0)
            self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 32 * MIB - 4096)
        result = self.run_replay("none", 0, [1], max_requests=1)
        self.assertEqual(result["accepted"], {"count": 1, "bytes": 4096})
        self.assertIsNone(result["rejection"])

    def test_others_above_the_limit(self):
        result = self.run_replay("direct-flip", 400 * MIB, [32 * MIB], kmd="older")
        self.assertEqual(result["accepted"]["count"], 0)
        self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 0)
        result = self.run_replay("direct-flip", 400 * MIB, [32 * MIB], max_requests=4)
        self.assertEqual(result["accepted"]["count"], 4)
        result = self.run_replay("direct-flip", 400 * MIB, [32 * MIB], low_memory_below=1 << 62)
        self.assertEqual((result["accepted"]["count"], result["rejection"]["nvk_heap_budget_bytes"]), (0, MIB))

    def test_device_counter_precedes_kmd(self):
        result = self.run_replay("none", 0, [64 * MIB], kmd="older")
        self.assertEqual(result["accepted"]["bytes"], 512 * MIB)
        self.assertEqual(result["rejection"]["reason"], "nvk-device-counter")
        result = self.run_replay("none", 0, [64 * MIB])
        self.assertEqual(result["accepted"]["bytes"], 1984 * MIB)
        self.assertEqual(result["rejection"]["reason"], "nvk-device-counter")

    def test_budget_tracks_free_ram(self):
        result = self.run_replay("direct-flip", 0, [32 * MIB], free=512 * MIB, kmd="older")
        rejection = result["rejection"]
        self.assertEqual(result["accepted"]["bytes"], 288 * MIB)
        self.assertEqual(rejection["nvk_heap_budget_bytes"], 388 * MIB)
        self.assertEqual(rejection["nvk_advertised_headroom_bytes"], 100 * MIB)
        self.assertEqual(rejection["kmd_headroom_bytes"], 24 * MIB)

    def test_invalid_inputs(self):
        for args, kwargs in ((("dock", 0, [MIB]), {}), (("none", -1, [MIB]), {}), (("none", 0, [0]), {}),
                             (("none", 0, []), {}), (("none", 0, [MIB]), {"kmd": "newer"}),
                             (("none", 0, [MIB]), {"physical": -1}), (("none", 0, [MIB]), {"low_memory_below": -1})):
            with self.assertRaises(ValueError):
                self.run_replay(*args, **kwargs)


GIB = 1024 * MIB
TABLES_4G = 174 * 128 * 1024


def trailer_line(phase, ceiling=1784 * MIB, floor=312 * MIB, charged=160 * MIB, scanout=200 * MIB,
                 tables=TABLES_4G, physical=4 * GIB, flags=0, limit=None, valid=1):
    limit = (floor if flags & 1 else ceiling) if limit is None else limit
    return (f"{phase}: memory trailer valid={valid} version=0x00010001 flags=0x{flags:08x} limit={limit} "
            f"ceiling={ceiling} floor={floor} charged={charged} scanout={scanout} tables={tables} "
            f"physical={physical}")


def probe_log(rows, end=None, adapter_ceiling=512 * MIB, groups=(), statuses=(), measured=None, trailers=()):
    lines = ["scan status=0x00000000",
             f"GM20B luid=00000000000a8add ceiling={adapter_ceiling} allocation={32 * MIB}", *trailers]
    for index, (limit, aperture) in enumerate(rows):
        lines.append(f"segment {index}: CommitLimit={limit} BytesCommitted=0 BytesResident=0 "
                     f"Aperture={aperture} SegmentProperties=0x0000000000000000")
    if end is not False:
        lines.append(f"segment {len(rows) if end is None else end}: D3DKMTQueryStatistics status=0xc000000d")
    for phase, group, budget, usage in groups:
        lines.append(f"{phase}: group={group} Budget={budget} CurrentUsage={usage} CurrentReservation=0 "
                     f"AvailableForReservation=0")
    lines += [f"{operation} status=0x{status:08x}" for operation, status in statuses]
    if measured:
        lines.append("MEASURED: ordinary allocations are charged to the non-local group; with "
                     f"NVK_WINDOWS_BUDGET_GROUP=non-local the heap would report heapBudget={measured} "
                     f"heapUsage={32 * MIB}")
    return "\r\n".join(lines) + "\r\n"


TABLE, APERTURE = (16 * MIB, 0), (MIB, 1)
TABLE_4G = (TABLES_4G, 0)


class Probe(unittest.TestCase):
    def ids(self, report):
        return [f["id"] for f in report["findings"]]

    def test_older_kmd_direct_flip_with_appended_system_segment(self):
        text = probe_log([TABLE, APERTURE, (200 * MIB, 0), (1800 * MIB, 1)],
                         groups=[("allocation resident", "non-local", 1800 * MIB, 32 * MIB),
                                 ("allocation resident", "local", 0, 0)],
                         statuses=[("tg_kmt_allocate", 0)], measured=512 * MIB)
        report = tool.analyze_probe(FACTS, text)
        self.assertEqual(report["scanout"], {"configuration": "direct-flip", "segment_bytes": 200 * MIB})
        self.assertEqual((report["kmd"], report["start"]), ("older", "legacy"))
        self.assertEqual(report["kmd_ordinary_ceiling_bytes"], 312 * MIB)
        self.assertEqual(self.ids(report), ["no-memory-trailer", "vidmm-budget-above-kmd-ceiling",
                                            "measured-heap-budget-above-kmd-ceiling"])

    def test_current_kmd_trailer(self):
        trailers = [trailer_line("before device"), trailer_line("allocation resident", charged=192 * MIB),
                    trailer_line("allocation freed")]
        text = probe_log([TABLE_4G, APERTURE, (200 * MIB, 0), (1800 * MIB, 1)], trailers=trailers,
                         groups=[("allocation resident", "non-local", 1800 * MIB, 32 * MIB)], measured=1784 * MIB)
        report = tool.analyze_probe(FACTS, text)
        self.assertEqual((report["kmd"], report["start"]), ("current", "grown"))
        self.assertEqual(report["kmd_ordinary_ceiling_bytes"], 1784 * MIB)
        self.assertEqual(report["kmd_headroom_before_device_bytes"], 1624 * MIB)
        self.assertEqual(report["memory_trailers"]["allocation resident"]["charged_bytes"], 192 * MIB)
        self.assertEqual(self.ids(report), ["vidmm-budget-above-kmd-ceiling"])

    def test_current_kmd_legacy_start_and_low_memory(self):
        text = probe_log([TABLE, APERTURE, (200 * MIB, 0)],
                         trailers=[trailer_line("before device", ceiling=312 * MIB, tables=16 * MIB, flags=1)])
        report = tool.analyze_probe(FACTS, text)
        self.assertEqual((report["kmd"], report["start"], report["kmd_ordinary_ceiling_bytes"]),
                         ("current", "legacy", 312 * MIB))
        self.assertEqual(self.ids(report), ["low-memory-condition"])
        self.assertEqual(report["kmd_headroom_before_device_bytes"], 152 * MIB)

    def test_trailer_disagreements(self):
        cases = {
            "trailer-ceiling-differs-from-source-rule": trailer_line("before device", ceiling=1800 * MIB),
            "trailer-scanout-differs-from-segments": trailer_line("before device", scanout=16 * MIB,
                                                                  floor=496 * MIB, ceiling=1968 * MIB),
            "trailer-tables-differ-from-segment": trailer_line("before device", tables=16 * MIB),
        }
        for finding, line in cases.items():
            with self.subTest(finding):
                report = tool.analyze_probe(FACTS, probe_log([TABLE_4G, APERTURE, (200 * MIB, 0)], trailers=[line]))
                self.assertIn(finding, self.ids(report))
        # A pool the RAM does not explain.
        text = probe_log([(130 * 128 * 1024, 0), APERTURE, (200 * MIB, 0)],
                         trailers=[trailer_line("before device", tables=130 * 128 * 1024)])
        self.assertIn("trailer-tables-not-from-source-rule", self.ids(tool.analyze_probe(FACTS, text)))
        # An invalid trailer or a failed query is treated as an older KMD.
        for line in (trailer_line("before device", valid=0), "before device: memory trailer status=0xc0000022"):
            report = tool.analyze_probe(FACTS, probe_log([TABLE, APERTURE, (200 * MIB, 0)], trailers=[line]))
            self.assertEqual((report["kmd"], report["kmd_ordinary_ceiling_bytes"]), ("older", 312 * MIB))
            self.assertEqual(self.ids(report), ["no-memory-trailer"])
        report = tool.analyze_probe(FACTS, probe_log([TABLE_4G, APERTURE, (200 * MIB, 0)]))
        self.assertEqual(self.ids(report), ["no-memory-trailer", "table-segment-without-trailer"])
        twice = probe_log([TABLE_4G, APERTURE], trailers=[trailer_line("before device")] * 2)
        with self.assertRaises(tool.ProbeError):
            tool.analyze_probe(FACTS, twice)

    def test_fallback_has_the_table_size(self):
        report = tool.analyze_probe(FACTS, probe_log([TABLE, APERTURE, (16 * MIB, 0)]))
        self.assertEqual(report["scanout"]["configuration"], "fallback")
        self.assertEqual(report["kmd_ordinary_ceiling_bytes"], 496 * MIB)
        self.assertEqual(self.ids(report), ["no-memory-trailer"])

    def test_render_only_layouts(self):
        for rows in ([TABLE, APERTURE], [TABLE, APERTURE, (1800 * MIB, 1)]):
            report = tool.analyze_probe(FACTS, probe_log(rows))
            self.assertEqual(report["scanout"], {"configuration": "none", "segment_bytes": 0})
            self.assertEqual(report["kmd_ordinary_ceiling_bytes"], 512 * MIB)

    def test_unrecognized_layouts(self):
        cases = {
            "table is aperture": probe_log([(16 * MIB, 1), APERTURE, (200 * MIB, 0)]),
            "table size": probe_log([(32 * MIB, 0), APERTURE, (200 * MIB, 0)]),
            "odd table count": probe_log([(129 * 128 * 1024, 0), APERTURE, (200 * MIB, 0)]),
            "second not aperture": probe_log([TABLE, (MIB, 0), (200 * MIB, 0)]),
            "odd third segment": probe_log([TABLE, APERTURE, (64 * MIB, 0)]),
            "two trailing segments": probe_log([TABLE, APERTURE, (200 * MIB, 0), (MIB, 1), (MIB, 1)]),
            "trailing not aperture": probe_log([TABLE, APERTURE, (200 * MIB, 0), (1800 * MIB, 0)]),
            "no terminator": probe_log([TABLE, APERTURE, (200 * MIB, 0)], end=False),
            "terminator index": probe_log([TABLE, APERTURE, (200 * MIB, 0)], end=5),
            "one row": probe_log([TABLE]),
        }
        for name, text in cases.items():
            with self.subTest(name), self.assertRaises(tool.ProbeError):
                tool.analyze_probe(FACTS, text)
        gap = probe_log([TABLE, APERTURE, (200 * MIB, 0)]).replace("segment 1:", "segment 7:", 1)
        duplicate = probe_log([TABLE, APERTURE]).replace("segment 1:", "segment 0:", 1)
        for text in (gap, duplicate, "scan status=0x00000000\r\n"):
            with self.assertRaises(tool.ProbeError):
                tool.analyze_probe(FACTS, text)

    def test_rejection_and_ceiling_findings(self):
        text = probe_log([TABLE, APERTURE, (200 * MIB, 0)], adapter_ceiling=1024 * MIB,
                         statuses=[("tg_kmt_allocate", 0xC01E0100)])
        findings = tool.analyze_probe(FACTS, text)["findings"]
        self.assertEqual([f["id"] for f in findings], ["no-memory-trailer", "adapter-ceiling-differs-from-source",
                                                       "allocation-rejected-no-video-memory"])
        self.assertEqual(findings[2]["possible_sources"], ["nvk-device-counter", "kmd-ordinary-limit"])

    def test_text_encodings(self):
        text = probe_log([TABLE_4G, APERTURE, (200 * MIB, 0)], trailers=[trailer_line("before device")])
        for data in (text.encode("utf-16"), b"\xef\xbb\xbf" + text.encode(), text.encode()):
            report = tool.analyze_probe(FACTS, tool.decode_text(data))
            self.assertEqual((report["scanout"]["configuration"], report["kmd"]), ("direct-flip", "current"))


class CommandLine(unittest.TestCase):
    def run_tool(self, *args):
        return subprocess.run([sys.executable, "-I", str(TOOL), *map(str, args)],
                              capture_output=True, text=True, check=False)

    def test_modes_and_exit_status(self):
        result = self.run_tool("contract")
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout)
        self.assertEqual(report["configurations"][0]["kmd_ordinary_ceiling_bytes"], 1784 * MIB)
        self.assertEqual(report["configurations"][0]["older_kmd"]["kmd_ordinary_ceiling_bytes"], 312 * MIB)
        result = self.run_tool("contract", "--physical-mib", 1024)
        self.assertEqual(json.loads(result.stdout)["configurations"][0]["kmd_ordinary_ceiling_bytes"], 312 * MIB)
        self.assertEqual(self.run_tool("contract", "--total-ram-mib", 0).returncode, 2)
        result = self.run_tool("replay", "--scanout", "direct-flip", "--others-mib", 160,
                               "--chunk-mib", 32, "--free-ram-mib", 2048)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["accepted"]["count"], 50)
        for extra, count in ((["--kmd", "older"], 4), (["--legacy-start"], 4),
                             (["--low-memory-below-mib", 1 << 20], 4), (["--physical-mib", 1024], 4)):
            result = self.run_tool("replay", "--scanout", "direct-flip", "--others-mib", 160,
                                   "--chunk-mib", 32, "--free-ram-mib", 2048, *extra)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)["accepted"]["count"], count, extra)
        self.assertEqual(self.run_tool("replay", "--scanout", "none", "--chunk-mib", 0,
                                       "--free-ram-mib", 1).returncode, 2)
        with tempfile.TemporaryDirectory() as directory:
            good, bad = Path(directory, "good.txt"), Path(directory, "bad.txt")
            good.write_bytes(probe_log([TABLE, APERTURE, (16 * MIB, 0)]).encode("utf-16"))
            bad.write_text("not a probe log\n")
            result = self.run_tool("probe", good)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(json.loads(result.stdout)["kmd_ordinary_ceiling_bytes"], 496 * MIB)
            self.assertEqual(self.run_tool("probe", bad).returncode, 3)
        with SourceTree() as tree:
            tree.edit("allocation",
                      "limit=tg_gpu_ordinary_ceiling(ordinary_working_set(e),e->Tables->Scanout.Bytes);",
                      "limit=TG_GPU_MEMORY_BUDGET_BYTES;")
            result = self.run_tool("--root", tree.root, "contract")
            self.assertEqual(result.returncode, 4)
            self.assertIn("kmd.ordinary_limit", result.stderr)


if __name__ == "__main__":
    unittest.main()
