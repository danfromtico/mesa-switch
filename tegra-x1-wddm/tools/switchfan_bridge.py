#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Report what a SwitchFan source lacks for t214/gpu_pmic.h.

t214/gpu_pmic.h is a fragment, not a self-contained header. The SwitchFan
source that includes it under SWITCH_LITE_GPU must already declare the device
fields, locks and helpers the fragment uses. build.py calls this before it
compiles anything, so that a source the bridge cannot be built from is refused
by name instead of failing in the compiler, and is never built without the
bridge in its place.

Only text is read, and only what is certain is reported: a device field the
fragment reaches through Dev-> that the device structure does not name, and a
SwitchFan or EMC vote name the fragment uses but does not define that the
source does not mention before the include. Everything else is left to the
compiler: #if and #elif regions of the fragment, the device fields when the
device structure is not found, and whether a name that is mentioned is
declared correctly. A quoted include that is not found next to the including
file or under the given directories is taken to declare none of these names.
"""
import argparse
from pathlib import Path
import re
import sys

BRIDGE_HEADER = "t214/gpu_pmic.h"
DEVICE_TYPE = "SWFAN_DEVICE"
WORD = r"[A-Za-z_]\w*"
# Names the fragment takes from the source that includes it.
COMPANION_NAME = re.compile(r"\b(?:SwFan\w+|SwCpu\w+|SWFAN_\w+|tg_emc_gpu_\w+)")
DEVICE_FIELD = re.compile(r"\b(?:Dev\b|dev\s*\))\s*->\s*(" + WORD + ")")
DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+(" + WORD + ")", re.M)


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8", errors="replace")


def strip_comments(text: str, literals: bool = False) -> str:
    """Blank out comments, and string literals on request, keeping line breaks."""
    def blank(match: re.Match) -> str:
        token = match.group(0)
        if token.startswith(("\"", "'")) and not literals:
            return token
        return re.sub(r"[^\n]", " ", token)
    return re.sub(r'"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'|/\*.*?\*/|//[^\n]*',
                  blank, text, flags=re.S)


def text_before_bridge(source: Path, include_dirs: list[Path]) -> tuple[str, Path | None, bool]:
    """The source with its quoted includes expanded, up to the bridge include,
    the fragment that include names, and whether the include is there."""
    seen: set[Path] = set()

    def expand(path: Path) -> tuple[str, Path | None, bool]:
        seen.add(path.resolve())
        out: list[str] = []
        for line in strip_comments(read(path)).splitlines():
            include = re.match(r'\s*#\s*include\s*"([^"]+)"', line)
            if not include:
                out.append(line)
                continue
            name = include.group(1)
            target = next((base / name for base in [path.parent, *include_dirs] if (base / name).is_file()), None)
            if name.replace("\\", "/").endswith(BRIDGE_HEADER):
                return "\n".join(out), target, True
            if target and target.resolve() not in seen:
                text, fragment, found = expand(target)
                out.append(text)
                if found:
                    return "\n".join(out), fragment, True
        return "\n".join(out), None, False

    return expand(source)


def device_fields(text: str) -> set[str] | None:
    """Every name inside the SwitchFan device structure, if the structure is there:
    `struct _SWFAN_DEVICE { ... }` or `typedef struct { ... } SWFAN_DEVICE`."""
    tagged = re.search(r"\bstruct\s+_" + DEVICE_TYPE + r"\s*\{", text)
    closed = re.search(r"\}\s*" + DEVICE_TYPE + r"\b", text)
    if tagged:
        start, step, stop = tagged.end() - 1, 1, len(text)
    elif closed:
        start, step, stop = closed.start(), -1, -1
    else:
        return None
    depth = 0
    for offset in range(start, stop, step):
        depth += (text[offset] == "{") - (text[offset] == "}")
        if not depth:
            return set(re.findall(WORD, text[min(start, offset) + 1:max(start, offset)]))
    return None


def defined_names(text: str) -> set[str]:
    """What a text names at file scope: its macros, enumerators, and every
    name outside all braces and parentheses (functions, objects, types)."""
    names = set(DEFINE.findall(text))
    for body in re.findall(r"\benum\b[^{;]*\{([^{}]*)\}", text):
        names.update(re.findall(WORD, body))
    depth = 0
    for line in text.splitlines():
        if line.lstrip().startswith("#"):
            continue
        for token in re.findall(WORD + r"|[(){}]", line):
            if token in "({":
                depth += 1
            elif token in ")}":
                depth = max(depth - 1, 0)
            elif not depth:
                names.add(token)
    return names


def bridge_needs(header: str, defined: set[str]) -> tuple[list[str], list[str]]:
    """Device fields and companion names the fragment uses, in order of use."""
    defined = set(defined)
    compiled: list[str] = []
    # Each entry: (region is compiled, an #else may still turn it on).
    regions: list[tuple[bool, bool]] = []

    def active() -> bool:
        return all(on for on, _ in regions)

    header = re.sub(r"\\[ \t]*\n", " ", strip_comments(header, literals=True))
    for line in header.splitlines():
        directive = re.match(r"\s*#\s*([a-z]+)\b\s*(.*)", line)
        if not directive:
            compiled.append(line if active() else "")
            continue
        kind, rest = directive.groups()
        symbol = re.match(WORD, rest)
        if kind in ("ifdef", "ifndef") and symbol:
            on = (symbol.group(0) in defined) == (kind == "ifdef")
            regions.append((on, not on))
        elif kind in ("if", "elif"):
            if kind == "elif" and regions:
                regions.pop()
            regions.append((False, False))  # not evaluated: left to the compiler
        elif kind == "else" and regions:
            _, may_turn_on = regions.pop()
            regions.append((may_turn_on, False))
        elif kind == "endif" and regions:
            regions.pop()
        elif kind == "define" and symbol and active():
            defined.add(symbol.group(0))
            compiled.append(line)
    text = "\n".join(compiled)
    own = defined_names(text)
    fields = list(dict.fromkeys(match.group(1) for match in DEVICE_FIELD.finditer(text)))
    names = list(dict.fromkeys(match.group(0) for match in COMPANION_NAME.finditer(text)))
    return fields, [name for name in names if name not in own]


def companion_gaps(source: Path, include_dirs: list[Path], defines: set[str] | None = None) -> list[str]:
    """What `source` certainly lacks before it includes the bridge fragment."""
    before, header, includes_bridge = text_before_bridge(source, include_dirs)
    if not includes_bridge:
        return [f'#include "{BRIDGE_HEADER}"']
    if header is None:
        return [f"{BRIDGE_HEADER} (not found from {source.name})"]
    before = strip_comments(before, literals=True)
    defines = defines or set()
    fields, names = bridge_needs(read(header), set(DEFINE.findall(before)) | defines)
    have_fields = device_fields(before)
    gaps = []
    if have_fields is not None:
        gaps += [f"device field {field}" for field in fields if field not in have_fields]
    mentioned = set(re.findall(WORD, before)) | defines
    header_text = strip_comments(read(header), literals=True)
    for name in names:
        if name in mentioned:
            continue
        if re.search(r"\bstruct\s+" + re.escape(name) + r"\b", header_text):
            gaps.append(f"struct {name}")
        elif re.search(r"\b" + re.escape(name) + r"\s*\(", header_text):
            gaps.append(f"{name}()")
        else:
            gaps.append(name)
    return gaps


def main() -> int:
    root = Path(__file__).resolve().parents[1]
    bundled = root / "integration/switch-lite/windows/SwitchFan/src/switchfan.c"
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source", type=Path, default=bundled)
    parser.add_argument("--include", type=Path, action="append", default=None,
                        help="include directory searched after the including file's own (default: the driver root)")
    args = parser.parse_args()
    gaps = companion_gaps(args.source, args.include or [root], {"SWITCH_LITE_GPU"})
    for gap in gaps:
        print(gap)
    if gaps:
        print(f"{args.source}: {len(gaps)} declarations missing for {BRIDGE_HEADER}", file=sys.stderr)
        return 1
    print(f"{args.source}: nothing {BRIDGE_HEADER} uses is missing by name; the compiler decides the rest")
    return 0


if __name__ == "__main__":
    sys.exit(main())
