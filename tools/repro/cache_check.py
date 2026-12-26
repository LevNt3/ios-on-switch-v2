#!/usr/bin/env python3
"""Cache check: action keys do not depend on where the checkout or the output base is.

A second worktree of this commit, built in a fresh output base against the shared caches, must execute nothing: every
action is a disk-cache hit of this checkout's build.

    bazel run //tools/repro:cache_check                    # //:boot //:gpu
    bazel run //tools/repro:cache_check -- //:kernel       # just these
    bazel run //tools/repro:cache_check -- --keep          # keep the second worktree and output base

Build the targets in this checkout first (that fills the disk cache). The check adds this commit as a temporary git
worktree, builds the same targets there in a fresh output base with a compact execution log, and lists every spawn that
was not a cache hit (mnemonic, first output). An absolute workspace or output-base path in a command line, an
environment variable or a tool's output shows up as an executed action. The working tree must be clean: the second
worktree builds the commit.
"""

import argparse
import ctypes
import os
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Iterator
from pathlib import Path

from tools.common import paths

_ZSTD_CHUNK = 128 * 1024


class _ZstdInBuffer(ctypes.Structure):
    _fields_ = [('src', ctypes.c_void_p), ('size', ctypes.c_size_t), ('pos', ctypes.c_size_t)]


class _ZstdOutBuffer(ctypes.Structure):
    _fields_ = [('dst', ctypes.c_void_p), ('size', ctypes.c_size_t), ('pos', ctypes.c_size_t)]


def _zstd_library() -> Path | None:
    env = os.environ.get('SWITCH_ZSTD_LIB')
    if env:
        resolved = paths.located(env)
        if resolved and Path(resolved).is_file():
            return Path(resolved)
    resolved = paths.located('_main/bootstrap/libzstd.dylib')
    if resolved and Path(resolved).is_file():
        return Path(resolved)
    return None


def _decompress_zstd(path: Path, library: Path | None = None) -> bytes:
    lib_path = library or _zstd_library()
    if lib_path is None:
        return subprocess.run(['zstd', '-dc', str(path)], capture_output=True, check=True).stdout
    codec = ctypes.CDLL(str(lib_path))
    codec.ZSTD_createDStream.restype = ctypes.c_void_p
    codec.ZSTD_freeDStream.argtypes = [ctypes.c_void_p]
    codec.ZSTD_freeDStream.restype = ctypes.c_size_t
    codec.ZSTD_initDStream.argtypes = [ctypes.c_void_p]
    codec.ZSTD_initDStream.restype = ctypes.c_size_t
    codec.ZSTD_decompressStream.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(_ZstdOutBuffer),
        ctypes.POINTER(_ZstdInBuffer),
    ]
    codec.ZSTD_decompressStream.restype = ctypes.c_size_t
    codec.ZSTD_isError.argtypes = [ctypes.c_size_t]
    codec.ZSTD_isError.restype = ctypes.c_uint

    dstream = codec.ZSTD_createDStream()
    if not dstream:
        raise RuntimeError('ZSTD_createDStream failed')
    try:
        rc = codec.ZSTD_initDStream(dstream)
        if codec.ZSTD_isError(rc):
            raise ValueError('ZSTD_initDStream failed')
        out_raw = ctypes.create_string_buffer(_ZSTD_CHUNK)
        out_addr = ctypes.addressof(out_raw)
        chunks: list[bytes] = []
        last_rc = 0
        with path.open('rb') as stream:
            while data := stream.read(_ZSTD_CHUNK):
                in_raw = ctypes.create_string_buffer(data, len(data))
                in_buf = _ZstdInBuffer(ctypes.addressof(in_raw), len(data), 0)
                while in_buf.pos < in_buf.size:
                    out_buf = _ZstdOutBuffer(out_addr, _ZSTD_CHUNK, 0)
                    last_rc = codec.ZSTD_decompressStream(dstream, ctypes.byref(out_buf), ctypes.byref(in_buf))
                    if codec.ZSTD_isError(last_rc):
                        raise ValueError(f'{path}: zstd decompression failed')
                    if out_buf.pos:
                        chunks.append(out_raw.raw[: out_buf.pos])
        if last_rc != 0:
            raise ValueError(f'{path}: truncated zstd stream')
        return b''.join(chunks)
    finally:
        codec.ZSTD_freeDStream(dstream)


def _read_varint(buf: memoryview, pos: int) -> tuple[int, int]:
    value = 0
    shift = 0
    while True:
        byte = buf[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        if not (byte & 0x80):
            return value, pos
        shift += 7


def _iter_fields(buf: memoryview) -> Iterator[tuple[int, int, int | memoryview]]:
    pos, end = 0, len(buf)
    while pos < end:
        tag, pos = _read_varint(buf, pos)
        field_num, wire = tag >> 3, tag & 7
        if wire == 0:
            val, pos = _read_varint(buf, pos)
            yield field_num, wire, val
        elif wire == 1:
            pos += 8
        elif wire == 2:
            size, pos = _read_varint(buf, pos)
            yield field_num, wire, buf[pos : pos + size]
            pos += size
        elif wire == 5:
            pos += 4
        else:
            raise ValueError(f'unsupported protobuf wire type {wire}')


def _first_string_field(buf: memoryview, target_field: int) -> str:
    for field_num, wire, val in _iter_fields(buf):
        if field_num == target_field and wire == 2:
            return bytes(val).decode('utf-8', errors='replace')
    return ''


def _parse_output(buf: memoryview, entry_paths: dict[int, str]) -> str:
    for field_num, wire, val in _iter_fields(buf):
        if field_num == 5 and wire == 0:
            return entry_paths.get(int(val), '')
        if field_num == 4 and wire == 2:
            return bytes(val).decode('utf-8', errors='replace')
    return ''


def _parse_spawn(buf: memoryview, entry_paths: dict[int, str]) -> dict:
    mnemonic = ''
    runner = ''
    cache_hit = False
    outputs: list[str] = []
    for field_num, wire, val in _iter_fields(buf):
        if field_num == 6 and wire == 2:
            path = _parse_output(val, entry_paths)
            if path:
                outputs.append(path)
        elif field_num == 8 and wire == 2:
            mnemonic = bytes(val).decode('utf-8', errors='replace')
        elif field_num == 11 and wire == 2:
            runner = bytes(val).decode('utf-8', errors='replace')
        elif field_num == 12 and wire == 0:
            cache_hit = bool(val)
    return {'mnemonic': mnemonic, 'runner': runner, 'cache_hit': cache_hit, 'outputs': outputs}


def spawns(log: Path, library: Path | None = None) -> Iterator[dict]:
    """Yield spawns from a Bazel --execution_log_compact_file (zstd stream of delimited ExecLogEntry protos)."""
    raw = memoryview(_decompress_zstd(Path(log), library))
    pos, end = 0, len(raw)
    entry_paths: dict[int, str] = {}
    while pos < end:
        length, pos = _read_varint(raw, pos)
        entry = raw[pos : pos + length]
        pos += length
        entry_id = 0
        entry_path: str | None = None
        spawn_buf: memoryview | None = None
        for field_num, wire, val in _iter_fields(entry):
            if field_num == 1 and wire == 0:
                entry_id = int(val)
            elif field_num in (3, 4, 5) and wire == 2:
                entry_path = _first_string_field(val, 1)
            elif field_num == 7 and wire == 2:
                spawn_buf = val
        if entry_id and entry_path is not None:
            entry_paths[entry_id] = entry_path
        if spawn_buf is not None:
            yield _parse_spawn(spawn_buf, entry_paths)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('targets', nargs='*', default=['//:boot', '//:gpu'])
    parser.add_argument('--keep', action='store_true')
    args = parser.parse_args()
    workspace = os.environ.get('BUILD_WORKSPACE_DIRECTORY') or sys.exit('run with bazel run')
    bazel = os.environ.get('BAZEL', 'bazel')
    dirty = subprocess.run(
        ['git', '-C', workspace, 'status', '--porcelain', '--untracked-files=no'],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    if dirty.strip():
        sys.exit('commit or stash first (the second worktree builds the commit):\n' + dirty)
    scratch = Path(tempfile.mkdtemp(prefix='switch-cache-check-'))
    tree, base, log = scratch / 'worktree', scratch / 'output-base', scratch / 'exec.zst'
    subprocess.run(['git', '-C', workspace, 'worktree', 'add', '--detach', str(tree), 'HEAD'], check=True)
    try:
        build = subprocess.run(
            [
                bazel,
                '--output_base=' + str(base),
                'build',
                '--experimental_convenience_symlinks=ignore',
                '--execution_log_compact_file=' + str(log),
                *args.targets,
            ],
            cwd=tree,
            capture_output=True,
            text=True,
            check=False,
        )
        for line in build.stderr.splitlines():
            if line.startswith('INFO: Elapsed') or ' processes' in line:
                print('second worktree:', line)
        if build.returncode:
            sys.exit(build.stderr[-4000:])
        executed = [
            s for s in spawns(log) if not s['cache_hit'] and s['runner'] not in ('disk cache hit', 'remote cache hit')
        ]
        print(f'{len(executed)} spawns executed in the second worktree')
        for s in executed[:40]:
            print('  {} {}'.format(s['mnemonic'], s['outputs'][0] if s['outputs'] else ''))
        if executed:
            sys.exit('action keys differ between worktrees (see above)')
    finally:
        subprocess.run([bazel, '--output_base=' + str(base), 'shutdown'], cwd=tree, capture_output=True, check=False)
        if not args.keep:
            subprocess.run(
                ['git', '-C', workspace, 'worktree', 'remove', '--force', str(tree)], capture_output=True, check=False
            )
            subprocess.run(['chmod', '-R', 'u+w', str(scratch)], capture_output=True, check=False)
            shutil.rmtree(scratch, ignore_errors=True)


if __name__ == '__main__':
    main()
