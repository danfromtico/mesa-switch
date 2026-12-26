# SPDX-License-Identifier: MIT
"""Controls for tools/switchfan_bridge.py and the --probe refusal in tools/build.py.

Host-only. Text and argument checks: nothing is compiled, no device or network
access. The declarations written here only answer the names the check asks
for; they are not a bridge implementation and are never built.
"""
import hashlib
import importlib.util
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools/switchfan_bridge.py"
spec = importlib.util.spec_from_file_location("switchfan_bridge", TOOL)
bridge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bridge)

FAN = Path("integration/switch-lite/windows/SwitchFan/src")
DEFINES = {"SWITCH_LITE_GPU"}
INCLUDE = f'#include "{bridge.BRIDGE_HEADER}"'
REFUSAL = "--probe cannot build the SwitchFan bridge"
FIRMWARE = "require --gr-firmware"

# What the bundled 1.0.0.12 source lacks for the fragment, in the fragment's
# order of use. For exactly these two files the list was compared with a
# compiler's complaints (host gcc with stand-in WDK declarations, not the WDK).
PINNED_FILES = {
    "switchfan.c": "11348de23fdc326723c65fe5d317778a9b0f31fddbb2c6f30f6278b6e04947c2",
    bridge.BRIDGE_HEADER: "4da3eaeebc33f6f4fd855bf95ac78b83bd0a6f4e7d337713fe39581995410ef8",
}
PINNED_GAPS = [
    "device field EmcGpuVote", "device field GpuAbiTime", "device field TempSampleTime",
    "device field Emc", "device field GpuBridgeSeen", "device field GpuDvfsPolicy",
    "device field GpuReportedKhz", "device field GpuSampleTime", "device field GpuReportedUv",
    "device field GpuStatusWord", "device field EmcGpuAbiTime",
    "struct tg_emc_gpu_vote", "tg_emc_gpu_ack()", "tg_emc_gpu_consumer_live()",
    "SwFanCpuLock()", "SwFanCpuUnlock()", "SwFanPmicLock()", "SwFanPmicUnlock()",
    "SWFAN_EMC_RATE_VALID",
]

# A fragment with every construct the check has to read.
FRAGMENT = """\
/* SwFanInBlockComment(Dev->InBlockComment) */
// SWFAN_IN_LINE_COMMENT Dev->InLineComment
#define OWN_LIMIT 4u
#ifndef SWFAN_HOOK
#ifdef SWFAN_HAVE_EVENTS
static BOOLEAN SwFanOwnWait(PSWFAN_DEVICE Dev)
{
    return tg_emc_gpu_wait(&Dev->Vote, &Dev->Event);
}
#define SWFAN_HOOK(dev) SwFanOwnWait(dev)
#else
#define SWFAN_HOOK(dev) FALSE
#endif
#endif
#ifndef SWFAN_NOTIFY
#define SWFAN_NOTIFY(dev) ((VOID)SwFanSignal(&(dev)->Ack))
#endif
#if SWFAN_LEVEL > 1
static VOID SwFanOwnLevel(PSWFAN_DEVICE Dev) { Dev->LevelTwo = SwFanLevelTwo(); }
#elif SWFAN_LEVEL
static VOID SwFanOwnLevel(PSWFAN_DEVICE Dev) { Dev->LevelOne = SwFanLevelOne(); }
#else
static VOID SwFanOwnLevel(PSWFAN_DEVICE Dev) { Dev->LevelNone = SwFanLevelNone(); }
#endif
static NTSTATUS SwFanOwnEntry(PSWFAN_DEVICE Dev)
{
    const char *text = "SwFanInString Dev->InString";
    struct tg_emc_gpu_state *state = &Dev->State;
    SwFanLock(Dev);
    if (Dev->Rate & SWFAN_RATE_VALID) Dev->Count = OWN_LIMIT;
    (void)SWFAN_HOOK(Dev);
    SWFAN_NOTIFY(Dev);
    SwFanUnlock(Dev);
    return text && state ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}
"""
# Definitions of the fragment's own, in the forms a kernel source writes them.
OWN_FORMS = """\
enum { SWFAN_OWN_FIRST = 1, SWFAN_OWN_SECOND };
typedef struct _SWFAN_OWN_RECORD { ULONG Value; } SWFAN_OWN_RECORD;
static const UCHAR SwFanOwnTable[] = {1, 2, 3};
_Use_decl_annotations_
NTSTATUS
SwFanOwnMultiLine(
    PSWFAN_DEVICE Dev
    )
{
    SWFAN_OWN_RECORD record = {SWFAN_OWN_FIRST + SwFanOwnTable[0]};
    return SwFanNeeded(Dev, &record, SWFAN_OWN_SECOND);
}
#define SWFAN_OWN_MACRO(dev) \\
    SwFanNeededInMacro((dev)->MacroField, \\
                       SWFAN_NEEDED_CONSTANT)
"""
FRAGMENT_FIELDS = ["Ack", "State", "Rate", "Count"]
FRAGMENT_NAMES = ["SwFanSignal", "tg_emc_gpu_state", "SwFanLock", "SWFAN_RATE_VALID", "SwFanUnlock"]
FRAGMENT_GAPS = ["device field Ack", "device field State", "device field Rate", "device field Count",
                 "SwFanSignal()", "struct tg_emc_gpu_state", "SwFanLock()", "SWFAN_RATE_VALID", "SwFanUnlock()"]


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def companion(gaps, drop=None, after=None):
    """A source that declares what `gaps` name; `drop` is left out, `after` comes too late."""
    lines, fields, late = [], [], []
    for gap in gaps:
        if gap == drop:
            continue
        if gap.startswith("device field "):
            fields.append(f"    int {gap.split()[-1]};")
            continue
        if gap.startswith("struct "):
            text = f"{gap} {{ int unused; }};"
        elif gap.endswith("()"):
            text = f"void {gap[:-2]}(void);"
        else:
            text = f"#define {gap} 0"
        (late if gap == after else lines).append(text)
    return "\n".join([*lines, "typedef struct _SWFAN_DEVICE {", *fields, "} SWFAN_DEVICE, *PSWFAN_DEVICE;",
                      INCLUDE, *late, ""])


class Tree:
    """A driver root holding only what the check and the --probe refusal read."""

    def __init__(self, source=None, fragment=None):
        self.directory = tempfile.TemporaryDirectory()
        self.root = Path(self.directory.name)
        shutil.copytree(ROOT / FAN, self.root / FAN)
        (self.root / "tools").mkdir()
        for name in ("build.py", "switchfan_bridge.py"):
            shutil.copyfile(ROOT / "tools" / name, self.root / "tools" / name)
        self.source = self.root / FAN / "switchfan.c"
        if source is not None:
            self.source.write_text(source)
        if fragment is not None:
            self.write(FAN / bridge.BRIDGE_HEADER, fragment)

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)

    def gaps(self, defines=frozenset(DEFINES)):
        return bridge.companion_gaps(self.source, [self.root], set(defines))

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.directory.cleanup()


def build(root, *options):
    """Run build.py as far as its argument checks; none of these runs gets past them."""
    with tempfile.TemporaryDirectory() as scratch:
        out = Path(scratch) / "out"
        run = subprocess.run([sys.executable, "-B", str(root / "tools/build.py"), "--wdk-include", "wdk",
                              "--sdk-include", "sdk", "--out", str(out), *options],
                             capture_output=True, text=True, check=False)
        if out.exists() or run.stdout:
            raise AssertionError(f"build.py {' '.join(options)} went past its argument checks")
    return run


def refused(run):
    """The declarations a refusal names, or None when the run was not refused."""
    listed = re.search(re.escape(REFUSAL) + r".*? uses \((.*)\)\. The bridge is provided by", run.stderr, re.S)
    return listed.group(1).split(", ") if listed else None


class BundledSource(unittest.TestCase):
    """The tree as it is: build.py refuses exactly what the check reports."""

    def setUp(self):
        self.gaps = bridge.companion_gaps(ROOT / FAN / "switchfan.c", [ROOT], DEFINES)

    def test_probe_is_refused_for_what_the_check_reports(self):
        run = build(ROOT, "--probe")
        self.assertEqual(run.returncode, 2)
        if self.gaps:
            self.assertEqual(refused(run), self.gaps)
            self.assertIn("use --probe --keep-fan to build only the GPU probe", run.stderr)
        else:
            self.assertIsNone(refused(run))
            self.assertIn(FIRMWARE, run.stderr)

    def test_keep_fan_builds_no_bridge_and_is_not_refused(self):
        run = build(ROOT, "--probe", "--keep-fan")
        self.assertEqual(run.returncode, 2)
        self.assertIsNone(refused(run))
        self.assertIn(FIRMWARE, run.stderr)

    def test_builds_without_the_probe_do_not_depend_on_the_bundled_source(self):
        for option in ("--display", "--render"):
            run = build(ROOT, option)
            self.assertEqual(run.returncode, 2, option)
            self.assertIsNone(refused(run), option)
            self.assertIn(FIRMWARE, run.stderr, option)

    def test_frozen_snapshot(self):
        for name, digest in PINNED_FILES.items():
            if sha256(ROOT / FAN / name) != digest:
                self.skipTest(f"{name} changed; the recorded list describes the older pair of files")
        self.assertEqual(self.gaps, PINNED_GAPS)

    def test_a_copy_of_the_tree_reads_the_same(self):
        with Tree() as tree:
            self.assertEqual(tree.gaps(), self.gaps)
            self.assertEqual(refused(build(tree.root, "--probe")), self.gaps or None)

    def test_command_line(self):
        run = subprocess.run([sys.executable, "-B", str(TOOL)], capture_output=True, text=True, check=False)
        self.assertEqual(run.stdout.splitlines()[:len(self.gaps)], self.gaps)
        self.assertEqual(run.returncode, 1 if self.gaps else 0)
        self.assertEqual("nothing" in run.stdout, not self.gaps)


class RealFragment(unittest.TestCase):
    """The fragment as it is, against generated declarations."""

    def setUp(self):
        with Tree(source=companion([])) as tree:
            self.needs = tree.gaps()

    def test_an_empty_source_lacks_fields_and_names(self):
        self.assertTrue(any(need.startswith("device field ") for need in self.needs))
        self.assertTrue(any(not need.startswith("device field ") for need in self.needs))
        self.assertEqual(len(self.needs), len(set(self.needs)))

    def test_a_source_that_declares_everything_is_accepted(self):
        with Tree(source=companion(self.needs)) as tree:
            self.assertEqual(tree.gaps(), [])
            run = build(tree.root, "--probe")
            self.assertEqual(run.returncode, 2)
            self.assertIsNone(refused(run))
            self.assertIn(FIRMWARE, run.stderr)
            tool = subprocess.run([sys.executable, "-B", str(TOOL), "--source", str(tree.source),
                                   "--include", str(tree.root)], capture_output=True, text=True, check=False)
            self.assertEqual((tool.returncode, tool.stderr), (0, ""))
            self.assertIn("nothing", tool.stdout)

    def test_each_missing_declaration_is_reported_alone(self):
        for need in self.needs:
            with Tree(source=companion(self.needs, drop=need)) as tree:
                self.assertEqual(tree.gaps(), [need])

    def test_one_missing_declaration_refuses_the_probe(self):
        for need in (self.needs[0], self.needs[-1]):
            with Tree(source=companion(self.needs, drop=need)) as tree:
                run = build(tree.root, "--probe")
                self.assertEqual(run.returncode, 2)
                self.assertEqual(refused(run), [need])
                self.assertIsNone(refused(build(tree.root, "--probe", "--keep-fan")))

    def test_a_declaration_after_the_fragment_is_too_late(self):
        late = [need for need in self.needs if not need.startswith("device field ")]
        for need in late:
            with Tree(source=companion(self.needs, after=need)) as tree:
                self.assertEqual(tree.gaps(), [need])

    def test_optional_regions_ask_for_more(self):
        if sha256(ROOT / FAN / bridge.BRIDGE_HEADER) != PINNED_FILES[bridge.BRIDGE_HEADER]:
            self.skipTest("the fragment changed; these names describe the older one")
        with Tree(source=companion(self.needs)) as tree:
            self.assertEqual(tree.gaps(DEFINES | {"SWFAN_HAVE_GPU_EVENTS"}),
                             ["device field GpuEvt", "device field EmcGpuAckEvent", "tg_emc_gpu_wait_live()"])
            self.assertEqual(tree.gaps(DEFINES | {"SWFAN_HAVE_SENSOR_SAMPLE"}), ["SwFanSampleTemp()"])
            self.assertEqual(tree.gaps(DEFINES | {"SWFAN_GPU_WAIT_LIVE", "SWFAN_GPU_ACK_NOTIFY",
                                                  "SWFAN_HAVE_GPU_EVENTS"}), [])


class HostStandIn(unittest.TestCase):
    """tests/test_platform_threads.c compiles the fragment against a stand-in
    device of its own; the host build runs it. The check must accept it."""

    SOURCE = ROOT / "tests/test_platform_threads.c"

    def setUp(self):
        self.text = self.SOURCE.read_text(encoding="utf-8")
        include = re.search(r'^#include "[^"\n]*' + re.escape(bridge.BRIDGE_HEADER) + '"', self.text, re.M)
        if not include:
            self.skipTest("the thread test no longer includes the fragment")
        self.head, self.tail = self.text[:include.start()], self.text[include.start():]

    def test_the_stand_in_is_accepted(self):
        self.assertEqual(bridge.companion_gaps(self.SOURCE, [ROOT], DEFINES), [])

    def test_each_declaration_the_stand_in_makes_is_required(self):
        before, fragment, _ = bridge.text_before_bridge(self.SOURCE, [ROOT])
        fields, names = bridge.bridge_needs(fragment.read_text(encoding="utf-8"),
                                            set(bridge.DEFINE.findall(before)))
        renamed = 0
        with tempfile.TemporaryDirectory() as scratch:
            copy = Path(scratch) / self.SOURCE.name
            for need in [*fields, *names]:
                word = re.compile(r"\b" + re.escape(need) + r"\b")
                if not word.search(self.head) or f"struct {need}" in self.head:
                    continue          # declared by a header the stand-in includes, or named as a type
                copy.write_text(word.sub(need + "_renamed", self.head) + self.tail, encoding="utf-8")
                gaps = bridge.companion_gaps(copy, [ROOT], DEFINES)
                self.assertEqual(len(gaps), 1, need)
                self.assertRegex(gaps[0], r"\b" + re.escape(need) + r"\b")
                self.assertEqual(gaps[0].startswith("device field "), need in fields, need)
                renamed += 1
        self.assertGreaterEqual(renamed, len(fields))


class Fragment(unittest.TestCase):
    """What the check reads in a fragment."""

    def needs(self, *defined):
        return bridge.bridge_needs(FRAGMENT, set(defined))

    def test_uses_outside_guarded_regions(self):
        self.assertEqual(self.needs(), (FRAGMENT_FIELDS, FRAGMENT_NAMES))

    def test_comments_strings_and_own_definitions_are_not_needs(self):
        fields, names = self.needs()
        for name in ("InBlockComment", "InLineComment", "InString"):
            self.assertNotIn(name, fields)
        for name in ("SwFanInBlockComment", "SWFAN_IN_LINE_COMMENT", "SwFanInString", "SwFanOwnEntry",
                     "SwFanOwnWait", "SWFAN_HOOK", "SWFAN_NOTIFY", "OWN_LIMIT"):
            self.assertNotIn(name, names)

    def test_ifdef_region_counts_when_its_symbol_is_defined(self):
        self.assertEqual(self.needs("SWFAN_HAVE_EVENTS"),
                         (["Vote", "Event", *FRAGMENT_FIELDS], ["tg_emc_gpu_wait", *FRAGMENT_NAMES]))

    def test_ifndef_default_is_skipped_when_the_source_defines_the_hook(self):
        fields, names = self.needs("SWFAN_HOOK", "SWFAN_HAVE_EVENTS")
        self.assertEqual(fields, FRAGMENT_FIELDS)
        self.assertEqual(names, ["SwFanSignal", "tg_emc_gpu_state", "SwFanLock", "SWFAN_RATE_VALID",
                                 "SWFAN_HOOK", "SwFanUnlock"])
        fields, names = self.needs("SWFAN_NOTIFY")
        self.assertEqual(fields, ["State", "Rate", "Count"])
        self.assertEqual(names, ["tg_emc_gpu_state", "SwFanLock", "SWFAN_RATE_VALID", "SWFAN_NOTIFY",
                                 "SwFanUnlock"])

    def test_if_regions_are_left_to_the_compiler(self):
        for defined in ((), ("SWFAN_LEVEL",)):
            fields, names = self.needs(*defined)
            for name in ("LevelTwo", "LevelOne", "LevelNone"):
                self.assertNotIn(name, fields)
            for name in ("SwFanLevelTwo", "SwFanLevelOne", "SwFanLevelNone", "SwFanOwnLevel"):
                self.assertNotIn(name, names)

    def test_what_the_fragment_defines_itself_is_not_a_need(self):
        self.assertEqual(bridge.bridge_needs(OWN_FORMS, set()),
                         (["MacroField"], ["SwFanNeeded", "SwFanNeededInMacro", "SWFAN_NEEDED_CONSTANT"]))

    def test_gaps_say_what_kind_of_declaration_is_missing(self):
        with Tree(source=companion([]), fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), FRAGMENT_GAPS)
            self.assertEqual(refused(build(tree.root, "--probe")), FRAGMENT_GAPS)
        with Tree(source=companion(FRAGMENT_GAPS), fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), [])
            self.assertIsNone(refused(build(tree.root, "--probe")))

    def test_a_symbol_from_the_command_line_counts_as_declared(self):
        with Tree(source=companion([gap for gap in FRAGMENT_GAPS if gap != "SWFAN_RATE_VALID"]),
                  fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), ["SWFAN_RATE_VALID"])
            self.assertEqual(tree.gaps(DEFINES | {"SWFAN_RATE_VALID"}), [])


class DeviceStructure(unittest.TestCase):
    TEXT = """
typedef struct _OTHER { ULONG NotOurs; } OTHER;
typedef struct _SWFAN_DEVICE {
    WDFDEVICE Device;
    ULONG A, B;
    UCHAR Buffer[16];
    struct { ULONGLONG SampleTime; BOOLEAN Published; } Emc;
    union { ULONG Word; UCHAR Bytes[4]; };
    VOID (*Callback)(struct _SWFAN_DEVICE *Dev, ULONG Code);
    ULONG Flag : 1;
#ifdef SWITCH_LITE_GPU
    DECLSPEC_ALIGN(8) ULONGLONG Aligned;
#endif
    ULONG Last;
} SWFAN_DEVICE, *PSWFAN_DEVICE;
typedef struct _LATER { ULONG AlsoNotOurs; } LATER;
"""

    def test_names_inside_the_structure(self):
        fields = bridge.device_fields(self.TEXT)
        for name in ("Device", "A", "B", "Buffer", "Emc", "Word", "Bytes", "Callback", "Flag", "Aligned", "Last"):
            self.assertIn(name, fields)
        for name in ("NotOurs", "AlsoNotOurs", "SWFAN_DEVICE", "PSWFAN_DEVICE"):
            self.assertNotIn(name, fields)

    def test_empty_and_absent(self):
        self.assertEqual(bridge.device_fields("struct _SWFAN_DEVICE {\n};"), set())
        self.assertIsNone(bridge.device_fields("struct _SWFAN_DEVICE;\ntypedef struct _SWFAN_DEVICE *PSWFAN_DEVICE;"))
        self.assertIsNone(bridge.device_fields("struct _SWFAN_DEVICE { ULONG Unfinished;"))

    def test_a_field_named_only_outside_the_structure_is_missing(self):
        declared = companion(FRAGMENT_GAPS, drop="device field Rate")
        for elsewhere in ("typedef struct _OTHER { ULONG Rate; } OTHER;\n",
                          "static ULONG Rate;\n",
                          "static VOID Other(PSWFAN_DEVICE Dev, ULONG Rate);\n"):
            with Tree(source=elsewhere + declared, fragment=FRAGMENT) as tree:
                self.assertEqual(tree.gaps(), ["device field Rate"], elsewhere)
        inside = declared.replace("typedef struct _SWFAN_DEVICE {",
                                  "typedef struct _SWFAN_DEVICE {\n    union { ULONG Rate; };")
        with Tree(source=inside, fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), [])


class Source(unittest.TestCase):
    """What the check reads in the source that includes the fragment."""

    def test_source_that_does_not_include_the_fragment(self):
        for text in ("typedef struct _SWFAN_DEVICE { int Rate; } SWFAN_DEVICE;\n",
                     companion(FRAGMENT_GAPS).replace(INCLUDE, "// " + INCLUDE),
                     companion(FRAGMENT_GAPS).replace(INCLUDE, "/* " + INCLUDE + " */"),
                     companion(FRAGMENT_GAPS).replace(INCLUDE, "/*\n" + INCLUDE + "\n*/")):
            with Tree(source=text, fragment=FRAGMENT) as tree:
                self.assertEqual(tree.gaps(), [INCLUDE])
                self.assertEqual(refused(build(tree.root, "--probe")), [INCLUDE])

    def test_fragment_that_is_not_there(self):
        with Tree(source=companion(FRAGMENT_GAPS)) as tree:
            (tree.root / FAN / bridge.BRIDGE_HEADER).unlink()
            self.assertEqual(tree.gaps(), [f"{bridge.BRIDGE_HEADER} (not found from switchfan.c)"])
            self.assertIsNotNone(refused(build(tree.root, "--probe")))

    def test_device_fields_are_left_to_the_compiler_when_the_structure_is_not_found(self):
        names = [gap for gap in FRAGMENT_GAPS if not gap.startswith("device field ")]
        with Tree(source=INCLUDE + "\n", fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), names)
        with Tree(source="typedef struct _SWFAN_DEVICE *PSWFAN_DEVICE;\n" + INCLUDE + "\n",
                  fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), names)

    def test_declarations_in_local_headers_count(self):
        declarations = companion(FRAGMENT_GAPS).replace(INCLUDE + "\n", "")
        with Tree(source=f'#include <ntddk.h>\n#include "device.h"\n{INCLUDE}\n', fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), FRAGMENT_GAPS[4:])      # device.h not found: structure unknown
            tree.write(FAN / "device.h", declarations)
            self.assertEqual(tree.gaps(), [])
        with Tree(source=f'#include "shared/device.h"\n{INCLUDE}\n', fragment=FRAGMENT) as tree:
            tree.write("shared/device.h", declarations)            # found through the include directory
            self.assertEqual(tree.gaps(), [])

    def test_fragment_included_through_a_local_header(self):
        declarations = companion(FRAGMENT_GAPS, drop="SwFanLock()").replace(INCLUDE + "\n", "")
        with Tree(source=declarations + '#include "all.h"\nvoid SwFanLock(void);\n', fragment=FRAGMENT) as tree:
            tree.write(FAN / "all.h", f'#include "first.h"\n{INCLUDE}\n#define SWFAN_TOO_LATE 1\n')
            tree.write(FAN / "first.h", '#include "all.h"\n#include "first.h"\n')   # a cycle ends
            self.assertEqual(tree.gaps(), ["SwFanLock()"])

    def test_names_in_the_source_comments_and_strings_do_not_declare(self):
        text = companion(FRAGMENT_GAPS, drop="SwFanLock()")
        commented = ('/* void SwFanLock(void); */\n// #define SwFanLock(dev) 0\n'
                     'static const char *const Text = "\\nvoid SwFanLock(void);\\n";\n' + text)
        with Tree(source=commented, fragment=FRAGMENT) as tree:
            self.assertEqual(tree.gaps(), ["SwFanLock()"])

    def test_a_name_mentioned_before_the_fragment_is_left_to_the_compiler(self):
        text = companion(FRAGMENT_GAPS, drop="SwFanLock()")
        for mention in ("static VOID SwFanLock(PSWFAN_DEVICE Dev)\n{\n}\n",
                        "_Use_decl_annotations_\nVOID\nSwFanLock(\n    PSWFAN_DEVICE Dev\n    )\n{\n}\n",
                        "#define SwFanLock(dev) ((void)(dev))\n",
                        "extern SWFAN_LOCK_ROUTINE SwFanLock;\n",
                        "enum { SwFanLock = 1 };\n",
                        "static VOID Other(PSWFAN_DEVICE Dev)\n{\n    SwFanLock(Dev);\n}\n"):
            with Tree(source=mention + text, fragment=FRAGMENT) as tree:
                self.assertEqual(tree.gaps(), [], mention)
        for other in ("static VOID SwFanLockOther(VOID);\n", "static VOID NotSwFanLock(VOID);\n",
                      "static VOID swfanlock(VOID);\n"):
            with Tree(source=other + text, fragment=FRAGMENT) as tree:
                self.assertEqual(tree.gaps(), ["SwFanLock()"], other)


if __name__ == "__main__":
    unittest.main()
