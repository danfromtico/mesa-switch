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
        self.assertEqual(FACTS.direct_flip_segment, 200 * MIB)
        self.assertEqual(FACTS.fallback_segment, 16 * MIB)
        self.assertEqual(FACTS.table_segment, 16 * MIB)
        self.assertEqual(FACTS.paging_aperture, MIB)
        self.assertEqual(FACTS.no_video_memory, 0xC01E0100)
        self.assertEqual([FACTS.ordinary_ceiling(FACTS.scanout_bytes(c)) for c in tool.SCANOUT_CONFIGURATIONS],
                         [312 * MIB, 496 * MIB, 512 * MIB])

    def test_recorded_lines_point_at_the_statements(self):
        expected = {
            "kmd.ordinary_limit": "limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes;",
            "kmd.primary_excluded": "TG_GPU_ALLOCATION_DISPLAY_PRIMARY) {",
            "kmd.adapter_wide_charge": "e->AllocationBytes>limit",
            "kmd.scanout_order": "TG_GPU_DIRECT_FLIP_SEGMENT_BYTES, &Segment->Scanout",
            "nvk.heap_size": "heap_size = MIN2(heap_size, adapter->memory_budget_bytes);",
            "nvk.device_counter": "dev->budget = info->memory_budget_bytes;",
        }
        seen = {}
        for check in FACTS.checks:
            seen.setdefault(check["id"], check)
        for check_id, text in expected.items():
            record = seen[check_id]
            line = (tool.ROOT / record["file"]).read_text(encoding="utf-8").splitlines()[record["line"] - 1]
            self.assertIn(text, line, check_id)

    def assertDrift(self, key, old, new, check_id):
        with SourceTree() as tree:
            tree.edit(key, old, new)
            with self.assertRaises(tool.ContractError) as caught:
                tool.check_sources(tree.root)
            self.assertIn(check_id, str(caught.exception))

    def test_limit_without_scanout_deduction(self):
        self.assertDrift("allocation", "limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes;",
                         "limit=TG_GPU_MEMORY_BUDGET_BYTES;", "kmd.ordinary_limit")

    def test_commented_statement_is_not_source(self):
        self.assertDrift("allocation", "limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes;",
                         "/* limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes; */ "
                         "limit=TG_GPU_MEMORY_BUDGET_BYTES;", "kmd.ordinary_limit")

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
        self.assertDrift("pdev", "heap_size = MIN2(heap_size, adapter->memory_budget_bytes);", "",
                         "nvk.heap_size")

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
            self.assertEqual([c["kmd_ordinary_ceiling_bytes"] for c in report["configurations"]],
                             [768 * MIB, 1008 * MIB, 1024 * MIB])
            self.assertEqual(report["nvk"]["heap_size_bytes"], 1024 * MIB)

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
        self.assertEqual(tool.nvk_heap_size(FACTS, 1 << 30, 0.25), 256 * MIB)
        self.assertEqual(tool.nvk_heap_size(FACTS, 1536 * MIB, 0.5), 512 * MIB)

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

    def test_low_process_usage_rejected_with_direct_flip(self):
        result = self.run_replay("direct-flip", 160 * MIB, [32 * MIB])
        self.assertEqual(result["accepted"], {"count": 4, "bytes": 128 * MIB})
        rejection = result["rejection"]
        self.assertEqual((rejection["reason"], rejection["request_bytes"]), ("kmd-ordinary-ceiling", 32 * MIB))
        self.assertEqual(rejection["kmd_headroom_bytes"], 24 * MIB)
        self.assertEqual(rejection["nvk_heap_budget_bytes"], 512 * MIB)
        self.assertEqual(rejection["nvk_advertised_headroom_bytes"], 384 * MIB)
        self.assertEqual(rejection["status"], "0xc01e0100")

    def test_fallback_cycle(self):
        result = self.run_replay("fallback", 160 * MIB, [32 * MIB, 64 * MIB])
        self.assertEqual(result["accepted"], {"count": 7, "bytes": 320 * MIB})
        self.assertEqual(result["rejection"]["request_bytes"], 64 * MIB)
        self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 16 * MIB)

    def test_exact_boundary_and_rounding(self):
        ceiling = 312 * MIB
        result = self.run_replay("direct-flip", ceiling - 32 * MIB, [32 * MIB])
        self.assertEqual(result["accepted"]["count"], 1)
        self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 0)
        result = self.run_replay("direct-flip", ceiling - 32 * MIB + 1, [32 * MIB])
        self.assertEqual(result["accepted"]["count"], 0)
        self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 32 * MIB - 4096)
        result = self.run_replay("none", 0, [1], max_requests=1)
        self.assertEqual(result["accepted"], {"count": 1, "bytes": 4096})
        self.assertIsNone(result["rejection"])

    def test_others_above_ceiling(self):
        result = self.run_replay("direct-flip", 400 * MIB, [32 * MIB])
        self.assertEqual(result["accepted"]["count"], 0)
        self.assertEqual(result["rejection"]["kmd_headroom_bytes"], 0)

    def test_device_counter_precedes_kmd(self):
        result = self.run_replay("none", 0, [64 * MIB])
        self.assertEqual(result["accepted"]["bytes"], 512 * MIB)
        self.assertEqual(result["rejection"]["reason"], "nvk-device-counter")

    def test_budget_tracks_free_ram(self):
        result = self.run_replay("direct-flip", 0, [32 * MIB], free=512 * MIB)
        rejection = result["rejection"]
        self.assertEqual(result["accepted"]["bytes"], 288 * MIB)
        self.assertEqual(rejection["nvk_heap_budget_bytes"], 388 * MIB)
        self.assertEqual(rejection["nvk_advertised_headroom_bytes"], 100 * MIB)
        self.assertEqual(rejection["kmd_headroom_bytes"], 24 * MIB)

    def test_invalid_inputs(self):
        for args in (("dock", 0, [MIB]), ("none", -1, [MIB]), ("none", 0, [0]), ("none", 0, [])):
            with self.assertRaises(ValueError):
                self.run_replay(*args)


def probe_log(rows, end=None, adapter_ceiling=512 * MIB, groups=(), statuses=(), measured=None):
    lines = ["scan status=0x00000000",
             f"GM20B luid=00000000000a8add ceiling={adapter_ceiling} allocation={32 * MIB}"]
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


class Probe(unittest.TestCase):
    def test_direct_flip_with_appended_system_segment(self):
        text = probe_log([TABLE, APERTURE, (200 * MIB, 0), (1800 * MIB, 1)],
                         groups=[("allocation resident", "non-local", 1800 * MIB, 32 * MIB),
                                 ("allocation resident", "local", 0, 0)],
                         statuses=[("tg_kmt_allocate", 0)], measured=512 * MIB)
        report = tool.analyze_probe(FACTS, text)
        self.assertEqual(report["scanout"], {"configuration": "direct-flip", "segment_bytes": 200 * MIB})
        self.assertEqual(report["kmd_ordinary_ceiling_bytes"], 312 * MIB)
        self.assertEqual([f["id"] for f in report["findings"]],
                         ["vidmm-budget-above-kmd-ceiling", "measured-heap-budget-above-kmd-ceiling"])

    def test_fallback_has_the_table_size(self):
        report = tool.analyze_probe(FACTS, probe_log([TABLE, APERTURE, (16 * MIB, 0)]))
        self.assertEqual(report["scanout"]["configuration"], "fallback")
        self.assertEqual(report["kmd_ordinary_ceiling_bytes"], 496 * MIB)
        self.assertEqual(report["findings"], [])

    def test_render_only_layouts(self):
        for rows in ([TABLE, APERTURE], [TABLE, APERTURE, (1800 * MIB, 1)]):
            report = tool.analyze_probe(FACTS, probe_log(rows))
            self.assertEqual(report["scanout"], {"configuration": "none", "segment_bytes": 0})
            self.assertEqual(report["kmd_ordinary_ceiling_bytes"], 512 * MIB)

    def test_unrecognized_layouts(self):
        cases = {
            "table is aperture": probe_log([(16 * MIB, 1), APERTURE, (200 * MIB, 0)]),
            "table size": probe_log([(32 * MIB, 0), APERTURE, (200 * MIB, 0)]),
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
        self.assertEqual([f["id"] for f in findings],
                         ["adapter-ceiling-differs-from-source", "allocation-rejected-no-video-memory"])
        self.assertEqual(findings[1]["possible_sources"], ["nvk-device-counter", "kmd-ordinary-ceiling"])

    def test_text_encodings(self):
        text = probe_log([TABLE, APERTURE, (200 * MIB, 0)])
        for data in (text.encode("utf-16"), b"\xef\xbb\xbf" + text.encode(), text.encode()):
            report = tool.analyze_probe(FACTS, tool.decode_text(data))
            self.assertEqual(report["scanout"]["configuration"], "direct-flip")


class CommandLine(unittest.TestCase):
    def run_tool(self, *args):
        return subprocess.run([sys.executable, "-I", str(TOOL), *map(str, args)],
                              capture_output=True, text=True, check=False)

    def test_modes_and_exit_status(self):
        result = self.run_tool("contract")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["configurations"][0]["kmd_ordinary_ceiling_bytes"], 312 * MIB)
        result = self.run_tool("replay", "--scanout", "direct-flip", "--others-mib", 160,
                               "--chunk-mib", 32, "--free-ram-mib", 2048)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["accepted"]["count"], 4)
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
            tree.edit("allocation", "limit=TG_GPU_MEMORY_BUDGET_BYTES-e->Tables->Scanout.Bytes;",
                      "limit=TG_GPU_MEMORY_BUDGET_BYTES;")
            result = self.run_tool("--root", tree.root, "contract")
            self.assertEqual(result.returncode, 4)
            self.assertIn("kmd.ordinary_limit", result.stderr)


if __name__ == "__main__":
    unittest.main()
