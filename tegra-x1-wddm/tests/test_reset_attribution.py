#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the production ResetFromTimeout failure paths with host substitutes.

The actual adapter_reset.c, reset_backend.c and nvdec_adapter.c fragments and
the Event 8 layout are sliced from the tree. Not a Windows kernel, dxgkrnl,
timing, GPU or device test. Also checks that both decoders name the C enums.
"""
from pathlib import Path
import argparse, hashlib, json, re, subprocess, sys

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc', default='clang')
p.add_argument('--out', type=Path, required=True)
a = p.parse_args()
root = Path(__file__).resolve().parents[1]
windows = root / 'windows'


def fragment(name, begin, end, inclusive=False):
    source = (windows / name).read_text()
    assert source.count(begin) == 1, (name, begin)
    start = source.index(begin)
    stop = source.index(end, start)
    return source[start:stop + (len(end) if inclusive else 0)] + '\n'


fragments = {
    'TG_TDR_EVENT_FRAGMENT': fragment('diagnostic_events.h', 'enum tg_gpu_tdr_operation {',
                                      'C_ASSERT(sizeof(TG_GPU_TDR_EVENT)==64);', True),
    'TG_RESET_SITE_FRAGMENT': fragment('reset_backend.h', 'enum tg_gpu_reset_site {',
                                       '/* Serialized PASSIVE lifetime'),
    'TG_NVDEC_STEP_FRAGMENT': fragment('nvdec_adapter.h', 'enum tg_nvdec_stop_step {', '};', True),
    'TG_NVDEC_FRAGMENT': fragment('nvdec_adapter.c', 'static NTSTATUS lock_gate(KMUTEX *gate)',
                                  '/* Translate only assigned ranges.') +
                         fragment('nvdec_adapter.c', 'static bool clock_release(void *ctx)',
                                  'static NTSTATUS close_device(') +
                         fragment('nvdec_adapter.c', 'static NTSTATUS adapter_stop(',
                                  '/* This miniport owns the assigned Host1x aperture'),
    'TG_BACKEND_FRAGMENT': fragment('reset_backend.c', '/* tg_gpu_power_down proves PMC clamp',
                                    'NTSTATUS TgGpuRestartBackendEx('),
    'TG_ADAPTER_FRAGMENT': fragment('adapter_reset.c', '/* Caller holds Engine.Lock;',
                                    'NTSTATUS TgGpuRestartAdapterHardware('),
    'TG_QUERY_GROUP_FRAGMENT': fragment('adapter_reset.c', 'static NTSTATUS APIENTRY query_group(',
                                        'static NTSTATUS APIENTRY query_engine('),
}
# The dependent-node mask above is checked against this single reported node.
assert (windows / 'query.c').read_text().count('GpuEngineTopology.NbAsymetricProcessingNodes=1;') == 1
a.out.mkdir(parents=True, exist_ok=True)
shim = a.out / 'nt-shim'
shim.mkdir(exist_ok=True)
(shim / 'wdm.h').write_text('/* host substitute: definitions come from reset_attribution_model.h */\n')
defines = []
for macro, text in fragments.items():
    path = a.out / (macro.lower() + '.inc')
    path.write_text(text)
    defines.append(f'-D{macro}="{path.resolve()}"')
exe = a.out / 'test-reset-attribution'
cmd = [a.cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
       '-fno-sanitize-recover=all', f'-I{shim}', f'-I{windows}', *defines,
       str(root / 'tests/test_reset_attribution.c'), '-o', str(exe)]
subprocess.run(cmd, check=True)
r = subprocess.run([str(exe.resolve())], text=True, capture_output=True, timeout=30)


def enum_names(header, name, prefix):
    body = re.search(r'enum ' + name + r' \{(.*?)\};', (windows / header).read_text(), re.S).group(1)
    names = [item.strip() for item in body.split(',') if item.strip()]
    assert all(n.startswith(prefix) and '=' not in n for n in names), names
    return tuple(n[len(prefix):] for n in names)


sys.dont_write_bytecode = True
sys.path.insert(0, str(root / 'tools'))
from decode_recovery import RESET_SITES
from decode_debug_report import RESTART_SITES
reset_sites = enum_names('reset_backend.h', 'tg_gpu_reset_site', 'TgGpuResetSite')
restart_sites = enum_names('reset_backend.h', 'tg_gpu_restart_site', 'TgGpuRestart')
decoders_match = reset_sites == RESET_SITES and restart_sites == RESTART_SITES
result = {'command': cmd,
          'source_sha256': {n: hashlib.sha256((windows / n).read_bytes()).hexdigest()
                            for n in ('adapter_reset.c', 'reset_backend.c', 'reset_backend.h',
                                      'nvdec_adapter.c', 'nvdec_adapter.h', 'diagnostic_events.h')},
          'fragment_sha256': {m: hashlib.sha256(t.encode()).hexdigest() for m, t in fragments.items()},
          'decoder_sites_match_c_enums': decoders_match,
          'exit_code': r.returncode, 'stdout': r.stdout, 'stderr': r.stderr,
          'windows_kernel': False, 'physical_device': False}
(a.out / 'reset-attribution-result.json').write_text(json.dumps(result, indent=2) + '\n')
print(r.stdout, end='')
print(r.stderr, end='', file=sys.stderr)
assert r.returncode == 0
assert decoders_match, (reset_sites, RESET_SITES, restart_sites, RESTART_SITES)
print('PASS: decoder reset/restart site names match the C enums')
