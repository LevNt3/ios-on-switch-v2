#!/usr/bin/env python3
"""directlink: the pack (runtime/pack.h) from the direct compile's records (directpack.mm), by mkpack's rules.

A record holds the 3D registers emit makes for its state. Every other register is the context a draw meets: the
channel's registers after its context init (context.log), with what draw_context.txt changes of them, over which each
state's own are laid. mkpack.py's split_registers then tells the per-pipeline registers from the baseline, and the
programs, constexpr samplers and records are laid out as mkpack.py lays out the probe's.

usage: directlink.py <out dir> [--archives <inventory.tsv>] <bucket dir>...
(make_pack.py's buckets: records.bin holds states and kernels; bucket 0 holds context.log, the context init as nvdec ran
it: context_state.cpp; the inventory gives the binary archives' declared states, archives.py)
writes <out dir>/pack.bin, pack.json, layouts.txt, programs.bin (every render program, for nvdec) and report.txt
"""

import ctypes
import functools
import hashlib
import os
import struct
import sys
import time
from collections.abc import Callable

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'iterated'))
import archives
import fetchfree_link
import kernels
import mkpack
import packfile
import segments
import splits

PIPELINE = struct.Struct('<QIIIIIBBBBHHI')
PROGRAM_IDS: dict[bytes, str] = {}  # program_id's: a 16-byte BLAKE2b of the named bytes -> their FNV-1a in hex
# SET_PIPELINE_PROGRAM(vertex B, pixel): where each program sits in the shader heap, which the probe saw differ by state
PROGRAM_OFFSETS = (0x2044, 0x2144)
PIPELINE_BYTES = (
    PIPELINE.size
    + packfile.PACK_ENTRIES * 8
    + 4
    + 32 * 4
    + 4
    + 36
    + 16
    + packfile.PIPELINE_V15.size
    + packfile.PIPELINE_V18.size
    + packfile.PIPELINE_V20.size
    + packfile.PIPELINE_V21.size
    + packfile.PIPELINE_V22.size
    + packfile.PIPELINE_V24.size
    + packfile.PIPELINE_V36.size
)
# Where each record tail starts in a PackPipeline
V36_AT = PIPELINE_BYTES - packfile.PIPELINE_V36.size
V24_AT = V36_AT - packfile.PIPELINE_V24.size
V22_AT = V24_AT - packfile.PIPELINE_V22.size
V21_AT = V22_AT - packfile.PIPELINE_V21.size
V20_AT = V21_AT - packfile.PIPELINE_V20.size
ENTRY_UBO, ENTRY_COLOR_TABLE = 1, 5
TABLE_KINDS = {code: kind for kind, code in packfile.TABLE_KINDS.items()}
# SET_VERTEX_STREAM_A_FORMAT(0), 16 bytes apart, and its STRIDE field (bits 11:0)
STREAM_FORMAT, STREAM_STRIDE = 0x1C00, 0xFFF
TEXTURE_KINDS = {2: 'slot', 3: 'fetch', 4: 'tex3d', 6: 'depth_test', 7: 'stencil_test'}
SAMPLER_SLOT, SAMPLER_CONSTEXPR = 1, 2
# The heap's tier 0 ends on this boundary (runtime/pack.h kPackTierAlign) with an instruction prefetch's room after its
# last slot (runtime/program_pages.h kProgramPrefetchBytes)
TIER_ALIGN, PREFETCH = 128 << 10, 0x1000


U32_STRUCT = struct.Struct('<I')
U32_UNPACK = U32_STRUCT.unpack_from
DFKY_STRUCT = struct.Struct('<QQQ')
FACTS_STRUCT = struct.Struct('<4I')
HEADER_STRUCT = struct.Struct('<8I')
ENTRY_UNPACK = struct.Struct('<HBBBBBB').unpack_from
PUSH_UNPACK = struct.Struct('<33I').unpack_from
HALF_UNPACK = struct.Struct('<HH').unpack_from
STORAGE_UNPACK = struct.Struct('<BBBB8I').unpack_from
TESTS_UNPACK = struct.Struct('<BBBBIII').unpack_from
SPILL_HIGH_UNPACK = struct.Struct('<H').unpack_from
_PIPE_UNPACK = PIPELINE.unpack_from
_V15_UNPACK = packfile.PIPELINE_V15.unpack_from
_V18_UNPACK = packfile.PIPELINE_V18.unpack_from
_V20_UNPACK = packfile.PIPELINE_V20.unpack_from
_V21_UNPACK = packfile.PIPELINE_V21.unpack_from
_V22_UNPACK = packfile.PIPELINE_V22.unpack_from
_V24_UNPACK = packfile.PIPELINE_V24.unpack_from
_V36_UNPACK = packfile.PIPELINE_V36.unpack_from
_PUSH_AT = PIPELINE.size + packfile.PACK_ENTRIES * 8
_TAIL_AT = V20_AT - packfile.PIPELINE_V18.size - packfile.PIPELINE_V15.size
_HALF_AT = _TAIL_AT - 56
_STORAGE_AT = _TAIL_AT - 52
_TESTS_AT = _TAIL_AT - 16
_V18_AT = _TAIL_AT + packfile.PIPELINE_V15.size
_SPILL_HIGH_AT = V22_AT + packfile.V22_SPILL_HIGH
_ZERO_80 = bytes(80)
_NVPG_HEAD = struct.Struct('<4sIII').pack

_METHOD_SLOTS = 4096
_METHOD_LIMIT = _METHOD_SLOTS * 4
_OWNED_TABLE = bytes(1 if mkpack.owned(i * 4) else 0 for i in range(_METHOD_SLOTS))


class _RegScanState(ctypes.Structure):
    _fields_ = (
        ('defaults', ctypes.c_uint32 * _METHOD_SLOTS),
        ('override_val', ctypes.c_uint32 * _METHOD_SLOTS),
        ('override_count', ctypes.c_uint32 * _METHOD_SLOTS),
        ('gen', ctypes.c_uint32 * _METHOD_SLOTS),
        ('varies', ctypes.c_uint8 * _METHOD_SLOTS),
        ('owned', ctypes.c_uint8 * _METHOD_SLOTS),
        ('state_count', ctypes.c_uint32),
        ('target_count', ctypes.c_uint32 * 8),
    )


class _RegLookupState(ctypes.Structure):
    _fields_ = (
        ('val', ctypes.c_uint32 * _METHOD_SLOTS),
        ('gen', ctypes.c_uint32 * _METHOD_SLOTS),
        ('cur_gen', ctypes.c_uint32),
    )


_REG_SCAN_C = None
_REG_LOOKUP_C = None
if packfile._PACK_FAST is not None:
    _REG_SCAN_C = packfile._PACK_FAST.switch_pack_reg_scan_state
    _REG_SCAN_C.argtypes = (
        ctypes.POINTER(_RegScanState),
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.c_uint32,
    )
    _REG_SCAN_C.restype = ctypes.c_int
    _REG_LOOKUP_C = packfile._PACK_FAST.switch_pack_lookup_regs
    _REG_LOOKUP_C.argtypes = (
        ctypes.POINTER(_RegLookupState),
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_uint32),
        ctypes.POINTER(ctypes.c_uint32),
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_uint32),
    )
    _REG_LOOKUP_C.restype = ctypes.c_int


class Reader:
    def __init__(self, data: bytes):
        self.data, self.at = data, 0

    def take(self, n: int) -> bytes:
        at = self.at
        self.at = at + n
        return self.data[at : at + n]

    def u32(self) -> int:
        val = U32_STRUCT.unpack_from(self.data, self.at)[0]
        self.at += 4
        return val

    def blob(self) -> bytes:
        n = U32_STRUCT.unpack_from(self.data, self.at)[0]
        start = self.at + 4
        self.at = start + n
        return self.data[start : start + n]

    def words(self) -> list[int]:
        n = U32_STRUCT.unpack_from(self.data, self.at)[0]
        start = self.at + 4
        self.at = start + n
        return list(struct.unpack_from(f'<{n // 4}I', self.data, start)) if n else []

    def headers(self) -> list[list[int]]:
        n = U32_STRUCT.unpack_from(self.data, self.at)[0]
        start = self.at + 4
        self.at = start + n
        unpack = HEADER_STRUCT.unpack_from
        return [list(unpack(self.data, start + 32 * i)) for i in range(n // 32)]

    def done(self) -> bool:
        return self.at >= len(self.data)


def program(r: Reader) -> dict:
    image = r.blob()
    data = r.blob()
    cbufs = list(r.blob())
    far_n = r.u32()
    far_start = r.at
    r.at = far_start + far_n
    far_ubos = list(struct.unpack_from(f'<{far_n // 2}H', r.data, far_start)) if far_n else []
    words = r.u32()
    return {
        'image': image,
        'data': data,
        'cbufs': cbufs,
        'far_ubos': far_ubos,
        'gprs': words & 0xFF,
        'bound_textures': words >> 8 & 0xFF,
        'facts': words >> 16,
    }


def words_of(blob: bytes) -> list[int]:
    return list(struct.unpack(f'<{len(blob) // 4}I', blob)) if blob else []


def headers(blob: bytes) -> list[list[int]]:
    unpack = HEADER_STRUCT.unpack_from
    return [list(unpack(blob, 32 * i)) for i in range(len(blob) // 32)]


def load_records(path: str) -> tuple[list[dict], list[dict], dict[tuple[bool, int], bytes]]:
    """Give a records.bin's states, kernels and reflections (directpack.mm's layout).

    A reflection is a state's: a render state's under its key's hash, a compute state's under its computeStateKey's
    (a kernel key's part before its dispatch shape, as kernels.state_facts names it).
    """
    return read_records(path)[:3]


def _read_records(
    path: str, *, raw_regs: bool = False
) -> tuple[list[dict], list[dict], dict[tuple[bool, int], bytes], list[tuple[int, int, int]]]:
    with open(path, 'rb') as f:
        data = f.read()
    size = len(data)
    at = 0
    u32 = U32_UNPACK
    unpack_dfky = DFKY_STRUCT.unpack_from
    unpack_facts = FACTS_STRUCT.unpack_from
    unpack_hdr = HEADER_STRUCT.unpack_from
    unpack_from = struct.unpack_from
    fnv = packfile.fnv
    zero_80 = _ZERO_80

    def read_prog() -> dict:
        nonlocal at
        n = u32(data, at)[0]
        at += 4
        image = data[at : at + n]
        at += n
        n = u32(data, at)[0]
        at += 4
        pdata = data[at : at + n]
        at += n
        n = u32(data, at)[0]
        at += 4
        cbufs = list(data[at : at + n]) if n else []
        at += n
        n = u32(data, at)[0]
        at += 4
        far_ubos = list(unpack_from(f'<{n >> 1}H', data, at)) if n else []
        at += n
        w = u32(data, at)[0]
        at += 4
        return {
            'image': image,
            'data': pdata,
            'cbufs': cbufs,
            'far_ubos': far_ubos,
            'gprs': w & 0xFF,
            'bound_textures': (w >> 8) & 0xFF,
            'facts': w >> 16,
        }

    states, kernel_recs, reflections, fast = [], [], {}, []
    while at < size:
        tag = data[at : at + 4]
        at += 4
        if tag == b'DFKY':
            n = u32(data, at)[0]
            at += 4
            fast.append(unpack_dfky(data, at) if n == 24 else DFKY_STRUCT.unpack(data[at : at + n]))
            at += n
            continue
        if tag == b'DRFL':
            compute = bool(u32(data, at)[0])
            at += 4
            kn = u32(data, at)[0]
            at += 4
            key_b = data[at : at + kn]
            at += kn
            bn = u32(data, at)[0]
            at += 4
            blob = data[at : at + bn]
            at += bn
            if compute:
                bar = key_b.find(b' | tg=')
                state_b = key_b[:bar] if bar >= 0 else key_b
            else:
                state_b = key_b
            reflections.setdefault((compute, fnv(state_b)), blob)
            continue
        if tag != b'DREC' and tag != b'DKRN':
            raise ValueError(f'{path}: no record at byte {at - 4}')
        outcome = u32(data, at)[0]
        at += 4
        kn = u32(data, at)[0]
        at += 4
        key_s = data[at : at + kn].decode()
        at += kn
        wn = u32(data, at)[0]
        at += 4
        why_s = data[at : at + wn].decode() if wn else ''
        at += wn
        rec: dict = {'outcome': outcome, 'key': key_s, 'why': why_s}
        if tag == b'DKRN':
            if outcome == 0:
                n = u32(data, at)[0]
                at += 4
                rec['kernel'] = data[at : at + n]
                at += n
                n1 = u32(data, at)[0]
                at += 4
                code_b = data[at : at + n1]
                at += n1
                n2 = u32(data, at)[0]
                at += 4
                dat_b = data[at : at + n2]
                at += n2
                n3 = u32(data, at)[0]
                at += 4
                cbufs_l = list(data[at : at + n3]) if n3 else []
                at += n3
                rec['program'] = {'image': zero_80 + code_b, 'data': dat_b, 'cbufs': cbufs_l}
                sn = u32(data, at)[0]
                at += 4
                rec['samplers'] = [list(unpack_hdr(data, at + 32 * i)) for i in range(sn >> 5)] if sn else []
                at += sn
                spn = u32(data, at)[0]
                at += 4
                rec['spill'] = list(unpack_from(f'<{spn >> 2}I', data, at)) if spn else []
                at += spn
                fn = u32(data, at)[0]
                at += 4
                rec['facts'] = unpack_facts(data, at) if fn == 16 else FACTS_STRUCT.unpack(data[at : at + fn])
                at += fn
            kernel_recs.append(rec)
            continue
        if outcome == 0:
            pn = u32(data, at)[0]
            at += 4
            rec['pipeline'] = data[at : at + pn]
            at += pn
            ksn = u32(data, at)[0]
            at += 4
            if not raw_regs:
                rec['key_string'] = data[at : at + ksn].decode()
            at += ksn
            reg_n = u32(data, at)[0]
            at += 4
            if raw_regs:
                rec['regs_bin'] = data[at : at + reg_n]
            else:
                words = unpack_from(f'<{reg_n >> 2}I', data, at) if reg_n else ()
                rec['regs'] = dict(zip(words[0::2], words[1::2], strict=True))
            at += reg_n
            rec['programs'] = [read_prog(), read_prog()]
            sn = u32(data, at)[0]
            at += 4
            rec['samplers'] = [list(unpack_hdr(data, at + 32 * i)) for i in range(sn >> 5)] if sn else []
            at += sn
            has_split = u32(data, at)[0]
            at += 4
            if has_split:
                srn = u32(data, at)[0]
                at += 4
                srec = data[at : at + srn]
                at += srn
                rec['split'] = {'record': srec, 'programs': [read_prog(), read_prog()]}
            vc = u32(data, at)[0]
            at += 4
            if vc:
                variants = []
                for _ in range(vc):
                    assume = u32(data, at)[0]
                    at += 4
                    vp = read_prog()
                    memory = u32(data, at)[0]
                    at += 4
                    v: dict = {'assume': assume, 'program': vp, 'memory': memory}
                    vsplit = u32(data, at)[0]
                    at += 4
                    if vsplit:
                        srn = u32(data, at)[0]
                        at += 4
                        srec = data[at : at + srn]
                        at += srn
                        v['split'] = {'record': srec, 'programs': [read_prog(), read_prog()]}
                    variants.append(v)
                rec['variants'] = variants
            else:
                rec['variants'] = []
            itn = u32(data, at)[0]
            at += 4
            rec['iterated'] = data[at : at + itn].decode() if itn else ''
            at += itn
            spn = u32(data, at)[0]
            at += 4
            rec['spill'] = list(unpack_from(f'<{spn >> 2}I', data, at)) if spn else []
            at += spn
            if raw_regs:
                at += 4
                at += 4 + u32(data, at)[0]
                at += 4 + u32(data, at)[0]
                at += 4 + u32(data, at)[0]
            else:
                mask = u32(data, at)[0]
                at += 4
                n = u32(data, at)[0]
                at += 4
                push = list(unpack_from(f'<{n >> 2}I', data, at)) if n else []
                at += n
                n = u32(data, at)[0]
                at += 4
                sp0 = list(unpack_from(f'<{n >> 2}I', data, at)) if n else []
                at += n
                n = u32(data, at)[0]
                at += 4
                sp1 = list(unpack_from(f'<{n >> 2}I', data, at)) if n else []
                at += n
                rec['bound'] = {'mask': mask, 'push': push, 'spill': [sp0, sp1]}
            tc = u32(data, at)[0]
            at += 4
            rec['tess_programs'] = [read_prog() for _ in range(tc)] if tc else []
            en = u32(data, at)[0]
            at += 4
            if en:
                ew = unpack_from(f'<{en >> 2}I', data, at)
                rec['extras'] = list(zip(ew[0::2], ew[1::2], strict=True))
            else:
                rec['extras'] = []
            at += en
            rn = u32(data, at)[0]
            at += 4
            if rn:
                rw = unpack_from(f'<{rn >> 2}I', data, at)
                rec['restore'] = list(zip(rw[0::2], rw[1::2], strict=True))
            else:
                rec['restore'] = []
            at += rn
            fn = u32(data, at)[0]
            at += 4
            rec['far'] = list(unpack_from(f'<{fn >> 2}I', data, at)) if fn else []
            at += fn
        states.append(rec)
    return states, kernel_recs, reflections, fast


@functools.cache  # each bucket's records.bin is parsed once for callers outside link_buckets
def read_records(
    path: str,
) -> tuple[list[dict], list[dict], dict[tuple[bool, int], bytes], list[tuple[int, int, int]]]:
    """Give load_records' and each corpus line's fast key, its state's key hash and its line's tier (DFKY)."""
    return _read_records(path, raw_regs=False)


def fast_keys(lines: list[tuple[int, int, int]]) -> tuple[dict[int, int], dict[int, int]]:
    """Give each fast key its state's key hash, and each state the lowest tier of its lines.

    The lines are directpack.mm's DFKY (fast key, key hash, tier), one per corpus line. A fast key of two states, or a
    state of two fast keys, is refused: the fast key has to name what the key's text names
    (TegraGM20BMetalPipelineKey.h fastKey), no more and no less.
    """
    by_fast: dict[int, int] = {}
    by_state: dict[int, int] = {}
    tiers: dict[int, int] = {}
    for fast, state, tier in lines:
        if by_fast.setdefault(fast, state) != state:
            raise ValueError(f'fast key {fast:016x} names states {by_fast[fast]:016x} and {state:016x}')
        if by_state.setdefault(state, fast) != fast:
            raise ValueError(f'state {state:016x} has fast keys {by_state[state]:016x} and {fast:016x}')
        tiers[state] = min(tier, tiers.get(state, tier))
    return by_fast, tiers


def set_tiers(
    states: list[dict],
    tiers: dict[int, int],
    key_hashes: dict[int, int] | None = None,
    *,
    vnames: list[str] | None = None,
) -> None:
    """Give each made state its tier: its lines' (`tiers`), 0 for a state no line names (the driver's own).

    A stride twin is in the lowest tier of its own and those of the states it is the twin of, so a state's twin is never
    of a tier after it.
    """
    if vnames is None:
        hashes = [packfile.key_hash(rec) for rec in states]
    else:
        hashes = [packfile.key_hash(rec, vn) for rec, vn in zip(states, vnames, strict=True)]
    if key_hashes is not None:
        for rec, h in zip(states, hashes, strict=True):
            key_hashes[id(rec)] = h
    for rec, h in zip(states, hashes, strict=True):
        rec['tier'] = tiers.get(h, 0)
    twins: dict[int, int] = {}
    unpack_v24 = _V24_UNPACK
    for rec in states:
        twin = unpack_v24(rec['pipeline'], V24_AT)[2]
        if twin:
            twins[twin] = min(rec['tier'], twins.get(twin, rec['tier']))
    for rec, h in zip(states, hashes, strict=True):
        rec['tier'] = min(rec['tier'], twins.get(h, rec['tier']))


def lay_out_tiers(
    states: list[dict],
    programs: dict[str, dict],
    found: dict[str, dict],
    report: list[str],
    pid_cache: dict[int, str] | None = None,
    prog_hashes: dict[int, int] | None = None,
) -> tuple[tuple, list[dict], int, int]:
    """Give the heap image `laid`, tier 0's programs first, the splits, and tier 0's programs and bytes.

    Each tier's generic programs, then its program variants, then its splits. Tier 0's part of the heap ends on a
    TIER_ALIGN boundary with PREFETCH bytes or more after its last slot (empty: no tier 0).
    """
    laid: tuple = (bytearray(), {}, [])
    split: list[dict] = []
    split_done: set[str] = set()
    tier0 = (0, 0)
    place = packfile.place_graphics
    for tier in (0, 1):
        group = [rec for rec in states if rec['tier'] == tier]
        report.append(f'tier {tier}: {len(group)} states')
        if group and 'probe' in group[0]:
            mkpack.place_programs([rec['probe'] for rec in group], programs, laid, prog_hashes=prog_hashes)
        else:
            used_progs: dict[str, None] = {}
            for rec in group:
                for p in stage_programs(rec):
                    used_progs.setdefault(_pid(p, pid_cache, prog_hashes))
            for pid in used_progs:
                place(pid, programs, *laid, prog_hashes=prog_hashes)
        lay_out_variants(group, programs, laid, report, pid_cache, prog_hashes)
        used = [_pid(rec['programs'][1], pid_cache, prog_hashes) for rec in group if rec['programs'][1]['image']]
        used += [
            _pid(v['program'], pid_cache, prog_hashes)
            for rec in group
            for v in rec.get('variants', ())
            if v.get('split') and v['program']['image']
        ]
        fresh = [pid for pid in dict.fromkeys(used) if pid not in split_done]
        split_done.update(fresh)
        split += splits.lay_out(fresh, found, programs, laid, report)
        heap = laid[0]
        if tier == 0 and heap:
            heap += bytes(-(len(heap) + PREFETCH) % TIER_ALIGN + PREFETCH)
            tier0 = (len(laid[2]), len(heap))
    heap, _, prog_recs = laid
    data = sum(1 for pr in prog_recs if pr['data_bytes'])
    report.append(f'{len(prog_recs)} programs ({data} with shader data), shader heap image {len(heap) // 1024} KiB')
    return laid, sorted(split, key=lambda s: s['whole']), *tier0


def stage_programs(rec: dict) -> list[dict]:
    """Give a record's vertex program and its fragment program, which a state of no fragment function has none of."""
    return [p for p in rec['programs'] if p['image']]


def program_id(program: dict, prog_hashes: dict[int, int] | None = None) -> str:
    """Name a program by its header, code, shader data and constant buffer types (FNV-1a).

    One code can read its uniform buffers at other set-0 offsets in another state (its constant buffer types): each is
    a program of its own, so neither state binds the other's.
    """
    image = program['image']
    data = program['data']
    cbufs_list = program['cbufs']
    identity = program.get('identity', b'')
    far_ubos = program.get('far_ubos')
    fnv2 = packfile._FNV2_C
    if fnv2 is not None and type(image) is bytes and type(data) is bytes:
        base = fnv2(image, len(image), data, len(data), 0xCBF29CE484222325)
        if prog_hashes is not None:
            prog_hashes[id(program)] = base
        v = base
        if cbufs_list:
            cbufs = bytes(cbufs_list)
            v = packfile._FNV_C(cbufs, len(cbufs), v)
        if identity:
            v = packfile._FNV_C(identity, len(identity), v) if type(identity) is bytes else packfile.fnv(identity, v)
        if far_ubos:
            far = struct.pack(f'<{len(far_ubos)}H', *far_ubos)
            v = packfile._FNV_C(far, len(far), v)
        return f'{v:x}'
    cbufs = bytes(cbufs_list)
    far = struct.pack(f'<{len(far_ubos)}H', *far_ubos) if far_ubos else b''
    # A program comes here once per state, variant and split that uses it (over a million times a pack): its FNV-1a, a
    # Python loop over every byte, is made once and found again by a C digest of the same bytes
    h = hashlib.blake2b(digest_size=16)
    h.update(image)
    if data:
        h.update(data)
    if cbufs:
        h.update(cbufs)
    if identity:
        h.update(identity)
    if far:
        h.update(far)
    digest = h.digest()
    known = PROGRAM_IDS.get(digest)
    if known is None:
        base = packfile.program_hash(program)
        if prog_hashes is not None:
            prog_hashes[id(program)] = base
        v = base
        if cbufs:
            v = packfile.fnv(cbufs, v)
        if identity:
            v = packfile.fnv(identity, v)
        if far:
            v = packfile.fnv(far, v)
        known = PROGRAM_IDS[digest] = f'{v:x}'
    return known


def _pid(program: dict, pid_cache: dict[int, str] | None, prog_hashes: dict[int, int] | None = None) -> str:
    if pid_cache is None:
        return program_id(program, prog_hashes)
    key = id(program)
    known = pid_cache.get(key)
    if known is None:
        known = pid_cache[key] = program_id(program, prog_hashes)
    return known


def entries_of(
    pipeline: bytes,
    count: int,
    samplers: list[list[int]],
    constexpr_tsc: list[list[int]],
    far: bytes = b'',
    tsc_index: dict[tuple[int, ...], int] | None = None,
) -> list[dict]:
    """Give a record's set-0 entries as mkpack.py's pipeline() makes them, constexpr samplers numbered in the pack's.

    Its entries past packfile.PACK_ENTRIES are in `far`, its far block's (set_entries.h).
    """
    out = []
    out_append = out.append
    unpack_entry = ENTRY_UNPACK
    pipe_base = PIPELINE.size
    pack_entries = packfile.PACK_ENTRIES
    table_kinds = TABLE_KINDS
    tex_kinds = TEXTURE_KINDS
    arr_bit = packfile.ENTRY_ARRAY_VIEW
    raw_bit = packfile.ENTRY_RAW_UNORM
    cmp_bit = packfile.ENTRY_COMPARES
    for i in range(count):
        if i < pack_entries:
            off, kind, stage, slot, sampler_kind, sampler, pad = unpack_entry(pipeline, pipe_base + 8 * i)
        else:
            off, kind, stage, slot, sampler_kind, sampler, pad = unpack_entry(far, 8 * (i - pack_entries))
        if kind == ENTRY_UBO:
            residual = sampler_kind >> 2
            out_append(
                {
                    'off': off,
                    'kind': 'ubo',
                    'stage': 'v' if stage == 1 else 'f',
                    'slot': slot,
                    'ssbo': bool(sampler_kind & 1),
                    'residual': 0x700 + 4 * (residual - 1) if residual else None,
                    'window': (sampler | pad << 8) << 4,
                }
            )
        elif kind == ENTRY_COLOR_TABLE:
            out_append({'off': off, 'kind': 'color_table'})
        elif kind in table_kinds:
            out_append({'off': off, 'kind': table_kinds[kind], 'stage': stage})
        else:
            entry = {'off': off, 'kind': 'handle', 'tex': (tex_kinds[kind], slot) if kind else None, 'smp': None}
            if stage == 1:
                entry['stage'] = 'v'
            if pad & arr_bit:
                entry['array_view'] = True
            if pad & raw_bit:
                entry['raw_unorm'] = True
            if sampler_kind == SAMPLER_SLOT:
                entry['smp'] = ('slot', sampler)
                entry['compare'] = bool(pad & cmp_bit)
            elif sampler_kind == SAMPLER_CONSTEXPR:
                header = samplers[sampler]
                if tsc_index is not None:
                    hkey = tuple(header)
                    idx = tsc_index.get(hkey)
                    if idx is None:
                        idx = tsc_index[hkey] = len(constexpr_tsc)
                        constexpr_tsc.append(header)
                else:
                    if header not in constexpr_tsc:
                        constexpr_tsc.append(header)
                    idx = constexpr_tsc.index(header)
                entry['smp'] = ('constexpr', idx)
            out_append(entry)
    return out


def _layout_strides_head(head: str) -> dict[int, int]:
    out = {}
    for field in head.split():
        if field[:1] == 'a':
            eq = field.find('=')
            if eq > 1 and field[1:eq].isdigit():
                parts = field[eq + 1 :].split(':')
                if len(parts) == 6 and all(p.isdigit() for p in parts):
                    out[int(parts[2])] = int(parts[3])
    return out


def layout_strides(key: str, cache: dict[str, dict[int, int]] | None = None) -> dict[int, int]:
    """Give each Metal vertex buffer's layout stride, as the key's a<i>=format:offset:buffer:stride:... fields say."""
    bar = key.find(' | ')
    head = key[:bar] if bar >= 0 else key
    if cache is None:
        return _layout_strides_head(head)
    strides = cache.get(head)
    if strides is None:
        strides = cache[head] = _layout_strides_head(head)
    return strides


def check_streams(
    key: str,
    slot: int,
    dynamic: bool,
    streams: list[int],
    regs: dict[int, int],
    *,
    strides_cache: dict[str, dict[int, int]] | None = None,
) -> None:
    """Refuse a record whose fixed-function vertex stream fetches at another stride than its layout's.

    m2v pulls a layout past maxVertexInputBindingStride (2048) in the shader, so no stream's stride is past the format's
    12 bits; a record that says otherwise would draw at its stride's low bits. A stream of a dynamic stride (stream 0's
    `dynamic`, a STREAM_BIND_STRIDE stream) holds none: each draw writes its bind's.
    """
    if slot == 0xFF and not streams:
        return
    buffers = ([(slot, dynamic)] if slot != 0xFF else []) + [
        ((s & ~packfile.STREAM_BIND_STRIDE) - 1, bool(s & packfile.STREAM_BIND_STRIDE)) for s in streams
    ]
    strides = layout_strides(key, strides_cache)
    for k, (buffer, bind_stride) in enumerate(buffers):
        stride = 0 if bind_stride else strides.get(buffer)
        held = regs.get(STREAM_FORMAT + 0x10 * k, 0) & STREAM_STRIDE
        if stride is None or stride > STREAM_STRIDE or held != stride:
            raise ValueError(f'vertex stream {k} of buffer {buffer} at stride {held}, its layout {stride}: {key}')


def _blob_methods(
    varying: list[int],
    targets: int,
    storage_mask: int,
    has_shadow: bool,
    raster_ordered: bool,
) -> list[int]:
    if not (storage_mask or has_shadow or raster_ordered):
        return [m for m in varying if m not in PROGRAM_OFFSETS and not mkpack.foreign(m, targets)]
    methods = list(varying)
    # a shader-side stencil's program runs in the ordered interlock as a storage form's does
    if storage_mask or has_shadow:
        for method in (0x0210, 0x0754, 0x1224):
            if method not in methods:
                methods.append(method)
        if storage_mask:
            for i in range(8):
                if storage_mask >> i & 1:
                    method = 0x1A00 + 4 * i
                    if method not in methods:
                        methods.append(method)
    if raster_ordered and 0x1224 not in methods:  # PipelineRasterOrdered: its interlock control is its own
        methods.append(0x1224)
    return [m for m in methods if m not in PROGRAM_OFFSETS and not mkpack.foreign(m, targets)]


def _unpack_regs_dict(regs_bin: bytes) -> dict[int, int]:
    if not regs_bin:
        return {}
    words = struct.unpack_from(f'<{len(regs_bin) >> 2}I', regs_bin)
    return dict(zip(words[0::2], words[1::2], strict=True))


def _make_reg_lookup_ctx() -> tuple | None:
    if _REG_LOOKUP_C is None:
        return None
    st = _RegLookupState()
    ptr = ctypes.byref(st)
    if sys.byteorder == 'little' and ctypes.sizeof(ctypes.c_uint32) == 4:
        gen_view = memoryview(st.gen).cast('B').cast('I')
        val_view = memoryview(st.val).cast('B').cast('I')
    else:
        gen_view = st.gen
        val_view = st.val
    return st, ptr, gen_view, val_view


def _check_streams_lookup(
    key: str,
    slot: int,
    dynamic: bool,
    streams: bytes | list[int],
    reg_lookup: _RegLookupState,
    gen_view,
    val_view,
    norm_ctx: dict[int, int],
    strides_cache: dict[str, dict[int, int]] | None,
) -> None:
    buffers = ([(slot, dynamic)] if slot != 0xFF else []) + [
        ((s & ~packfile.STREAM_BIND_STRIDE) - 1, bool(s & packfile.STREAM_BIND_STRIDE)) for s in streams
    ]
    strides = layout_strides(key, strides_cache)
    cur_gen = reg_lookup.cur_gen
    for k, (buffer, bind_stride) in enumerate(buffers):
        stride = 0 if bind_stride else strides.get(buffer)
        m = STREAM_FORMAT + 0x10 * k
        idx = m >> 2
        held = (val_view[idx] if gen_view[idx] == cur_gen else norm_ctx.get(m, 0)) & STREAM_STRIDE
        if stride is None or stride > STREAM_STRIDE or held != stride:
            raise ValueError(f'vertex stream {k} of buffer {buffer} at stride {held}, its layout {stride}: {key}')


def _check_streams_sparse(
    key: str,
    slot: int,
    dynamic: bool,
    streams: bytes | list[int],
    raw_regs: dict[int, int],
    norm_ctx: dict[int, int],
    strides_cache: dict[str, dict[int, int]] | None,
) -> None:
    if slot == 0xFF and not streams:
        return
    buffers = ([(slot, dynamic)] if slot != 0xFF else []) + [
        ((s & ~packfile.STREAM_BIND_STRIDE) - 1, bool(s & packfile.STREAM_BIND_STRIDE)) for s in streams
    ]
    strides = layout_strides(key, strides_cache)
    for k, (buffer, bind_stride) in enumerate(buffers):
        stride = 0 if bind_stride else strides.get(buffer)
        m = STREAM_FORMAT + 0x10 * k
        v = raw_regs.get(m)
        held = (norm_ctx.get(m, 0) if v is None else (0 if mkpack.disabled_stream(m, v) else v)) & STREAM_STRIDE
        if stride is None or stride > STREAM_STRIDE or held != stride:
            raise ValueError(f'vertex stream {k} of buffer {buffer} at stride {held}, its layout {stride}: {key}')


def pipeline_of(
    rec: dict,
    varying: list[int],
    prog_index: dict[str, int],
    constexpr_tsc: list[list[int]],
    *,
    pid_cache: dict[int, str] | None = None,
    prog_hashes: dict[int, int] | None = None,
    tsc_index: dict[tuple[int, ...], int] | None = None,
    varying_by_targets: dict[int, list[int]] | None = None,
    norm_ctx: dict[int, int] | None = None,
    reg_lookup_ctx: tuple | None = None,
    method_cache: dict[tuple[int, int, bool, bool], tuple] | None = None,
    strides_cache: dict[str, dict[int, int]] | None = None,
) -> dict:
    """Give a state's pipeline as mkpack.py's pipeline() gives the probe's."""
    p = rec['pipeline']
    if len(p) != PIPELINE_BYTES:
        raise ValueError('pipeline record has an obsolete layout')
    _hash, _key, _vs, _fs, _blob, _dwords, entries, _pushes, slot, entries_high, stride, set_bytes, flags = _PIPE_UNPACK(
        p
    )
    entries |= entries_high << 8
    far = rec.get('far', ())
    far_entries = entries - packfile.PACK_ENTRIES if entries > packfile.PACK_ENTRIES else 0
    masks = (far_entries + 31) >> 5 if far_entries else 0
    if len(far) != 2 * far_entries + 2 * masks:
        raise ValueError(f'{rec["key"]}: a far block of {len(far)} words for {entries} entries')
    far_bits = (
        [sum(far[2 * far_entries + m * masks + i] << 32 * i for i in range(masks)) for m in range(2)]
        if masks
        else (0, 0)
    )
    mask = U32_UNPACK(p, _PUSH_AT)[0]
    if mask:
        _, *words = PUSH_UNPACK(p, _PUSH_AT)
        push_list = [(0x700 + 4 * i, words[i]) for i in range(32) if mask >> i & 1]
    else:
        push_list = []
    *written_format, xr_slots = _V22_UNPACK(p, V22_AT)
    head, array_length_word, pulled, streams, viewport_count_word = _V21_UNPACK(p, V21_AT)
    stride_twin, layer_word, viewport_word = _V24_UNPACK(p, V24_AT)[2:5]
    guest_base_word, guest_base_slot = _V36_UNPACK(p, V36_AT)
    z = streams.find(0)
    if z >= 0:
        streams = streams[:z]
    half, _reserved = HALF_UNPACK(p, _HALF_AT)
    storage_mask, storage_write_mask, storage_samples, storage_tests, *storage_tic = STORAGE_UNPACK(p, _STORAGE_AT)
    depth_word, stencil_word, test_flags, shadow_word, depth_tic, stencil_tic, _reserved = TESTS_UNPACK(p, _TESTS_AT)
    v15 = _V15_UNPACK(p, _TAIL_AT)
    _variants, vertex_variants, _fragment_variants, storage_blend_mask, storage_blend_model = v15[:5]
    bound_entries, uniform, fetch_rung, _variant_name = v15[5:]
    (memory_entries,) = _V18_UNPACK(p, _V18_AT)
    v20 = _V20_UNPACK(p, V20_AT)
    heap_arrays, heap_bytes, heap_words = v20[6], v20[7], v20[8:24]
    (spill_high,) = SPILL_HIGH_UNPACK(p, _SPILL_HIGH_AT)
    spill_entry = [v20[24] | (spill_high & 0xFF) << 8, v20[25] | (spill_high >> 8) << 8]
    spill_words, spill = v20[26:28], rec.get('spill', [])
    key = rec['key']
    if 'regs_bin' in rec and norm_ctx is not None:
        targets = rec['targets']
        index = rec['index']
        form = rec['form']
        regs_bin = rec['regs_bin']
        mkey = (targets, storage_mask, bool(shadow_word), bool(flags & 256))
        if method_cache is not None:
            entry = method_cache.get(mkey)
            if entry is None:
                methods = _blob_methods(varying, targets, storage_mask, bool(shadow_word), bool(flags & 256))
                n_methods = len(methods)
                if reg_lookup_ctx is not None and _REG_LOOKUP_C is not None and all(
                    0 <= m < _METHOD_LIMIT and (m & 3) == 0 for m in methods
                ):
                    if n_methods:
                        arr_t = ctypes.c_uint32 * n_methods
                        c_methods = arr_t(*methods)
                        c_defaults = arr_t(*(norm_ctx.get(m, 0) for m in methods))
                        c_out = arr_t()
                        unpack_out = struct.Struct(f'<{n_methods}I').unpack_from
                    else:
                        c_methods = c_defaults = c_out = unpack_out = None
                    entry = (methods, c_methods, c_defaults, c_out, unpack_out, n_methods, True)
                else:
                    entry = (methods, None, None, None, None, n_methods, False)
                method_cache[mkey] = entry
            methods, c_methods, c_defaults, c_out, unpack_out, n_methods, c_ok = entry
        else:
            methods = _blob_methods(varying, targets, storage_mask, bool(shadow_word), bool(flags & 256))
            c_methods = c_defaults = c_out = unpack_out = None
            n_methods = len(methods)
            c_ok = False
        if (
            c_ok
            and reg_lookup_ctx is not None
            and _REG_LOOKUP_C(reg_lookup_ctx[1], regs_bin, len(regs_bin), c_methods, c_defaults, n_methods, c_out) == 0
        ):
            if slot != 0xFF or streams:
                _check_streams_lookup(
                    key, slot, bool(head[3]), streams, reg_lookup_ctx[0], reg_lookup_ctx[2], reg_lookup_ctx[3], norm_ctx, strides_cache
                )
            blob = list(zip(methods, unpack_out(c_out))) if n_methods else []
        else:
            raw_regs = _unpack_regs_dict(regs_bin)
            _check_streams_sparse(key, slot, bool(head[3]), streams, raw_regs, norm_ctx, strides_cache)
            blob = [
                (
                    m,
                    norm_ctx.get(m, 0)
                    if (v := raw_regs.get(m)) is None
                    else (0 if mkpack.disabled_stream(m, v) else v),
                )
                for m in methods
            ]
    else:
        probe = rec['probe']
        regs = probe['records'][0]['regs']
        check_streams(key, slot, bool(head[3]), streams, regs, strides_cache=strides_cache)
        targets = probe['targets']
        index = probe['index']
        form = probe['form']
        if storage_mask or shadow_word or (flags & 256):
            methods = _blob_methods(varying, targets, storage_mask, bool(shadow_word), bool(flags & 256))
        elif varying_by_targets is not None:
            methods = varying_by_targets.get(targets)
            if methods is None:
                methods = varying_by_targets[targets] = [
                    m for m in varying if m not in PROGRAM_OFFSETS and not mkpack.foreign(m, targets)
                ]
        else:
            methods = [m for m in varying if m not in PROGRAM_OFFSETS and not mkpack.foreign(m, targets)]
        blob = [(m, regs.get(m, 0)) for m in methods]
    extras = rec.get('extras')
    if extras:
        blob += extras
    far_bin = struct.pack(f'<{2 * far_entries}I', *far[: 2 * far_entries]) if far_entries else b''
    tess_progs = rec.get('tess_programs')
    rec_variants = rec.get('variants')
    return {
        'index': index,
        'key': key,
        'form': form,
        'vs': prog_index[_pid(rec['programs'][0], pid_cache, prog_hashes)],
        'fs': (
            prog_index[_pid(rec['programs'][1], pid_cache, prog_hashes)]
            if rec['programs'][1]['image']
            else packfile.NO_PROGRAM
        ),
        'blob': blob,
        'restore': rec.get('restore', []),
        'tess': [prog_index[_pid(t, pid_cache, prog_hashes)] for t in tess_progs] if tess_progs else [0, 0],
        'runtime_head': head,
        'pulled_stride': pulled,
        'stride_twin': stride_twin,
        'amplification_layer_word': layer_word,
        'amplification_viewport_word': viewport_word,
        'guest_base_word': list(guest_base_word),
        'guest_base_slot': list(guest_base_slot),
        'push': push_list,
        'push_metadata': bool(flags & 4),
        'turn_refused': bool(flags & 64),
        'amplification_instanced': bool(flags & 128),
        'raster_ordered': bool(flags & 256),
        'half_blend_color_word': half,
        'xr_slots': xr_slots,
        'storage_mask': storage_mask,
        'storage_write_mask': storage_write_mask,
        'storage_samples': storage_samples,
        'storage_tests': storage_tests,
        'storage_blend_mask': storage_blend_mask,
        'storage_blend_model': storage_blend_model,
        'depth_test_word': depth_word,
        'stencil_test_word': stencil_word,
        'test_flags': test_flags,
        'shadow_stencil_word': shadow_word,
        'depth_tic': depth_tic,
        'stencil_tic': stencil_tic,
        'storage_tic': storage_tic,
        'set_size': set_bytes,
        'entries': entries_of(p, entries, rec['samplers'], constexpr_tsc, far_bin, tsc_index),
        'vbs': [{'stream': 0, 'slot': slot, 'stride': stride}] if slot != 0xFF else [],
        'vertex_streams': list(streams),
        'array_length_word': array_length_word,
        'viewport_count_word': viewport_count_word,
        'fetch': bool(flags & 1),
        'clears': 0,
        'problems': [],
        'bound_entries': bound_entries | far_bits[0] << packfile.PACK_ENTRIES,
        'memory_entries': memory_entries | far_bits[1] << packfile.PACK_ENTRIES,
        'root_table_word': list(v20[0:2]),
        'status_word': list(v20[2:4]),
        'root_slots': list(v20[4:6]),
        'heap': (
            [{'class': heap_words[2 * i], 'offset': heap_words[2 * i + 1]} for i in range(heap_arrays)]
            if heap_arrays
            else []
        ),
        'heap_bytes': heap_bytes,
        'spill_entry': spill_entry,
        'spill': [spill[: spill_words[0]], spill[spill_words[0] : spill_words[0] + spill_words[1]]],
        'uniform': uniform,
        'fetch_rung': list(fetch_rung),
        'iterated_name': rec.get('iterated', ''),
        'fs_image': rec['programs'][1]['image'],
        'written_format': written_format,
        'variants': (
            [
                {
                    'stage': 0 if i < vertex_variants else 1,
                    'assume': v['assume'],
                    'program': prog_index[_pid(v['program'], pid_cache, prog_hashes)],
                    'memory': v['memory'],
                }
                for i, v in enumerate(rec_variants)
            ]
            if rec_variants
            else []
        ),
    }


def init_records(path: str) -> list[tuple[int, int, int, int]]:
    """Give the context init as the pack holds it: each method's subchannel, method, word and relocation (I lines)."""
    with open(path) as f:
        rows = [line.split()[1:] for line in f if line.startswith('I ')]
    return [(int(sc), int(m, 16), int(d, 16), int(reloc)) for sc, m, d, reloc in rows]


def draw_context(post: dict[int, int]) -> dict[int, int]:
    """Give the registers a state's draw meets but does not set: post-init's, as draw_context.txt changes them."""
    context = dict(post)
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'draw_context.txt')) as f:
        for line in f:
            if not line.strip() or line.startswith('#'):
                continue
            method, value = line.split()
            if value == '-':
                context.pop(int(method, 16), None)
            else:
                context[int(method, 16)] = int(value, 16)
    return context


def gather(
    buckets: list[str], context: dict[int, int], pid_cache: dict[int, str] | None = None
) -> tuple[list[dict], list[dict]]:
    """Give the buckets' made states, each (form, key) once, their registers laid over `context`, and those refused."""
    states, seen, refused = [], set(), []
    for d in buckets:
        for rec in load_records(os.path.join(d, 'records.bin'))[0]:
            flags = PIPELINE.unpack_from(rec['pipeline'])[12] if rec['outcome'] == 0 else 0
            form = 'free' if flags & 32 else 'barrier' if flags & 2 else ''
            if (form, rec['key']) in seen:
                continue
            seen.add((form, rec['key']))
            if rec['outcome']:
                refused.append(rec)
            else:
                rec['form'] = form
                states.append(rec)
    split_identities(states, pid_cache)
    context_cache: dict[int, dict[int, int]] = {}
    for index, rec in enumerate(states):
        rec['probe'] = probe_of(rec, index, context, pid_cache=pid_cache, context_cache=context_cache)
    return states, refused


def probe_of(
    rec: dict,
    index: int,
    context: dict[int, int],
    *,
    pid_cache: dict[int, str] | None = None,
    context_cache: dict[int, dict[int, int]] | None = None,
) -> dict:
    """Give a made state as mkpack.py takes a probe's.

    Its registers are laid over `context`, less those of the targets its draw does not write (mkpack.targets).
    """
    n = mkpack.targets(rec['key'])
    if context_cache is not None:
        base = context_cache.get(n)
        if base is None:
            base = context_cache[n] = {
                m: 0 if mkpack.disabled_stream(m, v) else v for m, v in context.items() if not mkpack.foreign(m, n)
            }
        regs = dict(base)
        for m, v in rec['regs'].items():
            if not mkpack.foreign(m, n):
                regs[m] = 0 if mkpack.disabled_stream(m, v) else v
    else:
        regs = dict(context)
        regs.update(rec['regs'])
        regs = {m: 0 if mkpack.disabled_stream(m, v) else v for m, v in regs.items() if not mkpack.foreign(m, n)}
    programs = stage_programs(rec)
    ids = [_pid(program, pid_cache) for program in programs]
    for method, pid in zip(PROGRAM_OFFSETS, ids, strict=False):
        regs[method] = int(pid, 16) & 0xFFFFFFFF
    return {
        'index': index,
        'key': rec['key'],
        'form': rec['form'],
        'targets': n,
        'records': [{'regs': regs, 'prog': dict(zip((1, 5), ((i,) for i in ids), strict=False))}],
    }


def _compute_kernels_from_records(
    records: list[dict], constexpr_tsc: list[list[int]], laid: tuple, report: list[str]
) -> tuple[list[dict], list[dict]]:
    programs = {}
    for rec in records:
        if rec['outcome'] == 0:
            rec['program'], program = program_id(rec['program']), rec['program']
            programs[rec['program']] = program
    computes, skipped = kernels.from_records(records, constexpr_tsc)
    kernels.lay_out(computes, programs, *laid)
    report.append(f'{len(computes)} compute kernels, {len(skipped)} dispatch shapes left out')
    report += [f'  skipped kernel {key}: {why}' for key, why in skipped]
    facts = kernels.state_facts(records)
    report.append(f'{len(facts)} compute states answered')
    return computes, facts


def compute_kernels(
    buckets: list[str], constexpr_tsc: list[list[int]], laid: tuple, report: list[str]
) -> tuple[list[dict], list[dict]]:
    """Give the buckets' kernels (kernels.py) and answers, their programs appended to the heap image `laid` holds."""
    records = [rec for d in buckets for rec in load_records(os.path.join(d, 'records.bin'))[1]]
    return _compute_kernels_from_records(records, constexpr_tsc, laid, report)


def split_identities(
    states: list[dict], pid_cache: dict[int, str] | None = None, prog_hashes: dict[int, int] | None = None
) -> None:
    """Keep distinct splits of identical whole programs addressable, with one shared whole-program heap slot."""
    variants: dict[str, set[bytes]] = {}
    entries = []

    def add(owner: dict, prog: dict, split: dict | None) -> None:
        if not prog['image']:
            return
        whole = _pid(prog, pid_cache, prog_hashes)
        identity = (
            split['record']
            + b''.join(bytes.fromhex(_pid(p, pid_cache, prog_hashes).zfill(16)) for p in split['programs'])
            if split
            else b''
        )
        variants.setdefault(whole, set()).add(identity)
        entries.append((owner, prog, whole, identity))

    for rec in states:
        add(rec, rec['programs'][1], rec.get('split'))
        for v in rec.get('variants', ()):
            add(v, v['program'], v.get('split'))
    for owner, old, whole, identity in entries:
        if len(variants[whole]) > 1:
            if pid_cache is not None:
                pid_cache.pop(id(old), None)
            if prog_hashes is not None:
                prog_hashes.pop(id(old), None)
            updated = dict(old, identity=identity, storage_id=whole)
            if 'programs' in owner:
                owner['programs'][1] = updated
            else:
                owner['program'] = updated


def split_programs(
    states: list[dict],
    programs: dict[str, dict],
    pid_cache: dict[int, str] | None = None,
    prog_hashes: dict[int, int] | None = None,
) -> dict[str, dict]:
    """Give the states' splits by their whole program's id; their per-pixel programs and prologues join `programs`."""
    found = {}

    def add(whole: dict, split: dict | None) -> None:
        if not split:
            return
        fs, prologue = split['programs']
        ids = [_pid(fs, pid_cache, prog_hashes), _pid(prologue, pid_cache, prog_hashes)]
        programs.update(zip(ids, (fs, prologue), strict=True))
        found[_pid(whole, pid_cache, prog_hashes)] = splits.of_record(split['record'], *ids)

    for rec in states:
        add(rec['programs'][1], rec.get('split'))
        for v in rec.get('variants', ()):
            add(v['program'], v.get('split'))
    return found


def lay_out_variants(
    states: list[dict],
    programs: dict[str, dict],
    laid: tuple,
    report: list[str],
    pid_cache: dict[int, str] | None = None,
    prog_hashes: dict[int, int] | None = None,
) -> None:
    """Append the states' variant and tessellation programs to the heap image `laid` holds, after every generic one."""
    count = tessellating = 0
    place = packfile.place_graphics
    for rec in states:
        variants = rec.get('variants')
        if variants:
            count += len(variants)
            for v in variants:
                p = v['program']
                pid = _pid(p, pid_cache, prog_hashes)
                programs.setdefault(pid, p)
                place(pid, programs, *laid, prog_hashes=prog_hashes)
        tess = rec.get('tess_programs')
        if tess:
            tessellating += 1
            for p in tess:
                pid = _pid(p, pid_cache, prog_hashes)
                programs.setdefault(pid, p)
                place(pid, programs, *laid, prog_hashes=prog_hashes)
    report.append(f'{count} program variants, {tessellating} tessellation states')


def _split_direct_registers_py(
    states: list[dict],
    norm_ctx: dict[int, int],
    post: dict[int, dict[int, int]],
    pid_cache: dict[int, str] | None,
    prog_hashes: dict[int, int] | None,
) -> tuple[list[int], dict[int, int]]:
    post0 = post[0]
    state_count = len(states)
    target_counts = [0] * 8
    override_val: dict[int, int] = {}
    override_count: dict[int, int] = {}
    varies: set[int] = set()
    owned_fn = mkpack.owned
    target_of = mkpack._target_of
    disabled_fn = mkpack.disabled_stream
    ctx_get = norm_ctx.get
    ov_get = override_count.get
    unpack_from = struct.unpack_from

    for rec in states:
        mask = rec['targets']
        for t in range(8):
            if mask >> t & 1:
                target_counts[t] += 1
        seen_m: set[int] = set()
        for method, p in zip(PROGRAM_OFFSETS, stage_programs(rec), strict=False):
            seen_m.add(method)
            v = int(_pid(p, pid_cache, prog_hashes), 16) & 0xFFFFFFFF
            if v != ctx_get(method, 0):
                cnt = ov_get(method, 0)
                if cnt == 0:
                    override_val[method] = v
                elif override_val[method] != v:
                    varies.add(method)
                override_count[method] = cnt + 1
        regs_bin = rec.get('regs_bin')
        if regs_bin:
            words = unpack_from(f'<{len(regs_bin) >> 2}I', regs_bin)
            for i in range(len(words) - 2, -1, -2):
                m = words[i]
                if m in seen_m:
                    continue
                seen_m.add(m)
                t = target_of(m)
                if t >= 0 and not (mask >> t & 1):
                    continue
                v = words[i + 1]
                if 0x1C00 <= m < 0x1E00 and ((m - 0x1C00) & 0xF) == 0 and not (v & 0x1000):
                    v = 0
                if v != ctx_get(m, 0):
                    cnt = ov_get(m, 0)
                    if cnt == 0:
                        override_val[m] = v
                    elif override_val[m] != v:
                        varies.add(m)
                    override_count[m] = cnt + 1
        elif 'regs' in rec:
            for m, v in rec['regs'].items():
                if m in seen_m:
                    continue
                seen_m.add(m)
                t = target_of(m)
                if t >= 0 and not (mask >> t & 1):
                    continue
                if disabled_fn(m, v):
                    v = 0
                if v != ctx_get(m, 0):
                    cnt = ov_get(m, 0)
                    if cnt == 0:
                        override_val[m] = v
                    elif override_val[m] != v:
                        varies.add(m)
                    override_count[m] = cnt + 1

    candidates = set(post0) | set(norm_ctx) | set(override_count)
    varying: list[int] = []
    baseline: dict[int, int] = {}
    for m in sorted(candidates):
        if owned_fn(m):
            continue
        t = target_of(m)
        relevant = state_count if t < 0 else target_counts[t]
        if relevant == 0:
            continue
        ov = ov_get(m, 0)
        if m in varies or (0 < ov < relevant):
            varying.append(m)
        else:
            first = override_val[m] if ov == relevant else ctx_get(m, 0)
            if first != post0.get(m, 0):
                baseline[m] = first
    return varying, baseline


def _split_direct_registers(
    states: list[dict],
    norm_ctx: dict[int, int],
    post: dict[int, dict[int, int]],
    pid_cache: dict[int, str] | None = None,
    prog_hashes: dict[int, int] | None = None,
) -> tuple[list[int], dict[int, int]]:
    if not states:
        return [], {}
    post0 = post[0]
    scan_fn = _REG_SCAN_C
    if (
        scan_fn is not None
        and all(0 <= m < _METHOD_LIMIT and (m & 3) == 0 for m in post0)
        and all(0 <= m < _METHOD_LIMIT and (m & 3) == 0 for m in norm_ctx)
    ):
        scan = _RegScanState()
        ctypes.memmove(scan.owned, _OWNED_TABLE, _METHOD_SLOTS)
        defaults = scan.defaults
        for m, v in norm_ctx.items():
            defaults[m >> 2] = v
        scan_ptr = ctypes.byref(scan)
        ok = True
        for rec in states:
            regs_bin = rec.get('regs_bin')
            if regs_bin is None:
                ok = False
                break
            progs = stage_programs(rec)
            n_progs = len(progs)
            if n_progs >= 1:
                has_vs = 1
                vs_lo = int(_pid(progs[0], pid_cache, prog_hashes), 16) & 0xFFFFFFFF
            else:
                has_vs = 0
                vs_lo = 0
            if n_progs >= 2:
                has_fs = 1
                fs_lo = int(_pid(progs[1], pid_cache, prog_hashes), 16) & 0xFFFFFFFF
            else:
                has_fs = 0
                fs_lo = 0
            if scan_fn(scan_ptr, regs_bin, len(regs_bin), rec['targets'], has_vs, vs_lo, has_fs, fs_lo) != 0:
                ok = False
                break
        if ok:
            varying: list[int] = []
            baseline: dict[int, int] = {}
            state_count = scan.state_count
            target_counts = tuple(scan.target_count[t] for t in range(8))
            owned_table = _OWNED_TABLE
            override_count = scan.override_count
            override_val = scan.override_val
            varies = scan.varies
            target_of = mkpack._target_of
            for idx in range(_METHOD_SLOTS):
                if owned_table[idx]:
                    continue
                m = idx << 2
                ov = override_count[idx]
                default = defaults[idx]
                p0 = post0.get(m, 0)
                if ov == 0 and default == p0:
                    continue
                t = target_of(m)
                relevant = state_count if t < 0 else target_counts[t]
                if relevant == 0:
                    continue
                if varies[idx] or (0 < ov < relevant):
                    varying.append(m)
                else:
                    first = override_val[idx] if ov == relevant else default
                    if first != p0:
                        baseline[m] = first
            return varying, baseline
    return _split_direct_registers_py(states, norm_ctx, post, pid_cache, prog_hashes)


def write_programs(path: str, programs: dict[str, dict]) -> None:
    """Write the programs as mkprograms.py does (nvdec names a bound program by them: test/eq.sh RAWCAP_PROGRAMS)."""
    pack_head = _NVPG_HEAD
    with open(path, 'wb', buffering=1 << 20) as f:
        write = f.write
        for p in programs.values():
            image = p['image']
            cbufs = p['cbufs']
            data = p['data']
            write(pack_head(b'NVPG', len(image) - 80, len(cbufs), len(data)))
            if cbufs:
                write(bytes(cbufs))
            write(image)
            if data:
                write(data)


# The forms a variant record's name holds (runtime/pack.h variantNameAt), as the report counts them
VARIANT_FORMS = (
    ('tests=', 'of a test class'),
    ('cubic', 'of cubic samplers'),
    ('xrs=', 'of sampled two-plane textures'),
    ('wtex=', 'of written formats'),
)


def variant_report(states: list[dict], *, vnames: list[str] | None = None) -> list[str]:
    """Give the report's count of variant records by form, then each sampled two-plane variant a corpus line named."""
    named = [packfile.variant_name(rec['key']) for rec in states] if vnames is None else vnames
    counts = ', '.join(f'{sum(1 for n in named if tag in n)} {what}' for tag, what in VARIANT_FORMS)
    sampled = dict.fromkeys(
        (n, rec['key']) for rec, n in zip(states, named, strict=True) if 'xrs=' in n and 'tests=' not in n
    )
    return [f'{sum(1 for n in named if n)} variant records: {counts}'] + [
        f'  sampled two-plane variant ({n.removeprefix(" | ")}): {key[:150]}' for n, key in sampled
    ]


def read_option(buckets: list[str], name: str) -> str | None:
    if name not in buckets:
        return None
    at = buckets.index(name)
    with open(buckets[at + 1]) as f:
        text = f.read()
    del buckets[at : at + 2]
    return text


def read_reflections(buckets: list[str], report: list[str]) -> dict[tuple[bool, int], bytes]:
    reflections: dict[tuple[bool, int], bytes] = {}
    for d in buckets:
        for state, blob in read_records(os.path.join(d, 'records.bin'))[2].items():
            reflections.setdefault(state, blob)
    report.append(
        f'{sum(not c for c, _ in reflections)} render and {sum(c for c, _ in reflections)} compute reflections, '
        f'{len(set(reflections.values()))} distinct'
    )
    return reflections


def write_outputs(
    out_dir: str,
    pack: packfile.Pack,
    varying: list[int],
    programs: dict[str, dict],
    phase: Callable[[str], None],
    hashes: list[int] | None = None,
    vnames: list[str] | None = None,
) -> tuple[bytes, int, list[int]]:
    os.makedirs(out_dir, exist_ok=True)
    hdr, total_size, blob = packfile.write_pack(
        os.path.join(out_dir, 'pack.bin'), pack, hashes=hashes, vnames=vnames
    )
    phase('bytes')
    packfile.write_json(os.path.join(out_dir, 'pack.json'), pack, varying)
    phase('json')
    packfile.write_layouts(os.path.join(out_dir, 'layouts.txt'), pack)
    write_programs(os.path.join(out_dir, 'programs.bin'), programs)
    phase('files')
    return hdr, total_size, blob


def link_buckets(out_dir: str, buckets: list[str], inventory: str = '') -> tuple[list[str], dict[str, float]]:
    # Each step's seconds, printed (not in report.txt, which must not differ between two links of the same buckets)
    phases: dict[str, float] = {}
    since = [time.monotonic()]

    def phase(name: str) -> None:
        now = time.monotonic()
        phases[name] = now - since[0]
        since[0] = now

    pid_cache: dict[int, str] = {}
    prog_hashes: dict[int, int] = {}
    key_hashes: dict[int, int] = {}
    warm = next(d for d in buckets if os.path.exists(os.path.join(d, 'context.log')))
    _, post = mkpack.load_init(os.path.join(warm, 'context.log'))
    context = draw_context(post[0])
    norm_ctx = {m: (0 if mkpack.disabled_stream(m, v) else v) for m, v in context.items()}
    states: list[dict] = []
    seen: set[tuple[str, str]] = set()
    refused: list[dict] = []
    kernel_records: list[dict] = []
    reflections: dict[tuple[bool, int], bytes] = {}
    dfky_lines: list[tuple[int, int, int]] = []
    for d in buckets:
        b_states, b_kernels, b_reflections, b_fast = _read_records(os.path.join(d, 'records.bin'), raw_regs=True)
        for rec in b_states:
            flags = _PIPE_UNPACK(rec['pipeline'])[12] if rec['outcome'] == 0 else 0
            form = 'free' if flags & 32 else 'barrier' if flags & 2 else ''
            fkey = (form, rec['key'])
            if fkey in seen:
                continue
            seen.add(fkey)
            if rec['outcome']:
                refused.append(rec)
            else:
                rec['form'] = form
                states.append(rec)
        kernel_records.extend(b_kernels)
        for state, blob in b_reflections.items():
            reflections.setdefault(state, blob)
        dfky_lines.extend(b_fast)
    split_identities(states, pid_cache, prog_hashes)
    targets_fn = mkpack.targets
    vnames = [packfile.variant_name(rec['key']) for rec in states]
    for index, rec in enumerate(states):
        rec['index'] = index
        rec['targets'] = targets_fn(rec['key'])
    fast, tiers = fast_keys(dfky_lines)
    set_tiers(states, tiers, key_hashes, vnames=vnames)
    phase('gather')
    programs = {_pid(p, pid_cache, prog_hashes): p for rec in states for p in stage_programs(rec)}
    found = split_programs(states, programs, pid_cache, prog_hashes)
    report = [
        f'{len(states) + len(refused)} states made directly, {len(states)} records, {len(refused)} refused',
        *variant_report(states, vnames=vnames),
    ]
    phase('programs')
    varying, baseline = _split_direct_registers(states, norm_ctx, post, pid_cache, prog_hashes)
    report.append(f'{len(varying)} per-pipeline registers: ' + ' '.join(f'{m:x}' for m in varying))
    report.append(f'{len(baseline)} baseline registers over post-init')
    phase('registers')
    laid, split, tier0_programs, tier0_heap = lay_out_tiers(states, programs, found, report, pid_cache, prog_hashes)
    heap, prog_index, prog_recs = laid
    phase('tiers')
    constexpr_tsc: list[list[int]] = []
    tsc_index: dict[tuple[int, ...], int] = {}
    method_cache: dict[tuple[int, int, bool, bool], tuple] = {}
    strides_cache: dict[str, dict[int, int]] = {}
    reg_lookup_ctx = _make_reg_lookup_ctx()
    pipe_hashes: dict[int, int] = {}
    pipe_vnames: dict[int, str] = {}
    pipes = []
    for rec, vn in zip(states, vnames, strict=True):
        pipe = pipeline_of(
            rec,
            varying,
            prog_index,
            constexpr_tsc,
            pid_cache=pid_cache,
            prog_hashes=prog_hashes,
            tsc_index=tsc_index,
            norm_ctx=norm_ctx,
            reg_lookup_ctx=reg_lookup_ctx,
            method_cache=method_cache,
            strides_cache=strides_cache,
        )
        pipe['tier'] = rec['tier']
        pid_obj = id(pipe)
        pipe_hashes[pid_obj] = key_hashes[id(rec)]
        pipe_vnames[pid_obj] = vn
        pipes.append(pipe)
    pipes.sort(key=lambda rec: (rec['tier'], pipe_hashes[id(rec)]))
    phase('pipelines')
    pipes, iterated = fetchfree_link.attach(pipes, report)
    phase('fetchfree')
    computes, compute_facts = _compute_kernels_from_records(kernel_records, constexpr_tsc, laid, report)
    phase('kernels')
    init_recs = init_records(os.path.join(warm, 'context.log'))
    declared, kinds = archives.declared(inventory, archives.refused_keys(states, refused))
    held = archives.held_kernels([k['key'] for k in computes])
    report.append(archives.report(declared, kinds, held))
    report.append(
        f'{sum(not c for c, _ in reflections)} render and {sum(c for c, _ in reflections)} compute reflections, '
        f'{len(set(reflections.values()))} distinct'
    )
    phase('reflections')
    pack = packfile.Pack(
        pipes,
        prog_recs,
        constexpr_tsc,
        baseline,
        init_recs,
        heap,
        computes,
        split,
        archives.section(declared, held),
        iterated,
        compute_facts,
        reflections,
        fast,
        tier0_programs,
        tier0_heap,
    )
    segments.build_tier0_segments(pack, report)
    phase('segments')
    hdr, pack_size, blob = write_outputs(
        out_dir,
        pack,
        varying,
        programs,
        phase,
        hashes=[pipe_hashes[id(r)] for r in pack.pipes],
        vnames=[pipe_vnames[id(r)] for r in pack.pipes],
    )
    unshared = sum(len(p['blob']) * 2 for p in pipes)
    report.append(
        f'pack.bin {pack_size // 1024} KiB: {len(pipes)} pipelines, {len(computes)} kernels, '
        f'{len(prog_recs)} programs, {len(split)} splits, {len(constexpr_tsc)} constexpr samplers, '
        f'{len(blob)} blob dwords ({unshared} unshared), {len(baseline)} baseline regs'
    )
    report.append(packfile.sections_line(hdr))
    report += [f'  refused ({rec["why"]}): {rec["key"][:150]}' for rec in refused]
    with open(os.path.join(out_dir, 'report.txt'), 'w') as f:
        f.write('\n'.join(report) + '\n')
    return report, phases


def main() -> None:
    out_dir, *buckets = sys.argv[1:]
    inventory = read_option(buckets, '--archives') or ''
    report, phases = link_buckets(out_dir, buckets, inventory)
    print('\n'.join(report))  # the refused states too: a state the pack drops is named in the build's log
    print('link seconds: ' + ', '.join(f'{name} {s:.1f}' for name, s in phases.items()))


if __name__ == '__main__':
    main()
