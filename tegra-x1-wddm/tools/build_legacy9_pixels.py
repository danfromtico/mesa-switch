#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the native legacy9 pixel client with the existing content cache/Ninja."""
import argparse
import json
from pathlib import Path
import shlex
import subprocess

from build_reuse import add_arguments, copy_if_changed, run_cached, sha, write_if_changed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--toolchain', type=Path, required=True)
    parser.add_argument('--headers', type=Path, required=True, help='Qualified SDK/WDK header directory')
    parser.add_argument('--abi', choices=['arm64', 'arm64ec', 'x64', 'x86'], required=True)
    add_arguments(parser)
    args = parser.parse_args()
    source = Path(__file__).resolve().parents[2]
    toolchain = args.toolchain.resolve()
    triple = {'arm64': 'aarch64', 'arm64ec': 'arm64ec', 'x64': 'x86_64', 'x86': 'i686'}[args.abi] + '-w64-mingw32'
    cc, cxx = (toolchain / 'bin' / (triple + suffix) for suffix in ('-clang', '-clang++'))
    resource = Path(subprocess.check_output([cc, '--print-resource-dir'], text=True).strip())
    cxx_library = Path(subprocess.check_output([cxx, '--print-file-name=libc++.a'], text=True).strip())
    if not cxx_library.is_absolute() or not cxx_library.is_file():
        parser.error('The selected compiler did not resolve its C++ runtime library')
    deps = {'cc': cc, 'cxx': cxx, 'linker': toolchain / 'bin/ld.lld',
            'clang-resource': resource, 'mingw-headers': toolchain / 'generic-w64-mingw32/include',
            'target-libraries': cxx_library.parent, 'sdk-wdk': args.headers}
    if run_cached(args, source, 'legacy9-pixels', args.abi, deps):
        return
    out = args.out.resolve()
    build = out / 'build'
    build.mkdir(parents=True, exist_ok=True)
    native = source / 'src/nouveau/tgd3d/tests/native/legacy9_pixels.cpp'
    kmt = source / 'src/nouveau/vulkan/nvkmd/windows/kmt.c'
    includes = ['-I' + str(args.headers.resolve()), '-I' + str(source / 'include/winddk'), '-I' + str(kmt.parent)]

    def command(parts):
        return shlex.join(str(p) for p in parts).replace('$', '$$')

    def path(p):
        return str(p).replace('$', '$$').replace(' ', '$ ').replace(':', '$:')

    text = ('rule cc\n  command = ' + command([cc, '-O2', '-MMD', '-MF']) + ' $out.d -c $in -o $out\n'
            '  depfile = $out.d\n  deps = gcc\n'
            'rule cxx\n  command = ' + command([cxx, '-O2', '-std=c++17', *includes, '-MMD', '-MF']) + ' $out.d -c $in -o $out\n'
            '  depfile = $out.d\n  deps = gcc\n'
            'rule link\n  command = ' + command([cxx, '-static', '-municode']) + ' $in -ladvapi32 -o $out\n'
            'build kmt.obj: cc ' + path(kmt) + '\n'
            'build pixels.obj: cxx ' + path(native) + '\n'
            'build legacy9-pixels.exe: link pixels.obj kmt.obj\n'
            'default legacy9-pixels.exe\n')
    write_if_changed(build / 'build.ninja', text)
    subprocess.run(['ninja', '-C', str(build), '-j2'], check=True)
    copy_if_changed(build / 'legacy9-pixels.exe', out / 'legacy9-pixels.exe')
    write_if_changed(out / 'manifest.json', json.dumps({
        'component': 'legacy9-pixels', 'abi': args.abi,
        'scope': 'Native legacy9 DDI client; compilation is not hardware or ordinary runtime acceptance',
        'files': {'legacy9-pixels.exe': sha(out / 'legacy9-pixels.exe')},
    }, indent=2) + '\n')


if __name__ == '__main__':
    main()
