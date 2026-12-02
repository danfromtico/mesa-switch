# Q35 — native D3D9 / D3D9Ex implementation status

Updated 2026-12-01. **Q35 is not complete.** This is an implementation map, not
hardware acceptance. The authoritative queue remains
[NEXT_QUEUE](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md).
The order is Q34 build reuse → Q35 native D3D9/9Ex → Q28 DXVK → Q29 Zink.
Existing native D3D10/11 acceptance and optimizations remain inherited.
The local code base is published `ea3b7c9d9b2` plus Q34 `9c067b55069` and the
first Q35 blend increment `83d2025e4a5`. The second increment below is also local;
neither Q35 increment is a promoted or published runtime.
At the last local pointer check, the owner-selected runtime had changed to the
original `7e61` KMD package (boot 137150), retaining `87a` UMD/NVK; it is explicitly
not a new qualified baseline. This patch changes no KMD, selected package or
baseline pointer. Any future authorized deployment/restoration must reread
[current-baseline](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/current-baseline.json),
not restore the older KMD bundled in this source checkout.

## First local implementation: framebuffer blending

Previously, enabling blending or changing its factors/operations returned
`D3DERR_NOTAVAILABLE`; only the all-channel write mask was accepted. Constant
blend color was ignored. The new candidate implements these states in the real
legacy draw path, not only in a test:

- Standard source/destination factors, including constant color/inverse color,
  source-alpha saturation and the two legacy source modes overriding destination.
- ADD, SUBTRACT, REVSUBTRACT, MIN, MAX; independent alpha factors/operation and
  restoration of the stored RGB/alpha state when separate-alpha is toggled.
- Packed ARGB blend constants converted to RGBA; all sixteen channel masks.
- X8 render targets treat destination alpha as one, irrespective of the unused
  byte in their A8 Vulkan storage. Switching A8↔X8 reencodes the equation without
  discarding stored D3D9 state. The common draw layer still masks X8 alpha writes.
- Changed state ORs `DIRTY_BLEND`; duplicate values preserve pending dirty bits
  without new invalidation. Invalid values leave the state unchanged. Binding
  uses the existing common blend state and packed NVK fast path. Teardown unbinds
  the state before its owner is freed. No new GPU allocation, submission,
  completion shortcut or synchronization relaxation is introduced.
- Corresponding blend/color-write caps are exposed. D3D9Ex dual-source factors
  remain explicitly unsupported until the required programmable PS outputs exist.

Production: [state translation](../../src/nouveau/tgd3d/tgd3d_legacy9_blend.h),
[DDI and draw integration](../../src/nouveau/tgd3d/tgd3d_legacy9_draw.cpp),
[capabilities](../../src/nouveau/tgd3d/tgd3d_legacy9.cpp).
Semantics follow Microsoft's [D3DBLEND](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dblend)
and [D3DRENDERSTATETYPE](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3drenderstatetype).

## Second local implementation: native legacy shader compilation and objects

The pinned `dxbc-spirv` dependency already contains an SM1/2/3 converter. This
increment enables it rather than introducing a DXVK runtime/proxy or a second
shader compiler. The dependency source is unchanged. New production code:

- [Portable bytecode adapter](../../src/nouveau/tgd3d/tgd3d_legacy9_shader.cpp)
  snapshots the supplied bytes, bounds instruction/operand/comment lengths and
  register banks, checks declaration/semantic conflicts and relative/predicate
  extensions, and rejects malformed structured flow, missing labels and recursive
  calls before the upstream parser/converter. This is not a complete replacement
  for the Windows runtime's shader-model semantic validator.
- [Parameter ABI](../../src/nouveau/tgd3d/tgd3d_legacy9_shader.h) lowers legacy
  float/int/bool registers and alpha/fog/clip/point/sampler/texture-stage builtins
  to nine separate common CBV slots. Uniform booleans use U32 storage with a
  nonzero comparison, not illegal Boolean Uniform members. Loads use scalar
  alignment; relative indices do not falsely promise `InBounds`. Distinct
  2D/cube/volume SRV slots preserve SM1's dynamic texture-dimension selection.
  This is compiler lowering; the D3D9 constant/state upload setters are still open.
- [Common shader integration](../../src/nouveau/tgd3d/tgd3d_shader.cpp) accepts
  the owned legacy source and keeps the existing reflection, IR legalization,
  SPIR-V, program interning, binary import/cache and completion-safe retirement.
  A tagged `TGSM3` + ABI + stage + exact bytecode identity is separate from DXBC.
  Existing SM4/5 inputs retain their original converter and shared backend.
- [Shader object DDI](../../src/nouveau/tgd3d/tgd3d_legacy9_shader_ddi.cpp)
  implements VS/PS create, bind and delete, including stage/owner validation,
  failure without publishing a handle, retry and device teardown. Logical binding
  is serialized with the existing device mutex; destruction uses the common last
  submission sequence. It does not introduce another submission/lifetime system.
- **Programmable drawing is not wired yet.** Non-null binds now retain real
  compiled objects, but a nonempty draw while either application stage is bound
  returns `D3DERR_NOTAVAILABLE` instead of drawing fixed function in its place.
  Declarations, semantic stage linking, constant/state uploads and D3D9 coordinate
  conventions must be integrated before that guard can be removed or shader caps
  exposed. General SM2.x/SWVP, `BREAKP`, and predicate-register `IF`/`CALLNZ` are not
  complete; the latter two pinned-converter limitations are explicitly rejected.
  No complete SM3/D3D9 capability claim is made by this increment.

## Validation boundaries

- [Portable controls](../../src/nouveau/tgd3d/tests/legacy9_blend_contracts.cpp)
  execute the production translator with the installed MinGW D3D9 enum header,
  not a recreated enum list. Release and ASan/UBSan runs each passed 691,267
  assertions covering factor/op combinations, separate alpha, constants, A8/X8,
  masks, disabled blending and rejected state. The numerical oracle evaluates
  equations on the CPU; it is not a hardware pixel test. LSan was not run.
- [DDI controls](../../src/nouveau/tgd3d/tests/legacy9_blend_ddi_contracts.cpp)
  exercise production render-state callbacks, draw binding, dirty-state dedup,
  A8/X8 target switching, failed updates and teardown. Only shader/resource
  creation and drawing are substituted. These controls are included in the
  Windows contract executable; cross compilation is not Windows execution.
- The isolated [evidence directory](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-blend/)
  records exact source/artifact hashes, three-ABI build results, failures and
  same-session review. Candidates are local only; no deployment or push.
- Ordinary Windows D3D9/D3D9Ex entry, GPU pixels, game compatibility and on-screen
  acceptance are still open. No FPS or frame-time gain is claimed.

- [Shader compiler controls](../../src/nouveau/tgd3d/tests/legacy9_shader_contracts.cpp)
  execute the production adapter plus the real pinned converter, legalization and
  SPIR-V builder. Sixteen bytecode fixtures cover VS1.1, PS1.1/1.4, VS/PS2.0 and
  VS/PS3.0, constant banks, relative indexing, texture dimensions, loops,
  subroutines and predication. Optimized and ASan/UBSan runs each passed **67,307
  CPU assertions**; the sanitized run instruments the compiler dependency itself.
  Each run's sixteen emitted shaders passed `spirv-val --target-env vulkan1.3
  --scalar-block-layout`. The independent small scalar IR oracle observes the
  actual lowered legacy MUL outputs, including zero times Inf/NaN. This is CPU
  translation/IR validation, not GPU shader execution or pixel correctness.
- [Shader DDI contracts](../../src/nouveau/tgd3d/tests/legacy9_shader_ddi_contracts.cpp)
  contain the real create→compiler→common cache/program→delete path with a counting
  Vulkan backend, checking ownership, failures, program reuse, explicit draw
  rejection and sequence retirement. They are included in all three Windows
  contract builds, with an isolated `--legacy9-shader-only` mode. **Windows
  execution of these contracts remains pending.**
- The second [local evidence set](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/)
  retains host hashes, numerical-oracle assumption failures, two corrected target
  compile errors and the final three-ABI build receipt. All 24 exported artifacts
  were hashed and 21 PE images checked; ARM64EC uses raw AMD64 PE machine plus
  verified CHPE metadata/effective ARM64EC architecture. These are complete
  UMD/contract/tool cross-builds, not ARM64X assembly/signing or Windows execution.
  The review is by the implementing agent in this session, not an external review.

To rerun the blend controls on a non-Windows host:

```sh
python3 src/nouveau/tgd3d/tests/test-legacy9-blend-host.py \
  --d3d9types /path/to/llvm-mingw/generic-w64-mingw32/include/d3d9types.h \
  --out /new/evidence/directory
```

## Required capability map — not a reduced definition of completion

| Area | Current implementation / remaining work | Required evidence |
| --- | --- | --- |
| Ordinary runtime / caps | Legacy OpenAdapter and WDDM2 table exist. Current caps are a small subset, not SM3; ordinary entry acceptance remains open. | System D3D9 and D3D9Ex, actual LUID and module paths/hashes; no proxy fallback. |
| SM1.x / 2.x / 3.0 | Native compiler adapter and VS/PS create/bind/delete now exist; sixteen compiler fixtures and three-ABI builds pass. Programmable draw integration, full instruction/semantic validation and GPU acceptance remain; shader caps are not yet exposed. | Complete register/constants/flow/texture/derivative semantics, declaration/stage linking and uploads, Windows DDI execution, ordinary runtime and GPU reference pixels. |
| Fixed function | POSITIONT color and one texture stage; only select/modulate combinations. GPU T&L, full texture stages, alpha test and fog still need implementation/integration. | State transitions, software references, pixels and real game scenes. |
| Vertex/index input | Transformed stream zero, CPU-expanded triangle list/strip, 16/32-bit index inputs. General declarations, streams, instancing and other primitives remain. | Offset/stride/range errors, indexed and instanced geometry, lifetime. |
| Framebuffer blending | First local candidate above; standard blend state implemented, no GPU acceptance yet. | Windows DDI execution, ordinary-runtime A8/X8 reference pixels and state round trips. |
| Depth/stencil, MRT, MSAA | Non-null depth binding is rejected; single RT and no legacy multisampling. Native D3D11 support is not evidence of legacy9 wiring. | Formats/views, clear/read-only/state semantics, MRT, resolve and pixels. |
| Resources/formats | A8/X8 2D textures/mips, buffers and basic lock/upload paths exist. Other required formats, cube/volume, renderable textures and full pool/usage coverage remain. | Upload/readback/copy, row/mip bounds, lock flags and allocation-failure retry. |
| Queries/state blocks | Query count is zero. Complete setter/state-block behavior and query callbacks/results remain. | API create/use/release, ordering, not-ready results, capture/apply. |
| Presentation/Reset/9Ex | Present1/Flush1, simple shared surfaces and common lifetime infrastructure exist; complete swap-chain/Reset/loss/recovery and 9Ex acceptance remain. | Correct present/resize/reset, sharing, fault/recovery, normal exit and restored desktop. |
| Delivery | Preserve latest inherited baseline and all four model paths. ARM64/EC/x86 build separately; complete ARM64X, Windows execution, hardware acceptance and release are later gates. | Lite results only cover Lite; restore/promotion/publish/CI and rollback records. |

Full Q35 remains mandatory. These local increments cannot close it, substitute
DXVK or D3D9On12, or justify caps claiming unimplemented shader/resource support.
The next implementation focus is programmable declarations, semantic linking,
constant/render-state upload and actual native draw integration, followed by the
remaining instruction, fixed-function and resource/state requirements. Device
access requires new explicit authorization for this chat; local implementation
is not blocked by that restriction.
