#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the production ordinary-allocation admission and NVK's view of it on the host.

Slices TgGpuDdiCreateAllocation, TgGpuDdiDestroyAllocation and their helpers from
windows/allocation.c, and buffers() plus the UMDRIVERPRIVATE reply from
windows/query.c. In the current tree it also slices StartDevice's memory-policy
helpers from windows/adapter.c (RAM, low-memory event, page-table pool and its
fallback, publication and release) and tg_kmt_query_memory plus charge_memory
from NVK's kmt_native.c. All of them are compiled with
tests/test_memory_admission.c against host substitutes for the WDK/SDK types.
StartDevice and StopDevice themselves need the WDK; only the order in which they
call those helpers is checked here.

--baseline REV builds the KMD fragments from REV and expects the fixed
"512 MiB minus scanout" rule, so the old rejection is shown, not assumed.
The current tree additionally runs --legacy-rev's UMDRIVERPRIVATE reply as an
older KMD behind the new NVK query, and compares old and new replies byte for
byte for every pre-existing reply size.
Not a Windows kernel, dxgkrnl, VidMm, residency or device test.
"""
from pathlib import Path
import argparse, io, re, subprocess, sys, tarfile

LEGACY_REV = '5b22548e3f9e6665a35d20746eb9c2fd8ce0e996'
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc', default='cc')
p.add_argument('--out', type=Path, required=True)
p.add_argument('--baseline', metavar='REV',
               help='build the KMD fragments from this revision and expect its behavior')
p.add_argument('--legacy-rev', default=LEGACY_REV,
               help='older KMD whose reply the current NVK query must tolerate')
a = p.parse_args()
here = Path(__file__).resolve().parents[1]
top = Path(subprocess.run(['git', '-C', str(here), 'rev-parse', '--show-toplevel'],
                          check=True, capture_output=True, text=True).stdout.strip())
prefix = str(here.relative_to(top))
nvk_prefix = 'src/nouveau/vulkan/nvkmd/windows'
a.out.mkdir(parents=True, exist_ok=True)


def git_has(rev):
    return subprocess.run(['git', '-C', str(top), 'cat-file', '-e', f'{rev}^{{commit}}'],
                          capture_output=True).returncode == 0


if a.baseline:
    blob = subprocess.run(['git', '-C', str(top), 'archive', a.baseline, f'{prefix}/windows',
                           f'{prefix}/platform', f'{prefix}/core', nvk_prefix],
                          check=True, capture_output=True).stdout
    dest = a.out / 'baseline-src'
    with tarfile.open(fileobj=io.BytesIO(blob)) as t:
        t.extractall(dest, filter='data')
    root, nvk = dest / prefix, dest / nvk_prefix
else:
    root, nvk = here, top / nvk_prefix


def fragment(source, begin, end, name):
    assert source.count(begin) == 1, (name, begin)
    start = source.index(begin)
    stop = source.index(end, start)
    return source[start:stop] + '\n'


def in_order(source, needles, name):
    at = 0
    for needle in needles:
        found = source.find(needle, at)
        assert found >= 0, (name, 'missing or out of order', needle)
        at = found + len(needle)


def query_case(source, name):
    return fragment(source, '    case DXGKQAITYPE_UMDRIVERPRIVATE: {',
                    '    case DXGKQAITYPE_QUERYSEGMENT4: {', name)


allocation = (root / 'windows/allocation.c').read_text()
query = (root / 'windows/query.c').read_text()
fragments = {
    'TG_ALLOCATION_FRAGMENT': fragment(allocation, 'C_ASSERT(TG_GPU_DIRECT_FLIP_SEGMENT_BYTES',
                                       'static NTSTATUS APIENTRY describe_allocation(', 'allocation.c'),
    'TG_DESTROY_FRAGMENT': fragment(allocation, 'NTSTATUS APIENTRY TgGpuDdiDestroyAllocation(',
                                    'static void close_one(', 'allocation.c'),
    'TG_BUFFERS_FRAGMENT': fragment(query, 'static NTSTATUS buffers(',
                                    '/* The registered DDI controls the reply size.', 'query.c'),
    'TG_QUERY_CASE_FRAGMENT': query_case(query, 'query.c'),
}
notes = []
if not a.baseline:
    adapter = (root / 'windows/adapter.c').read_text()
    fragments['TG_ADAPTER_POLICY_FRAGMENT'] = fragment(adapter, '/* RAM known to the memory manager',
                                                       'static BOOLEAN mapped(', 'adapter.c')
    start = fragment(adapter, 'NTSTATUS APIENTRY TgGpuDdiStartDevice(',
                     'NTSTATUS APIENTRY TgGpuDdiRemoveDevice(', 'adapter.c')
    in_order(start, ['physical=physical_memory();',
                     'status=reserve_tables(a,physical,&working_set,&low);',
                     'if(!NT_SUCCESS(status))goto fail;',
                     'status=TgGpuInitializeContextEngine(&a->Engine,dxgk,&a->Tables);',
                     'a->EngineReady=TRUE;',
                     'publish_memory_policy(&a->Engine,physical,working_set,low);low=NULL;',
                     'status=TgGpuInitializeWorkQueue(', 'fail:',
                     'if(low)ObfDereferenceObject(low);', 'cleanup=TgGpuDdiStopDevice(a);'],
             'TgGpuDdiStartDevice')
    assert start.count('TgGpuCreateTableSegment') == 0, 'StartDevice reserves tables only via reserve_tables'
    stop = fragment(adapter, 'NTSTATUS APIENTRY TgGpuDdiStopDevice(',
                    'NTSTATUS APIENTRY TgGpuDdiStartDevice(', 'adapter.c')
    in_order(stop, ['status=TgGpuStopContextEngine(&a->Engine);', 'close_memory_policy(&a->Engine);',
                    'status=TgGpuDestroyTableSegment('], 'TgGpuDdiStopDevice')
    kmt = (nvk / 'kmt_native.c').read_text()
    fragments['TG_KMT_QUERY_FRAGMENT'] = fragment(kmt, 'LONG\ntg_kmt_query_memory(',
                                                  'LONG\ntg_kmt_query_segment(', 'kmt_native.c')
    fragments['TG_KMT_CHARGE_FRAGMENT'] = fragment(kmt, 'static bool\ncharge_memory(',
                                                   'static LONG\nmake_resident(', 'kmt_native.c')
    if git_has(a.legacy_rev):
        legacy = subprocess.run(['git', '-C', str(top), 'show', f'{a.legacy_rev}:{prefix}/windows/query.c'],
                                check=True, capture_output=True, text=True).stdout
        fragments['TG_LEGACY_QUERY_CASE_FRAGMENT'] = query_case(legacy, f'{a.legacy_rev}:query.c')
    else:
        notes.append(f'SKIP older-KMD reply: revision {a.legacy_rev} is not in this checkout')

# Segment numbers and sizes follow the real headers, not copies.
constants = []
for name, header in (('table_segment.h', r'#define (TG_GPU_(?:PAGING_APERTURE|SCANOUT|DIRECT_FLIP)_\w+) .+'),
                     ('allocation.h', r'#define (TG_GPU_EXPLICIT_TABLE_SEGMENT) .+'),
                     ('adapter.h', r'#define (TG_GPU_ADAPTER_TABLE_BYTES) .+')):
    text = (root / 'windows' / name).read_text()
    found = [m.group(0) for m in re.finditer(header, text)]
    assert found, (name, header)
    constants += found
(a.out / 'segment_constants.h').write_text('\n'.join(constants) + '\n')

defines = []
for macro, text in fragments.items():
    path = a.out / (macro.lower() + '.inc')
    path.write_text(text)
    defines.append(f'-D{macro}="{path.resolve()}"')
if a.baseline:
    defines.append('-DTG_EXPECT_BASELINE=1')
exe = a.out / 'test-memory-admission'
cmd = [a.cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
       '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
       f'-I{a.out}', f'-I{root / "windows"}', f'-I{root / "platform"}', f'-I{nvk}', *defines,
       str(here / 'tests/test_memory_admission.c'), '-o', str(exe)]
subprocess.run(cmd, check=True)
for note in notes:
    print(note)
r = subprocess.run([str(exe.resolve())], text=True, capture_output=True, timeout=300)
sys.stdout.write(r.stdout)
sys.stderr.write(r.stderr)
sys.exit(r.returncode)
