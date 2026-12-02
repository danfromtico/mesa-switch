#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the production SM1/2/3 adapter, run CPU controls and spirv-val.

The supplied dxbc-spirv Meson build is reused with Ninja, never wiped. For a
sanitized run it must itself use -Db_sanitize=address,undefined: instrumenting
only this adapter would not check the compiler's internal memory accesses.
No Windows runtime, Vulkan device, pixels, clocks or performance are tested.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler-build', type=Path, required=True)
    parser.add_argument('--spirv-val', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--cxx', default='c++')
    parser.add_argument('--sanitize', action='store_true')
    suite_options = parser.add_mutually_exclusive_group()
    suite_options.add_argument('--fixed-function', action='store_true', help='run generated fixed stages and numeric IR references')
    suite_options.add_argument('--fragment-state', action='store_true', help='run alpha-test/fog state and numeric IR references')
    suite_options.add_argument('--fixed-client', action='store_true', help='qualify fixed-stage GPU client cases and shaders')
    suite_options.add_argument('--point-state', action='store_true', help='run point-size and point-coordinate controls')
    suite_options.add_argument('--point-client', action='store_true', help='qualify point GPU-client shaders and reference grids')
    suite_options.add_argument('--line-geometry', action='store_true', help='qualify native line geometry and endpoint coverage')
    suite_options.add_argument('--clip-state', action='store_true', help='qualify six user clip planes and their parameter ABI')
    suite_options.add_argument('--component-io', action='store_true', help='qualify packed SM3 semantic components and dynamic I/O')
    suite_options.add_argument('--semantic-client', action='store_true', help='qualify exact packed-I/O and SM2 GPU client bytecode and numeric colors')
    args = parser.parse_args()
    source = Path(__file__).resolve().parents[4]
    dependency = source / 'subprojects/dxbc-spirv'
    files = [source / 'src/nouveau/tgd3d' / name for name in (
        'tgd3d_legacy9_shader.h', 'tgd3d_legacy9_shader.cpp', 'tests/legacy9_shader_contracts.cpp',
        'tests/test-legacy9-shader-host.py', 'tgd3d_legacy9_constants.h', 'tgd3d_legacy9_buffer.h',
        'tgd3d_legacy9_texture.h', 'tgd3d_legacy9_multisample.h', 'tgd3d_legacy9_sampler.h', 'tgd3d_sampler.h',
        'tgd3d_legacy9_line.h')]
    suite = files[2]
    if args.fixed_function or args.fragment_state or args.fixed_client or args.point_state or args.point_client or args.line_geometry or args.clip_state or args.component_io or args.semantic_client:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_fixed_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tgd3d_legacy9_fixed.h']
    if args.fragment_state:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_fragment_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tgd3d_legacy9_fragment.h']
    if args.fixed_client:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_fixed_client_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tests/native/legacy9_fixed_cases.h']
    if args.point_state or args.point_client:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_point_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tgd3d_legacy9_point.h',
                  source / 'src/nouveau/tgd3d/tests/native/legacy9_fixed_cases.h']
    if args.point_client:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_point_client_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tests/native/legacy9_point_cases.h']
    if args.line_geometry:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_line_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tgd3d_legacy9_line.h',
                  source / 'src/nouveau/tgd3d/tests/native/legacy9_point_cases.h',
                  source / 'src/nouveau/tgd3d/tests/native/legacy9_fixed_cases.h']
    if args.clip_state:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_clip_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tgd3d_legacy9_clip.h',
                  source / 'src/nouveau/tgd3d/tests/native/legacy9_point_cases.h',
                  source / 'src/nouveau/tgd3d/tests/native/legacy9_fixed_cases.h']
    if args.component_io or args.semantic_client:
        suite = source / 'src/nouveau/tgd3d/tests/legacy9_component_host.cpp'
        files += [suite, source / 'src/nouveau/tgd3d/tests/native/legacy9_semantic_cases.h']
    files += sorted(p for p in dependency.rglob('*') if p.is_file() and '.git' not in p.relative_to(dependency).parts)
    initial = {str(p.relative_to(source)): digest(p) for p in files}
    build = args.compiler_build.resolve()
    info = json.loads((build / 'meson-info/meson-info.json').read_text())
    assert Path(info['directories']['source']).resolve() == dependency, 'wrong compiler source tree'
    options = {row['name']: row['value'] for row in json.loads((build / 'meson-info/intro-buildoptions.json').read_text())}
    assert options['enable_sm3'] and options['enable_spirv'], 'SM3 and SPIR-V must be enabled'
    sanitizers = options['b_sanitize']
    sanitizers = sanitizers if isinstance(sanitizers, list) else sanitizers.split(',')
    assert args.sanitize == ('address' in sanitizers and 'undefined' in sanitizers), 'compiler/adapter sanitizer modes must match'
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    commands = []
    env = os.environ.copy()
    if args.sanitize:
        env['ASAN_OPTIONS'] = 'detect_leaks=0:abort_on_error=1'
        env['UBSAN_OPTIONS'] = 'halt_on_error=1:print_stacktrace=1'

    def run(name, command):
        row = {'name': name, 'command': [str(part) for part in command]}
        commands.append(row)
        with (out / (name + '.stdout')).open('wb') as stdout, (out / (name + '.stderr')).open('wb') as stderr:
            result = subprocess.run(row['command'], cwd=source, env=env, stdout=stdout, stderr=stderr)
        row['exit_code'] = result.returncode
        if result.returncode:
            raise RuntimeError(f'{name} failed ({result.returncode}); see {out / (name + ".stderr")}')

    status = 'failed'
    try:
        run('compiler-reuse', ['ninja', '-C', build, '-j4'])
        run('compiler-version', [args.cxx, '--version'])
        run('validator-version', [args.spirv_val, '--version'])
        flags = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer'] if args.sanitize else []
        run('build', [args.cxx, '-std=c++17', '-O2', '-g', *flags,
            '-DDXBC_SPV_ENABLE_SM3', '-DDXBC_SPV_ENABLE_SM5', '-DDXBC_SPV_ENABLE_SPIRV',
            '-DTGD3D_LEGACY9_SHADER_STANDALONE', '-I' + str(dependency),
            '-I' + str(source / 'src/nouveau/tgd3d'), files[1], suite, build / 'libdxbc_spv.a', '-o', out / 'contracts'])
        run('controls', [out / 'contracts', out, *(['--client'] if args.semantic_client else [])])
        names = re.findall(r'^compiled (\S+) ', (out / 'controls.stdout').read_text(), re.M)
        assert len(names) >= (3 if args.fragment_state or args.point_state or args.point_client or args.line_geometry or args.clip_state or args.component_io or args.semantic_client else 37) and len(set(names)) == len(names), 'fixture output missing'
        for name in names:
            run('validate-' + name, [args.spirv_val, '--target-env', 'vulkan1.3', '--scalar-block-layout', out / (name + '.spv')])
        assert initial == {str(p.relative_to(source)): digest(p) for p in files}, 'inputs changed while testing'
        status = 'passed'
    finally:
        (out / 'manifest.json').write_text(json.dumps({
            'status': status, 'mode': 'ASan+UBSan' if args.sanitize else 'optimized CPU controls',
            'suite': 'semantic GPU client' if args.semantic_client else 'semantic components' if args.component_io else 'user clip planes' if args.clip_state else 'line geometry' if args.line_geometry else 'point GPU client' if args.point_client else 'point states' if args.point_state else 'fixed GPU client' if args.fixed_client else 'fragment states' if args.fragment_state else 'fixed-function' if args.fixed_function else 'application shaders',
            'validation': 'Native host translation and SPIR-V validation only; not Windows/DDI/GPU/rendering/FPS acceptance',
            'leak_detection': 'disabled; unsupported by macOS ASan',
            'source_files': initial, 'compiler_build': str(build), 'compiler_options': options,
            'compiler_library_sha256': digest(build / 'libdxbc_spv.a'),
            'cxx': str(Path(shutil.which(args.cxx) or args.cxx).resolve()),
            'spirv_val_sha256': digest(args.spirv_val), 'commands': commands,
            'binaries': {p.name: digest(p) for p in sorted(out.glob('*.spv'))},
            'intermediate_ir': {p.name: digest(p) for p in sorted(out.glob('*.ir'))},
        }, indent=2) + '\n')
    print(f'{status}: {len(names)} native bytecode fixtures + bounds/identity controls; all SPIR-V binaries valid')
    return 0


if __name__ == '__main__':
    sys.exit(main())
