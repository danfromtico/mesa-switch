#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Indirect GPFIFO packets on runtime-owned D3D contexts, NVK -> tgd3d -> KMD.

tgd3d gives every NVK-backed D3D11.1 / WDDM 2.0 device a runtime-owned queue.
Stream-output resume (WebGL2 transform feedback through ANGLE), DrawAuto,
DrawInstancedIndirect, DrawIndexedInstancedIndirect and DispatchIndirect each
become an indirect packet on GM20B: an inline prefix that opens an MME call,
the GPU-resident argument range and, for dispatch, a continuation.

Three host programs are built from production code:
  1. win_ctx_exec()/win_ctx_exec_indirect() and helpers from NVK's
     nvkmd_windows_queue.c, with the real exec_transport.h,
     indirect_payload.h and native_payload.h;
  2. tgd3d's runtime transport (submit, submit_payload and the context guard)
     from tgd3d_runtime_queue.cpp;
  3. the KMD's TgGpuCaptureCommandSnapshot() from windows/command_snapshot.c,
     linked with core/command_stream.c.
Stage 1 runs each scenario on a KMT-owned and a runtime-owned context and
requires identical submissions on both. Stage 2 replays the runtime records
through tgd3d's callbacks. Stage 3 captures what the D3D runtime callback would
deliver and the KMT payloads, and requires the same snapshots.

--baseline REV also builds stage 1 from REV, expects its rejection of every
indirect packet on runtime-owned contexts and requires each submission REV did
make to be unchanged. Mutants of the new code must each fail a stage. Not a
GPU, dxgkrnl, D3D runtime or browser test.
"""
from pathlib import Path
import argparse, io, os, re, subprocess, sys, tarfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc', default='cc')
p.add_argument('--cxx', default=None, help='C++ compiler (default: derived from --cc)')
p.add_argument('--out', type=Path, required=True)
p.add_argument('--baseline', metavar='REV', help='build NVK from REV and expect its behavior')
p.add_argument('--no-mutants', action='store_true')
a = p.parse_args()
here = Path(__file__).resolve().parents[1]
top = Path(subprocess.run(['git', '-C', str(here), 'rev-parse', '--show-toplevel'],
                          check=True, capture_output=True, text=True).stdout.strip())
cxx = a.cxx or os.environ.get('CXX') or (
    a.cc[:-5] + 'clang++' if a.cc.endswith('clang') else
    a.cc[:-3] + 'g++' if a.cc.endswith('gcc') else 'c++')
a.out.mkdir(parents=True, exist_ok=True)
nvk_rel = 'src/nouveau/vulkan/nvkmd/windows'


def fragment(source, begin, end, name):
    assert source.count(begin) == 1, (name, begin)
    start = source.index(begin)
    stop = source.index(end, start)
    return source[start:stop] + '\n'


def tree(rev):
    """Return the source root for REV (extracted) or the working tree."""
    if not rev:
        return top
    blob = subprocess.run(['git', '-C', str(top), 'archive', rev, 'src/nouveau', 'src/vulkan/util',
                           'include/vulkan', 'include/vk_video'],
                          check=True, capture_output=True).stdout
    dest = a.out / 'baseline-src'
    with tarfile.open(fileobj=io.BytesIO(blob)) as t:
        t.extractall(dest, filter='data')
    return dest


def nvk_fragments(src, mutate=None):
    queue = (src / nvk_rel / 'nvkmd_windows_queue.c').read_text()
    if mutate:
        old, new = mutate
        assert queue.count(old) == 1, ('mutant does not apply', old)
        queue = queue.replace(old, new)
    nvkmd = (src / 'src/nouveau/vulkan/nvkmd/nvkmd.h').read_text()
    index = (src / nvk_rel / 'win_memory_index.h').read_text()
    exec_struct = fragment(nvkmd, 'struct nvkmd_ctx_exec {', 'struct nvkmd_ctx_bind {', 'nvkmd.h')
    exec_struct = re.sub(r'^#(ifdef _WIN32|endif)\s*$\n', '', exec_struct, flags=re.M)
    return {
        'TG_RANGE_FRAGMENT': fragment(index, 'static inline bool\nwin_memory_range_valid(',
                                      '#endif /* WIN_MEMORY_INDEX_H */', 'win_memory_index.h'),
        'TG_EXEC_STRUCT_FRAGMENT': exec_struct,
        'TG_CTX_FRAGMENT': fragment(queue, 'struct windows_ctx {',
                                    'static const struct wsi_win32_runtime *\nsync_runtime(', 'queue.c'),
        'TG_EXEC_FRAGMENT': fragment(queue, 'static VkResult\ncopy_exec_cpu_words(',
                                     'static VkResult\nwin_ctx_bind(', 'queue.c'),
    }


def tgd3d_fragments(mutate=None):
    queue = (top / 'src/nouveau/tgd3d/tgd3d_runtime_queue.cpp').read_text()
    if mutate:
        old, new = mutate
        assert queue.count(old) == 1, ('mutant does not apply', old)
        queue = queue.replace(old, new)
    return {
        'TG_TGD3D_TYPES_FRAGMENT': fragment(queue, 'struct RuntimeSubmitContext {',
                                            'static VkResult result(HRESULT hr)', 'runtime_queue.cpp'),
        'TG_TGD3D_RESULT_FRAGMENT': fragment(queue, 'static VkResult result(HRESULT hr)',
                                             'static void context_unref(', 'runtime_queue.cpp'),
        'TG_TGD3D_GUARD_FRAGMENT': fragment(queue, 'static void context_unref(',
                                            'static VkResult destroy_context(', 'runtime_queue.cpp'),
        'TG_TGD3D_SUBMIT_FRAGMENT': fragment(queue, 'static VkResult submit(',
                                             'static RuntimeSubmitFence *fence_ref(', 'runtime_queue.cpp'),
        'TG_TGD3D_PAYLOAD_FRAGMENT': fragment(queue, '/* Check the exact span of NVK',
                                              'static VkResult quiesce(', 'runtime_queue.cpp'),
    }


def kmd_fragments(mutate=None):
    capture = (here / 'windows/command_snapshot.c').read_text()
    header = (here / 'windows/command_snapshot.h').read_text()
    if mutate:
        old, new = mutate
        assert capture.count(old) == 1, ('mutant does not apply', old)
        capture = capture.replace(old, new)
    return {
        'TG_SNAPSHOT_TYPE_FRAGMENT': fragment(header, 'typedef struct _TG_GPU_COMMAND_SNAPSHOT {',
                                              'NTSTATUS TgGpuCaptureCommandSnapshot(', 'command_snapshot.h'),
        'TG_CAPTURE_FRAGMENT': capture[capture.index('NTSTATUS TgGpuCaptureCommandSnapshot('):] + '\n',
    }


def write_defines(out, fragments):
    out.mkdir(parents=True, exist_ok=True)
    defines = []
    for macro, text in fragments.items():
        path = out / (macro.lower() + '.inc')
        path.write_text(text)
        defines.append(f'-D{macro}="{path.resolve()}"')
    return defines


def run(cmd, expect_ok=True, quiet=False):
    r = subprocess.run([str(c) for c in cmd], text=True, capture_output=True, timeout=300)
    if not quiet or (expect_ok and r.returncode):
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
    if expect_ok and r.returncode:
        sys.exit(f'FAILED: {" ".join(map(str, cmd))}')
    return r


sanitize = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
            '-fno-sanitize-recover=all']


def build_nvk(out, src, baseline, mutate=None):
    defines = write_defines(out, nvk_fragments(src, mutate))
    if baseline:
        defines.append('-DTG_EXPECT_BASELINE=1')
    exe = out / 'nvk'
    run([a.cc, '-std=c11', *sanitize, f'-I{src / "src"}', f'-I{src / nvk_rel}',
         f'-I{src / "src/nouveau/headers"}', f'-I{src / "include"}', *defines,
         here / 'tests/test_runtime_indirect_nvk.c', '-o', exe], quiet=mutate is not None)
    return exe


def build_tgd3d(out, mutate=None):
    defines = write_defines(out, tgd3d_fragments(mutate))
    exe = out / 'tgd3d'
    run([cxx, '-std=c++17', '-pthread', *sanitize, f'-I{top / "src"}', f'-I{top / "include"}', *defines,
         here / 'tests/test_runtime_indirect_tgd3d.cpp', '-o', exe], quiet=mutate is not None)
    return exe


def build_kmd(out, mutate=None):
    defines = write_defines(out, kmd_fragments(mutate))
    exe = out / 'kmd'
    mesa = top / 'src'
    run([a.cc, '-std=c11', *sanitize, f'-I{mesa}', f'-I{mesa / "nouveau/headers"}',
         f'-I{mesa / "nouveau/headers/nvidia/classes"}', f'-I{here / "windows"}',
         f'-I{top / nvk_rel}', *defines,
         here / 'core/command_stream.c', here / 'core/copy_stream.c', here / 'core/present_halfturn.c',
         here / 'tests/test_runtime_indirect_kmd.c', '-o', exe], quiet=mutate is not None)
    return exe


def chain(out, nvk_mut=None, tgd3d_mut=None, kmd_mut=None, quiet=False):
    """Run all three stages; return (True, logs) only if every stage passes."""
    rt, kmt, dma = out / 'runtime.bin', out / 'kmt.bin', out / 'dma.bin'
    logs = []
    for stage, exe, args in (
            ('NVK', lambda: build_nvk(out / 'nvk', top, False, nvk_mut), (rt, kmt)),
            ('tgd3d', lambda: build_tgd3d(out / 'tgd3d', tgd3d_mut), (rt, dma)),
            ('KMD', lambda: build_kmd(out / 'kmd', kmd_mut), (dma, kmt))):
        r = run([exe(), *args], expect_ok=False, quiet=True)
        if r.returncode:
            if not quiet:
                sys.stdout.write(r.stdout)
                sys.stderr.write(r.stderr)
            return False, stage
        logs.append(r.stdout)
    return True, logs


def lines(log, prefix):
    return [l for l in log.splitlines() if l.startswith(prefix)]


ok, logs = chain(a.out / 'current')
if not ok:
    sys.exit(f'FAILED in the {logs} stage')
nvk_log = logs[0]
for log in logs:
    sys.stdout.write(''.join(l + '\n' for l in lines(log, 'PASS')))
(a.out / 'current-routes.txt').write_text(nvk_log)

if a.baseline:
    # REV's NVK on the same scenarios: what changed, and what did not.
    src = tree(a.baseline)
    exe = build_nvk(a.out / 'baseline-nvk', src, True)
    r = run([exe, a.out / 'baseline-runtime.bin', a.out / 'baseline-kmt.bin'], quiet=True)
    (a.out / 'baseline-routes.txt').write_text(r.stdout)
    sys.stdout.write(''.join(l + '\n' for l in lines(r.stdout, 'BASELINE')))
    if lines(r.stdout, 'KMT ') != lines(nvk_log, 'KMT '):
        sys.exit('FAILED: KMT-owned submissions differ from the baseline')
    # Every runtime-owned submission the baseline made is unchanged and in order.
    current = iter(lines(nvk_log, 'RUNTIME '))
    old = lines(r.stdout, 'RUNTIME ')
    if not all(l in current for l in old):
        sys.exit('FAILED: runtime-owned submissions the baseline accepted have changed')
    print(f'PASS fidelity: {len(lines(nvk_log, "KMT "))} KMT-owned submissions identical to {a.baseline[:12]}; '
          f'its {len(old)} runtime-owned submissions unchanged; '
          f'{len(lines(nvk_log, "RUNTIME ")) - len(old)} indirect or later submissions added')

if not a.no_mutants:
    mutants = [
        ('NVK rejects runtime-owned indirect packets again',
         ('   struct tg_win_exec_slice slices[3];\n',
          '   if (ctx_runtime(base->dev)) return VK_ERROR_FEATURE_NOT_PRESENT;\n'
          '   struct tg_win_exec_slice slices[3];\n'), None, None),
        ('NVK sends the payload through the linear callback',
         ('result = runtime->submit_payload(runtime->context, ctx->runtime_context,',
          'result = runtime->submit(runtime->context, ctx->runtime_context,'), None, None),
        ('NVK truncates the payload',
         ('slices[0].addr, payload.data, payload.size_B,\n                                       execs[0]',
          'slices[0].addr, payload.data, payload.size_B - 4,\n                                       execs[0]'),
         None, None),
        ('NVK drops the written primaries',
         ('payload.size_B,\n                                       execs[0].written_count,',
          'payload.size_B,\n                                       0,'), None, None),
        ('tgd3d uses the payload size as the DMA length', None,
         ('args.Commands = address; args.CommandLength = bytes;\n   args.BroadcastContextCount = 1; args.BroadcastContext[0] = c->handle;\n   args.pPrivateDriverData = const_cast',
          'args.Commands = address; args.CommandLength = payload_bytes;\n   args.BroadcastContextCount = 1; args.BroadcastContext[0] = c->handle;\n   args.pPrivateDriverData = const_cast'),
         None),
        ('tgd3d accepts a continuation offset past the commands', None,
         ('indirect.suffix_offset >= request.command_bytes) return 0;',
          'indirect.suffix_offset > request.command_bytes) return 0;'), None),
        ('tgd3d accepts an unknown request version', None,
         ('   } else if (request.version != TG_GPU_SUBMIT_ABI) {\n      return 0;\n   }\n   const UINT bytes',
          '   } else if (request.version > 9) {\n      return 0;\n   }\n   const UINT bytes'), None),
        ('tgd3d does not advance the context sequence', None,
         ('   args.RenderCBSequence = ++c->sequence;\n   trace(TGD3D_TRACE_RUNTIME_TRANSPORT, E_PENDING, (UINT64_C(10)',
          '   args.RenderCBSequence = c->sequence;\n   trace(TGD3D_TRACE_RUNTIME_TRANSPORT, E_PENDING, (UINT64_C(10)'),
         None),
        ('tgd3d skips the per-context lock', None,
         ('   auto *state = static_cast<RuntimeQueueState *>(opaque);\n   ContextCall call(state, token);\n   if (!call.context) return VK_ERROR_INVALID_EXTERNAL_HANDLE;\n   auto *c = call.context;\n   if (c->sequence == 0x7fffffffu) return VK_ERROR_DEVICE_LOST;\n   D3DDDICB_SUBMITCOMMAND',
          '   auto *state = static_cast<RuntimeQueueState *>(opaque);\n   auto *c = static_cast<RuntimeSubmitContext *>(token);\n   if (c->sequence == 0x7fffffffu) return VK_ERROR_DEVICE_LOST;\n   D3DDDICB_SUBMITCOMMAND'),
         None),
        ('KMD compares the DMA length with the payload size', None, None,
         ('request.command_bytes!=a->DmaBufferSize', 'request.size!=a->DmaBufferSize')),
    ]
    detected = 0
    for i, (name, nvk_mut, tgd3d_mut, kmd_mut) in enumerate(mutants):
        ok, where = chain(a.out / f'mutant-{i}', nvk_mut, tgd3d_mut, kmd_mut, quiet=True)
        if ok:
            print(f'UNDETECTED mutant: {name}')
        else:
            detected += 1
            print(f'detected mutant in {where} stage: {name}')
    if detected != len(mutants):
        sys.exit(f'FAILED: {detected}/{len(mutants)} mutants detected')
    print(f'PASS mutants: {detected}/{len(mutants)} detected')
