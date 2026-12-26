"""Binary trace codecs, decmpfs header parsing, locality metrics, and mockable macOS APFS ops for linearize.py."""

import ctypes
import errno
import fcntl
import os
import struct
import sys
import uuid
from collections.abc import Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import NamedTuple

from tools.install import extents as extent_ranges, host

PREFETCH_V2_MAGIC, PREFETCH_V3_MAGIC = b'SWCHPF02', b'SWCHPF03'
PREFETCH_VERSION, PREFETCH_CRYPTEX_COUNT, PREFETCH_VOLUME_COUNT = 3, 2, 4
PREFETCH_LIST_PAGE, PREFETCH_MAX_RUN_LIMIT, PREFETCH_MAX_RUNS = 4096, 128, 1 << 18
VOL_SYSTEM_CRYPTEX, VOL_APP_CRYPTEX, VOL_ROOT, VOL_DATA = 0, 1, 2, 3

PREFETCH_HEADER_STRUCT = struct.Struct('<8sIIQQqqQQqq16s16sIIQ')
PREFETCH_RUN_STRUCT = struct.Struct('<QQqqIHBB')

F_PREALLOCATE, F_ALLOCATECONTIG, F_ALLOCATEALL, F_PEOFPOSMODE, F_LOG2PHYS_EXT = 42, 0x2, 0x4, 3, 65
FSTORE_STRUCT = struct.Struct('<Iiqqq')
LOG2PHYS_STRUCT = struct.Struct('<Iqq')  # #pragma pack(4) in <sys/fcntl.h>

UF_IMMUTABLE, UF_APPEND, UF_COMPRESSED = 0x2, 0x4, 0x20
SF_IMMUTABLE, SF_APPEND, SF_RESTRICTED, SF_NOUNLINK, SF_DATALESS = 0x20000, 0x40000, 0x80000, 0x100000, 0x40000000
SKIP_FILE_FLAGS = UF_IMMUTABLE | UF_APPEND | SF_IMMUTABLE | SF_APPEND | SF_RESTRICTED | SF_NOUNLINK | SF_DATALESS

XATTR_NOFOLLOW, XATTR_SHOWCOMPRESSION = 0x1, 0x20
DECMPFS_XATTR, RESOURCE_FORK_XATTR, DECMPFS_MAGIC = 'com.apple.decmpfs', 'com.apple.ResourceFork', 0x636D7066
DECMPFS_HEADER_STRUCT = struct.Struct('<IIQ')
CMP_TYPE_INLINE_RAW, CMP_TYPE_ZLIB_XATTR, CMP_TYPE_ZLIB_RSRC = 1, 3, 4
CMP_TYPE_LZVN_XATTR, CMP_TYPE_LZVN_RSRC, CMP_TYPE_LZFSE_XATTR, CMP_TYPE_LZFSE_RSRC = 7, 8, 11, 12
SLOW_ZLIB_TYPES = frozenset({CMP_TYPE_ZLIB_XATTR, CMP_TYPE_ZLIB_RSRC})
DATALESS_TYPES = frozenset({0x80000001, 0x80000002})

ATTR_BIT_MAP_COUNT, ATTR_CMN_RETURNED_ATTRS, ATTR_VOL_CAPABILITIES, ATTR_VOL_INFO = 5, 0x80000000, 0x20000, 0x80000000
ATTR_CMNEXT_EXT_FLAGS, FSOPT_NOFOLLOW, FSOPT_ATTR_CMN_EXTENDED = 0x200, 0x1, 0x20
VOL_CAP_FMT_SEALED, EF_CLONE_MASK = 0x02000000, 0x1 | 0x40
ATTRLIST_STRUCT = struct.Struct('<HHIIIII')
EXT_FLAGS_REPLY_STRUCT = struct.Struct('<I5IQ')
VOL_CAPS_REPLY_STRUCT = struct.Struct('<I5I8I')

AU_BYTES, MERGE_GAP_BYTES = 32 << 20, 32 << 10
DEFAULT_SEEK_MS, DEFAULT_READ_US_PER_KIB, DEFAULT_ZLIB_INFLATE_US_PER_KIB = 0.58, 5.5, 18.0


class LinearizeError(host.HostError):
    pass


class ImageKey(NamedTuple):
    size_bytes: int
    file_id: int
    mtime_sec: int
    mtime_nsec: int


class PrefetchRun(NamedTuple):
    file_id: int
    file_size: int
    mtime_sec: int
    mtime_nsec: int
    page: int
    pages: int
    when: int
    volume: int


class PrefetchTrace(NamedTuple):
    version: int
    images: tuple[ImageKey, ImageKey]
    root_uuid: uuid.UUID
    data_uuid: uuid.UUID
    files: int
    runs: tuple[PrefetchRun, ...]


class DecmpfsHeader(NamedTuple):
    magic: int
    compression_type: int
    uncompressed_size: int


class Extent(NamedTuple):
    file_offset: int
    phys_offset: int
    length: int


@dataclass(frozen=True)
class SdTimingModel:
    seek_ms: float = DEFAULT_SEEK_MS
    read_us_per_kib: float = DEFAULT_READ_US_PER_KIB
    zlib_inflate_us_per_kib: float = DEFAULT_ZLIB_INFLATE_US_PER_KIB
    au_bytes: int = AU_BYTES
    merge_gap_bytes: int = MERGE_GAP_BYTES


@dataclass(frozen=True)
class LocalityMetrics:
    files_measured: int = 0
    total_bytes: int = 0
    total_extents: int = 0
    fragmented_files: int = 0
    lba_span_bytes: int = 0
    discontinuities: int = 0
    backward_seeks: int = 0
    au_spans: int = 0
    au_crossings: int = 0
    estimated_seek_ms: float = 0.0
    estimated_transfer_ms: float = 0.0
    estimated_inflate_ms: float = 0.0
    estimated_total_ms: float = 0.0


def parse_prefetch_trace(raw: bytes) -> PrefetchTrace:
    """Decode an SWCHPF03 .boot-prefetch or .user-prefetch binary trace (kernel/switch/vm/prefetch_list.h)."""
    if len(raw) >= 8 and raw[:8] == PREFETCH_V2_MAGIC:
        raise LinearizeError('unsupported SWCHPF02 prefetch trace format')
    if len(raw) < PREFETCH_HEADER_STRUCT.size:
        raise LinearizeError('prefetch trace too short')
    fields = PREFETCH_HEADER_STRUCT.unpack_from(raw, 0)
    magic, version, header_bytes = fields[0], fields[1], fields[2]
    if magic != PREFETCH_V3_MAGIC:
        raise LinearizeError(f'not an SWCHPF03 prefetch trace (magic {magic!r})')
    if version != PREFETCH_VERSION or header_bytes != PREFETCH_HEADER_STRUCT.size:
        raise LinearizeError(f'unsupported SWCHPF03 version {version} (header {header_bytes} bytes)')
    run_count, file_count = fields[13], fields[14]
    if run_count == 0 or run_count > PREFETCH_MAX_RUNS:
        raise LinearizeError(f'invalid prefetch run count {run_count}')
    want = PREFETCH_HEADER_STRUCT.size + run_count * PREFETCH_RUN_STRUCT.size
    if len(raw) != want:
        raise LinearizeError(f'torn prefetch trace: {len(raw)} bytes, expected {want}')
    runs = _unpack_prefetch_runs(raw, run_count)
    images = (ImageKey(*fields[3:7]), ImageKey(*fields[7:11]))
    return PrefetchTrace(version, images, uuid.UUID(bytes=fields[11]), uuid.UUID(bytes=fields[12]), file_count, runs)


def _unpack_prefetch_runs(raw: bytes, count: int) -> tuple[PrefetchRun, ...]:
    runs: list[PrefetchRun] = []
    offset = PREFETCH_HEADER_STRUCT.size
    for index in range(count):
        run = PrefetchRun(*PREFETCH_RUN_STRUCT.unpack_from(raw, offset + index * PREFETCH_RUN_STRUCT.size))
        if (
            run.volume >= PREFETCH_VOLUME_COUNT
            or run.file_id == 0
            or run.file_size == 0
            or run.pages == 0
            or run.pages > PREFETCH_MAX_RUN_LIMIT
        ):
            raise LinearizeError(f'invalid prefetch run at index {index}')
        runs.append(run)
    return tuple(runs)


def load_prefetch_trace(path: Path) -> PrefetchTrace:
    try:
        return parse_prefetch_trace(Path(path).read_bytes())
    except OSError as error:
        raise LinearizeError(f'cannot read prefetch trace {path}: {error}') from error


def encode_prefetch_trace(trace: PrefetchTrace) -> bytes:
    """Serialize a PrefetchTrace into the kernel's SWCHPF03 binary format."""
    if not trace.runs or len(trace.runs) > PREFETCH_MAX_RUNS:
        raise LinearizeError(f'invalid prefetch run count {len(trace.runs)}')
    header = PREFETCH_HEADER_STRUCT.pack(
        PREFETCH_V3_MAGIC,
        PREFETCH_VERSION,
        PREFETCH_HEADER_STRUCT.size,
        *trace.images[0],
        *trace.images[1],
        trace.root_uuid.bytes,
        trace.data_uuid.bytes,
        len(trace.runs),
        trace.files,
        0,
    )
    return header + b''.join(PREFETCH_RUN_STRUCT.pack(*run) for run in trace.runs)


def parse_decmpfs_header(raw: bytes) -> DecmpfsHeader | None:
    if len(raw) < DECMPFS_HEADER_STRUCT.size:
        return None
    magic, cmp_type, uncompressed_size = DECMPFS_HEADER_STRUCT.unpack_from(raw, 0)
    return DecmpfsHeader(magic, cmp_type, uncompressed_size) if magic == DECMPFS_MAGIC else None


def zlib_inflate_us(header: DecmpfsHeader, timing: SdTimingModel) -> float:
    rsrc_seek_us = timing.seek_ms * 1000.0 if header.compression_type == CMP_TYPE_ZLIB_RSRC else 0.0
    return (header.uncompressed_size / 1024.0) * timing.zlib_inflate_us_per_kib + rsrc_seek_us


def write_all(fd: int, data: bytes) -> None:
    view = memoryview(data)
    while view:
        written = os.write(fd, view)
        if written <= 0:
            raise OSError('short write')
        view = view[written:]


@dataclass
class _LocalityAcc:
    files_measured: int = 0
    total_bytes: int = 0
    total_extents: int = 0
    fragmented_files: int = 0
    min_phys: int | None = None
    max_end: int = 0
    discontinuities: int = 0
    backward_seeks: int = 0
    au_crossings: int = 0
    inflate_us: float = 0.0
    prev_end: int | None = None
    aus: set[int] = field(default_factory=set)

    def add_extent(self, ext: Extent, timing: SdTimingModel) -> None:
        end = ext.phys_offset + ext.length
        self.total_bytes += ext.length
        self.min_phys = ext.phys_offset if self.min_phys is None else min(self.min_phys, ext.phys_offset)
        self.max_end = max(self.max_end, end)
        start_au, end_au = ext.phys_offset // timing.au_bytes, (end - 1) // timing.au_bytes
        self.aus.update(range(start_au, end_au + 1))
        if end_au > start_au:
            self.au_crossings += 1
        if self.prev_end is not None:
            gap = ext.phys_offset - self.prev_end
            if gap < 0:
                self.discontinuities += 1
                self.backward_seeks += 1
            elif gap > timing.merge_gap_bytes:
                self.discontinuities += 1
        self.prev_end = end


def compute_locality(
    file_data: Sequence[tuple[Sequence[Extent], float]],
    timing: SdTimingModel | None = None,
) -> LocalityMetrics:
    """Compute physical extent count, LBA span, AU locality, and estimated SD read/seek/inflate time."""
    model = timing or SdTimingModel()
    acc = _LocalityAcc()
    for extents, file_inflate_us in file_data:
        acc.inflate_us += file_inflate_us
        if not extents:
            continue
        acc.files_measured += 1
        acc.total_extents += len(extents)
        if len(extents) > 1:
            acc.fragmented_files += 1
        for ext in extents:
            acc.add_extent(ext, model)
    span = max(0, acc.max_end - (acc.min_phys or 0)) if acc.files_measured else 0
    seek_ms = acc.discontinuities * model.seek_ms
    transfer_ms = (acc.total_bytes / 1024.0) * model.read_us_per_kib / 1000.0
    inflate_ms = acc.inflate_us / 1000.0
    return LocalityMetrics(
        acc.files_measured,
        acc.total_bytes,
        acc.total_extents,
        acc.fragmented_files,
        span,
        acc.discontinuities,
        acc.backward_seeks,
        len(acc.aus),
        acc.au_crossings,
        seek_ms,
        transfer_ms,
        inflate_ms,
        seek_ms + transfer_ms + inflate_ms,
    )


def _make_darwin_libc() -> ctypes.CDLL | None:
    if sys.platform != 'darwin':
        return None
    libc = ctypes.CDLL(None, use_errno=True)
    c_str, c_vp, c_sz, c_u32, c_i = ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_int
    libc.listxattr.argtypes, libc.listxattr.restype = [c_str, c_str, c_sz, c_i], ctypes.c_ssize_t
    libc.getxattr.argtypes, libc.getxattr.restype = [c_str, c_str, c_vp, c_sz, c_u32, c_i], ctypes.c_ssize_t
    libc.setxattr.argtypes, libc.setxattr.restype = [c_str, c_str, c_vp, c_sz, c_u32, c_i], c_i
    libc.getattrlist.argtypes, libc.getattrlist.restype = [c_str, c_vp, c_vp, c_sz, ctypes.c_uint], c_i
    return libc


_LIBC = _make_darwin_libc()


class FsOps:
    """Host filesystem operations abstracted so macOS APFS ioctls and xattrs stay mockable in unit tests."""

    def is_read_only(self, root: Path) -> bool:
        try:
            vfs = os.statvfs(root)
        except OSError:
            return True
        return bool(vfs.f_flag & getattr(os, 'ST_RDONLY', 1)) or not os.access(root, os.W_OK) or self.is_sealed(root)

    def is_sealed(self, root: Path) -> bool:
        if _LIBC is None:
            return False
        vol_attr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES
        req = ATTRLIST_STRUCT.pack(ATTR_BIT_MAP_COUNT, 0, ATTR_CMN_RETURNED_ATTRS, vol_attr, 0, 0, 0)
        buf = ctypes.create_string_buffer(VOL_CAPS_REPLY_STRUCT.size)
        if _LIBC.getattrlist(os.fsencode(root), req, buf, len(buf), FSOPT_NOFOLLOW) != 0:
            return False
        out = VOL_CAPS_REPLY_STRUCT.unpack_from(buf.raw, 0)
        return bool(
            (out[2] & ATTR_VOL_CAPABILITIES) and (out[10] & VOL_CAP_FMT_SEALED) and (out[6] & VOL_CAP_FMT_SEALED)
        )

    def stat_meta(self, path: Path) -> tuple[os.stat_result, int, int]:
        info = os.lstat(path)
        return info, getattr(info, 'st_flags', 0), info.st_blocks * 512

    def is_clone(self, path: Path) -> bool:
        if _LIBC is None:
            return False
        req = ATTRLIST_STRUCT.pack(ATTR_BIT_MAP_COUNT, 0, ATTR_CMN_RETURNED_ATTRS, 0, 0, 0, ATTR_CMNEXT_EXT_FLAGS)
        buf = ctypes.create_string_buffer(EXT_FLAGS_REPLY_STRUCT.size)
        if _LIBC.getattrlist(os.fsencode(path), req, buf, len(buf), FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED) != 0:
            return False
        out = EXT_FLAGS_REPLY_STRUCT.unpack_from(buf.raw, 0)
        return bool((out[5] & ATTR_CMNEXT_EXT_FLAGS) and (out[6] & EF_CLONE_MASK))

    def preallocate(self, fd: int, length: int) -> bool:
        if sys.platform != 'darwin' or length <= 0:
            return False
        aligned = ((length + PREFETCH_LIST_PAGE - 1) // PREFETCH_LIST_PAGE) * PREFETCH_LIST_PAGE
        for alloc_flags in (F_ALLOCATECONTIG | F_ALLOCATEALL, F_ALLOCATEALL):
            try:
                fcntl.fcntl(fd, F_PREALLOCATE, FSTORE_STRUCT.pack(alloc_flags, F_PEOFPOSMODE, 0, aligned, 0))
            except OSError as error:
                if error.errno in (errno.ENOSPC, errno.EINVAL, errno.ENOTSUP, errno.EOPNOTSUPP):
                    continue
                return False
            else:
                return True
        return False

    def file_extents(self, path: Path, size: int) -> list[Extent]:
        if sys.platform != 'darwin' or size <= 0:
            return []
        try:
            fd = os.open(path, os.O_RDONLY | getattr(os, 'O_NOFOLLOW', 0))
        except OSError:
            return []
        try:
            ranges = extent_ranges.data_ranges(fd, 0, size, PREFETCH_LIST_PAGE)
            if not ranges and os.fstat(fd).st_blocks > 0:
                ranges = [(0, size)]
            return _query_log2phys(fd, ranges, size)
        finally:
            os.close(fd)

    def list_xattrs(self, path: Path) -> list[str]:
        if _LIBC is None:
            return []
        encoded = os.fsencode(path)
        size = _LIBC.listxattr(encoded, None, 0, XATTR_NOFOLLOW)
        if size <= 0:
            return []
        buf = ctypes.create_string_buffer(size)
        got = _LIBC.listxattr(encoded, buf, size, XATTR_NOFOLLOW)
        return [n.decode('utf-8', 'surrogateescape') for n in buf.raw[: max(0, got)].split(b'\0') if n]

    def get_xattr(self, path: Path, name: str, *, show_compression: bool = False) -> bytes | None:
        if _LIBC is None:
            return None
        encoded, attr = os.fsencode(path), os.fsencode(name)
        options = XATTR_NOFOLLOW | (XATTR_SHOWCOMPRESSION if show_compression else 0)
        size = _LIBC.getxattr(encoded, attr, None, 0, 0, options)
        if size <= 0:
            return b'' if size == 0 else None
        buf = ctypes.create_string_buffer(size)
        got = _LIBC.getxattr(encoded, attr, buf, size, 0, options)
        return buf.raw[:got] if got >= 0 else None

    def set_xattr(self, path: Path, name: str, value: bytes) -> None:
        if _LIBC is None:
            return
        if _LIBC.setxattr(os.fsencode(path), os.fsencode(name), value, len(value), 0, XATTR_NOFOLLOW) != 0:
            err = ctypes.get_errno()
            raise OSError(err, os.strerror(err), str(path))

    def get_decmpfs_header(self, path: Path) -> DecmpfsHeader | None:
        raw = self.get_xattr(path, DECMPFS_XATTR, show_compression=True)
        return parse_decmpfs_header(raw) if raw is not None else None

    def set_flags(self, path: Path, flags: int) -> None:
        if hasattr(os, 'lchflags'):
            os.lchflags(path, flags)


def _query_log2phys(fd: int, ranges: list[tuple[int, int]], size: int) -> list[Extent]:
    extents: list[Extent] = []
    for start, end in ranges:
        pos, limit = start, min(end, size)
        while pos < limit:
            try:
                reply = fcntl.fcntl(fd, F_LOG2PHYS_EXT, LOG2PHYS_STRUCT.pack(0, limit - pos, pos))
            except OSError:
                return extents
            _, contig, dev_offset = LOG2PHYS_STRUCT.unpack(reply)
            if contig <= 0:
                break
            step = min(contig, limit - pos)
            if dev_offset >= 0:
                _append_extent(extents, Extent(pos, dev_offset, step))
            pos += step
    return extents


def _append_extent(extents: list[Extent], ext: Extent) -> None:
    if (
        extents
        and extents[-1].phys_offset + extents[-1].length == ext.phys_offset
        and extents[-1].file_offset + extents[-1].length == ext.file_offset
    ):
        prev = extents[-1]
        extents[-1] = Extent(prev.file_offset, prev.phys_offset, prev.length + ext.length)
    else:
        extents.append(ext)
