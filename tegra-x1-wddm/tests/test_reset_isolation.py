#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the production reset, isolation and restart flow on a register model.

The actual ResetFromTimeout/RestartFromTimeout/SetPowerState code, the reset
backend, hardware isolation, queue reset and context-work reset are sliced from
the tree and linked with the unmodified platform/t214_power.c and
platform/t214_clock.c. Injected failures cover the MC drain, the clamp and
reset writes and readbacks, the clock-register restore and the rail release.

Each scenario checks three separate things: that a successful reset coincides
with a clamped, reset GPU in the model; that work, fences and GPU-visible
memory are only retired after that; and that hardware is only started again
once the rail was returned and the GPU still reads back as isolated.

--tree compiles the same scenarios against another checkout and --observe
prints what happened without judging it, to compare a tree before a change.

Not a Windows kernel, Dxgkrnl, timing, SPB, GPU or device test.
"""
from pathlib import Path
import argparse, hashlib, json, subprocess, sys

p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
p.add_argument('--cc', default='clang')
p.add_argument('--out', type=Path, required=True)
p.add_argument('--tree', type=Path, help='tegra-x1-wddm directory to slice and link (default: this one)')
p.add_argument('--observe', action='store_true',
               help='report outcomes only; for a tree that predates the deferred-return contract')
a = p.parse_args()
here = Path(__file__).resolve().parents[1]
root = a.tree.resolve() if a.tree else here
windows = root / 'windows'


def fragment(name, begin, end=None, inclusive=False):
    source = (windows / name).read_text()
    assert source.count(begin) == 1, (name, begin)
    start = source.index(begin)
    if end is None:
        return source[start:] + '\n'
    stop = source.index(end, start)
    return source[start:stop + (len(end) if inclusive else 0)] + '\n'


fragments = {
    # Record layouts.
    'TG_WORK_RECORD_FRAGMENT': fragment('context.h', 'struct _TG_GPU_CONTEXT_WORK {', '};', True),
    'TG_QUEUE_RECORD_FRAGMENT': fragment('work_queue.h', 'typedef struct _TG_GPU_PAGING_BUFFER {',
                                         '} TG_GPU_WORK_QUEUE;', True),
    'TG_HARDWARE_RECORD_FRAGMENT': fragment('hardware.h', 'typedef struct _TG_GPU_HARDWARE {',
                                            '} TG_GPU_HARDWARE;', True),
    'TG_WORKER_RECORD_FRAGMENT': fragment('worker.h', 'typedef struct _TG_GPU_WORKER {',
                                          '} TG_GPU_WORKER;', True),
    'TG_EVENT_FRAGMENT': fragment('diagnostic_events.h', 'enum tg_gpu_recovery_source {', '};', True) +
                         fragment('diagnostic_events.h', 'enum tg_gpu_execution_source {', '};', True) +
                         fragment('diagnostic_events.h', 'enum tg_gpu_tdr_operation {',
                                  'C_ASSERT(sizeof(TG_GPU_TDR_EVENT)==64);', True),
    'TG_RESET_SITE_FRAGMENT': fragment('reset_backend.h', 'enum tg_gpu_restart_site {',
                                       '/* Serialized PASSIVE lifetime'),
    'TG_NVDEC_STEP_FRAGMENT': fragment('nvdec_adapter.h', 'enum tg_nvdec_stop_step {', '};', True),
    # Functions.
    'TG_CONTEXT_FRAGMENT': fragment('context.c', 'NTSTATUS TgGpuCancelCapturedWork(',
                                    'NTSTATUS TgGpuAcquireContextWork(') +
                           fragment('context.c', 'NTSTATUS TgGpuCancelContextNotification(',
                                    'NTSTATUS TgGpuCaptureSoftwareWork('),
    'TG_SUBMIT_FRAGMENT': fragment('submit_worker.c', 'static void drop_work(',
                                   'NTSTATUS TgGpuObserveContextWork(') +
                          fragment('submit_worker.c', 'NTSTATUS TgGpuResetContextWork('),
    'TG_QUEUE_FRAGMENT': fragment('work_queue.c', 'NTSTATUS TgGpuResetWorkQueue(',
                                  'NTSTATUS TgGpuResumeWorkQueue(') +
                         fragment('work_queue.c', 'NTSTATUS TgGpuStopWorkQueue('),
    'TG_HARDWARE_FRAGMENT': fragment('hardware.c', 'NTSTATUS TgGpuStartHardware('),
    'TG_BACKEND_FRAGMENT': fragment('reset_backend.c', '/* tg_gpu_power_down proves PMC clamp'),
    'TG_ADAPTER_FRAGMENT': fragment('adapter_reset.c', '/* Caller holds Engine.Lock;',
                                    'static BOOLEAN engine_idle('),
}
a.out.mkdir(parents=True, exist_ok=True)
shim = a.out / 'nt-shim'
shim.mkdir(exist_ok=True)
(shim / 'wdm.h').write_text('/* host substitute: definitions come from reset_isolation_model.h */\n')
defines = ['-DTG_RESET_OBSERVE_ONLY=1'] if a.observe else []
for macro, text in fragments.items():
    path = a.out / (macro.lower() + '.inc')
    path.write_text(text)
    defines.append(f'-D{macro}="{path.resolve()}"')
exe = a.out / 'test-reset-isolation'
sources = [root / 'platform/t214_power.c', root / 'platform/t214_clock.c',
           here / 'tests/test_reset_isolation.c']
cmd = [a.cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
       '-fno-sanitize-recover=all', f'-I{shim}', f'-I{root}', f'-I{windows}', f'-I{here / "tests"}',
       *defines, *map(str, sources), '-o', str(exe)]
subprocess.run(cmd, check=True)
r = subprocess.run([str(exe.resolve())], text=True, capture_output=True, timeout=120)
result = {'command': cmd, 'tree': str(root), 'observe_only': a.observe,
          'source_sha256': {str(s.relative_to(root if s.is_relative_to(root) else here)):
                            hashlib.sha256(s.read_bytes()).hexdigest() for s in sources},
          'fragment_sha256': {m: hashlib.sha256(t.encode()).hexdigest() for m, t in fragments.items()},
          'exit_code': r.returncode, 'stdout': r.stdout, 'stderr': r.stderr,
          'windows_kernel': False, 'physical_device': False}
(a.out / 'reset-isolation-result.json').write_text(json.dumps(result, indent=2) + '\n')
print(r.stdout, end='')
print(r.stderr, end='', file=sys.stderr)
assert r.returncode == 0
