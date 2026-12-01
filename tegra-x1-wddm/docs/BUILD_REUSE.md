# Reusing local Windows target builds

The POSIX cross-build entries `tools/build_tgd3d.py` and
`src/nouveau/vulkan/nvkmd/windows/build_icd.py` retain their existing Meson/Ninja
recipes. They now keep an incremental work directory independently of `--out`.
A new evidence directory does not create another complete build tree.

```sh
python3 tegra-x1-wddm/tools/build_tgd3d.py \
  --out /path/to/evidence/round-1 \
  --work-dir /path/to/stable/tgd3d-arm64 \
  --cross-file /path/to/windows-arm64.ini \
  --sdk-include /path/to/sdk/Include/10.0.26100.0 \
  --wdk-include /path/to/wdk/Include/10.0.26100.0 \
  --dll-name tg_d3d_arm64
```

Run the same command with another `--out` for the next round. `--work-dir` is
optional: the default is `$XDG_CACHE_HOME/mesa-switch-build/<checkout-id>/<component>-<abi>`
(or `~/.cache`). The checkout ID follows the filesystem directory identity, so
renaming the checkout does not automatically discard its cache. Use an explicit
work directory when its location must be known by another build controller.
Separate ABIs/components use separate directories; an attempt to mix them in
one managed directory is rejected without changing the existing cache.

Both entries accept `--jobs N` and `--force-rebuild 'specific reason'`. A forced
rebuild asks Ninja to clean its generated outputs and records the reason. An
existing unmanaged build directory is preserved and rejected, so historical
Q27 build trees are not silently adopted or modified. Existing signing and
full ARM64X assembly steps remain separate.

## Identity, reuse and invalidation

A successful reuse requires the same actual source contents, recipe, build
options, ABI, compiler/linker installation, SDK/WDK headers, Rust dependencies,
Python build dependencies and relevant environment inputs. New untracked source
files and staged/unstaged edits participate. Git commit messages and documentation
do not. Argument order, explicit defaults, `--jobs` and the evidence destination
are not semantic input changes.

All required exported products and their corresponding built products are checked
by full SHA-256. Missing or corrupted products are removed from the build side
where necessary and regenerated. A failed or interrupted build invalidates the
success record before any compiler is invoked; the next invocation resumes the
existing incremental tree and cannot report that failed run as a hit.

Source changes use Ninja's dependency graph. Content changes with a preserved
mtime invalidate dependent outputs explicitly. Unchanged copied SDK headers retain
their mtime. Compiler/dependency or relevant environment changes recreate Meson's
configuration, preserving the old configuration/log directory. NVK's build ID
uses the checked content/configuration identity, not HEAD or a whole Git diff.
This changes local shader-cache identity; it is not a rendering acceptance result.

The source identity is deliberately conservative across Mesa source/build inputs.
Unrelated source edits can cause a cache miss, and NVK build-ID changes can rebuild
NVK objects; this is not a promise of minimum possible invalidation. Exact repeated
inputs and documentation-only changes avoid invoking the build recipe. Toolchain
hashing still takes time on a cache hit; its cost is included in the measured time.

## Outputs and evidence

`--out` contains the exported products, the worker's original `manifest.json`,
`build-result.json`, and a separate receipt for each invocation under `build-runs/`.
Misses also retain their compiler log there. A reused manifest retains the original
build provenance; `build-result.json` records the current invoking HEAD and source
content identity. No signature, hardware result, FPS claim, baseline selection or
promotion is inferred from cache reuse. An unchanged accepted artifact may reuse
its original acceptance only when its full hash and applicable scope match.

The stable directory contains `.reuse-state.json`, the generated headers/bridge
objects, and Meson's `build/`. Do not remove it during a build. A process lock
prevents two writers from using the same work directory.

The local `followup-20261128/build-targets.py` controller accepts `--repo`,
`tgd3d --cross-file`, `--work-dir` and `--force-rebuild`, and references the reuse
receipt from its result. Frozen historical round controllers are not rewritten.

Not connected in this change: KMD `tools/build.py`, legacy Gallium `build_umd.py`,
DXVK recipes, standalone probe builders, full ARM64X assembly, and signing. Their
existing outputs/caches remain intact. These entries must not be described as
covered by this reuse implementation.

## Validation

`tools/tests/test_build_reuse.py --out /path/to/new/control-evidence` uses real
Meson/Ninja builds and runs the resulting native executable. It covers generation,
repeat hits, documentation/commit changes, source/header edits with preserved
mtimes, options, missing/corrupt products, compiler failure/recovery, ABI rejection,
dependency changes, explicit rebuild, and checkout relocation followed by an edit.

Q34 also records complete ARM64, ARM64EC and x86 tgd3d/NVK target builds, repeat
invocations, PE identity and hashes in the external `queue-q34/` evidence directory.
Those are cross-build checks; the selected hardware baseline remains unchanged.

## Q34 measured results (2026-12-01)

The final invocation pairs below used the same source/tool inputs and different
evidence directories. The first column is an incremental completion/validation
run, not a claim that every target was rebuilt from an empty tree.

| Component | ABI | Incremental run (s) | Repeat hit (s) | Saved in this pair (s) |
|---|---|---:|---:|---:|
| tgd3d | arm64 | 16.642 | 4.178 | 12.463 |
| tgd3d | arm64ec | 16.677 | 4.244 | 12.433 |
| tgd3d | x86 | 16.395 | 4.023 | 12.372 |
| nvk | arm64 | 34.749 | 4.881 | 29.868 |
| nvk | arm64ec | 33.449 | 5.787 | 27.662 |
| nvk | x86 | 33.646 | 5.652 | 27.993 |

Earlier cold NVK runs took 92.9–111.3 seconds and repeated calls took 5.6–5.9
seconds; the final incremental pairs above are recorded separately. All timings
include content/hash checks. They measure local build time, not GPU performance.

Validation: 18 real native compiler controls; seven actual tgd3d source/header/option,
failure/recovery and product-repair controls; six complete target builds and repeat
hits. The temporary source and diagnostic settings were restored. The source-only
edit compiled three objects, the header edit compiled nine, a missing export
required no compilation, and a corrupted linked DLL required one link.
The Windows ABI headers and probe C/C++ sources outside Mesa src/include are included
in the content identity. See queue-q34/final-targets-qualified.json for the final
PE/hash and observed repository dependency coverage, and build-result.json for each
invocation. No hardware was accessed and no selected runtime component was changed.
