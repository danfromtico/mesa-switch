#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run production DVFS DispatchGate interleavings with real threads.

Slices step_clock and its EMC helpers from windows/dvfs.c and TG_GPU_DVFS from
windows/dvfs.h, and compiles them with the actual windows/worker.c loop,
windows/dispatch_wait.h and platform/t214_clock.c against host substitutes
(tests/test_dvfs_gate_threads.c). --baseline REV builds the same harness from
REV's sources with pre-fix expectations, so the defect is shown, not assumed.
Not a Windows kernel, dxgkrnl, GPU, PMIC, timing or device test.
"""
from pathlib import Path
import argparse, subprocess, sys, tarfile, io

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc', default='clang')
p.add_argument('--out', type=Path, required=True)
p.add_argument('--baseline', metavar='REV',
               help='build from this git revision and expect the pre-fix behavior')
a = p.parse_args()
here = Path(__file__).resolve().parents[1]
a.out.mkdir(parents=True, exist_ok=True)

if a.baseline:
    top = subprocess.run(['git', '-C', str(here), 'rev-parse', '--show-toplevel'],
                         check=True, capture_output=True, text=True).stdout.strip()
    prefix = str(here.relative_to(Path(top)))
    blob = subprocess.run(['git', '-C', top, 'archive', a.baseline, f'{prefix}/windows',
                           f'{prefix}/platform', f'{prefix}/core'],
                          check=True, capture_output=True).stdout
    dest = a.out / 'baseline-src'
    with tarfile.open(fileobj=io.BytesIO(blob)) as t:
        t.extractall(dest, filter='data')
    root = dest / prefix
else:
    root = here
windows, platform = root / 'windows', root / 'platform'


def fragment(name, begin, end, inclusive=False):
    source = (root / name).read_text()
    assert source.count(begin) == 1, (name, begin)
    start = source.index(begin)
    stop = source.index(end, start)
    return source[start:stop + (len(end) if inclusive else 0)] + '\n'


dvfs = (windows / 'dvfs.c').read_text()
stable = 'VOID TgGpuDvfsSetStablePower('
assert dvfs.count(stable) == 1
step_begin = dvfs.index('\n}\n', dvfs.index(stable)) + 3
step_end = dvfs.index('NTSTATUS TgGpuDvfsStep(')
assert 'static NTSTATUS step_clock(' in dvfs[step_begin:step_end]
fragments = {
    'TG_DVFS_STRUCT_FRAGMENT': fragment('windows/dvfs.h', 'enum tg_gpu_dvfs_mode {', '} TG_GPU_DVFS;', True),
    'TG_DVFS_CONSTANTS_FRAGMENT': fragment('windows/dvfs.c', '#define TG_DVFS_POLL_INTERVAL_US',
                                           'static ULONGLONG query_now_us('),
    'TG_DVFS_REQUEST_FRAGMENT': fragment('windows/dvfs.c', 'static NTSTATUS dvfs_request(',
                                         'static BOOLEAN send_report('),
    'TG_DVFS_EMC_FAILURE_FRAGMENT': fragment('windows/dvfs.c', 'static VOID report_emc_failure(',
                                             'static NTSTATUS poll_platform_state('),
    'TG_DVFS_EMC_FRAGMENT': fragment('windows/dvfs.c', 'static VOID acknowledge_emc(',
                                     'VOID TgGpuDvfsAttach('),
    'TG_DVFS_STEP_FRAGMENT': dvfs[step_begin:step_end] + '\n',
}
shim = a.out / 'nt-shim'
shim.mkdir(exist_ok=True)
for hdr in ('ntifs.h', 'wdm.h'):
    (shim / hdr).write_text('/* host substitute: definitions come from test_dvfs_gate_threads.c */\n')
defines = [f'-DTG_WORKER_SOURCE="{(windows / "worker.c").resolve()}"']
for macro, text in fragments.items():
    path = a.out / (macro.lower() + '.inc')
    path.write_text(text)
    defines.append(f'-D{macro}="{path.resolve()}"')
if a.baseline:
    defines.append('-DTG_EXPECT_BASELINE=1')
exe = a.out / 'test-dvfs-gate-threads'
cmd = [a.cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
       '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
       f'-I{shim}', f'-I{windows}', f'-I{platform}', *defines,
       str(here / 'tests/test_dvfs_gate_threads.c'), str(platform / 't214_clock.c'), '-o', str(exe)]
subprocess.run(cmd, check=True)
r = subprocess.run([str(exe.resolve())], text=True, capture_output=True, timeout=120)
sys.stdout.write(r.stdout)
sys.stderr.write(r.stderr)
sys.exit(r.returncode)
