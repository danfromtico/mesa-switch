#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the actual D3D9 blend translator on a non-Windows host (no GPU/DDI claim)."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--d3d9types', type=Path, required=True,
                   help='installed MinGW d3d9types.h, not a locally recreated enum list')
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--cxx', default='clang++')
    a = p.parse_args()
    header = a.d3d9types.resolve(strict=True)
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    shim = out / 'include'
    shim.mkdir()
    (shim / 'd3d9types.h').symlink_to(header)
    source = Path(__file__).resolve().parent
    repo = source.parents[3]
    records = []
    for label, flags in [('release', ['-O2']),
                         ('asan-ubsan', ['-O1', '-g', '-fsanitize=address,undefined', '-fno-omit-frame-pointer'])]:
        exe = out / label
        build = [a.cxx, '-std=c++17', '-Wall', '-Wextra', '-Werror', *flags,
                 '-DTGD3D_LEGACY9_BLEND_STANDALONE', '-I' + str(shim),
                 '-I' + str(source.parent), '-I' + str(repo / 'include'),
                 str(source / 'legacy9_blend_contracts.cpp'), '-o', str(exe)]
        proc = subprocess.run(build, text=True, capture_output=True)
        (out / (label + '-build.log')).write_text(proc.stdout + proc.stderr)
        record = {'mode': label, 'build_command': build, 'build_exit': proc.returncode}
        if proc.returncode == 0:
            env = os.environ.copy()
            # LeakSanitizer is not supported by the macOS runtime. This test
            # owns no allocations; do not describe the run as an LSan result.
            env.update(ASAN_OPTIONS='detect_leaks=0', UBSAN_OPTIONS='halt_on_error=1')
            run = subprocess.run([str(exe)], env=env, text=True, capture_output=True)
            (out / (label + '-run.log')).write_text(run.stdout + run.stderr)
            record.update(run_exit=run.returncode, stdout=run.stdout, stderr=run.stderr,
                          binary_sha256=hashlib.sha256(exe.read_bytes()).hexdigest())
        records.append(record)
        passed = all(x.get('run_exit') == 0 for x in records)
        manifest = {'result': 'pass' if passed else 'fail',
                    'scope': 'production translator CPU tests, not Windows DDI or GPU execution',
                    'd3d9types': str(header), 'd3d9types_sha256': hashlib.sha256(header.read_bytes()).hexdigest(),
                    'sources': {str(f.relative_to(repo)): hashlib.sha256(f.read_bytes()).hexdigest()
                                for f in (source / 'legacy9_blend_contracts.cpp', source.parent / 'tgd3d_legacy9_blend.h')},
                    'runs': records}
        (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        if not passed:
            raise SystemExit(f'Failed {label}; see {out}')
        print(record['stdout'].strip())
    print(f'Host controls passed: {out / "manifest.json"}')


if __name__ == '__main__':
    main()
