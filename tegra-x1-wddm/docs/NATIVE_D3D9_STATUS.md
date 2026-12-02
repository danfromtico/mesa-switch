# Q35 — native D3D9 / D3D9Ex implementation status

Updated 2026-12-02. **Q35 is not complete.** This is an implementation map, not
hardware acceptance. The authoritative queue remains
[NEXT_QUEUE](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md).
The current order is Q34 build reuse → full Q35 native D3D9/9Ex acceptance,
applicable promotion and publication → verified recoverable source/audit ZIP in
the Mac Downloads directory and supervisor/executor handoff → pause, as the user
requested on 2026-12-02. Q26/Q31, Q28 and Q29 remain queued for a later resumption.
Existing native D3D10/11 acceptance and optimizations remain inherited.
The local code base now incorporates published `ae35198d8f73`, Q34 build reuse,
the Q35 increments below, and the sampler review fixes. The Q35 additions remain
local candidates. The new publication retains the underlying Q27 capabilities
while using the owner's FL11_0 default and explicit per-process modern-DDI /
FL11_1 opt-ins; Q27 is not treated as missing or reimplemented.
After the user granted device access, the observed runtime was the owner-selected
MPO-disabled profile on boot 138783 (Code 0), with UMD hash prefix `3ccaf6ea892b`
and KMD hash prefix `9887d04b91c3`. The registered baseline pointer initially
still referred to `87a`, then advanced to owner-selected `5d45f201a2f4` with the
new publication. The automatic promotion gate remains unpassed; these records
do not prove Q35 GPU acceptance.
ARM64, ARM64EC and x86 Windows CPU contracts now pass on that boot. No Q35 GPU
driver was installed or selected for those tests. Future deployment/restoration must reread
[current-baseline](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/current-baseline.json),
and the actual current component state, not restore the older KMD bundled in
this source checkout.

The device's stale `87a` restoration registration was subsequently aligned with
the already-published owner-selected `5d45f201a2f4` profile. The exact registered
owner-selection check passed against current component hashes and desktop
modules; previous metadata/history were retained. Only policy/restoration
metadata changed. Boot 138783, driver files, desktop processes and the existing
permanent grant remained unchanged; automatic qualification is still unpassed.

## Latest public-runtime checkpoints (2026-12-02)

The sections below retain chronological implementation and failure evidence;
their earlier “pending” statements describe those checkpoints. The capability
map below supersedes their summary status. Live device ownership, active
controllers and the selected daily profile are recorded only in NEXT_QUEUE and
current-baseline; do not infer the current boot from an older paragraph.

The ordinary runtime now accepts the advertised SM3 HAL capabilities on the
ARM64 diagnostic entry. Its subsequent CreateDevice access violation was traced
with exact loaded hashes and a minidump to the missing UpdateWInfo DDI. The
943c59d7 callback repair and related ValidateDevice implementation pass complete
ARM64/ARM64EC/x86 builds and Windows CPU contracts; four ordinary-runtime clients
also build. On once boot145099 the ARM64 ordinary CreateDevice and fixed ValidateDevice
passed with exact loaded hashes; the first BeginScene then returned E_FAIL.
The exact system runtime maps it to SCENECAPTURE62, which the UMD rejected.
The scene-notification follow-up passes three-ABI complete builds and Windows
CPU checks, reusing the unchanged eight public/private clients; its hardware
validation remains pending. See
[scene notification qualification](q35-runtime-hal-20261202/scene-capture-local.json),
[the root cause](q35-runtime-hal-20261202/update-winfo-root-cause.json) and
[local qualification](q35-runtime-hal-20261202/runtime-callbacks-local.json).

The next once boot145468 passed the ARM64 BeginScene, DrawPrimitiveUP,
EndScene and GetRenderTargetData calls. Readback LockRect on its preallocated
SYSTEMMEM surface returned NOTAVAILABLE before any image was verified. The
standalone surface path omitted the NotifyOnly support already present for
buffers and textures. Its fix now passes complete three-ABI builds and Windows
CPU readback/write-copy, padded-row, ownership, pairing and loss controls. The
existing eight clients and shader evidence are reused; hardware pixels and
presentation remain pending. See
[surface notification diagnosis](q35-runtime-hal-20261202/surface-notify-diagnosis.json)
and [local qualification](q35-runtime-hal-20261202/surface-notify-local.json).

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
  This second increment supplied compiler lowering; the upload implementation
  is described in the third increment below.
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
- **At this second increment, programmable drawing remained guarded.** Non-null
  binds retained compiled objects but nonempty programmable draws returned
  `D3DERR_NOTAVAILABLE`. The third increment below supersedes this blanket guard
  only for a narrow native draw path. General SM2.x/SWVP remains incomplete.
  The `BREAKP` and predicate-register `IF`/`CALLNZ` limitations were subsequently
  removed by the local predicate-flow increment below; hardware acceptance is
  still pending. No complete SM3/D3D9 capability claim is made.

## Third local implementation: native programmable draw plumbing

This increment first connected the [draw path](../../src/nouveau/tgd3d/tgd3d_legacy9_draw.cpp)
for nonempty, untextured triangle lists/strips with both application VS and PS bound
through the common native graphics draw DDI. The fourth increment below adds
narrow 2D sampling. This is implemented production plumbing, **not Windows
execution, GPU pixel acceptance, or a public SM3 cap**.

- Stream zero accepts FLOAT1–4, D3DCOLOR, UBYTE4N, SHORT2N/4N, USHORT2N/4N and
  FLOAT16_2/4 declarations. GPU formats decode raw attributes; the CPU uploads
  bounded raw vertex spans instead of executing the application's vertex shader
  or converting every attribute to float4. Existing indexed expansion remains.
  Raw declaration prefixes above NVK's 2048-byte binding-stride limit are rejected
  pending compact layouts; larger source strides with a fitting prefix still work.
  Layouts are cached by real input semantics/locations and live input mask, not
  declaration order or `v#`. Foreign/stale declaration handles are checked against
  the device registry, and deleting a current layout unbinds it before freeing.
- [Source metadata and stage linking](../../src/nouveau/tgd3d/tgd3d_legacy9_shader.cpp)
  reuse the pinned compiler's `IoMap`/`LowerIoPass`. Linked pixel variants share
  their original immutable token snapshot, use the actual producer map (including
  custom varying locations), and append its full serialized identity to ABI2
  cache inputs. Metadata and serialized producer signatures are cached, with a
  producer-pointer fast path and full-signature reuse on VS changes. An imported
  GPU binary can still require one lazy frontend conversion to recover metadata;
  the warm path is not claimed to be entirely frontend-free on first use.
- [Constant storage](../../src/nouveau/tgd3d/tgd3d_legacy9_constants.h) and the
  [six constant DDIs](../../src/nouveau/tgd3d/tgd3d_legacy9_shader_ddi.cpp) retain
  independent VS/PS float4/int4/scalar-BOOL banks. Range errors do not mutate the
  banks, floats/ints retain exact bits, and BOOL truth values canonicalize to U32
  zero/one. Only statically used CBVs allocate, and only dirty banks map/discard;
  identical updates do not dirty them. Failed uploads stay dirty for retry. The
  existing completion-safe resource allocator/retirement is reused. Disabled
  alpha/fog/clip and one-pixel point defaults are supplied; enabling their full
  state machines is not implied by uploading defaults.
- Half-pixel correction uses a +0.5 viewport origin with integer viewport/scissor
  intersection, not a VS rewrite, new VS variant, extra vertex instructions or
  private CBV. The original POSITIONT CPU transform is unchanged and is not
  shifted twice. Mutable legacy raster state keeps the inherited dirty-state
  handling. The pinned SM3 converter already adjusts pixel `vPos` loads.
- VS1 DCL is now accepted; VS3 without declared POSITION0 output is rejected before
  the upstream position assertion. Undeclared VS1 register-to-declaration mapping
  is not guessed during drawing. Samplers, MRT outputs, mixed fixed/programmed
  stages, absent required vertex attributes, extra streams, instancing and the
  five remaining packed/scaled declaration types remain explicitly unavailable
  in this path. Shader caps remain unadvertised until full Q35 is qualified.

The third-increment [optimized host receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v10/manifest.json)
and [ASan/UBSan receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v10-asan/manifest.json)
each cover 24 emitted/validated SPIR-V fixtures and 68,015 CPU assertions, including
custom varying permutation, input declaration order, missing producer inputs,
immutable link identity, constant units, exact-bit dedup and BOOL normalization.
The compiler dependency itself is instrumented in the sanitized run. Expanded
[DDI contracts](../../src/nouveau/tgd3d/tests/legacy9_shader_ddi_contracts.cpp)
exercise production draw/state/compiler logic with CPU allocation/map/final-draw
transport substitutes, including duplicate uploads, failed-upload retry, viewport
bounds, indexed raw copies and cleanup. They still require Windows execution.
Source-matched per-ABI build receipts are retained with the same evidence set;
no cross-build or CPU control is presented as GPU/game/FPS acceptance.

## Fourth local implementation: native 2D pixel sampling

This increment connected the [native draw path](../../src/nouveau/tgd3d/tgd3d_legacy9_draw.cpp)
for statically used 2D pixel sampler zero with both application shader stages bound.
The fifth increment below extends this to all 16 PS and 4 VS 2D sampler slots.
It reuses the existing A8/X8 2D texture/mipmap storage, pending upload rectangles,
views and common descriptor/state bindings. Upload errors prevent drawing and keep
the pending rectangle for retry; locked texture levels cannot be sampled. The
shared binding helper creates neither fixed-function shaders nor their combiner
CB0, so it cannot replace the application PS/VS or overwrite its float constants.
The original POSITIONT fixed-function texture path uses that same helper.

- [Legacy sampler parameters](../../src/nouveau/tgd3d/tgd3d_legacy9_shader_ddi.cpp)
  now derive sampler-zero's scalar U32 null flag from the actual binding. Only a
  null/non-null transition dirties that bank; non-null texture changes update the
  view binding without changing the source/link key or recompiling shaders.
  Type/depth-compare/projection/gather/dref defaults retain the pinned seven-word
  ABI. ABI2 is unchanged because no compiled layout or source identity changed.
- Existing point/linear min/mag/mip filters, wrap/clamp and max-mip state feed the
  shared sampler. Identical setters keep its cached object, and sampler creation
  failure prevents drawing and leaves creation pending for retry. Texture setters
  use the device registry rather than dereferencing arbitrary resource handles;
  texture/sampler setters now use the same DDI serialization/loss checks as draws.
- Additional pixel samplers, vertex samplers, cube/volume and SM1 dynamic-dimension
  sampling, sRGB/anisotropic/projective/depth texture states and mixed stages
  remain open. Unsupported static resource dimensions/slots still return
  `D3DERR_NOTAVAILABLE`; an unbound supported 2D sampler uses the compiler's null
  texture path rather than silently skipping the application's shader. Full Q35
  and public shader caps remain pending.

The fourth-increment [optimized host receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v11/manifest.json)
and [full-compiler ASan/UBSan receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v11-asan/manifest.json)
each pass 27 SPIR-V fixtures and 68,297 CPU assertions. The three added programs
cover an SM2 texcoord producer, a sampled-and-modulated pixel shader and its actual
linked variant; the sampler-state and float banks remain distinct. Expanded
[DDI controls](../../src/nouveau/tgd3d/tests/legacy9_shader_ddi_contracts.cpp)
cover null-to-bound transitions, retained upload retries, unchanged texture/filter
reuse, failed sampler creation/retry, no combiner-CB0 clobber, locked-level and
cube/volume rejection, bad handles and sampler teardown. These DDI controls still
require Windows execution. Cross-builds and host translation do not establish
hardware texture pixels, game acceptance or measured FPS/frame-time improvements.

## Fifth local implementation: independent PS/VS 2D sampler slots

The [native bridge](../../src/nouveau/tgd3d/tgd3d_legacy9_draw.cpp) now binds all
16 pixel and 4 vertex samplers for statically typed 2D sampling, including VS3
`texldl`. Pixel DDI slots 0..15 and vertex DDI slots 17..20 have separate texture
references and point/linear, wrap/clamp U/V/W and max-mip shadows. Public-API vertex
aliases 257..260 map to the same VS records. Displacement-map encodings 16 and 256
are not aliased to VS0; their non-null binding remains unsupported. This matches
the normalization and stage separation in Microsoft's published DDI reference
([mapping](https://github.com/microsoft/D3D9On12/blob/8edda2de8a2118eaeb900a4daaa3a306e4021deb/include/9on12PipelineStateStructures.h#L510-L525),
[slot constants](https://github.com/microsoft/D3D9On12/blob/8edda2de8a2118eaeb900a4daaa3a306e4021deb/include/pch.h#L97-L105));
that code is reference only, not a renderer dependency or substitute path. Additional
fixed-function combiners are still disabled, not silently implemented by accepting
extra native texture slots. The existing fixed-function stage-zero path uses the
same slot-zero helper.

- Immutable slot/dimension qualification is [computed once at shader creation](../../src/nouveau/tgd3d/tgd3d_legacy9_shader_ddi.cpp),
  including cache imports, rather than rescanning SRV masks on each draw. The
  [portable qualifier](../../src/nouveau/tgd3d/tgd3d_legacy9_shader.h) rejects
  cube/volume/dynamic dimensions, stage overflow and SRVs without a matching
  sampler. Resource slots remain dimension-distinct: VS s3 -> SRV9; PS s15 ->
  SRV45, crossing into the second resource-mask word.
- Each stage keeps null/non-null binding dirty bits. Sampler-bank synchronization
  visits changed bits only; the unchanged hot path skips the full 20-binding
  scan. Non-null image changes leave the sampler CB and shader key untouched.
  CPU capture can clear binding dirty bits before a GPU map succeeds because
  the parameter bank's independent dirty flag retains failed-upload retry.
  Pinned sampler ABI2 remains four VS / sixteen PS records of seven words.
- Only statically used samplers allocate GPU sampler objects. Existing objects
  survive unchanged settings, and one shared image's pending upload is consumed
  once even when referenced in both stages. Descriptor setters retain the common
  backend's pointer-state dedup. This is reduced CPU work/implementation scope,
  **not a measured game-FPS or frame-time claim**.
- [Resource destruction](../../src/nouveau/tgd3d/tgd3d_legacy9_device.cpp) now clears
  all 20 texture references and marks the corresponding stage records dirty.
  It checks the owned-resource registry before dereferencing stale/foreign
  handles, and serializes teardown with drawing. Common view/resource destruction
  and completion-safe retirement remain in use.

The fifth-increment [optimized receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v13/manifest.json)
and [full-compiler ASan/UBSan receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v13-asan/manifest.json)
each pass 31 emitted/validated SPIR-V programs and 68,905 CPU assertions. Added
programs sample VS s3, PS s15, PS s0+s15, and link the sampled vertex producer to
the sampled pixel consumer. Every stage-valid 2D slot and rejected dimensions,
orphan/high SRVs and sampler overflow are covered by portable controls. Expanded
[DDI controls](../../src/nouveau/tgd3d/tests/legacy9_shader_ddi_contracts.cpp)
cover all 20 canonical DDI bindings plus API vertex aliases, independent filters,
real SRV9/SRV45 state, shared-image
upload reuse, unchanged/non-null rebind dedup, failed null-bank upload retry,
multiple simultaneous PS samples, all-slot teardown and stale handles. These
controls are cross-built; Windows execution, GPU pixels, ordinary runtime/game
acceptance, full Q35 and public shader-cap qualification remain pending.

## Local sixth implementation: resident native vertex buffers

The [native draw path](../../src/nouveau/tgd3d/tgd3d_legacy9_draw.cpp) no longer
maps/discards a transient IA buffer and copies every vertex on every eligible
non-indexed draw. A driver-owned stream-zero VB instead lazily gets one common
GPU buffer, initialized from its CPU shadow. Draws bind the original stride and
`streamOffset + drawOffset`; repeated unchanged draws require no vertex map,
vertex upload, prefix-copy loop or replacement GPU resource. Existing span,
shader/input-layout and viewport/scissor validation remains in place.

- [Upload state](../../src/nouveau/tgd3d/tgd3d_legacy9_buffer.h) coalesces writable
  Lock/Unlock ranges, buffer blits and UpdateSubresourceUP writes. ReadOnly locks
  leave it clean; zero-sized lock ranges conservatively cover the remaining tail.
  Initial data and UP input are still consumed into the owned CPU store, not
  borrowed until a later draw. Resource creation, stream binding and writes are
  serialized with drawing. Failed creation/upload leaves allocation/dirty state
  retryable; only a successful operation marks the range clean.
- The [common updater](../../src/nouveau/tgd3d/tgd3d_resource.cpp#L1478-L1513)
  retains its in-flight copy-on-write and untouched-byte preservation; the
  [common destructor](../../src/nouveau/tgd3d/tgd3d_resource.cpp#L797-L815)
  unbinds the resource and retires its allocation by actual last-use/write
  sequence. Legacy resource teardown destroys a GPU buffer only if it was
  successfully created. The original CPU store remains for locks and fallback.
- First use copies/allocates the whole VB in addition to that CPU shadow. Dirty
  writes upload a coalesced interval; an in-flight common-buffer rename can
  additionally copy untouched bytes. This is not a claim of zero-copy writes or
  reduced memory use. No duplicate IA transport is allocated for resident draws.
- UP/borrowed system memory, active locks (including MightDrawFromLocked), indexed
  drawing and fixed-function conversion keep per-call snapshots. Source strides
  over 2048, non-four-byte-aligned strides/offsets and sizes outside signed DDI
  update boxes also keep the prefix-copy path. Those cases are not rejected or
  incorrectly cached. True indexed GPU reuse was the separate next step,
  implemented for the eligible owned-buffer route in the seventh increment below.

The [optimized receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v14/manifest.json)
and [full-compiler ASan/UBSan receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v14-asan/manifest.json)
each pass 31 SPIR-V programs and 68,963 CPU assertions. The added portable checks
exercise the actual dirty-range/eligibility helpers; no shader ABI/compiler
semantics changed. [Native DDI controls](../../src/nouveau/tgd3d/tests/legacy9_shader_ddi_contracts.cpp)
use the same resource-entry installer as production and cover warm no-map/no-upload
reuse, padded/offset bindings, ReadOnly and writable locks, coalesced blit/UP
writes, allocation/upload retry, locked/external/large-stride/indexed snapshots
and destruction while bound. Their counting assertions are cross-built only,
not Windows-executed work measurements. GPU snapshots, pixels, ordinary runtime,
games and FPS still require actual acceptance; no hardware or speedup is claimed.

## Local seventh implementation: native resident indexed draws

Eligible native VS+PS stream-zero draws now use actual common `DrawIndexed`
with resident 16/32-bit IBs as well as the preceding resident VB path. They no
longer expand indices into a CPU vertex list or map/discard/copy the resulting
transient vertex data every draw. The [draw path](../../src/nouveau/tgd3d/tgd3d_legacy9_draw.cpp)
still checks each referenced index against MinIndex/NumVertices on every draw;
this is not an unchecked/no-scan optimization or an FPS claim.

- The same [buffer uploader](../../src/nouveau/tgd3d/tgd3d_legacy9_device.cpp)
  selects the immutable resource's vertex/index bind flag. IB writes use the
  existing Lock/Unlock/BufBlt/UP dirty tracking and retry rules. First use copies
  the full owned IB; unchanged draws upload neither VB nor IB. In-flight updates
  and destruction still use the shared slice-renaming/last-use retirement path.
- Original index bytes are not rewritten. Bind the IB at the validated StartIndex
  byte offset, bind the VB at `streamOffset + (BaseVertexIndex + MinIndex) * stride`,
  then issue `DrawIndexed(count, 0, -MinIndex)`. This preserves negative API bases,
  raw index values, original stride and bounds. A single DDI scope now covers
  bound-resource lookup through dispatch, and index setters use that same scope.
  VB/IB setters resolve non-null handles against the device resource registry
  before dereferencing them; foreign/stale handles fail without changing bindings.
  Current bindings have a pointer fast path (destruction clears both references
  under the same scope); unchanged rebinds and draws do not scan the registry.
- The common D3D10 backend enables strip restart. D3D9 does not: a strip containing
  the corresponding cut value (currently valid 16-bit `0xffff`) deliberately
  retains the old expanded snapshot instead of dropping primitives. The value
  remains an ordinary GPU index in triangle lists. UP/borrowed indices, active
  locks, external stores and incompatible VB/IB layouts retain per-call snapshots;
  switching to those paths or non-indexed draws unbinds the common IB. No new
  rejection is introduced for these previously supported cases.
- No new shader variants, compiler changes, shader ABI or backend renderer are
  introduced. Shared IA setters still mark binding state dirty; this patch does
  not claim shared IA-state dedup or fewer GPU binding commands. Removed work is
  CPU vertex expansion/transport and unchanged-resource upload, not the required
  index bounds scan or first-use allocation/copy.

The [optimized host receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v15/manifest.json)
and [full-compiler ASan/UBSan receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/host-v15-asan/manifest.json)
each pass 31 SPIR-V programs and 69,029 CPU assertions, adding 66 actual index
range/alignment/strip-cut helper checks. [Native DDI controls](../../src/nouveau/tgd3d/tests/legacy9_shader_ddi_contracts.cpp)
exercise raw indexed fetches through captured common bindings, negative base,
nonzero IB offset, 16/32-bit switching, warm no-map/no-upload reuse, allocation and
upload retry, index writes/bounds, list versus strip `0xffff`, locked/external/UP
snapshots, indexed/non-indexed transitions, bound VB/IB destruction and
foreign/stale-handle rejection without state mutation. These DDI
controls are cross-built only, not Windows-executed. Actual GPU snapshots/pixels,
ordinary runtime/game/FPS acceptance and the remaining full Q35 scope stay open.

## Local eighth implementation: sampled native cube textures

This increment wires static cube sampling through the existing image/SRV and
shader paths. It is a capability addition, **not GPU/pixel/game acceptance or a
performance result**. No DXVK/D3D9On12 renderer or new backend is introduced.

- A8/X8 cube resources accept the CubeMap flag independently of the 2D Texture
  flag. Square dimensions, mip count, complete six-face surface count and every
  face/mip extent, row pitch and pointer span are checked before GPU creation.
  A portable production shape helper bounds multiplication and mip shifts.
- Subresources remain `face * MipLevels + mip`, matching the common image array.
  Each face/mip retains its own CPU bytes, optional borrowed SYSTEMMEM pitch,
  lock and pending-upload rectangle. Only mip descriptors are shared between
  faces. GPU creation uses one six-layer TEXTURECUBE resource and cube SRV;
  SYSTEMMEM cubes remain CPU-only and cannot be sampled directly.
- Lock/Unlock, UP and failed-upload retry address the complete face/mip range.
  TexBlt validates registered resources before dereference and copies only the
  selected CubeMapFace, matching source/destination mip sizes even when their
  level counts differ. Its single outer DDI scope protects the whole operation;
  per-mip copies call the shared already-locked UP body without reentering it.
  Initial resource/SRV failures leave no registered half-resource or leaked GPU
  resource; destruction follows the existing common view/image retirement path.
- Immutable shader qualification now accepts one static 2D **or** cube dimension
  at every stage-valid sampler, including PS15 and VS3. Orphan/high/out-of-stage
  SRVs, volume and multiple/dynamic dimensions remain rejected. Actual per-shader
  SRV reflection chooses `3 * sampler + dimension`, so cube slots never alias
  2D slots. Unused declarations perform no resource binding. A non-null texture
  with the wrong dimension fails before upload/binding; a null cube keeps the
  compiler's null-sampler behavior. Fixed-function cube sampling is not wired.
- The pinned compiler already selects static SM2+ dimensions from DCL, not the
  dynamic SM1 type word in the sampler CBV. Existing null synchronization,
  sampler-state objects, separate float/other CBV banks, semantic linking and
  cache identity are retained; no shader ABI bump or viewport rewrite is needed.
  Repeated unchanged cube draws do not add shader compilation, sampler creation,
  constant maps or texture uploads. This is source/counter intent, not FPS data.

[CreateResource2](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_createresource2)
defines the six-times-mip surface count;
[TexBlt1](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_d3dddiarg_texblt1)
selects a cube face. Face-major numbering is also consistent with Microsoft's
[pinned resource reference](https://github.com/microsoft/D3D9On12/blob/8edda2de8a2118eaeb900a4daaa3a306e4021deb/src/9on12Resource.cpp)
(`Resource::Init` and `ConvertAppSubresourceToDX12SubresourceInternal`); that code
is a DDI-layout reference only, not a runtime dependency or substitute renderer.

Optimized and complete-compiler ASan/UBSan host-v16 runs each pass **34 SPIR-V
fixtures / 70,875 CPU assertions**, including actual cube OpTypeImage inspection,
high VS/PS cube bytecode, semantic linking and the production layout/dimension
helpers. Native DDI controls additionally cover all face/mip initial bytes,
resource/SRV failures, null/2D/cube dimension transitions, warm state reuse,
independent locks, last-face pending retry and UP, padded SYSTEMMEM face copying
with different source/destination mip counts, bad/stale handles and bound-view
destruction. **These DDI controls are cross-compiled only, not Windows-executed.**
Renderable cubes, fixed-function cube coordinates/stages, additional formats,
volume textures, dynamic SM1 dimensions and remaining sampler states stay open.

## Local ninth implementation: sampled native volume textures

This increment adds sampled A8/X8 volume textures to the same resource and
shader bridge. It does not introduce another backend, enable renderable volumes
or claim ordinary-runtime, Windows/GPU/game acceptance or improved FPS.

- The Volume resource flag routes into texture creation independently of the
  2D/cube paths; CubeMap+Volume is rejected. Width, height **and depth** determine
  legal mip count and use the common device's 3D limit. One subresource is an
  entire 3D mip, not each z slice. Every mip depth/row/slice/address span is checked
  before GPU creation, including a one-texel-depth volume. The actual portable
  shape/span helpers are executed by the host controls, including modeled x86
  and 64-bit address wrapping and padded slices without unused final row padding.
- Owned CPU mips have dense row/slice storage; borrowed SYSTEMMEM volumes retain
  the application's separate row/slice pitches and remain CPU-only. GPU images
  use TEXTURE3D with ArraySize=1, per-mip depth, initial slice pitches and a 3D SRV.
  Existing resource/SRV failure cleanup, common upload queue/barriers and view/
  image retirement are reused. No board-specific initialization is changed.
- Volume Lock selects BoxValid instead of AreaValid and returns a z/y/x-offset
  pointer plus real row/slice pitches. Locks remain per mip. Unlock unions pending
  boxes in **all three axes**, preserves failed CPU writes, and retries before
  draw. Readonly/system locks do not upload. UP now shares dimension-aware row/
  slice span checking, GPU-acceptance-before-CPU-mirror commit and overlapping
  z-slab snapshots with the unchanged one-slice 2D/cube cases.
- VolBlt1 resolves registered source/destination handles under one whole-operation
  DDI scope. It validates volume/type/format/pool/bounds/affected locks, matches
  source/destination mip sizes including depth, projects/clamps all three NPOT
  axes and reuses the already-locked UP body. TexBlt explicitly rejects volumes
  instead of silently copying only slice zero. As with existing TexBlt, a later
  mip upload failure can leave earlier completed mip updates; it is not an atomic
  multi-mip transaction. Copy hints retain the existing stronger/default upload
  ordering rather than skipping synchronization.
- Shader qualification accepts exactly one static 2D/cube/volume dimension per
  declared stage-valid sampler, still rejecting all multiple/dynamic/orphan/high
  masks. Reflection chooses volume slots `3*s+2`, including PS15=47 and VS3=11,
  independently of adjacent cube/2D slots. Null handling and cached creation/
  import qualification remain; wrong-dimensional non-null textures fail before
  that texture's upload/binding. Static DCL already encodes dimension in shader
  source/cache identity. Compiler pin, shader ABI 2, separate constants, linking,
  viewport rules and inherited resident VB/IB draw paths are not rewritten.

Official references:
[resource Volume flag](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dukmdt/ns-d3dukmdt-_d3dddi_resourceflags)
(the ordinary DDI requires Texture with Volume),
[surface row/slice layout](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dukmdt/ns-d3dukmdt-_d3dddi_surfaceinfo),
[VolBlt1 parameters](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_d3dddiarg_volumeblt1)
and [callback](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_volblt1).
Permissive flag-only/VIDEO initial-data controls test driver-private robustness;
they are not evidence that ordinary runtime entry has been accepted.

Optimized and full-compiler ASan/UBSan host-v17 runs each pass **37 SPIR-V fixtures /
72,855 CPU assertions**, including actual 3D OpTypeImage, high VS/PS volume shaders,
semantic linking, dimension masks and production shape/address helpers. Native
DDI controls add NPOT 4x3x5 mips, padded initial rows/slices, layout/type/resource/
SRV failures, null/volume/mismatched-2D-or-cube binding, warm state reuse, independent
locks, disjoint-z pending-box union/failure retry, nonzero-z partial UP and overlap
snapshots, GPU-failure mirror preservation and bad pitches/pointers, padded borrowed
8x6x10 four-mip -> 4x3x5 three-mip VolBlt, last-NPOT-texel projection, locked/type/
bounds/stale rejection and cross-stage destruction/null redraw. **These DDI
controls are cross-compiled only; they have not been executed on Windows.**
Remaining sampler states, dynamic SM1 dimensions, renderable textures, full fixed
function and the rest of the required Q35 capability map remain mandatory.

## Local tenth implementation: native sampler state and sRGB views

This increment wires the remaining ordinary sampling state for the current
sampled A8/X8 2D/cube/volume route. It adds no new renderer, shader variant,
serialized shader ABI or advertised caps. It is not full Q35 or GPU acceptance.

- Per PS/VS slot, WRAP/MIRROR/CLAMP/BORDER/MIRRORONCE address modes, normalized
  ARGB border color, finite DWORD-as-float LOD bias, MaxMipLevel and physical-limit
  MaxAnisotropy are now actual state. Nonfinite bias, invalid addresses and zero/
  above-limit anisotropy fail before mutating state. Finite bias is clamped to
  the common device's Vulkan limit. The previously unrecorded physical
  `maxSamplerLodBias` is now forwarded into the private VulkanCaps snapshot,
  not hardcoded. NONE/POINT/LINEAR mip filters retain their
  distinct LOD clamps; anisotropic mip and unsupported quad/convolution filters
  are not silently treated as ordinary linear filtering.
- Min and mag anisotropy are independent of each other and of the mip filter.
  The common D3D10/11 sampler callback previously made **all** three filters
  linear whenever anisotropy was enabled. A documented private callback flag
  (`0x40000000`) now permits the legacy9 producer to retain independent filter
  bits, including mag POINT/mip POINT or NONE with min ANISOTROPIC. It is not a
  public D3D10/11 Filter enum. The actual common decoder is shared with portable
  controls; without that flag its previous public-filter behavior is unchanged.
  Anisotropy, mirror-clamp and custom-border Vulkan features were already
  required/checked/enabled by common device creation; this patch does not widen
  that device feature contract or change NVK/NAK/KMD or model-specific code.
- Dirty state is translated to a complete effective sampler description, compared
  only when dirty. Inactive border/aniso values are retained for later use but
  do not rebuild the sampler; signed-zero or equally clamped bias also reuses
  the existing object. sRGB changes only the resource view, not VkSampler.
  Changed effective descriptors still destroy through the common deferred
  sampler lifetime and recreate; failure prevents drawing and remains retryable.
  There is still one sampler object per used legacy slot, not global interning,
  and common binding/dirty commands have not been eliminated.
- A8/X8 sampled images now use their matching **typeless common resource** family
  so common creation enables mutable linear/sRGB format views for sampled-only
  images too. The logical D3D9 surface format and upload/copy bytes are unchanged.
  One linear view is created initially and an sRGB view only on first use;
  2D/cube/3D mip ranges share one descriptor creator. Switching per-slot sRGB
  selects the corresponding cached view without shader/CB0 replacement, another
  image/upload, or VkSampler creation. Warm view selection stays local to the
  draw path; only a cold sRGB view invokes the out-of-line creator. X8 uses the
  existing alpha-one view
  swizzle. A failed lazy view leaves the linear resource intact and retries;
  destruction unbinds and destroys both views before the common image. The
  second inline view storage adds private CPU storage; this is not a memory
  reduction or zero-copy claim. Renderable sRGB textures/sRGB output, other
  formats, multi-element/displacement and complete fixed-function state remain.
- Optimized and full-compiler ASan/UBSan host modes each pass **77,116 CPU
  assertions and 37 SPIR-V fixtures**. The added 4,261 assertions execute the
  production parameter/key generator, enum/finite/bounds checks, every independent
  min/mag/mip combination, and the real common filter decoder over 1,024 public
  bit patterns including TEXT_1BIT/reduction bits. That checks unchanged existing
  decoding, not additional D3D11 filter capability. All previous 37 SPIR-V/IR
  hashes and both corresponding compiler-library hashes remain identical.
- Native DDI controls cover both A8/X8 families across 2D/cube/volume (six cases),
  actual high VS3/PS15 bindings, stored inactive state, all address modes/ARGB,
  independent min/mag anisotropy, max mip/bias clamps, invalid-state immutability,
  warm/effective-key sampler reuse, create failure/retry, lazy linear/sRGB view
  failure/reuse, API VS alias/nonzero-bool behavior, actual common X8 swizzle,
  null binding and dual-view destruction. They retain the application shaders
  and constants and check no added shader/CB map/texture UP in warm state.
  **These DDI controls are cross-compiled only, not Windows-executed.** Host
  controls do not execute CreateSampler or image-view Vulkan calls. Hardware
  address/border/aniso/LOD/sRGB filtering pixels, ordinary runtime and game/FPS
  acceptance remain open. No FPS or frame-time gain is inferred from source
  work elimination or local compilation.

The normative state/filter meanings used here are Microsoft's
[D3DSAMPLERSTATETYPE](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dsamplerstatetype)
and [D3DTEXTUREFILTERTYPE](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dtexturefiltertype).
The internal flag/typeless/view paths are driver implementation details, not a
substitute D3D9On12/DXVK runtime or evidence of ordinary D3D9 entry acceptance.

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
  SPIR-V builder. The initial sixteen bytecode fixtures cover VS1.1, PS1.1/1.4, VS/PS2.0 and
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

| Area | Implemented and qualified scope | Remaining acceptance / boundary |
| --- | --- | --- |
| Ordinary runtime / caps | SM3, runtime fixed T&L route and FOGINFVF are exposed with implementations. ARM64 system classic/Ex HAL caps/type queries pass. UpdateWInfo and ValidateDevice now have production implementations and three-ABI Windows CPU checks. | ARM64 ordinary CreateDevice, fixed ValidateDevice, Begin/Draw/End and GetRenderTargetData now return success. SYSTEMMEM LockRect blocked image verification; its NotifyOnly fix is CPU-qualified. Complete system D3D9/9Ex acceptance still needs all four entries with LUID/full loaded hashes, verified pixels and presentation. |
| SM1.x / 2.x / 3.0 | Native compiler, constants, semantic linking, predicate/control flow, packed inputs, SM2 extended instructions and static/dynamic sampler dimensions are implemented. Compiler/oracle and CPU DDI evidence is retained. | The frozen combined private batch has442 images per entry including extended shader/fixed/fragment cases; it has not yet passed hardware. Ordinary-runtime shader and game scenes remain. |
| Fixed function | Runtime converter handles untransformed T&L/material/transforms/texgen. Generated POSITIONT and mixed stages,26 combiner operations, bump operations, projection, alpha test, Z/vertex fog and separate FOG0 are connected. Signed bump formats are in the color-format table. | Accept combined pixels and actual runtime converter scenes. W fog and W buffering are unadvertised; UpdateWInfo state storage does not enable them. |
| Vertex/index input | All17 ordinary declaration formats,16 streams, resident VB/IB reuse and indexed instancing passed applicable four-client subsets. Triangle fans, point lists/sprites, inclusive/exclusive line endpoints and line-AA state have later implementations and CPU/reference evidence. | Later topology and mixed-stage cases are in the pending combined batch. Preserve accepted stream/instancing results without rerunning their full historical subsets. |
| Blend/depth/stencil/MRT | Blend translator and DDI controls pass. Five depth formats, stencil, depth bias and four-target MRT have accepted four-client offscreen subsets. | Combined fragment/blend pixels and ordinary-runtime integration remain; these results do not prove all presentation paths. |
| MSAA/resolve/queries | Physical sample-location/rate capabilities gate native MSAA and resolve. Event/occlusion queries and gated timestamp queries use common lifetimes. Three-ABI builds/Windows CPU checks pass. Windows NVK currently exposes no timestamp bits, so the client requires the two applicable query types. | Pending combined hardware batch; do not require unsupported optional timestamp queries or infer hardware success from CPU controls. |
| Resources/formats |32 sampled color formats and17 physically supported render-target formats,2D/cube/volume/mips, upload/copy/readback, compressed layouts and cached sRGB views passed the2208-image four-client resource batch. | New five-format shared2D RT reopen, actual runtime residency/priority and pool/lifetime integration are CPU-qualified; public classic/Ex/shared scenes remain. Autogen mips are not advertised. |
| Sampling state | Five address modes, border, finite LOD bias/MaxMipLevel, independent min/mag anisotropy and sRGB views are implemented; applicable earlier vertex/sampler pixels passed. | Mixed fixed/programmatic and ordinary application use remain in the combined/public suites. Quad/convolution and displacement sampling are not advertised. |
| State blocks / Reset / sharing | Windows runtime state-block route, classic Reset and Ex preservation/shared-resource cases are implemented in the37-image public suite. Actual resource ownership callbacks have CPU contract coverage. | Public hardware acceptance, device-loss/recovery and normal zero-reference release remain. |
| Presentation / swap chains | Present1/Flush1 and common lifetime/primary mechanisms exist. Legacy9 SetDisplayMode is currently absent; the common DXGI primary callback implementation exists for reuse. | Verify present/resize/reset, additional applicable swap-chain/fullscreen paths and required legacy callbacks before completing Q35. Absence is recorded, not treated as an accepted capability. |
| Games / delivery | Pinned FTEQW/LibreQuake x64/x86 executables, data and replay can be reused; prior DXVK game outcomes are not native D3D9 evidence. Full ARM64X and dedicated x86 candidates are built/signed, with separate native ARM64/EC NVK. | Native game visuals/input/window/normal exit, cold/warm timings, applicable War3 API determination, fault checks, promotion, explicit origin/tgd3d-vulkan publication/CI and recovery ZIP/handoff remain. Lite results apply only to tested Lite scope; preserve all four model paths. |

Full Q35 remains mandatory and incomplete. Accepted offscreen subsets remain
usable for their exact artifacts and scope; they do not replace ordinary system
entry, applicable required callbacks, game behavior or release gates. New
production code stays a candidate until its corresponding device evidence and
open-fault checks pass. The user’s current stop condition includes verified
backup and handoff after Q35 publication, then pause.

## Review follow-up R1: disabled mipmapping

The local review of `7279f1585198` found that `MAXMIPLEVEL` still changed
`MinLOD/MaxLOD` with `MIPFILTER=NONE`. The effective sampler now uses LOD zero
in that mode, retaining the raw maximum level for subsequent POINT/LINEAR
mip filtering. Changing the inactive value does not recreate the sampler.
The former host assertion expecting LOD 3 while disabled was corrected against
the Wine D3D9 visual compatibility test (MAXMIPLEVEL 0/1/2/3 all use level zero
when mipmapping is off). Added controls cover the inactive identity and re-enable
transition, plus the actual DDI setter/draw route in all six texture cases.

Thirty-seven compiler/SPIR-V fixtures passed and ARM64, ARM64EC and x86 complete
UMD/contract/tool builds passed. DDI controls are cross-compiled, not executed on
Windows. This is a local correctness fix, with no device or FPS claim. Review R2
(non-seamless cube filtering) is addressed by the local follow-up below; the full
capability map above remains pending.

## Review follow-up R2: native cube edge filtering

The local review found that legacy cube samplers inherited Vulkan's seamless
default. D3D9 instead applies the sampler address modes within the selected face,
as described in the [Khronos extension proposal](https://docs.vulkan.org/features/latest/features/proposals/VK_EXT_non_seamless_cube_map.html).
The adapter now queries and enables `VK_EXT_non_seamless_cube_map` when supported.
A private legacy sampler bit selects `VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT`;
public D3D10/11 filter values keep their existing seamless behavior. NVK already
implements this flag; no NVK source changes are needed.

All legacy samplers use the bit on capable devices. It has no effect on 2D/3D
views, and a texture-dimension change therefore needs no additional sampler or
per-draw capability scan. The existing dirty/effective-description cache remains
in use. Without this optional capability, binding a legacy cube texture returns
`D3DERR_NOTAVAILABLE` before changing the binding; modern device creation is not
made dependent on this extension.

Portable controls cover all filter combinations with the private bit. Added
Windows CPU controls cover feature query/enable chains, the actual common sampler
callback (modern/legacy, supported/unsupported), cube rejection before binding,
and the existing six linear/sRGB texture cases. Target compilation of those
controls is not Windows execution or GPU edge-pixel acceptance. This remains a
local candidate. The dynamic SM1 sampler-type word is addressed below; the full
capability map remains required. No hardware, baseline, or
publication was changed by R2.

## Local follow-up: SM1 dynamic sampler dimensions

The compiled SM1 sampling function already selects between three typed image
descriptors using its sampler constant. The native bridge now accepts a complete
dynamic trio for SM1 pixel shaders, writes the actual type and null words after
binding changes, and binds the selected 2D/cube/volume view while clearing the
other two typed slots. SM2/3 static dimensions retain the existing validation.
Partial multi-dimension masks and dynamic vertex sampling remain invalid.

The sampler-state ABI is 2D=0, volume=1, cube=2, whereas descriptor slots use
2D/cube/volume order. Explicit mapping is statically checked against the pinned
compiler enum; the former default `2` incorrectly selected cube. Changing two
non-null bindings between dimensions now dirties the sampler constants. Same
dimension replacement and repeated identical bindings do not upload constants.
Failed uploads retain GPU-dirty state after the CPU binding snapshot is captured.
Texture type changes do not compile another shader or create another sampler;
existing cold vertex/pixel signature linking and warm program reuse are retained.
The compiler output layout and source ABI are unchanged.

Added host fixtures cover TEX in PS1.1/1.2/1.3 at stage 3, TEXLD in PS1.4 at stage
5, and PS1.4 with stages 0 and 5. The stage comes from the destination register,
per [TEX](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/tex---ps)
and [TEXLD PS1.4](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/texld---ps-1-4).
All 42 compiler fixtures and SPIR-V validation pass in optimized and ASan/UBSan
host runs (77,959 CPU assertions each). Windows DDI controls cover every SM1
minor version, all three dimensions, null/destroyed bindings, linear/sRGB views,
same-dimension reuse, and failed constant upload/retry. Host results do not
execute those Windows DDI controls or prove texture pixels, ordinary runtime
support, games, or a performance improvement.

The final same-content ARM64, ARM64EC and x86 executables also passed the complete
Windows CPU suite on boot 138783, including 77,875 portable assertions (without
host artifact-write checks) and 9,301 native shader-DDI assertions per ABI.
The first Windows runs exposed two stale test assumptions: the NPOT blit fixture
had not registered its mock resources, and MinGW's public `D3D10_FLOAT32_MAX`
macro is a double literal rather than the WDK's float literal. The former now
sets up the required resource list; the latter is compared after conversion to
the DDI's FLOAT type. Production validation and sampler values were retained.
Initial failures and the launcher's missing-exit-code fix are recorded with the
original outputs. All three final runs exited zero without a boot change.

## Local follow-up: vertex declaration matching and absent inputs

The former plan incorrectly listed an implicit, declaration-free VS1.1 register
mapping as a required gap. Direct3D 9 VS1.1 requires DCL instructions and matching
external declaration semantics. All declared semantics must match, including a
DCL whose value is unused. VS2 and later permit absent declaration semantics;
the whole missing input is **undefined**, distinct from the specified `(0,0,0,1)`
completion of components omitted by a present vertex format. See Microsoft's
[declaration matching rules](https://learn.microsoft.com/en-us/windows/win32/direct3d9/mapping-fvf-codes-to-a-directx-9-declaration)
and [VS1.1 registers](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/dx9-graphics-reference-asm-vs-registers-vs-1-1).

The native layout cache now retains unmatched semantics alongside the existing
signature and live-register mask. VS1.1 rejects any mismatch with
`D3DERR_INVALIDCALL`, including cache hits originating from a permissive VS2/3
shader. For live VS2/3 missing inputs, layout creation selects a binding unused
by the matched inputs. The existing Vulkan null-descriptor support supplies
zero RGB through an `R32G32B32_FLOAT` attribute; format completion supplies W=1.
This is our deterministic choice for an undefined whole input, not a D3D9
requirement that the value be `(0,0,0,1)`. Present FLOAT1/2/3/4 attributes retain
their corresponding format and normal component completion.

No application stream is permanently reserved and no fallback GPU buffer,
shader variant or serialized compiler ABI is added. The at-most-16 input
registers leave a spare binding whenever an input is absent. Existing layout,
shader-link and resident-buffer reuse remain; switching back from a null slot
zero to a real stream restores the real binding. Declaration destruction uses
the existing layout unbind/lifetime path.

The complete ARM64, ARM64EC and x86 Windows CPU suites pass on boot 138783, with
9,531 native shader-DDI assertions per ABI. Added checks exercise live and unused
semantic mismatches, VS1.1/2/3 cache sharing and rejection, all-inputs-absent
binding, restoration of the real stream, FLOAT1/2/3/4 formats, warm shader reuse
and declaration teardown. All 283 inputs of each prior optimized/sanitized
42-fixture host proof are unchanged and those proofs are reused. Three complete
target builds and PE/export checks pass. These CPU checks inspect actual native
layout and binding state but do not execute Vulkan vertex fetch. GPU reference
pixels, ordinary runtime, games, complete ARM64X and Q35 delivery remain open.

## Local follow-up: remaining ordinary vertex declaration formats

UBYTE4, SHORT2, SHORT4, UDEC3 and DEC3N now join the twelve existing formats.
The first three use Vulkan USCALED/SSCALED vertex fetch, retaining integer
magnitudes as floating-point inputs. The two packed formats use native
A2B10G10R10 USCALED/SNORM fetch and discard the stored two-bit alpha. NVK already
supports these vertex formats; this change does not modify NVK or add a CPU
vertex converter. Original strides, offsets, bytes and resident VB/IB paths
remain in use. `D3DDECLTYPE_UNUSED` and non-default declaration methods are not
treated as additional ordinary formats.

Native layouts own a small Vulkan-format array because DXGI has no equivalent
for these five cases. The shared emitter uses that array only for those private
legacy layouts; public D3D10/11 layouts still validate and translate DXGI formats.
The layout's existing two-bit numeric-class key reserves value 3 for the legacy
packed-input W=1 rule. Classes 1/2 remain invalid for legacy shaders and retain
their uint/sint meaning for D3D10/11. Existing shader variants, program interning
and persistent source keys already include this complete per-register key.
Only a cold packed-input variant rewrites input loads before normal legalization;
it changes neither the immutable bytecode nor the source interface. Warm draws
reuse the variant. The shader source ABI and all previous zero-key SPIR-V/IR
outputs remain unchanged.

The format definitions follow Microsoft's
[D3DDECLTYPE specification](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3ddecltype).
The Vulkan mapping also agrees with the corresponding
[DXVK 2.7 implementation](https://github.com/doitsujin/dxvk/blob/v2.7/src/d3d9/d3d9_util.cpp#L239);
this is a source comparison, not use of the DXVK runtime or a hardware reference.

Optimized and full-compiler ASan/UBSan host runs each pass 46 SPIR-V fixtures
and 80,977 CPU assertions. The four additions cover VS1.1/2/3 and relative-input
loads; a numerical IR oracle covers all sixteen input locations, preserves XYZ
and distinguishes ordinary W from forced W=1. All previous 42 SPIR-V/IR hashes
are unchanged. Native DDI controls cover all seventeen formats, byte-exact UP
snapshots and resident buffers, layout/variant reuse, transient variant failure
and retry, teardown, and the unchanged public uint/sint format path. Three
complete target builds pass. ARM64, ARM64EC and x86 each pass the complete
Windows CPU suite on boot 138783, including 80,885 portable shader assertions
and 10,356 native shader-DDI assertions; all exit zero without a boot change.
These CPU checks do not execute physical vertex fetch or prove conversion
pixels, ordinary-runtime support, games or performance. Those remain required.

## Native GPU pixel client and hardware validation

[legacy9_pixels.cpp](../../src/nouveau/tgd3d/tests/native/legacy9_pixels.cpp)
opens the specified UMD through its real legacy adapter/device DDIs. It creates
real KMT context and paging-queue objects; unshared offscreen allocations and
rendering use NVK's existing independent queue. Unused runtime allocation/VA
callbacks return errors instead of fabricated handles. This deliberately scoped
client cannot establish ordinary D3D9/9Ex runtime, sharing or presentation support.

The planned 48 BGRA readbacks cover all seventeen ordinary declaration formats,
all four stored alpha encodings of both packed XYZ formats, and a VS2 missing
input, each through UP and resident indexed drawing. Scale/bias shaders map
known signed and unsigned endpoints to explicit color references. Each path
also repeats a warm draw; the client records full hashes of its loaded UMD/NVK
modules and checks context/paging teardown. These are expected checks, not
hardware results yet.

The client builds for ARM64, x64, ARM64EC and x86; PE inspection verifies all four,
including EC metadata. Its [build entry](../tools/build_legacy9_pixels.py) uses
the existing Q34 content cache and Ninja dependency files. A repeat ARM64 build
hit the cache. The UMD candidate was separately linked from the already-tested
ARM64/EC objects into a signed complete ARM64X DLL with distinct direct exports
in both views. Its first attempt and qualified vertex subset are recorded below.

The first controlled trial reached boot 138975, Code 0, and the expected
ARM64X/NVK desktop modules. The ARM64 pixel client then returned
`DXGI_ERROR_UNSUPPORTED` from legacy device creation, before drawing any image.
Its before/after boot, desktop processes and Code 0 were unchanged and no
abnormal system event was recorded. Other ABI tests were stopped and restoration
to the owner-selected `5d45f201a2f4` profile completed on boot 139153, with
Code 0, exact desktop module hashes and the prior permanent grant restored.

Source inspection found that the new client omitted the four synchronization
callbacks required by existing `sync_create`, even for an independent NVK queue.
The client now provides real KMT monitored-fence creation/destruction and CPU/GPU
wait/signal callbacks, preserving the driver's fence import and synchronization
contract. It also checks both fence objects are destroyed. Four corrected
clients build and pass PE inspection; the corrected vertex suite now passes
on all four client ABIs as detailed below.
See Microsoft's [KMT synchronization-object creation](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtcreatesynchronizationobject2)
and [GPU monitored-fence wait](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dkmthk/nf-d3dkmthk-d3dkmtwaitforsynchronizationobjectfromgpu).
The production driver payload is unchanged by this client correction.


On the second one-time candidate boot, 139332, ARM64, x64→ARM64EC, ARM64EC
and x86 each passed all 48 vertex-format images (192 total). Full loaded UMD/NVK
hashes match the frozen plan; all processes exit zero with 1/1 contexts,
1/1 paging queues and 2/2 monitored fences released. The boot, desktop processes
and Code 0 remain unchanged, with no abnormal system events. The signed 64-bit
UMD is the complete ARM64X implementation; x64 and EC clients both load EC NVK,
and x86 uses its separately built private UMD/NVK. See the
[vertex hardware receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/trial-v2/vertex-pixels-qualified.json).
This qualifies only those offscreen vertex/shader cases, not ordinary runtime,
presentation, all Q35 capabilities, games, performance or baseline promotion.

The client also has a separate `samplers` mode, avoiding repetition of the
qualified vertex cases. Its 126 planned images cover A8/X8 2D/cube/volume
linear/sRGB switching, MIPFILTER NONE versus MAXMIPLEVEL, explicit integer and
fractional LOD, all four VS and sixteen PS slots, SM1.1–1.4 null/dimension/sRGB
changes, six cube faces and nonseamless linear edges, address modes and a
bilinear reference. Uploads use padded source rows/slices; each image repeats
a warm draw. All 126 sampler images now pass for ARM64, x64→ARM64EC, ARM64EC and x86
on boot 139332, with matching loaded module hashes, normal cleanup and unchanged
desktop processes. Together with the vertex set, 696 images pass. See the
[sampler receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/samplers-v1/sampler-pixels-qualified.json).
The production payload was unchanged; candidate closure completed on boot
139423; exact owner-selected restoration then passed on boot 139515 (Code 0,
permanent permission and matching desktop hashes). All 756 batch files were
archived and verified before the three transient controller roots were removed.
Candidate artifacts and valid shader caches remain retained.


## Multiple programmable vertex streams — offscreen GPU-qualified candidate

The next candidate replaces the single stream-zero binding with sixteen
independent bindings, strides, offsets and owned snapshot buffers. Cached native
layouts retain only the streams and extents actually used by live shader inputs;
unmatched inputs still use a spare null binding. Resident VB/IB drawing is
retained, while borrowed, locked and wide-stride data keeps per-draw snapshots.
Indexed fallback snapshots use the same index order for every participating
stream. Buffer deletion clears every legacy stream referencing that buffer.

Ordinary draw offsets scale the vertex index separately for each stream.
[DrawPrimitive2](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_d3dddiarg_drawprimitive2)
and
[DrawIndexedPrimitive2](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_d3dddiarg_drawindexedprimitive2)
byte offsets affect stream zero, as specified by their DDI contracts. Zero stride
retains the same vertex, as documented for
[SetStreamSource](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_d3dddiarg_setstreamsource).

New CPU transport contracts cover independent strides/offsets, signed indexed
bases, zero stride, mixed resident/UP snapshots and mutation, map failure/retry,
unused and missing inputs, the sixteen-stream limit and cross-stream deletion.
ARM64, ARM64EC and x86 complete targets and Windows CPU contracts pass; each
runs 11,118 native shader-DDI assertions on unchanged boot 139515. All 135
materials were archived and verified before four temporary roots were removed.
The portable shader source inputs are unchanged and their prior optimized /
ASan+UBSan evidence is reused. This candidate is not included in the preceding
696-image hardware result. Fixed-function multi-stream input, instancing,
public shader caps and ordinary runtime support remain separate required work;
this change does not raise those capabilities prematurely.


The pixel client has a separate `streams` mode with 29 new images: every stream
position, simultaneous sixteen-stream input, independent strides and offsets,
16/32-bit signed-base indexing, UP mutation and return to resident data, zero
stride, unused/missing inputs, and the stream-zero-only byte-offset DDIs. It also
runs the 48 vertex images because the common legacy draw implementation changed.
All four client architectures pass the 77-image runs (308 images) on boot
139701, including actual module hashes and complete normal cleanup. The
[hardware receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/stream-trial-v1/stream-pixels-qualified.json)
records this offscreen scope. Exact owner-selected restoration passed on
139888; 331 files were archived and the transient controller root removed. The multi-stream UMD has separately been linked from
the CPU-qualified objects into a signed complete ARM64X image, without rebuilding
NVK or replacing the selected KMD.


## Indexed hardware instancing — offscreen GPU-qualified candidate

The next candidate implements `SetStreamSourceFreq` for indexed geometry and
per-instance data, using the existing common `DrawIndexedInstanced` /
`DrawInstanced` commands and NVK vertex divisors. It validates flag combinations,
nonzero counts, stream-zero ownership and the queried divisor capability.
Instance data does not inherit the geometry's base-vertex/min-index offset.
Bounds and borrowed snapshots use the number of instance records consumed by
the divisor. Borrowed instance data preserves resident geometry/index buffers;
geometry fallback retains a real instanced draw rather than looping on the CPU.

Input layouts cache used-stream divisors. Instance-count changes, repeated state
and unused-stream changes reuse the existing layout and shader identity; changed
used divisors can return to a prior cached layout. No shader ABI/cache-key or
NVK/KMD change is introduced. The implementation follows Microsoft's
[indexed instancing contract](https://learn.microsoft.com/en-us/windows/win32/direct3d9/efficiently-drawing-multiple-instances-of-geometry)
and [stream-frequency DDI](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_d3dddiarg_setstreamsourcefreq).
Unflagged divisors greater than one belong to the separate software-VP path;
that path and fixed-function instancing are not claimed by this increment.

New CPU transport controls cover rate/count changes, cache reuse, bad flags,
unsupported divisors, short buffers, signed geometry bases, UP mutation,
map failure/retry, both resident and fallback instanced commands and resetting
to ordinary drawing. Three complete targets and Windows CPU runs now pass,
each including 11,481 native shader-DDI assertions on unchanged boot 139888.
All 135 files were archived and four temporary roots removed. The instance-only
index-boundary counterexample was added before these runs. The preceding 308
multi-stream images were not used to qualify the new instancing candidate. Its
subsequent matching hardware results are recorded below.


The separate `instancing` pixel mode adds seventeen images. Additive overlapping
instances expose the count and divisors in the resulting color, including two
instance streams with different divisors. Cases also cover a short buffer that
is valid for a large divisor, rejection before drawing when it becomes too
short, UP mutation, zero stride, geometry/index fallback, 32-bit indices and
reset to ordinary drawing. The mode retains the 77 vertex/stream regressions
because this increment changes their common draw path. All four clients compile
and pass PE inspection. All four then passed the 94-image runs on boot 140070
(376 images), with exact loaded module hashes and normal context/queue/fence
teardown. Exact owner-selected restoration passed on 140252, followed by
verified archival of 399 files and removal of the transient controller root.
See the [instancing hardware receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/instance-trial-v1/instance-pixels-qualified.json).


## Depth/stencil — hardware-qualified offscreen subset

This increment wires standalone D16, D16_LOCKABLE, D24S8, D24X8 and
D32F_LOCKABLE surfaces into the existing resource/DSV path. Format enumeration
queries the actual Vulkan depth-attachment/transfer support. Lockable formats
reuse staging, copy, map and completion handling with their actual texel size;
D24X8 retains D24S8 storage but exposes no logical stencil plane. Incompatible
pools/usages, multisampling, sampled depth textures and unimplemented depth
formats remain explicitly rejected pending their own integration.

Depth enable/write/compare and stencil enable/reference/read-write masks,
operations and two-sided CW/CCW settings reach the existing common state emitter.
Inactive CCW settings survive toggling; duplicate effective values preserve
pending dirty bits. A null attachment disables depth/stencil while retaining
logical state for rebinding. Draws validate locked and undersized depth surfaces.
RT changes preserve the DSV, and destruction unbinds only the affected attachment.
No shader/cache ABI, NVK, KMD, model-specific or synchronization change is made.

Legacy clear validates all requested planes and rectangles before changing an
attachment. Full clears reuse pending-clear handling; partial depth/stencil
clears share the existing bounded rectangle emitter, with independent plane load
operations so unselected data is preserved. Public D3D11 ClearView retains its
existing allowed input contract. Depth-bias, W-buffering, additional formats,
MSAA and the full ordinary runtime scope are not claimed by this increment.

Semantics follow Microsoft's [render-state contract](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3drenderstatetype),
[depth-surface binding](https://learn.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3ddevice9-setdepthstencilsurface)
and [legacy clear DDI](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_d3dddiarg_clear).
Three complete target builds and Windows CPU suites pass, each including
11,894 native shader-DDI assertions plus depth-resource and rectangle-plane
controls. The hardware subset below now passes. Two initial local compile errors (a private
helper name and a CPU fixture pointer comparison) were corrected; their logs
remain retained, and neither version was deployed as a GPU driver.


The first ARM64 CPU execution stopped at a null callback in the new resource
fixture: it used `install_resource_functions`, while target/clear callbacks were
still installed separately by the full constructor. The retained minidump shows
PC zero and LR RVA 0x96ad8 in the fixture initialization. Those unchanged callback
assignments now reside in the shared installation helper used by both paths.
The full constructor therefore retains the same table. Boot 140252 and Code 0
were unchanged; no depth/stencil GPU candidate had been deployed. The corrected
three-ABI CPU runs all pass. All 145 attempt files were archived and six
temporary roots removed; the failure dump and application events remain
retained. The final device observation remains boot 140252, Code 0, with the
selected owner baseline and permanent permission unchanged.


The `depth` client suite passes 220 images per ABI: 126 depth/stencil cases and
94 affected vertex/stream/instancing regressions. It checks all eight depth and
stencil comparisons, depth writes/disable/detach, clipping/empty/viewport clears,
invalid attachment sizes, lock rejection while drawing, readable/writable D16
and D32F depth data, all eight stencil operations under pass/fail/depth-fail,
read/write masks, independent clear-plane preservation and both stencil faces.
Actual D16/D32F numeric readback bytes are saved separately. Four target clients
compile and pass PE inspection. ARM64, x64 via ARM64EC, ARM64EC and x86
each pass all 220 images and two raw depth files under one-time boot 140437.
D16 returns 32767 (within one unit of half depth), and D32F returns 0.5.
Actual loaded paths/full hashes and normal context/queue/fence teardown pass;
boot and desktop PIDs remain unchanged across testing. Controlled closure and
exact owner-selected restoration complete at boot 140620, Code 0, with permanent
permission. All 911 controller files are archived/hash-verified before removing
the completed temporary root; candidate and valid caches are retained.
See the [depth hardware closure receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/depth-gpu-batch-closed.json).
This is offscreen Lite acceptance, not full ordinary-runtime/game/Q35 acceptance,
automatic baseline promotion, other-model hardware testing or an FPS result.


## Floating-point depth bias — local work

Legacy D3D9 supplies an absolute float offset, while the shared D3D10/11
descriptor supplies an integer offset. The new private raster fields preserve
that distinction. NVK already exposes exact FORCE_UNORM depth bias; its FLOAT
representation is unavailable. Query and enable only the existing supported
features, then scale D16 offsets by 2^16 and D24/D32F by 2^24. An optional
CmdSetDepthBias2EXT after the unchanged packed raster command selects exact
FORCE_UNORM. Zero bias and public integer states retain the original path;
duplicate effective values do not dirty raster state, and depth attachment
changes recalculate the scale. Shader/cache and NVK packet ABIs are unchanged.

The slope term keeps its float value. Nonfinite values are rejected atomically;
absolute values whose scaled factor overflows float remain explicitly
unsupported. Features without exact FORCE_UNORM reject nonzero constant bias.
CPU boundary and shared-emitter tests cover supported formats, detach/rebind,
negative/zero values, duplicate states, unsupported capability, packed/rejected/
ordinary emission and public integer units. Complete ARM64, ARM64EC and x86 builds and Windows CPU suites pass,
including 12,089 native shader-DDI assertions per ABI and the shared raster
emitter checks. The four-client hardware subset below also passes. Semantics follow Microsoft
[Depth Bias](https://learn.microsoft.com/en-us/windows/win32/direct3d9/depth-bias)
and the Vulkan [depth-bias computation](https://docs.vulkan.org/spec/latest/chapters/primsrast.html#primsrast-depthbias-computation).


The bias client passes 178 images and six raw depth files per ABI (712 images
and 24 depth files total) under one-time boot 140802. It covers positive/negative
absolute offsets, slope and combined terms, format transitions, detach/rebind,
zero restoration, duplicate and rejected states, fixed/programmed drawing and
126 affected depth/stencil regressions. D16 numeric values are 40959/24576;
D32F values are 0.625/0.3749999702, within the expected format precision.
All four clients load the exact ARM64X/x86 UMD and ABI-specific NVK hashes and
exit normally. Restoration passes at boot 140985 with the original selected
owner baseline/permanent permission; 766 files are archived before cleaning
the completed controller root. Candidate and valid caches remain.

Before GPU execution, the Trial policy correctly rejected stale nested UMD
hashes in the first package manifest. The device stayed closed at 140710 with
no grant or reboot. Original metadata/package and failure receipts remain; the
corrected nested metadata is verified against all actual files, then a distinct
guarded continuation resumes from the already selected candidate. No boot
policy or binary was bypassed/changed for this repair. A preceding local linker
input-name check and transport argument-length failure are also retained.
See the [bias closure receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/bias-gpu-batch-closed.json).
Full Q35 ordinary runtime/game/promotion acceptance remains incomplete.


## Multiple render targets — hardware-qualified offscreen subset

Legacy9 now owns four color attachment slots and reports four simultaneous
render targets with independent write masks. Each binding updates the existing
common RTV array while preserving the DSV and the other slots. RT0 binding
retains viewport reset behavior; secondary bindings preserve the viewport, and
identical secondary bindings preserve pending dirty state. Invalid indices,
unregistered/locked surfaces and duplicate attachment aliases are rejected
before changing bindings. Draw validates all bound dimensions/locks, and
invalidates every written color shadow. Resource destruction clears only the
affected color slot; depth destruction preserves all color targets.

Clear validates all requested planes/locks/rectangles before emission and
clears every bound color target, independently of write masks. Computed clears
use RT0 viewport/scissor bounds, selecting full clears only when all active
attachment bounds match. COLORWRITEENABLE1/2/3 retain separate validated masks;
all targets use the shared blend parameters with format-specific X8 destination
alpha translation. Existing common commands, shader output locations, cache
identity and retirement are reused. NVK/KMD and model-specific paths are unchanged.

Complete ARM64/ARM64EC/x86 builds and Windows CPU contracts pass, including
12,126 native shader-DDI assertions per ABI and dedicated MRT binding, viewport,
clear validation, independent blend and destruction checks. The changed blend
translator passes 691,417 assertions in each optimized and ASan/UBSan host run.
The first compile attempt retained an obsolete no-padding assertion of ten
scalar words; the four masks require thirteen, and the corrected attempt passes.
The corrected MRT hardware subset below passes. Render-target textures/subresources,
additional formats, MSAA and ordinary runtime/game acceptance remain pending. The general
MRTPOSTPIXELSHADERBLENDING cap is not claimed while alpha-test/fog work remains.
Semantics follow Microsoft [Multiple Render Targets](https://learn.microsoft.com/en-us/windows/win32/direct3d9/multiple-render-targets).


The first MRT hardware attempt on ARM64 boot 141168 passes four target clears,
then returns D3DERR_NOTAVAILABLE on the first draw. The shader preparation
function still had its earlier oC0-only output-register predicate. No other ABI
was run; boot, Code 0 and desktop PIDs stay unchanged, with no abnormal events.
The original images/stdout/stderr and failed result are retained. A targeted
follow-up admits the four wired color slots and adds real DDI draws for SM2
contiguous and SM3 sparse outputs, warm compile/upload reuse and invalid oC4
rejection. Corrected CPU and GPU results are detailed below. This is a missing readiness check update, not a GPU reset.
See the [original failure analysis](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/mrt-trial-v1/failure-analysis.json).


The first added x86 CPU test used invalid SM2 output oC1 without oC0, exposing
a missing snapshot precondition and the pinned compiler
`IoMap::getColorValue` assumption. Dump5016 has RVA0x2dd053 in that function,
called by `Converter::finalize`; boot141346 remains unchanged. SM2 snapshots
now reject nonempty color-output masks that are not contiguous from oC0. SM3 sparse outputs remain
supported: an absent oC0 yields an undefined alpha value without declaring or
writing RT0; SM3 has no compiler-generated fixed-function fog. The small
compiler change is a tracked Meson wrap diff against pinned bf14419e5fa7, with
fresh-source patch reproduction checked. The original dump and failed CPU
results are retained. These distinctions follow Microsoft
[Output Color Register](https://learn.microsoft.com/en-us/windows/win32/direct3dhlsl/dx9-graphics-reference-asm-ps-registers-output-color).

Only SM3 sources without oC0 append NOC0 revision1 to their cache identity,
including linked variants; all other source keys stay unchanged. Fifty native
fixtures pass optimized and full-compiler ASan/UBSan runs (81,271 assertions
each), and the prior46 SPIR-V binaries and IR files remain byte-identical.
All three complete target builds and Windows CPU suites pass:81,171 portable
and12,614 native shader-DDI assertions per ABI.144 attempt files are archived
and five temporary roots removed, preserving the failed dump. That CPU-only phase left the device on daily boot 141346. The four 237-image
clients include sparse SM3 RT1/2/3 writes that must leave other targets unchanged.


The corrected source/client commit `5c7102a4b7ee` passes all four client ABIs
under one-time boot 141535: 237 images and two raw depth files each, totaling
948 images and eight raw depth files. Each client verifies real loaded module
paths/full hashes and normal context/queue/fence teardown. Boot and DWM/Explorer
PIDs remain unchanged during testing, with no abnormal events. The production
ARM64X contains both complete implementations; the x64 client executes its
ARM64EC implementation. The pinned compiler patch's final text-only packaging
change produces byte-identical exported binaries and clients, so prior matching
Windows CPU evidence is reused rather than rerun.

Controlled closure at 141620 and exact restoration at 141712 pass, with Code 0,
original owner-selected 5d45 components and permanent permission. The close
command's SSH reply timed out; the existing remote receipt and resulting state
were read back, then observation resumed without replaying the action. All
979 controller files were archived and hash-verified before deleting that
completed root and two remote archive copies. Candidates, valid shader caches,
the original GPU rejection and CPU dump remain retained. The cleanup manifest
counts 4,413,045 logical controller bytes; the post-cleanup free-space query
returned null, so physical space reclaimed is not measured.
See the [MRT closure receipt](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/pixel-client/mrt-v2-gpu-batch-closed.json).
This is Lite offscreen acceptance only. Q35 ordinary runtime, presentation,
games, remaining functionality and promotion/publication remain incomplete;
there is no FPS improvement or other-model hardware acceptance claim.


## Render-target textures and subresources — local CPU-qualified candidate

A8/X8 2D and cube textures can now be created as render targets. Each color
slot records its mip/face index; an attachment view is created on first use and
retained until resource destruction. SRVs remain separate and cover the original
image. RT0 viewport reset, scissor/clear bounds and draw-size validation use the
selected mip dimensions. Different cube faces may occupy different MRT slots;
duplicate aliases of the same subresource are rejected before changing bindings.
The same-format render-target format capability is exposed for these formats.

Render-target textures have no CPU mirror and cannot be locked, following the
[texture LockRect contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3dtexture9-lockrect).
Sampling uses their existing GPU image; a shader actively sampling an attached
render-target texture is rejected because the SRV covers all its subresources.
No new shader variant or shader/cache ABI is introduced. Volume/depth render
textures, shared texture opening, multisampling, sRGB output and further formats
remain separate gaps; those creation/state combinations are not silently accepted.

Straight same-format copies now carry source/destination subresource indices.
GPU copies and overlap handling reuse the common ResourceCopyRegion path and
its completion-safe retirement. Rendered textures can copy to standalone staging
surfaces or CPU-owned system-memory texture levels, as required by
[GetRenderTargetData](https://learn.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3ddevice9-getrendertargetdata).
Readback uses a lazily allocated reusable staging resource with matching mips and
faces, then the existing synchronized map path. SYSTEMMEM-to-SYSTEMMEM Blt waits
for GPU-backed staging access and leaves the actual CPU copy to the runtime,
per the [Blt DDI contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_blt).
Stretching and format conversion remain explicitly unavailable in this bridge.

Ordinary sampled textures retain their CPU storage and upload retry behavior.
A GPU destination copy invalidates only the written level's CPU mirror. Sampling
continues directly from the GPU; CPU Lock lazily refreshes that level, including
DoNotWait failure/retry. Partial CPU updates cannot mark an incomplete mirror
current. Pending uploads are completed before a later GPU copy or UP update can
supersede them. TexBlt uses GPU copying for rendered/stale-CPU source levels;
existing CPU-authoritative sources retain their direct upload path. No NVK, KMD,
board-specific or WDDM synchronization change is made.

Complete ARM64, ARM64EC and x86 builds pass. The three Windows CPU suites each
pass 81,171 portable and 15,184 native shader-DDI checks, including mip/face
selection, lazy-view failure/retry, non-lockable targets, per-level readback,
still-drawing retry, partial updates, overlap, GPU-to-GPU texture blits, active
feedback rejection, warm sampling reuse and attachment/SRV teardown. These use
CPU transport substitutes and establish no GPU pixels or ordinary-runtime result.
Both prior shader host runs are reused after checking all 283 input hashes and
the optimized/instrumented compiler archives; the new DDI code is not claimed
to have run under those portable sanitizers.

Original failures are retained: the first compile had two DDI const-pointer
signature mismatches; the next CPU run stopped at an unregistered legacy test
resource; the following run called the intentionally-null old CreateResource
entry in the new fixture. Dump 7604 shows PC zero and the return callsite at
RVA 0xc4898. The fixture now uses CreateResource2, matching the actual WDDM2.0
callback table; the production table was not relaxed. All runs kept boot 141712
and the daily driver unchanged. Hardware pixels, ordinary D3D9 runtime, games,
full Q35 and baseline promotion/publication remain pending.

## Combined resource batch — 32 color formats, CPU qualified

The legacy resource bridge now maps 32 color formats to existing common storage:
packed RGB/RGBA, A8 and luminance, UNORM/SNORM, half/full float, and DXT1–5.
Raw D3D9 bytes are preserved. SRV mappings implement luminance replication,
missing channels, X-format alpha and A2R10G10B10 channel order; A8 retains zero
RGB. Nineteen formats can use the render-target bridge when physically supported;
GM20B/NVK supports seventeen of them, with both 4444 formats limited to sampling.
Format enumeration
queries the physical image support separately for 2D, cube, volume, render-target
and available sRGB views. Sample-only formats are not advertised as targets.

Uncompressed uploads/copies/readback use the actual 1/2/4/8/16-byte stride.
Compressed textures use block rows and byte columns, including sub-block mip
tails. Top-level DXT dimensions and update origins are validated; projected dirty
mip copies may expand to matching block boundaries. Unrepresentable translated
sub-block copies fail before writing. TexBlt/VolBlt prevalidate the mip regions;
an allocation failure during later GPU work is not claimed to be atomic.
GPU-written CPU mirrors remain invalid until the existing synchronized readback
refreshes them. No new copy engine, resource retirement or submission path is
introduced.

The shared format layer enables the already-supported EXT_4444 A4R4G4B4 feature
and maps DXGI B4G4R4A4 to that exact Vulkan bit layout. The feature-disabled path
continues to reject it. NVK and KMD source are unchanged. Other four-model common
paths remain intact; no additional hardware model is claimed as tested.

The frozen `resources-v2` ARM64, ARM64EC and x86 full builds and complete Windows
CPU contracts pass on unchanged daily boot 141932. Each CPU run includes 82,126
portable and 36,051 native shader-DDI checks. Both optimized and instrumented
host runs pass 53 shader fixtures; their 283 input files and compiler archives
match and are reused. The original full x86 run failed because an old fixture
set its texture format after the first Lock; dump 7568 and the callsite are kept.
Moving that existing initialization before Lock changes only the three contract
EXEs. Every other exported executable and driver remains byte-identical.

Four architecture-specific pixel clients are built for a single resource batch:
188 render-target texture images, 257 format/upload/sample images and 111 MRT
binding images per client. Their original build receipts are retained; the
test-only fixture fix does not trigger a client rebuild. **These 556 images per
client have not yet been executed on the GPU.** The batch will use one candidate
boot and one final restoration/archive. Ordinary D3D9/9Ex entry, presentation,
games, remaining required capabilities and full Q35 publication remain pending.
Raw build, CPU, reuse and failure records are indexed in
[the resource CPU qualification](../../../switch-gm20b-perf-evidence-20261127/followup-20261128/queue-q35/dsh-shaders/resources-v2-windows-qualified.json).

The first hardware resource client stopped after 236 matching images on candidate
boot 142127. Its assertion incorrectly required a render-target bit for 4444.
The unchanged NVK `nil_formats.csv` has `NONE` for the 4444 color-target encoding
and only the `T` support flag. The actual production format query correctly
withheld those target bits. This agrees with the per-usage
[CheckDeviceFormat contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d9/nf-d3d9-idirect3d9-checkdeviceformat).
There was no pixel mismatch, abnormal system event, timeout or device restart;
the client exited with its assertion failure and the other clients were stopped.
All 238 files, including stdout/stderr, were fetched and checked before recovery.

The corrected client requires both target capability bits for the supported
seventeen formats and explicitly requires their absence for 4444. Its 32-format
sampling coverage remains; the four impossible 4444 clear/draw expectations are
removed. The batch is now 188 RTT + 253 format + 111 MRT = 552 images per client.
Production sources, driver binaries and full CPU qualification are unchanged.
Corrected client GPU execution and the complete Q35 scope remain pending.

## Resource batch — four-client offscreen subset passed

Production `f70e5460c1f1` and corrected client `a010e38b5092`
pass all four entry points on one-time boot 142492: ARM64, x64 loading the
ARM64EC implementation, ARM64EC and x86. Each produces 552 matching reference
images (188 RTT, 253 format/upload/sample and 111 MRT), totaling 2,208. Actual
loaded paths/full hashes match; all exit normally and desktop PIDs/boot remain
continuous with no abnormal events. This includes all 32 sampled formats and
the 17 physically supported render-target formats. The first client's 4444
capability-expectation failure and raw files remain retained.

Controlled closure 142582 and exact daily restoration 142674 pass. The
owner-selected 5d45 KMD disk hash and desktop component hashes match with Code 0
and permanent permission. Both GPU attempts and the three CPU stages, including
PID/time-matched temporary CPU caches, were archived together: 2629 files,
8 temporary roots removed. Candidate packages, valid caches and the CPU failure
dump remain. The user's transient black screen occurred during the controlled
GPU-disabled restart; the desktop subsequently returned and SSH/boot/permission
were verified, without claiming instrumented screen-pixel acceptance. Known
Edge/WebGL faults remain open.

This is a Lite offscreen resource subset. Ordinary D3D9/9Ex entry, presentation,
games, remaining functionality and Q35 promotion/publication are still pending.
See [portable resource evidence](q35-resource-batch-20261202/gpu-qualified.json).

## MSAA and resolve — local implementation, hardware pending

The legacy bridge now creates ordinary non-lockable color/depth attachments with
2/4/8 samples when the physical image query supports the requested format.
Explicit sample types expose one standard pattern; NONMASKABLE quality indices
enumerate the available counts. FORMATOP BltMsTypes and the quality-level query
use the real supported counts. Scanout/shared multisample resources and lockable
depth formats remain rejected, with no flip-MS declaration. A multisample
backbuffer must resolve into the existing single-sample presentation surface;
ordinary runtime acceptance is still pending.

The resource copy bridge dispatches whole-surface, matching-format resolves to
the existing ResourceResolveSubresource implementation, and equal-sample whole
copies to ResourceCopyRegion. It retains the common submission/dependency and
retirement behavior; failed resolves preserve the destination mirror state.
Partial MSAA copies, single-to-multisample uploads and direct CPU readback/Lock
remain unavailable. Applications resolve first before ordinary readback.

Sample-count mismatches among color and depth attachments fail before drawing.
MULTISAMPLEMASK reaches the common blend/sample-mask state and is ignored for a
single-sample target as required. MULTISAMPLEANTIALIAS false selects the existing
center sample-location commands without changing image identity or shader
variants. The private legacy rasterizer flag defaults false for public D3D10/11
objects. Duplicate states preserve pending work; changing the AA mode closes an
active multisample rendering pass, while single-sample state changes do not.
Semantics follow the [D3D9 render states](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3drenderstatetype),
[FORMATOP sample-bit convention](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ksmedia/ns-ksmedia-_ddpixelformat)
and [quality-level contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/ns-d3dumddi-_ddimultisamplequalitylevelsdata).

Both optimized and ASan/UBSan host runs pass 82,360 assertions and 53 shader
fixtures. All prior SPIR-V/IR and both compiler archives are byte-identical.
The complete x86 development build passes, including the compiled native DDI
allocation/quality/resolve/failure and sample-mask/center/mismatch controls.
These native controls have **not** run on Windows. The first development build
found the old unconditional-zero quality handler duplicated below the new one;
removing that obsolete case corrected the compile failure, whose log is retained.

The user has the device after the completed resource batch. There is no SSH or
hardware work for this candidate. ARM64/ARM64EC builds, full ARM64X assembly,
Windows execution and GPU reference pixels remain pending. Related queries are
next local work; affected architectures and hardware cases will be grouped after
the batch stabilizes. This increment does not complete Q35 or change its baseline.

## Queries — native bridge, three-ABI builds passed

The legacy DDI now registers CreateQuery, DestroyQuery, IssueQuery and GetQueryData.
Event and occlusion types are advertised; timestamp, disjoint and frequency types
are added when the physical timestamp capability exists. Query objects use the
existing common pools, fence completion, pass splitting and deferred destruction.
No second query backend, CPU timer, submission queue or sample-count conversion
is introduced. Device teardown releases outstanding owned queries before the
common device is released.

Handle validation uses a per-device hash registry, without dereferencing foreign
handles or scanning every other query on each poll. Creation/registry failures
leave the output handle unpublished and release any already-created common
query. Begin/End rules, restart, initial signaled state and invalid polling of an
active bracket are translated explicitly. Pending reads return S_FALSE without
changing the caller's output. Polling uses the common DO_NOT_FLUSH path; Flush1
remains the explicit submission entry.

Occlusion returns the low DWORD of the common sample count, retaining MSAA sample
semantics. Timestamp and frequency outputs preserve all 64 bits; event/disjoint
outputs are BOOL. The existing common timestamps are normalized to nanoseconds,
with the corresponding 1 GHz frequency. The behavior is based on Microsoft's
[query state/API contract](https://learn.microsoft.com/en-us/windows/win32/direct3d9/queries),
[GetQueryData DDI](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/d3dumddi/nc-d3dumddi-pfnd3dddi_getquerydata)
and [native DDI reference conversion](https://github.com/microsoft/D3D9On12/blob/main/src/9on12Query.cpp).
That reference is used for interface semantics only; this driver does not load
the D3D9On12 implementation.

The combined `msaa-queries-v1` ARM64, ARM64EC and x86 builds pass with all exported
hashes and effective PE architectures checked. Optimized/instrumented host
evidence is reused after verifying its unchanged inputs; query code is not part
of those portable host tests. New Windows CPU controls compile for creation and
registry failures, issue/poll state, unchanged pending output, exact output sizes,
reissue, foreign handles and cleanup after loss. **They have not executed on
Windows.** No query GPU pixels, ordinary D3D9/9Ex runtime, games or performance
acceptance is claimed. The device remains outside this chat's ownership.

The full ARM64X implementation is now linked from the qualified ARM64/EC objects
and signed; its two direct export views and CHPE metadata are checked. The x86
driver is signed separately. The new `msaa-queries` pixel client builds for ARM64,
x64, ARM64EC and x86 and contains forty images per entry point: 2/4/8-sample
clear/copy/resolve, explicit masks and NONMASKABLE selection, AA/center/AA state
round trips, per-sample depth/stencil and clears that ignore the draw mask. A
single-sample round trip checks the D3D9 mask exception. Its edge reference uses
NVK's standard sample positions; no changed shader bytecode is required.

Twenty-two associated query records check parallel occlusion counts, event
completion, timestamp order, frequency and disjoint status; a further reissue
case rejects stale occlusion results. Early polling permits either already-ready
data or S_FALSE with untouched output, and records the actual pending count.
These are compiled test definitions, **not executed GPU evidence**. Existing
resource/Q27 acceptance is retained. Candidate packaging against a live baseline
must wait for the device to be explicitly returned and its latest state reread.

## SM3 predicate flow — local implementation (2026-12-02)

The pinned SM3 converter incorrectly described BREAKP's predicate as a destination
operand and read a nonexistent predication extension. It also rejected a predicate
as the boolean source for IF/CALLNZ. A separate ordered Meson patch fixes the source
layout, boolean predicate loading, selected component and optional NOT. The adapter
now accepts these SM3 instructions while requiring p0, a replicate swizzle, legal
modifiers and structured loop scope; BREAKP cannot use b0. Existing malformed-token,
register bounds, call graph and source snapshot checks remain in place.

The existing compiler and control-flow lowering are reused. There is no new runtime
shader variant, per-draw token scan or change to the SM4/5 converter, NVK or KMD.
Shader ABI 2 and exact bytecode keys remain: these newly accepted streams could not
previously create successful shader/cache entries. Both ordered dependency patches
reproduce the modified pinned files exactly, including the earlier absent-oC0 fix.

[Local qualification](q35-predicate-flow-20261202/local.json) records optimized and
full compiler ASan/UBSan runs: each passes 107 SPIR-V fixtures and 93,778 assertions.
Six dynamic VS/PS fixtures retain their conditions; 48 constant cases independently
check the actual emitted IR output for IF/CALLNZ/BREAKP, all four components, NOT,
subroutine returns and nested REP. The small reference evaluator follows branch/phi
edges, excludes unrelated alpha-test coverage and clip/point work, and checks all
four main output values. Original 53 SPIR-V/IR pairs remain byte-identical in each
mode. Intermediate test-evaluator failures and the custom-iterator compile failure
are retained in the host qualification; they were not device failures.

ARM64, ARM64EC and x86 complete UMD/contracts/tool builds pass with verified hashes
and PE/EC metadata. These new contracts have **not run on Windows or the GPU**.
The device remains outside this chat's authorized window. Full ARM64X assembly and
hardware predicate pixels will join a later combined frozen batch; the earlier
signed MSAA/query candidate still identifies its original 716cc source, not this
new source. No baseline promotion, GitHub publication or performance claim is made.

## Native triangle fans — local implementation (2026-12-02)

Legacy nonindexed/indexed draws now accept TRIANGLEFAN and submit its original
`primitiveCount + 2` vertices through the shared draw path. The WDK reserves
D3D10 DDI topology value 6 for legacy triangle fans; the common emitter translates
that value to Vulkan TRIANGLE_FAN, with primitive restart disabled. NVK already
maps this to the GM20B legacy fan topology. No NVK/KMD change, geometry expansion,
new upload path, shader variant or cache ABI is introduced. Owned vertex/index
buffers remain resident; borrowed data keeps the existing ordered snapshot and
lifetime rules. In particular, index 65535 stays a real 16-bit fan vertex.

[Local qualification](q35-triangle-fan-20261202/local.json) covers complete ARM64,
ARM64EC and x86 builds. The final x86 run reused the exact development build in
2.987 seconds; its cached receipt and all artifact hashes match. A local collector
initially expected an exit-code field absent on successful cache hits. It was
corrected without rebuilding x86; the original receipt/failure record is retained.
The existing 107-fixture optimized/ASan host evidence is reused after verifying
all input files unchanged. New native DDI/common Vulkan capture checks are compiled
but **not Windows-executed**: count/order, byte offsets, residency, instancing,
all-ones indices, borrowed snapshots, map failure/retry, bounds, topology transitions
and restart/duplicate-state behavior. GPU fan pixels remain pending in the combined
batch. Point size/sprites and line endpoint coverage remain required separate gaps;
those draw modes have not been enabled by this patch. Q35 remains incomplete.

## Combined render-flow client — prepared, not hardware-executed (2026-12-02)

The `render-flow` suite combines the existing 40 MSAA/query images with 96 new
predicate images and six native fan images, for 142 per client entry (568 for all
four entries). Each VS/PS IF/CALLNZ/BREAKP combination covers four predicate
components, NOT and both runtime constant values without replacing the shader.
Fan cases cover resident nonindexed vertices, owned 16/32-bit indices, borrowed
32-bit indices, the strip-to-fan transition with vertex index 65535, and the
existing POSITIONT fixed-function path. Expected colors and the exact image names
are recorded before execution; the MSAA/query reference is inherited unchanged.

The shared generator is compiled by the real portable shader adapter/compiler:
49 exact client bytecode/link fixtures pass SPIR-V validation in optimized and
ASan/UBSan builds, with 2,163 host checks each. Four Windows clients build and their
PE/CHPE metadata and full hashes are verified. The initial client compilation
failed because a FLOAT[4][4] was passed to a FLOAT* pixel-constant callback; passing
the first row fixes the pointer type without changing bytecode or data layout.
All failed compile receipts remain archived. The helper harness includes an unused
renamed contract entry point, producing a return-value warning; that function is
not executed by these checks.

[Client qualification](q35-render-flow-client-20261202/local.json) identifies the
unchanged production driver at 5c871edbaee and the separately built client inputs.
No Windows CPU run, GPU image, ordinary runtime, presentation or performance result
is claimed. No candidate was staged and no device access occurred. Final ARM64X
assembly and integration with the then-current accepted baseline remain pending
for the later combined authorized batch. Full Q35 development continues locally.


## Fixed pixel combiners and transformed mixed stages — local candidate (2026-12-02)

The previous single-stage select/modulate path and CPU POSITIONT expansion have
been replaced by generated native SM bytecode using the existing owned
ShaderSource, compiler, semantic links, program cache and retirement. Generated
VS/PS can mix independently with application shaders. Original POSITIONT buffers
use the common native multistream/layout path; owned buffers stay resident when
eligible. Wide attribute offsets use compact gathered snapshots with original
source bounds. There is no CPU vertex transform or new graphics backend.

The eight-stage pixel generator covers D3DTOP 1–26, all seven D3DTA sources,
complement/alpha replication, CURRENT/TEMP, texture factor/stage constants,
separate alpha operations, DOT3 alpha override, PREMODULATE and final specular RGB.
2D/cube/volume sampling and projected coordinates share existing descriptors and
samplers. Bump offsets apply after projection; bump luminance uses the preceding
bump sample's Z component. Null-texture/disabled cascade termination is distinct
from a null implicit or alpha-only sample. Color-only operations are rejected in
ALPHAOP. Constants change private fixed-stage float banks without recompiling or
modifying stored application float registers, including failed-upload retry.

The transformed vertex generator reverses the viewport/depth range, preserves
RHW=0 behavior, supplies absent diffuse/specular/coordinates, reorders coordinates
and exports specular alpha as the TL fog value. The common viewport supplies the
D3D9 half-pixel offset. Texture matrices do not apply to POSITIONT. For PS1.1–1.3,
the last projected component is placed in W and the existing dynamic sampler
projection bit is updated; PS1.4 and later shader instructions keep their own
projection semantics. Programmable VS accepts PROJECTED without a fixed-function
coordinate count. Changing the pixel shader across that version boundary refreshes
the generated vertex source; unchanged draws do not scan/compile variants.

Primary semantics: Microsoft's [texture operations](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dtextureop),
[stage state](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dtexturestagestatetype),
[projection flags](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3dtexturetransformflags)
and [bump formulas](https://learn.microsoft.com/en-us/windows/win32/direct3d9/bump-mapping-formulas).
DXVK 3.1.1 fixed-function source was a semantics cross-reference only, with no
runtime dependency or proxy added. The shader ABI and pinned compiler remain
unchanged; generated exact bytecode distinguishes its cache entries.

[Local qualification](q35-fixed-stages-20261202/local.json) records 127 fixtures,
84,791 checks and 270 numerical output oracles in each optimized/full-compiler
ASan+UBSan run. All SPIR-V validates; both runs emit identical SPIR-V/IR. Numerical
references bind known inputs and texel results into actual production IR, following
its branches/phis and checking output math against independent scalar equations.
They do not emulate GPU sampling/filtering or rasterization. Clip/point outputs are
outside this suite. The unchanged previous 107 application-shader fixtures are
reused by exact compiler/input identity. Development test-evaluator failures,
one missing output-map stream argument, and the temporarily removed vertex-buffer
helper build failure are retained in the external evidence directory.

New Windows CPU contracts cover mixed-stage/application constant preservation,
warm reuse, fixed-bank map failure/retry, all eight stage constants, invalid-state
nonmutation, wide-offset packing and sampler projection toggles. They are compiled
in the ARM64/ARM64EC/x86 targets but have not executed on Windows. Full ARM64X
assembly, four-entry GPU tests, ordinary runtime, presentation and games are still
pending; caps are not advertised as complete. Untransformed T&L, material/lights,
texture matrices/texgen, alpha/fog/point state, remaining shader/resource/9Ex
requirements and public runtime integration remain in Q35. No device access,
promotion, publication or FPS claim follows from this local increment.


## Native runtime T&L route and fragment states — local candidate (2026-12-02)

Microsoft documents that the WDDM D3D9 runtime converts fixed-function vertex and
pixel state to SM2 when the corresponding driver shader capability is at least
2.0. Transform/material/light callbacks are unused with that converter enabled.
The intended public path therefore reuses the system converter feeding tgd3d's
native shader compiler/GPU path. It does not need a second independent T&L/light
compiler, and is not DXVK or D3D9On12. Shader caps/public activation and real
matrix/light/material/texgen scenes remain unverified; this finding is an
implementation route, not a completed T&L acceptance result. The unconverted
POSITIONT/mixed-stage path remains separately supported by the preceding patch.
See [Microsoft's conversion contract](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/converting-the-direct3d-fixed-function-state).

The driver now stores and uploads alpha-test enable/function/reference and fog
enable/color/mode/start/end/density using the existing compiler CBV ABI. All eight
alpha comparisons use an 8-bit round-to-nearest-even comparison and the low eight
reference bits. Disabled state retains application values while its effective
constant block remains unchanged. Fog uses the interpolated vertex factor for
NONE, or screen Z for LINEAR/EXP/EXP2; blending preserves alpha. PS3 keeps the
compiler's existing rule that shader code owns fog. W-fog is not advertised: the
UMD contract selecting Z versus W has not yet been established. This patch does
not invent UpdateWInfo fog semantics or implement W buffering.

Only changed effective banks map/discard; unchanged and disabled updates do not
recompile shaders or upload constants. Failed uploads stay dirty and retry before
binding; PS3 can retain fog changes for a later PS1/2 bind. Application float
registers remain independent. Alpha comparison, vertex/table fog and Z-fog caps
now match this local implementation; public shader/complete-D3D9 caps are still
pending. Invalid function/mode and nonfinite fog inputs leave state unchanged.

[Local qualification](q35-fragment-state-20261202/local.json) records three exact
SM1/SM2/SM3 fixtures with 864 numerical oracles and 106,084 host checks in each
optimized/full-compiler ASan+UBSan run. The bounded evaluator follows actual
compiler branches/phis and records Demote for all comparisons and reference
boundaries; fog formula/clamping, preserved alpha, simultaneous alpha rejection
and PS3 fog exclusion are compared with scalar references. All SPIR-V validates
and optimized/sanitized SPIR-V/IR are identical. The previous fixed-combiner and
application-shader evidence is reused for unchanged production generator/compiler
inputs; those old suites are not rerun just to extend the test evaluator.

Native DDI controls cover effective-buffer bytes, disabled/warm updates,
invalid-state nonmutation, failed map/retry and PS2→PS3→PS2 fog retention. They are
compiled with all three targets but have not executed on Windows. There has been
no device access, new GPU acceptance, baseline change, publication or performance
claim. The complete Q35 runtime/9Ex, state/resource, topology, presentation and
game requirements remain open for local implementation and later combined
four-entry hardware acceptance after this chat receives the device back.


## Combined fixed-stage/fragment client — prepared, not executed (2026-12-02)

The new `fixed-fragment` client option runs the existing 142-image render-flow
suite and 149 new fixed-stage/fragment images in the same process and candidate
boot. It plans 291 images per entry, 1,164 across ARM64, x64→ARM64EC, ARM64EC and
x86. Related windows, recovery and evidence archival remain one combined batch.
The existing resource and Q27 acceptances are not repeated by this suite.

The new cases cover all 26 color operations and 20 legal alpha operations,
argument sources/modifiers/TEMP, separate premodulation, eight stage constants
and updates, specular addition and null/disabled cascade termination. Additional
images cover cube/volume selection, projected fixed/PS1.1–1.3 coordinates, PS1.4
exclusion, application-VS projection, bump offsets/luminance, all four fixed/app
stage combinations, constant preservation, wide-offset POSITIONT, all alpha
comparisons at references 127/128/129, and fixed/PS2/PS3 fog. Draws warm each state
before readback. Expected colors use independent scalar equations or explicit
texel geometry; all new images check the scissored region and transparent border.

[Local qualification](q35-fixed-fragment-client-20261202/local.json) identifies
the unchanged production driver at 5ebc654ed5fc and the client source separately.
Four ABI builds, PE/CHPE metadata and complete hashes pass. The portable checker
compiles 91 exact generated/client/link fixtures and compares 82 state cases to
independent numerical results, with 18,492 checks in each optimized/full-compiler
ASan+UBSan mode. Both modes emit identical SPIR-V/IR and reference rows. The other
67 image expectations are prepared for real GPU verification, not claimed as
observed results. Full ARM64X assembly and staging wait for reconciliation with
the latest accepted baseline once this chat has device permission. No Windows
execution, GPU acceptance, ordinary-runtime result, promotion or push occurred.


## Native point lists, size and sprites — local candidate (2026-12-02)

Legacy nonindexed draws now route POINTLIST to the existing common Vulkan point
path with the correct vertex count. Indexed point lists are rejected as required
by D3D9. Original owned vertex data stays resident; the same bounded snapshots
serve borrowed data. POINTSIZE/MIN/MAX and POINTSPRITEENABLE are stored separately
from application shader constants and uploaded only when effective stage data
changes. PS sprite replacement is active only for POINTLIST; returning to triangles
restores the original texture coordinates. POSITIONT declarations can carry PSIZE,
which is passed to the compiler's clamped point-size output. The system T&L
converter owns distance scaling; POSITIONT sizes are already expressed in pixels.

The Vulkan adapter now enables the reported largePoints feature and queries its
point limit and clipping behavior. The D3D9 point path requires user-plane-only
point clipping and at least seven supported clip distances. MaxPointSize and FVF
PSIZE reflect that support; no Lite-specific or hardcoded hardware size is used.
The common NVK implementation already supplies these features; NVK/KMD are unchanged.

Two compiler gaps were fixed by a third ordered patch over pinned dxbc-spirv.
Read-only Texture registers were excluded from point-coordinate replacement,
which affected PS1.4 and PS2 (including generated fixed pixel shaders). The first
point host run demonstrated the PS1.4 failure; the fixed suite now checks PS1.1,
PS1.4, PS2 and PS3. Also, D3D9 zero-size points must disappear whereas Vulkan
requires positive PointSize. The compiler now writes a positive raster size and
reserves clip distance 6 after the six application planes. For point draws that
plane rejects nonpositive sizes and centers outside the homogeneous depth interval;
XY can remain outside the viewport so overlapping enlarged points stay visible.
The VS private point flag means POINTLIST; the PS flag remains sprite-and-point.
Triangles get a positive private clip distance. This changes legacy shader code
and private state meaning, so the shader cache ABI advances from 2 to 3. Modern
DXBC/D3D10/11 shader identity is unchanged.

Semantics follow Microsoft's [point sprite rules](https://learn.microsoft.com/en-us/windows/win32/direct3d9/point-sprites),
[Vulkan point clipping](https://docs.vulkan.org/refpages/latest/refpages/source/VkPointClippingBehavior.html)
and [point rasterization](https://github.khronos.org/Vulkan-Site/spec/latest/chapters/primsrast.html).
The Wine native D3D9 point-size tests were also inspected; the retrieved source
and its URL are retained externally. Projected-point combinations and exact GPU
coverage/orientation remain pending hardware validation, not assumed from IR.

[Local qualification](q35-points-20261202/local.json) records the nine new point
fixtures, 5,010 checks and 45 numerical point-size/clip/coordinate oracles in each
optimized and full-compiler ASan/UBSan mode. The affected 107 application, 127 fixed
and three fragment-state fixtures also pass in both modes; this extra check is
required by the compiler/ABI change. SPIR-V and IR are identical between modes.
The three dependency patches reproduce current source exactly; reversing only
the point patch restores the preceding dependency without removing its older
fixes. The original failed run and intermediate pre-depth-clipping run are kept.

Native DDI controls cover topology/count, point flags across triangle transitions,
state/map failure/retry, unchanged resident data, PSIZE layouts and indexed-point
rejection. They are compiled in the three ABI targets, not Windows-executed.
Point GPU cases have now joined the existing combined client (see below). No device access,
full ARM64X assembly, GPU acceptance, ordinary runtime result or publication is
claimed. Lines/LASTPIXEL and the remaining full Q35 scope continue locally.

## Point GPU client — local preparation (2026-12-02)

The existing `fixed-fragment` batch now contains 336 images per client, adding
42 point cases and three point/triangle transitions to the previous 291. It uses
the original resident vertex data and checks every pixel against a saved BGRA
reference grid. Cases cover state and per-vertex sizes, zero sizes, clamps,
VS1/2/3 PSIZE, depth and homogeneous clipping, partial viewport overlap,
fractional sizes, fixed and SM1/2/3 sprite coordinates, and multiple texture
stages. The triangle transition checks that a zero point size and sprite state
do not affect triangle coverage or texture coordinates.

[Local qualification](q35-point-client-20261202/local.json) records four client
builds, full file hashes and PE/ARM64EC metadata. The point host runs each validate
20 shader/link fixtures, 54,926 checks and 50 numerical IR oracles; the existing
fixed client was also checked against shader ABI3 (91 fixtures, 19,667 checks,
82 numerical oracles). Optimized and ASan/UBSan runs have identical SPIR-V, IR
and point reference grids. These references describe expected output; no GPU
rasterization, Windows execution, ordinary-runtime behavior or performance has
been measured. Production driver source remains the point implementation at
`9ba43a9577ff7b9bf274ce25f416b25442828503`.

The device qualifier must accept `RGBA=grid` and the additional `.reference.bgra`
files. Final full ARM64X assembly and four-entry execution remain pending until
this chat receives device access again. No device call, staging, promotion or
publication was performed. Continue with line topology and LASTPIXEL locally;
the full Q35 goal remains open.

## Exclusive-endpoint line lists and strips — local prerequisite (2026-12-02)

LINELIST and LINESTRIP now use native Vulkan draws when LASTPIXEL is FALSE.
The line extension and Bresenham feature are queried and enabled explicitly.
Private topology values distinguish legacy lines from D3D10/11 lines, restore
the default raster mode on exit and disable primitive restart for legacy strips.
Thus index 65535 remains a real vertex without forcing a CPU-expanded stream.
Resident buffers, borrowed-data snapshots, instancing, shader/program caches and
the common draw lifecycle are reused. No NVK or KMD implementation changed.

LASTPIXEL defaults to TRUE and is now stored rather than discarded. Its inclusive
endpoint behavior is **not implemented**: line draws with TRUE return
D3DERR_NOTAVAILABLE before shader preparation or drawing. Non-line primitives
remain usable with either value. This is an intermediate prerequisite, not full
D3D9 line support, and does not satisfy Q35's remaining endpoint requirement.
Antialiased lines also remain pending.

Microsoft's [render-state contract](https://learn.microsoft.com/en-us/windows/win32/direct3d9/d3drenderstatetype)
and [outline rules](https://learn.microsoft.com/en-us/windows/win32/direct3d9/outline-and-fill-state)
require the inclusive mode. Vulkan's [Bresenham rule](https://docs.vulkan.org/spec/latest/chapters/primsrast.html)
uses an exclusive endpoint. The local Nouveau NVC0 state code explicitly ignores
`line_last_pixel`; the inspected Maxwell-B class header and NVK line-state emitter
did not provide a verified inclusive-endpoint control. This absence is not proof
of a hardware limitation and is not grounds to waive the requirement.

Native DDI controls cover both line topologies, counts, warm reuse, 16-bit 65535
indices, borrowed 32-bit snapshots and map retry, instancing, range/limit errors,
feature absence and inclusive-state rejection. Common draw controls also cover
line/triangle transitions, restart and dynamic-state reuse. They are compiled
for Windows, not executed on this host. Shader-host inputs remain unchanged and
their existing evidence is reused. Local build and identity records are in
[the qualification receipt](q35-line-base-20261202/local.json); Windows/GPU,
ordinary runtime, final ARM64X and publication remain pending. Device access is
still held by the user.

## Line client added to the combined batch (2026-12-02)

The `fixed-fragment` client now adds thirteen line images, bringing the batch
to 349 images per entry (1,396 across four entries). Both POSITIONT and VS2
cover eight integer directions, a closed strip, viewport clipping and degenerate
segments, resident 16-bit index 65535 with a negative base, resident 32-bit
indices and borrowed 32-bit indices. A final full-screen triangle checks the
transition out of line rasterization while LASTPIXEL is TRUE.

[Client qualification](q35-line-client-20261202/local.json) records all four
client builds and PE metadata, the expected grids and the unchanged shader
inputs reused from the previous point/fixed client. The integer reference-grid
generator checks the independently specified coverage areas. The production
driver remains `d2385832f637a1ab900b36ef7c467846cc8b44a2`; it was not rebuilt for
this test-only change. These are local preparations, not Windows or hardware
acceptance. Inclusive endpoints, antialiased lines and the rest of Q35 still
require implementation and acceptance; no device access or publication occurred.

## Line antialiasing state — local development (2026-12-02)

ANTIALIASEDLINEENABLE is now stored and selects the existing physical NVK
`smoothLines` path for legacy lines on single-sample targets. Multisample targets
render aliased lines and ignore this state, as required by the D3D9 render-state
contract. Non-line primitives also ignore it. Only an effective mode change
invalidates raster state; warm draws retain the existing shader and buffer paths.
The common emitter restores ordinary D3D10/11 rasterization mode when switching
away from legacy lines.

[Development qualification](q35-line-aa-20261202/local.json) records the complete
x86 build and matching hashes. Native controls cover physical capability absence,
nonzero BOOL values, single-/multisample transitions and warm reuse; they have
not run on Windows. ARM64/ARM64EC builds are deferred to the stable combined
line candidate. No GPU acceptance is claimed. LASTPIXEL=TRUE and inclusive
endpoint handling remain in development, so this is still not full line support.

## Inclusive aliased lines — local candidate in progress (2026-12-02)

Aliased LASTPIXEL=TRUE now selects a generated geometry shader. It clips the
original line against the original viewport, depth interval and user planes,
then extends the same line through the terminal pixel diamond. It preserves
the perspective interpolation function along the line, including adjacent
helper locations used for implicit texture derivatives. The draw uses a
one-pixel viewport guard, the original scissor and depth clamp; no extra draw
or point primitive is submitted. GM20B's 16K image limit fits within NVK's 32K
viewport limit with this guard. LASTPIXEL=FALSE retains the native fast path.

The geometry source uses an independent TGLN algorithm identity (currently 2)
and the full output layout. Existing vertex/pixel identities and legacy shader
ABI3 are unchanged. The shader and its 16-byte viewport constant buffer use the
common program cache and resource retirement path. Active output signatures
skip repeated geometry generation; matching signatures share a geometry object.
The viewport version and effective value comparison avoid warm uploads and
preserve a failed upload for retry. Switching back to ordinary lines or other
primitives unbinds the geometry stage and restores viewport/depth clipping.

The first prototype emitted a separate constant-valued terminal segment. Its
central pixel and coverage checks passed, but review found that implicit
texture derivatives and FragCoord.w would differ. That prototype is retained
externally and is superseded; it was never deployed. The current oracle also
checks adjacent helper values and models NVK's declared eight-bit subpixel grid.
That model is not a substitute for actual GPU rasterization.

**Still incomplete:** smooth lines combined with LASTPIXEL=TRUE are rejected.
If reciprocal-W extrapolation crosses a pole past the original endpoint, the
candidate uses a bounded endpoint fallback whose reference semantics still
need to be established. This boundary is not accepted or waived. Windows DDI,
GPU, public runtime, full ARM64X, games, promotion and publication remain pending.
The new candidate must not be described as complete D3D9 line support.

[Local candidate receipt](q35-line-inclusive-20261202/local.json) records three
complete ABI builds (45 artifact hashes and 21 PE images). Optimized and full
ASan/UBSan geometry runs each pass 166,801 checks and 33 numerical/coverage
oracles, with matching SPIR-V and IR. The 20 ordinary point-client fixtures retain
their previous SPIR-V, IR and reference grids. New DDI controls are compiled only;
the current 349-image GPU client still needs inclusive/antialiased cases added.

## Inclusive-line projective poles — local correction (2026-12-02)

The previous TGLN2 bounded fallback is disproved by a quarter-pixel line with
endpoint W values 0.5 and 2: the terminal value should be 1, but the fallback
produces approximately 0.0769231. The failing host evidence is retained.

TGLN3 removes that fallback. Geometry uses W=1 and transmits affine f/W values
plus reciprocal W at two private locations, for center and centroid inputs.
An LNRP1 pixel variant reconstructs the original projective values and restores
FragCoord.w. Geometry remains finite when reciprocal W becomes zero or negative;
the actual projective division takes place in the pixel shader. Adjacent helper
values therefore follow the same function as the original line. The line pixel
variant has a distinct cache identity and is reused across matching interfaces.
Ordinary vertex/pixel identities and legacy shader ABI3 remain unchanged.

Nine geometry/pixel fixtures pass 195,194 checks and 58 numerical/coverage
oracles in optimized and full ASan/UBSan builds, with identical SPIR-V and IR.
The cases include the failing short line, another pole-crossing line, positive,
negative and zero reciprocal W, center/centroid selection and VPOS preservation.
The 20 ordinary point-client fixtures retain their previous binaries, IR and
reference grids. Native DDI controls also check ordinary/inclusive pixel shader
cache switching; those controls are compiled but not executed on Windows.

The mathematical pole fallback is removed. Actual GPU/reference comparisons,
smooth-line LASTPIXEL behavior and the remaining full Q35 scope are still pending.
This local correction is not a claim of complete line or D3D9 acceptance.

[The local receipt](q35-line-pole-20261202/local.json) records the three complete
ABI builds, 45 artifact hashes and 21 PE images, together with the failed
baseline and both passing host modes. No candidate was staged or published.
