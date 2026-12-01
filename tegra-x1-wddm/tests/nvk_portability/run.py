#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Local CPU controls; no driver, device, registry, network or GPU access.

Queue and memstream include the complete production translation units. Other
controls compile verbatim production functions against fault-injecting API
substitutes. The manifest identifies every extracted function and source hash.
This is not execution of the Windows PE binaries or hardware qualification.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]


def digest(data):
    return hashlib.sha256(data).hexdigest()


def function(source, name):
    matches = re.finditer(r'(?m)^(?:[\w* ]+\s+)?' + re.escape(name) + r'\(', source)
    match = next((m for m in matches if ';' not in source[m.end():source.index('{', m.end())]), None)
    if not match:
        raise ValueError(f'Function not found: {name}')
    start = match.start()
    if source[start:match.end()].startswith(name):
        start = source.rfind('\n', 0, start - 1) + 1
    brace = source.index('{', match.end())
    depth = 0
    tokens = r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"|\x27(?:\\.|[^\x27\\])*\x27|[{}]'
    for token in re.finditer(tokens, source[brace:]):
        if token.group() == '{':
            depth += 1
        elif token.group() == '}':
            depth -= 1
            if not depth:
                end = brace + token.end()
                return source[start:end], source.count('\n', 0, start) + 1
    raise ValueError(f'Unclosed function: {name}')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--out', type=Path, required=True)
    p.add_argument('--groups', nargs='+', default=['memstream', 'queue', 'specialization', 'meta', 'meta_race', 'thread', 'wsi', 'win32', 'cache'])
    p.add_argument('--sanitizer', choices=['none', 'address', 'thread'], default='none')
    p.add_argument('--cc', default='/usr/bin/clang')
    p.add_argument('--cxx', default='/usr/bin/clang++')
    a = p.parse_args()
    out = a.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    manifest = {'host': platform.platform(), 'machine': platform.machine(),
                'boundary': 'local macOS ARM64 CPU control; API substitutes or verbatim production functions; no Windows PE, WDDM, GPU or device execution',
                'sanitizer': a.sanitizer,
                'device_access': False, 'windows_pe_executed': False,
                'source_head': subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip(),
                'tracked_diff_sha256': digest(subprocess.check_output(['git', 'diff', '--binary', 'HEAD'], cwd=ROOT)),
                'inputs': {}, 'functions': [], 'commands': []}

    def record(path):
        manifest['inputs'][str(path.relative_to(ROOT))] = digest(path.read_bytes())

    def expand(match):
        path, name = match.group(1), match.group(2)
        file = ROOT / path
        record(file)
        text, line = function(file.read_text(), name)
        manifest['functions'].append({'path': path, 'name': name, 'line': line,
                                      'sha256': digest(text.encode())})
        return f'\n#line {line} "{file}"\n{text}\n'

    env = os.environ.copy()
    if a.sanitizer == 'address':
        env['ASAN_OPTIONS'] = 'detect_leaks=0:halt_on_error=1' if platform.system() == 'Darwin' else 'detect_leaks=1:halt_on_error=1'
    if a.sanitizer == 'thread':
        env['TSAN_OPTIONS'] = 'halt_on_error=1'

    def run(label, cmd):
        try:
            result = subprocess.run(list(map(str, cmd)), cwd=out, env=env, text=True,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
            rc, output = result.returncode, result.stdout
        except subprocess.TimeoutExpired as e:
            rc, output = 124, e.stdout or b''
            if isinstance(output, bytes):
                output = output.decode(errors='replace')
            output += '\nTIMEOUT\n'
        log = out / (label + '.log')
        log.write_text(output)
        manifest['commands'].append({'label': label, 'argv': list(map(str, cmd)),
                                     'exit_code': rc, 'log': str(log), 'sha256': digest(log.read_bytes())})
        print(label, 'exit', rc, flush=True)
        if output:
            print(output[-5000:], flush=True)
        if rc:
            raise RuntimeError(f'{label} failed; {log}')

    try:
        record(Path(__file__).resolve())
        for group in a.groups:
            cpp = group in ('wsi', 'win32')
            fixture = HERE / (group + ('.cpp' if cpp else '.c'))
            record(fixture)
            text = re.sub(r'/\* @source ([\w/.-]+):([\w]+) \*/', expand, fixture.read_text())
            text = text.replace('@ROOT@', str(ROOT))
            generated = out / fixture.name
            generated.write_text(text)
            flags = ['-std=c++17' if cpp else '-std=c11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                     '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-missing-field-initializers',
                     '-I' + str(ROOT / 'src'), '-I' + str(ROOT / 'include')]
            support = []
            if group == 'thread':
                flags += ['-pthread']
            elif group == 'meta_race':
                flags += ['-DHAVE_PTHREAD', '-DHAVE_STRUCT_TIMESPEC', '-DUSE_GCC_ATOMIC_BUILTINS',
                          '-DHAVE_FUNC_ATTRIBUTE_UNUSED', '-D_GNU_SOURCE', '-pthread']
                support = [ROOT / s for s in ['src/util/hash_table.c', 'src/util/ralloc.c']]
                for file in support:
                    record(file)
            elif group != 'queue':
                flags += ['-I' + str(HERE / 'stubs')]
            else:
                flags += ['-DHAVE_PTHREAD', '-DHAVE_STRUCT_TIMESPEC', '-DUSE_GCC_ATOMIC_BUILTINS',
                          '-DHAVE_FUNC_ATTRIBUTE_UNUSED', '-D_GNU_SOURCE', '-pthread',
                          '-Wno-sign-compare']
                support = [ROOT / s for s in ['src/util/u_thread.c', 'src/util/cnd_monotonic.c', 'src/util/os_time.c',
                           'src/util/u_call_once.c', 'src/c11/impl/threads_posix.c', 'src/c11/impl/time.c']]
                for file in support:
                    record(file)
                record(ROOT / 'src/util/u_queue.c')
                record(ROOT / 'src/util/u_queue.h')
            if group == 'meta':
                flags += ['-DHAVE_PTHREAD', '-DHAVE_STRUCT_TIMESPEC', '-DUSE_GCC_ATOMIC_BUILTINS',
                          '-DHAVE_FUNC_ATTRIBUTE_UNUSED', '-D_GNU_SOURCE', '-pthread']
                support = [ROOT / s for s in ['src/util/u_dynarray.c', 'src/util/ralloc.c']]
                for file in support:
                    record(file)
            if group == 'memstream':
                record(ROOT / 'src/util/memstream.c')
                record(ROOT / 'src/util/memstream.h')
            if group == 'win32':
                record(ROOT / 'src/util/u_win32_error.h')
                # This fixture combines verbatim C KMT and C++ UMD functions.
                flags += ['-Wno-c99-designator']
            record(HERE / 'stubs/windows.h')
            if a.sanitizer == 'address':
                flags += ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
            elif a.sanitizer == 'thread':
                flags += ['-O1', '-fsanitize=thread', '-fno-omit-frame-pointer', '-DTHREAD_SANITIZER=1']
            binary = out / group
            run(group + '-build', [a.cxx if cpp else a.cc, *flags, generated, *support, '-o', binary])
            run(group + '-run', [binary])
        manifest['passed'] = True
    finally:
        (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')


if __name__ == '__main__':
    main()
