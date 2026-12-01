# Q35 — native D3D9 / D3D9Ex implementation status

Updated 2026-12-01. **Q35 is not complete.** This is an implementation map, not
hardware acceptance. The authoritative queue remains
[NEXT_QUEUE](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md).
The order is Q34 build reuse → Q35 native D3D9/9Ex → Q28 DXVK → Q29 Zink.
Existing native D3D10/11 acceptance and optimizations remain inherited.
The local code base is published `ea3b7c9d9b2` plus Q34 `9c067b55069`.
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

To rerun the portable controls on a non-Windows host:

```sh
python3 src/nouveau/tgd3d/tests/test-legacy9-blend-host.py \
  --d3d9types /path/to/llvm-mingw/generic-w64-mingw32/include/d3d9types.h \
  --out /new/evidence/directory
```

## Required capability map — not a reduced definition of completion

| Area | Current implementation / remaining work | Required evidence |
| --- | --- | --- |
| Ordinary runtime / caps | Legacy OpenAdapter and WDDM2 table exist. Current caps are a small subset, not SM3; ordinary entry acceptance remains open. | System D3D9 and D3D9Ex, actual LUID and module paths/hashes; no proxy fallback. |
| SM1.x / 2.x / 3.0 | Programmable legacy shaders are not implemented. Non-null shader binding is rejected. | Bounded parser/translation, registers/constants/flow/texture/derivative semantics, compiler controls and GPU reference pixels. |
| Fixed function | POSITIONT color and one texture stage; only select/modulate combinations. GPU T&L, full texture stages, alpha test and fog still need implementation/integration. | State transitions, software references, pixels and real game scenes. |
| Vertex/index input | Transformed stream zero, CPU-expanded triangle list/strip, 16/32-bit index inputs. General declarations, streams, instancing and other primitives remain. | Offset/stride/range errors, indexed and instanced geometry, lifetime. |
| Framebuffer blending | First local candidate above; standard blend state implemented, no GPU acceptance yet. | Windows DDI execution, ordinary-runtime A8/X8 reference pixels and state round trips. |
| Depth/stencil, MRT, MSAA | Non-null depth binding is rejected; single RT and no legacy multisampling. Native D3D11 support is not evidence of legacy9 wiring. | Formats/views, clear/read-only/state semantics, MRT, resolve and pixels. |
| Resources/formats | A8/X8 2D textures/mips, buffers and basic lock/upload paths exist. Other required formats, cube/volume, renderable textures and full pool/usage coverage remain. | Upload/readback/copy, row/mip bounds, lock flags and allocation-failure retry. |
| Queries/state blocks | Query count is zero. Complete setter/state-block behavior and query callbacks/results remain. | API create/use/release, ordering, not-ready results, capture/apply. |
| Presentation/Reset/9Ex | Present1/Flush1, simple shared surfaces and common lifetime infrastructure exist; complete swap-chain/Reset/loss/recovery and 9Ex acceptance remain. | Correct present/resize/reset, sharing, fault/recovery, normal exit and restored desktop. |
| Delivery | Preserve latest inherited baseline and all four model paths. ARM64/EC/x86 build separately; complete ARM64X, Windows execution, hardware acceptance and release are later gates. | Lite results only cover Lite; restore/promotion/publish/CI and rollback records. |

Full Q35 remains mandatory. This blend patch cannot close it, substitute DXVK or
D3D9On12, or justify caps claiming unimplemented shader/resource support. The
next implementation focus is the missing native shader path and its declaration/
constant plumbing, followed by the remaining fixed-function and resource/state
requirements. Device access requires new explicit authorization for this chat;
local implementation is not blocked by that restriction.
