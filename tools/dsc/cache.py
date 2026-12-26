"""Read-only mmap reader for an Apple arm64e dyld_shared_cache and its subcaches.

Maps all subcache files without writing any sidecar index onto a read-only mounted cryptex DMG, decodes arm64e chained
shared-cache pointers, walks Mach-O segments/sections, and parses ObjC classes (including iOS 16+/27 small relative
method lists and ivar layouts).
"""

from __future__ import annotations

import bisect
import contextlib
import glob
import mmap
import os
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path

DSC_MAGIC = b'dyld_v1'
MH_MAGIC_64 = 0xFEEDFACF
LC_SEGMENT_64 = 0x19
SMALL_METHOD_FLAG = 0x80000000
DIRECT_SEL_FLAG = 0x40000000
RELATIVE_DIRECT_SEL_FLAG = 0x20000000


@dataclass(frozen=True)
class Mapping:
    start: int
    end: int
    file_offset: int
    mm: mmap.mmap
    filename: str


@dataclass(frozen=True)
class Section:
    segment: str
    section: str
    addr: int
    size: int


@dataclass(frozen=True)
class IvarInfo:
    name: str
    type_enc: str
    offset: int
    size: int


@dataclass(frozen=True)
class MethodInfo:
    name: str
    types: str
    imp: int
    is_class: bool = False


@dataclass
class ClassInfo:
    name: str
    va: int
    super_va: int
    super_name: str
    instance_size: int
    ivars: list[IvarInfo] = field(default_factory=list)
    methods: list[MethodInfo] = field(default_factory=list)
    class_methods: list[MethodInfo] = field(default_factory=list)


def discover_dsc(build: str = '') -> tuple[Path, str]:
    """Find a mounted dyld_shared_cache_arm64e under /Volumes and infer its IPSW build ID if omitted."""
    pattern = '/Volumes/*SystemCryptex*/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e'
    candidates = sorted(Path(p) for p in glob.glob(pattern) if Path(p).is_file())
    if build:
        for c in candidates:
            if build.upper() in str(c).upper():
                return c, build
    if not candidates:
        raise FileNotFoundError('no mounted SystemCryptex dyld_shared_cache_arm64e found under /Volumes; pass --dsc')
    chosen = candidates[0]
    m = re.search(r'([0-9]{2}[A-Z][0-9]{2,4}[a-z]?)', str(chosen))
    return chosen, build or (m.group(1) if m else '')


def _adrp_page(va: int, word: int) -> int:
    imm = (((word >> 5) & 0x7FFFF) << 2) | ((word >> 29) & 3)
    if imm & (1 << 20):
        imm -= 1 << 21
    return (va & ~0xFFF) + (imm << 12)


class DscCache:
    """Memory-mapped dyld_shared_cache supporting fast VA reads, Mach-O inspection, and ObjC metadata decoding."""

    def __init__(self, primary: Path):
        self.primary = primary
        self._files: list[object] = []
        self.mappings: list[Mapping] = []
        self._starts: list[int] = []
        self.images: dict[str, int] = {}
        self.images_by_name: dict[str, list[tuple[str, int]]] = {}
        self.base_va: int = 0
        self.sel_base: int = 0
        self._load_mappings()
        self._load_header_metadata()

    def close(self) -> None:
        for m in self.mappings:
            with contextlib.suppress(BufferError):
                m.mm.close()
        for f in self._files:
            f.close()  # type: ignore[attr-defined]
        self.mappings.clear()
        self._files.clear()

    def _map_subcache(self, path: str) -> None:
        f = open(path, 'rb')  # noqa: SIM115  kept open for mmap lifetime
        head = f.read(64)
        if not head.startswith(DSC_MAGIC):
            f.close()
            return
        self._files.append(f)
        moff, mcnt = struct.unpack_from('<II', head, 16)
        mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
        fname = os.path.basename(path)
        for i in range(mcnt):
            if moff + (i + 1) * 32 > len(mm):
                break
            addr, size, foff, _, _ = struct.unpack_from('<QQQII', mm, moff + i * 32)
            if size and foff + size <= len(mm):
                self.mappings.append(Mapping(addr, addr + size, foff, mm, fname))

    def _load_mappings(self) -> None:
        for p in sorted(glob.glob(str(self.primary) + '*')):
            if os.path.isfile(p) and not p.endswith('.map'):
                self._map_subcache(p)
        self.mappings.sort(key=lambda m: m.start)
        self._starts = [m.start for m in self.mappings]
        if not self.mappings:
            raise ValueError(f'no valid dyld_v1 mappings found at {self.primary}')
        self.base_va = self.mappings[0].start

    def _load_header_metadata(self) -> None:
        with self.primary.open('rb') as f:
            mm0 = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            try:
                ioff_old, icnt_old = struct.unpack_from('<II', mm0, 24)
                ioff, icnt = struct.unpack_from('<II', mm0, 0x1C0)
                if icnt == 0 and icnt_old > 0:
                    ioff, icnt = ioff_old, icnt_old
                for i in range(icnt):
                    addr, _, _, poff, _ = struct.unpack_from('<QQQII', mm0, ioff + i * 32)
                    end = mm0.find(b'\0', poff)
                    if end >= 0:
                        path = mm0[poff:end].decode('utf-8', 'replace')
                        self.images[path] = addr
                        self.images_by_name.setdefault(path.rsplit('/', 1)[-1], []).append((path, addr))
                if len(mm0) >= 0x1E0 and (objc_opts_off := struct.unpack_from('<Q', mm0, 0x1D0)[0]):
                    self._load_objc_opts(self.base_va + objc_opts_off)
            finally:
                mm0.close()

    def _load_objc_opts(self, opts_va: int) -> None:
        raw = self.read(opts_va, 0x40)
        if not raw or len(raw) < 0x38:
            return
        version = struct.unpack_from('<I', raw, 0)[0]
        field_off = 0x30 if version >= 2 else (0x20 if version == 1 else 0)
        if field_off and (sel_off := struct.unpack_from('<Q', raw, field_off)[0]):
            self.sel_base = self.base_va + sel_off

    def read(self, va: int, size: int) -> bytes | None:
        if size <= 0 or va <= 0:
            return None
        i = bisect.bisect_right(self._starts, va) - 1
        if i < 0:
            return None
        m = self.mappings[i]
        if va + size > m.end:
            return None
        off = m.file_offset + (va - m.start)
        return m.mm[off : off + size]

    def read_u32(self, va: int) -> int | None:
        raw = self.read(va, 4)
        return struct.unpack('<I', raw)[0] if raw else None

    def read_u64(self, va: int) -> int | None:
        raw = self.read(va, 8)
        return struct.unpack('<Q', raw)[0] if raw else None

    def read_cstr(self, va: int, max_len: int = 256) -> str:
        raw = self.read(va, max_len)
        if not raw:
            for sz in (64, 32, 16):
                raw = self.read(va, sz)
                if raw:
                    break
        return raw.split(b'\0', 1)[0].decode('utf-8', 'replace') if raw else ''

    def decode_ptr(self, raw: int) -> int:
        """Decode an arm64e shared-cache pointer (plain unslid VA or chained rebase offset from base_va)."""
        if raw == 0:
            return 0
        low48 = raw & 0xFFFFFFFFFFFF
        if self.base_va <= low48 < self.base_va + 0x200000000:
            return low48
        cand = self.base_va + (raw & 0x3FFFFFFFF)
        return cand if self.read(cand, 1) is not None else 0

    def find_image(self, query: str) -> tuple[str, int] | None:
        if query in self.images:
            return query, self.images[query]
        if hits := self.images_by_name.get(query):
            return min(hits, key=lambda kv: ('AccessibilityBundles' in kv[0], len(kv[0])))
        qlow = query.lower()
        for path, va in sorted(self.images.items(), key=lambda kv: ('AccessibilityBundles' in kv[0], len(kv[0]))):
            if qlow in path.lower():
                return path, va
        return None

    def sections(self, macho_va: int) -> list[Section]:
        hdr = self.read(macho_va, 32)
        if not hdr:
            return []
        magic, _, _, _, ncmds, sizeofcmds, _, _ = struct.unpack('<IIIIIIII', hdr)
        if magic != MH_MAGIC_64 or not (cmds := self.read(macho_va + 32, sizeofcmds)):
            return []
        out: list[Section] = []
        off = 0
        for _ in range(ncmds):
            if off + 8 > len(cmds):
                break
            cmd, csz = struct.unpack_from('<II', cmds, off)
            if cmd == LC_SEGMENT_64 and off + 72 <= len(cmds):
                nsects = struct.unpack_from('<I', cmds, off + 64)[0]
                for s in range(nsects):
                    so = off + 72 + s * 80
                    if so + 48 > len(cmds):
                        break
                    sname, sgname, saddr, ssize = struct.unpack_from('<16s16sQQ', cmds, so)
                    out.append(
                        Section(
                            sgname.split(b'\0', 1)[0].decode('ascii', 'replace'),
                            sname.split(b'\0', 1)[0].decode('ascii', 'replace'),
                            saddr,
                            ssize,
                        )
                    )
            if csz < 8:
                break
            off += csz
        return out

    def _decode_small_method(self, eva: int, entsize: int, is_class: bool) -> MethodInfo | None:
        raw = self.read(eva, 12)
        if not raw:
            return None
        nrel, trel, irel = struct.unpack('<iii', raw)
        if (entsize & RELATIVE_DIRECT_SEL_FLAG) and self.sel_base:
            name = self.read_cstr(self.sel_base + nrel)
            types = self.read_cstr(self.sel_base + trel) if trel > 0 else self.read_cstr(eva + 4 + trel)
        elif entsize & DIRECT_SEL_FLAG:
            name = self.read_cstr(eva + nrel)
            types = self.read_cstr(eva + 4 + trel)
        else:
            sel_raw = self.read_u64(eva + nrel) or 0
            name = self.read_cstr(self.decode_ptr(sel_raw))
            types = self.read_cstr(eva + 4 + trel)
        return MethodInfo(name, types, eva + 8 + irel, is_class)

    def _decode_method_list(self, ml_va: int, is_class: bool) -> list[MethodInfo]:
        if not ml_va or not (head := self.read(ml_va, 8)):
            return []
        entsize, count = struct.unpack('<II', head)
        small = bool(entsize & SMALL_METHOD_FLAG)
        stride = (entsize & 0xFFFC) if small else (entsize & 0xFFFF)
        if count > 20000 or stride < (12 if small else 24):
            return []
        out: list[MethodInfo] = []
        for i in range(count):
            eva = ml_va + 8 + i * stride
            if small:
                if (m := self._decode_small_method(eva, entsize, is_class)) is None:
                    break
                out.append(m)
            else:
                if not (raw := self.read(eva, 24)):
                    break
                np, tp, ip = struct.unpack('<QQQ', raw)
                out.append(
                    MethodInfo(
                        self.read_cstr(self.decode_ptr(np)),
                        self.read_cstr(self.decode_ptr(tp)),
                        self.decode_ptr(ip),
                        is_class,
                    )
                )
        return out

    def _decode_ivars(self, iv_va: int) -> list[IvarInfo]:
        if not iv_va or not (head := self.read(iv_va, 8)):
            return []
        entsize, count = struct.unpack('<II', head)
        if entsize < 32 or count > 4096:
            return []
        out: list[IvarInfo] = []
        for i in range(count):
            if not (raw := self.read(iv_va + 8 + i * entsize, 32)):
                break
            off_p, np, tp, _align, sz = struct.unpack('<QQQII', raw)
            off_va = self.decode_ptr(off_p)
            iv_off = self.read_u32(off_va) if off_va else 0
            out.append(
                IvarInfo(self.read_cstr(self.decode_ptr(np)), self.read_cstr(self.decode_ptr(tp)), iv_off or 0, sz)
            )
        return out

    def class_name_at(self, class_va: int) -> str:
        if not (cf := self.read(class_va, 40)):
            return ''
        ro_va = self.decode_ptr(struct.unpack('<5Q', cf)[4] & ~7)
        if not (ro := self.read(ro_va, 32)):
            return ''
        return self.read_cstr(self.decode_ptr(struct.unpack_from('<Q', ro, 24)[0]))

    def read_class(self, class_va: int) -> ClassInfo | None:
        if not (cf := self.read(class_va, 40)):
            return None
        isa_p, sup_p, _, _, bits = struct.unpack('<5Q', cf)
        if not (ro := self.read(self.decode_ptr(bits & ~7), 72)):
            return None
        _flags, _istart, isize, _, _lay, name_p, mlist_p, _, ivars_p, _, _ = struct.unpack('<IIIIQQQQQQQ', ro)
        if not (name := self.read_cstr(self.decode_ptr(name_p))):
            return None
        sup_va = self.decode_ptr(sup_p)
        cls_methods: list[MethodInfo] = []
        if (meta_va := self.decode_ptr(isa_p)) and (mf := self.read(meta_va, 40)):
            m_ro_va = self.decode_ptr(struct.unpack('<5Q', mf)[4] & ~7)
            if m_ro := self.read(m_ro_va, 40):
                cls_methods = self._decode_method_list(
                    self.decode_ptr(struct.unpack_from('<Q', m_ro, 32)[0]), is_class=True
                )
        return ClassInfo(
            name,
            class_va,
            sup_va,
            self.class_name_at(sup_va) if sup_va else '',
            isize,
            self._decode_ivars(self.decode_ptr(ivars_p)),
            self._decode_method_list(self.decode_ptr(mlist_p), is_class=False),
            cls_methods,
        )

    def find_class(self, class_name: str, image_hint: str = '') -> tuple[str, ClassInfo] | None:
        """Locate an ObjC class by exact name across one image (or all images if no hint)."""
        candidates = (
            [found]
            if image_hint and (found := self.find_image(image_hint))
            else (
                []
                if image_hint
                else sorted(self.images.items(), key=lambda kv: ('AccessibilityBundles' in kv[0], len(kv[0])))
            )
        )
        for path, macho_va in candidates:
            for sec in self.sections(macho_va):
                if sec.section != '__objc_classlist' or not sec.size or not (raw := self.read(sec.addr, sec.size)):
                    continue
                for (p,) in struct.iter_unpack('<Q', raw):
                    cva = self.decode_ptr(p)
                    if cva and self.class_name_at(cva) == class_name and (info := self.read_class(cva)):
                        return path, info
        return None

    def decode_objc_stub(self, va: int) -> str | None:
        """If `va` is a shared-cache __objc_stubs trampoline, return the ObjC selector string."""
        if not (raw := self.read(va, 16)):
            return None
        w0, w1 = struct.unpack('<II', raw[:8])
        if (w0 & 0x9F00001F) != 0x90000001:
            return None
        page = _adrp_page(va, w0)
        if (w1 & 0xFFC003FF) == 0x91000021:
            add_imm = ((w1 >> 10) & 0xFFF) << (12 if (w1 >> 22) & 1 else 0)
            sel = self.read_cstr(page + add_imm)
            return sel if sel and sel.isprintable() else None
        if (w1 & 0xFFC003FF) == 0xF9400021:
            sel_raw = self.read_u64(page + (((w1 >> 10) & 0xFFF) << 3)) or 0
            sel = self.read_cstr(self.decode_ptr(sel_raw))
            return sel if sel and sel.isprintable() else None
        return None

    def decode_branch_stub(self, va: int) -> int:
        """If `va` is a shared-cache `adrp x16; add/ldr x16; br/braa x16` branch island, return its target VA."""
        if not (raw := self.read(va, 12)):
            return 0
        w0, w1, w2 = struct.unpack('<III', raw)
        if (w0 & 0x9F00001F) != 0x90000010:
            return 0
        page = _adrp_page(va, w0)
        if (w1 & 0xFFC003FF) == 0x91000210 and w2 == 0xD61F0200:
            return page + (((w1 >> 10) & 0xFFF) << (12 if (w1 >> 22) & 1 else 0))
        if (w1 & 0xFFC003FF) == 0xF9400210 and (w2 == 0xD61F0200 or (w2 & 0xFFFFFC1F) == 0xD71F0810):
            return self.decode_ptr(self.read_u64(page + (((w1 >> 10) & 0xFFF) << 3)) or 0)
        return 0
