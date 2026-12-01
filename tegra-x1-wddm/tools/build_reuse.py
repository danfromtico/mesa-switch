#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Content-checked results around the existing Meson/Ninja build recipes.

The stable work directory owns the incremental build. --out owns one run's
exports and receipts. No signature or device acceptance is inferred here.
"""
import ast
import argparse
import configparser
import datetime
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import uuid


def sha(path):
    with Path(path).open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def write_if_changed(path, data):
    path = Path(path)
    data = data.encode() if isinstance(data, str) else data
    if path.is_file() and path.read_bytes() == data:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + '.tmp-' + uuid.uuid4().hex)
    temporary.write_bytes(data)
    temporary.replace(path)


def copy_if_changed(source, destination):
    destination = Path(destination)
    if not destination.is_file() or sha(source) != sha(destination):
        write_if_changed(destination, Path(source).read_bytes())


def add_arguments(parser):
    parser.add_argument('--work-dir', type=Path,
                        help='stable incremental directory, separate from each --out')
    parser.add_argument('--force-rebuild', metavar='REASON',
                        help='clean the incremental build and record why')
    parser.add_argument('--reuse-worker', action='store_true', help=argparse.SUPPRESS)


def tree_files(root):
    """Walk installed inputs, following file symlinks but not directory cycles."""
    root = Path(root)
    if root.is_file():
        yield root.name, root
        return
    if not root.is_dir():
        raise FileNotFoundError(root)
    for directory, dirs, names in os.walk(root):
        dirs[:] = sorted(d for d in dirs if d not in ('.git', '__pycache__', '.cache'))
        for name in sorted(names):
            path = Path(directory) / name
            if path.is_file() and path.suffix != '.pyc':
                yield str(path.relative_to(root)), path


def fingerprint(paths):
    records, seen = {}, {}
    for label, root in sorted(paths.items()):
        entries = []
        for relative, path in tree_files(root):
            actual = path.resolve()
            if actual not in seen:
                seen[actual] = sha(actual)
            entries.append((relative, seen[actual]))
        records[label] = digest(entries)
    return records


def source_inputs(source):
    # HEAD and documentation are provenance, not compiler inputs. Include new
    # untracked source files as well as staged/unstaged content and deletions.
    paths = subprocess.check_output([
        'git', '-C', str(source), 'ls-files', '-co', '--exclude-standard', '-z',
        '--', 'src', 'include', 'bin', 'meson.build', 'meson.options', 'VERSION',
        'subprojects', 'tegra-x1-wddm/windows', 'tegra-x1-wddm/tools',
    ]).decode().split('\0')
    files = {}
    for name in sorted(set(paths)):
        path = source / name
        # Runtime probes include the Windows NVDEC ABI header and compile the
        # process-dump tool directly. They are outside Mesa's src/include tree.
        if name.startswith('tegra-x1-wddm/') and path.suffix not in (
                '.c', '.cc', '.cpp', '.h', '.hpp', '.inc', '.hlsl', '.glsl', '.rc'):
            continue
        if name and path.is_file() and path.suffix not in ('.md', '.rst'):
            files[name] = path
    # Meson's extracted wrap dependencies are ignored by git. Their actual
    # source must still participate, including a locally modified dependency.
    for directory in (source / 'subprojects').iterdir():
        if directory.is_dir() and directory.name not in ('packagecache', '.wraplock'):
            for relative, path in tree_files(directory):
                if path.suffix not in ('.md', '.rst', '.log', '.pyc'):
                    files['subprojects/' + directory.name + '/' + relative] = path
    return {name: sha(path) for name, path in files.items()}


def invalidate_changed_inputs(work, source, old, current):
    """Use Ninja's dependency graph even when changed content kept its mtime."""
    build = work / 'build'
    if not old or not (build / 'build.ninja').is_file():
        return []
    changed = {str((source / name).resolve()) for name in old.keys() | current.keys()
               if old.get(name) != current.get(name)}
    if not changed:
        return []
    outputs = set()
    listing = subprocess.check_output(['ninja', '-C', str(build), '-t', 'deps'], text=True)
    output = None
    for line in listing.splitlines():
        if ': #deps ' in line:
            output = line.split(': #deps ', 1)[0]
        elif output and line.startswith('    '):
            if str((build / line.strip()).resolve()) in changed:
                outputs.add(output)
    # Generated files and Rust sources can be explicit graph edges instead of
    # compiler depfile entries. Query their downstream outputs as well.
    for name in changed:
        for spelling in (os.path.relpath(name, build), name):
            result = subprocess.run(['ninja', '-C', str(build), '-t', 'query', spelling],
                                    text=True, capture_output=True)
            if result.returncode == 0 and '  outputs:\n' in result.stdout:
                outputs.update(line.strip() for line in result.stdout.split('  outputs:\n', 1)[1].splitlines())
                break
    removed = []
    for name in sorted(outputs):
        path = (build / name).resolve()
        if path.is_relative_to(build) and path.is_file():
            path.unlink()
            removed.append(name)
    return removed


def cross_inputs(path):
    config = configparser.ConfigParser(interpolation=None)
    config.read(path)
    paths = {'cross-file': Path(path)}
    for name, raw in config.items('binaries'):
        value = ast.literal_eval(raw)
        executable = value[0] if isinstance(value, list) else value
        found = shutil.which(executable)
        if found:
            tool = Path(found)
            paths['cross-' + name] = tool
            # LLVM-MinGW ships headers, CRT/import libraries and resource
            # headers together. Hash that installation, not its version label.
            if name == 'c' and 'mingw' in executable:
                paths['mingw'] = tool.absolute().parent.parent
            if name == 'rust':
                sysroot = subprocess.check_output([tool, '--print', 'sysroot'], text=True).strip()
                paths['rust-sysroot'] = Path(sysroot)
    machine = dict(config.items('host_machine'))
    return paths, machine


def tool_inputs():
    paths = {'python': Path(sys.executable), 'reuse-recipe': Path(__file__)}
    for name in ('meson', 'ninja', 'bindgen', 'mesa_clc', 'vtn_bindgen2', 'pkg-config'):
        found = shutil.which(name)
        if found:
            paths['tool-' + name] = Path(found)
    for name in ('mesonbuild', 'mako', 'yaml', 'packaging'):
        spec = importlib.util.find_spec(name)
        if spec and spec.origin:
            paths['python-' + name] = Path(spec.origin).parent
    for name in ('LIB', 'LIBCLANG_PATH', 'PKG_CONFIG_PATH', 'PKG_CONFIG_LIBDIR'):
        for index, value in enumerate(os.environ.get(name, '').split(os.pathsep)):
            if value and Path(value).exists():
                paths[f'env-{name}-{index}'] = Path(value)
    return paths


def read_json(path):
    try:
        return json.loads(Path(path).read_text())
    except (FileNotFoundError, ValueError):
        return {}


def run_cached(args, source, component, abi, dependencies):
    """Return True in the parent; the worker executes the original recipe."""
    if args.reuse_worker:
        return False
    started = time.monotonic()
    source = Path(source).resolve()
    out = args.out.resolve()
    default_root = Path(os.environ.get('XDG_CACHE_HOME', Path.home() / '.cache')) / 'mesa-switch-build'
    source_stat = source.stat()
    # A checkout rename keeps its directory identity. Explicit --work-dir is
    # also available for callers with an established cache location.
    checkout = digest([source_stat.st_dev, source_stat.st_ino])[:16]
    work = (args.work_dir or default_root / checkout / f'{component}-{abi}').resolve()
    if out == work or work in out.parents or out in work.parents:
        raise SystemExit('--out and --work-dir must be separate, non-nested directories')
    if args.force_rebuild is not None and not args.force_rebuild.strip():
        raise SystemExit('--force-rebuild requires a nonempty reason')
    work.mkdir(parents=True, exist_ok=True)
    out.mkdir(parents=True, exist_ok=True)
    with (work / '.reuse.lock').open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise SystemExit(f'Build directory is in use: {work}')
        state_file = work / '.reuse-state.json'
        previous = read_json(state_file)
        if not previous and (work / 'build').exists():
            raise SystemExit(f'Unmanaged build directory preserved: {work}; choose a new --work-dir')
        old_config = previous.get('configuration', {})
        if previous and (old_config.get('abi') != abi or old_config.get('component') != component):
            raise SystemExit('Different ABI/component: choose a separate --work-dir; existing cache preserved')
        # Preserve the worker's exact arguments except the evidence destination
        # and force/worker controls. The build directory never follows --out.
        command, options = [sys.executable, str(Path(sys.argv[0]).resolve())], []
        raw = iter(sys.argv[1:])
        for item in raw:
            if item in ('--work-dir', '--force-rebuild', '--out'):
                next(raw)
            elif any(item.startswith(key + '=') for key in ('--work-dir', '--force-rebuild', '--out')):
                continue
            else:
                options.append(item)
        command += options + ['--out', str(work), '--reuse-worker']
        deps = {**tool_inputs(), **dependencies, 'entry-recipe': Path(sys.argv[0]).resolve()}
        tool_identity = fingerprint(deps)
        environment = {name: os.environ.get(name, '') for name in (
            'CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'RUSTFLAGS', 'LIB',
            'LIBCLANG_PATH', 'BINDGEN_EXTRA_CLANG_ARGS', 'PKG_CONFIG_PATH',
            'PKG_CONFIG_LIBDIR', 'SOURCE_DATE_EPOCH')}
        # Argument order, explicit defaults and scheduling are not build inputs.
        input_options = {key: str(value) if isinstance(value, Path) else value
                         for key, value in vars(args).items()
                         if key not in ('out', 'work_dir', 'force_rebuild', 'reuse_worker',
                                        'jobs', 'package_cache_dir', 'mesa')}
        configuration = {'component': component, 'abi': abi, 'options': input_options,
                         'tools_and_dependencies': tool_identity, 'environment': environment}
        sources = source_inputs(source)
        source_id = digest(sources)
        identity = digest({'source': source_id, 'configuration': configuration})
        invalid = [name for name, expected in previous.get('artifacts', {}).items()
                   if not (work / name).is_file() or sha(work / name) != expected]
        hit = (previous.get('status') == 'success' and previous.get('identity') == identity
               and previous.get('artifacts') and not invalid and not args.force_rebuild)
        run_id = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S') + '-' + uuid.uuid4().hex[:8]
        receipt_dir = out / 'build-runs'
        receipt_dir.mkdir(exist_ok=True)
        receipt = {'identity': identity, 'source_content': source_id, 'configuration': configuration,
                   'source': str(source), 'work_dir': str(work), 'command': command,
                   'head': subprocess.check_output(['git', '-C', str(source), 'rev-parse', 'HEAD'], text=True).strip(),
                   'cache_hit': bool(hit), 'invalid_artifacts': invalid,
                   'force_rebuild_reason': args.force_rebuild, 'device_acceptance': False}
        if not hit:
            # Ninja notices missing outputs but not corruption with an unchanged
            # timestamp. Remove only the invalid products before rebuilding.
            for name in invalid:
                (work / name).unlink(missing_ok=True)
            previous_tools = previous.get('configuration', {}).get('tools_and_dependencies', {})
            compiler_inputs = lambda values: {k: v for k, v in values.items()
                                               if k not in ('entry-recipe', 'reuse-recipe')}
            incompatible = previous and (
                compiler_inputs(previous_tools) != compiler_inputs(tool_identity)
                or previous.get('configuration', {}).get('environment') != environment
                or previous.get('configuration', {}).get('abi') != abi
                or previous.get('configuration', {}).get('component') != component)
            if args.force_rebuild or incompatible:
                # Keep the directory and its Ninja dependency state; ask the
                # existing build system to clean its own generated outputs.
                if (work / 'build/build.ninja').exists():
                    subprocess.run(['ninja', '-C', str(work / 'build'), '-t', 'clean'], check=True,
                                   stdout=subprocess.DEVNULL)
                if incompatible:
                    # Meson cannot change compilers/ABI in an existing setup.
                    backup = work / ('previous-build-' + run_id)
                    if (work / 'build').exists():
                        (work / 'build').rename(backup)
                    receipt['incompatible_build_preserved'] = str(backup)
            else:
                receipt['invalidated_outputs'] = invalidate_changed_inputs(
                    work, source, previous.get('source_inputs', {}), sources)
            # Invalidate before invoking any compiler. Failure/interruption must
            # never leave a previous success eligible for a hit.
            write_if_changed(state_file, json.dumps({'status': 'building', 'identity': identity,
                             'configuration': configuration, 'source_inputs': sources}) + '\n')
            env = dict(os.environ, MESA_REUSE_INPUT_ID=identity)
            with (receipt_dir / (run_id + '.log')).open('xb') as log:
                result = subprocess.run(command, cwd=source, env=env, stdout=log, stderr=subprocess.STDOUT)
            receipt['exit_code'] = result.returncode
            receipt['log'] = str(receipt_dir / (run_id + '.log'))
            inputs_changed = digest(source_inputs(source)) != source_id or fingerprint(deps) != tool_identity
            if result.returncode or inputs_changed:
                receipt['status'] = 'failed' if result.returncode else 'inputs-changed-during-build'
                receipt['elapsed_seconds'] = time.monotonic() - started
                write_if_changed(state_file, json.dumps({'status': receipt['status'], 'identity': identity,
                                 'configuration': configuration, 'source_inputs': sources}) + '\n')
                write_if_changed(receipt_dir / (run_id + '.json'), json.dumps(receipt, indent=2) + '\n')
                raise SystemExit(f"Build not reusable: {receipt['status']}; see {receipt['log']}")
            manifest = read_json(work / 'manifest.json')
            exports = manifest.get('files', {})
            if not exports or any(not (work / name).is_file() or sha(work / name) != expected
                                  for name, expected in exports.items()):
                raise SystemExit('Worker did not produce a complete matching manifest; cache remains invalid')
            artifacts = {'manifest.json': sha(work / 'manifest.json')}
            for path in work.rglob('*'):
                relative = str(path.relative_to(work))
                if (path.is_file() and not relative.startswith('previous-build-')
                        and (path.name in exports
                             or (path.parent == work and path.suffix in ('.obj', '.ini'))
                             or (path.parent == work and path.suffix == '.json' and not path.name.startswith('.')))):
                    artifacts[relative] = sha(path)
            if not artifacts:
                raise SystemExit('Build produced no reusable artifacts')
            previous = {'status': 'success', 'identity': identity, 'configuration': configuration,
                        'artifacts': artifacts, 'source': str(source), 'source_inputs': sources}
            write_if_changed(state_file, json.dumps(previous, indent=2) + '\n')
        for name in previous['artifacts']:
            if '/' not in name:
                copy_if_changed(work / name, out / name)
        receipt.update(status='success', artifacts=previous['artifacts'], elapsed_seconds=time.monotonic() - started)
        write_if_changed(receipt_dir / (run_id + '.json'), json.dumps(receipt, indent=2) + '\n')
        write_if_changed(out / 'build-result.json', json.dumps(receipt, indent=2) + '\n')
        print(f"{'REUSED' if hit else 'BUILT'} {component}/{abi}: {receipt['elapsed_seconds']:.3f}s; {out}")
    return True
