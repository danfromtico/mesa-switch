#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the complete production NVKMD registry with a device-free backend test.

Only a missing DRM discovery header is stubbed, in the output directory. Its
entrypoint aborts if called. Real Vulkan/core/Nouveau headers, Mesa atomics,
mutexes, RB-tree and C11 threading code are used. Unused GPU/debug entrypoints
are discarded by the host linker, not replaced with copied memory functions.

Example (from the repository root):
  python3 src/nouveau/vulkan/nvkmd/test-mem-registry-host.py \
    --build-dir build-mem-registry-host/o2 \
    --baseline-ref 4b002d5313d149bc4a61f3feccfe82244a187d04
  # Repeat with --sanitizer address, --sanitizer thread, or --ndebug in distinct
  # build directories. Windows may build test-mem-registry.c against libnvk;
  # this runner executes POSIX host binaries only.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shlex
import subprocess
import sys


DISCOVERY_STUB = """/* Test-only: registry control never discovers a DRM device. */
#ifndef NVKMD_REGISTRY_DISCOVERY_STUB_H
#define NVKMD_REGISTRY_DISCOVERY_STUB_H
#include "nvkmd.h"
#include <stdlib.h>
static inline VkResult
nvkmd_nouveau_try_create_pdev(struct _drmDevice *drm_device,
                             struct vk_object_base *log,
                             enum nvk_debug flags,
                             struct nvkmd_pdev **out)
{
   (void)drm_device;
   (void)log;
   (void)flags;
   (void)out;
   abort();
}
#endif
"""


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build-mem-registry-host/default"))
    parser.add_argument("--cc", default=os.environ.get("CC", "clang"))
    parser.add_argument("--sanitizer", choices=("none", "address", "thread"), default="none")
    parser.add_argument("--ndebug", action="store_true")
    parser.add_argument("--baseline-ref", help="Also require the original git-blob zero-ref regression to fail")
    parser.add_argument("--timeout", type=int, default=120)
    args = parser.parse_args()
    if sys.platform not in ("darwin", "linux"):
        parser.error("This runner supports macOS/Linux hosts; use the C test with libnvk on Windows")
    if args.timeout < 1:
        parser.error("--timeout must be positive")

    root = Path(__file__).resolve().parents[4]
    out = args.build_dir.resolve()
    # No deletion is needed. Keep generated headers/logs/binaries out of source.
    if out == root or out == root / ".git" or root / ".git" in out.parents:
        parser.error("Build directory must not be the repository root or .git")
    for source_dir in (root / "src", root / "include"):
        if out == source_dir or source_dir in out.parents:
            parser.error("Build directory must not be inside production source/include directories")
    out.mkdir(parents=True, exist_ok=True)

    production = root / "src/nouveau/vulkan/nvkmd/nvkmd.c"
    test = root / "src/nouveau/vulkan/nvkmd/test-mem-registry.c"
    support = [root / name for name in (
        "src/util/rb_tree.c",
        "src/util/simple_mtx.c",
        "src/util/u_call_once.c",
        "src/c11/impl/threads_posix.c",
        "src/c11/impl/time.c",
    )]
    tracked_inputs = [production, test, Path(__file__).resolve(), *support]
    tracked_inputs += [root / name for name in (
        "src/nouveau/vulkan/nvkmd/nvkmd.h",
        "src/nouveau/vulkan/nvkmd/windows/win_memory_index.h",
        "src/util/rb_tree.h", "src/util/simple_mtx.h", "src/util/u_atomic.h",
        "src/util/list.h", "src/util/u_call_once.h", "src/c11/threads.h",
        "include/vulkan/vulkan_core.h",
    )]
    manifest = {
        "host": platform.platform(),
        "python": sys.version,
        "sanitizer": args.sanitizer,
        "ndebug": args.ndebug,
        "production_source": str(production),
        "input_sha256": {str(p.relative_to(root)): sha256(p) for p in tracked_inputs},
        "commands": [],
        "scope": "Real production registry/ref/map/unref; fake backend storage; no device discovery/OS imports/KMT/GPU",
    }
    manifest_path = out / "manifest.json"
    env = dict(os.environ)
    if args.sanitizer == "address":
        # LeakSanitizer is not supported by Apple's ASan runtime.
        env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1" if sys.platform == "darwin" else "detect_leaks=1:halt_on_error=1"
        manifest["ASAN_OPTIONS"] = env["ASAN_OPTIONS"]
    if args.sanitizer == "thread":
        env["TSAN_OPTIONS"] = "halt_on_error=1"
        manifest["TSAN_OPTIONS"] = env["TSAN_OPTIONS"]

    def run(label, command):
        print(f"[{label}] {shlex.join(map(str, command))}", flush=True)
        timed_out = False
        try:
            result = subprocess.run(list(map(str, command)), cwd=out, env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    text=True, timeout=args.timeout, check=False)
            output, status = result.stdout, result.returncode
        except subprocess.TimeoutExpired as error:
            output = error.stdout or ""
            if isinstance(output, bytes):
                output = output.decode("utf-8", errors="replace")
            output += f"\nTIMEOUT after {args.timeout} seconds\n"
            status, timed_out = 124, True
        log = out / f"{label}.log"
        log.write_text("$ " + shlex.join(map(str, command)) + "\n" + output +
                       f"\n[exit code: {status}]\n", encoding="utf-8")
        manifest["commands"].append({"label": label, "argv": list(map(str, command)),
                                      "cwd": str(out), "exit_code": status,
                                      "timed_out": timed_out, "log": str(log),
                                      "log_sha256": sha256(log)})
        if output:
            print(output, end="" if output.endswith("\n") else "\n", flush=True)
        print(f"[{label}] exit code: {status}", flush=True)
        return status, output

    try:
        compiler = shlex.split(args.cc)
        if not compiler:
            raise RuntimeError("Empty compiler command")
        status, _ = run("compiler", [*compiler, "--version"])
        if status:
            raise RuntimeError("Compiler discovery failed")

        includes = [root / p for p in (
            "src", "include", "src/nouveau/headers",
            "src/nouveau/headers/nvidia/classes", "src/nouveau/vulkan/nvkmd",
            "src/nouveau/vulkan", "src/vulkan/runtime",
        )]
        discovery = root / "src/nouveau/vulkan/nvkmd/nouveau/nvkmd_nouveau.h"
        if not discovery.is_file():
            stub = out / "stubs/nouveau/nvkmd_nouveau.h"
            stub.parent.mkdir(parents=True, exist_ok=True)
            stub.write_text(DISCOVERY_STUB, encoding="utf-8")
            includes.append(out / "stubs")
            manifest["discovery_stub"] = {"path": str(stub), "sha256": sha256(stub),
                                           "behavior": "abort if the untested discovery entrypoint is called"}
        else:
            manifest["discovery_stub"] = None

        flags = ["-std=c11", "-g", "-Wall", "-Wextra", "-Werror",
                 "-Wno-unused-parameter", "-Wno-unused-function",
                 "-DHAVE_PTHREAD", "-DHAVE_STRUCT_TIMESPEC", "-DUSE_GCC_ATOMIC_BUILTINS",
                 "-D_GNU_SOURCE", "-ffunction-sections", "-fdata-sections"]
        if sys.platform == "linux":
            flags.append("-DHAVE_ENDIAN_H")
        if args.ndebug:
            # Mesa's ASSERTED annotation needs the normal compiler-feature define.
            # Two pre-existing nvkmd.c cache-sync locals are assert-only without
            # ASSERTED: retain those warnings, but do not edit production code
            # or let them prevent this unrelated release registry control.
            flags += ["-DNDEBUG", "-DHAVE_FUNC_ATTRIBUTE_UNUSED", "-Wno-error=unused-variable"]
        if args.sanitizer == "address":
            flags += ["-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
        elif args.sanitizer == "thread":
            flags += ["-O1", "-fsanitize=thread", "-fno-omit-frame-pointer", "-DTHREAD_SANITIZER=1"]
        else:
            flags.append("-O2")
        for path in includes:
            flags += ["-I", str(path)]
        linker = ["-pthread", "-lm", "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"]

        def build(label, source, binary):
            status, _ = run(label, [*compiler, *flags, test, source, *support, *linker, "-o", binary])
            if status:
                raise RuntimeError(f"{label} failed; see {label}.log")

        binary = out / "test-mem-registry"
        build("build-current", production, binary)
        status, _ = run("test-current", [binary])
        if status:
            raise RuntimeError("Production registry test failed")
        status, _ = run("zero-ref-current", [binary, "--zero-ref-only"])
        if status:
            raise RuntimeError("Current deterministic zero-ref control failed")

        if args.baseline_ref:
            # Preserve the exact old source blob. The C test and current headers
            # are shared; --zero-ref-only uses no new hooks and reaches the old
            # list/ref path without requiring any source extraction or rewrite.
            blob = subprocess.run(["git", "show", f"{args.baseline_ref}:src/nouveau/vulkan/nvkmd/nvkmd.c"],
                                  cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  timeout=args.timeout, check=False)
            if blob.returncode:
                raise RuntimeError("Cannot read baseline git blob: " + blob.stderr.decode("utf-8", errors="replace"))
            baseline_source = out / "baseline/nvkmd.c"
            baseline_source.parent.mkdir(parents=True, exist_ok=True)
            baseline_source.write_bytes(blob.stdout)
            manifest["baseline"] = {"ref": args.baseline_ref, "source": str(baseline_source),
                                    "source_sha256": sha256(baseline_source),
                                    "shared_current_headers": True, "test": "--zero-ref-only (NULL ops)"}
            baseline_binary = out / "test-mem-registry-baseline"
            build("build-baseline", baseline_source, baseline_binary)
            status, output = run("zero-ref-baseline", [baseline_binary, "--zero-ref-only"])
            if status != 1 or "ZERO_REF_RESURRECTION mode=null-ops returned_mem=1 refcnt=1 offset_changed=1" not in output:
                raise RuntimeError("Baseline did not produce the required deterministic zero-ref resurrection witness")
            manifest["baseline"]["expected_regression_observed"] = True
            print("PASS: baseline RED / current GREEN for the actual zero-ref registry path", flush=True)

        after = {str(p.relative_to(root)): sha256(p) for p in tracked_inputs}
        if after != manifest["input_sha256"]:
            raise RuntimeError("Test inputs changed during execution; repeat after source freeze")
        manifest["result"] = "pass"
        return 0
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        manifest["result"] = "fail"
        manifest["error"] = str(error)
        print(f"ERROR: {error}", file=sys.stderr, flush=True)
        return 1
    finally:
        manifest_path.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        print(f"Manifest: {manifest_path}", flush=True)


if __name__ == "__main__":
    sys.exit(main())
