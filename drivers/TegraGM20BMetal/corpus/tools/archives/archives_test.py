"""The archive readers on buffers laid out as Apple's are: one AIRP render state and one pipelines.desc render state.

The expected lines are the corpus lines the device journals for the same descriptors (fields Metal defaults written at
their defaults, constants at their type's size).
"""

import struct
import unittest

from drivers.TegraGM20BMetal.corpus.tools.archives import airp, declared, desc, gpubin
from drivers.TegraGM20BMetal.corpus.tools.archives.model import Constant, Function, Pipeline
from tools.gpu.shaders.metallib import Constant as Declared


class FlatBuffer:
    """A FlatBuffers writer enough for the tests: each object after the one that points at it."""

    def __init__(self, identifier: bytes) -> None:
        self.data = bytearray(struct.pack('<I', 8) + identifier)

    def _place(self, value: object) -> int:
        while len(self.data) % 4:
            self.data += b'\0'
        at = len(self.data)
        if isinstance(value, str):
            self.data += struct.pack('<I', len(value)) + value.encode() + b'\0'
        elif isinstance(value, bytes):
            self.data += value
        elif isinstance(value, list):
            self.data += struct.pack('<I', len(value)) + bytes(4 * len(value))
            for k, item in enumerate(value):
                slot = at + 4 + 4 * k
                struct.pack_into('<I', self.data, slot, self._place(item) - slot)
        else:
            at = self.table(value)
        return at

    def table(self, fields: dict[int, tuple[int, object]]) -> int:
        """Write a table: field number -> (width, scalar) or (0, object an offset points at)."""
        layout, offset = {}, 4
        for number, (width, _) in sorted(fields.items()):
            size = width or 4
            offset += -offset % size
            layout[number] = offset
            offset += size
        count = max(fields, default=-1) + 1
        vtable = struct.pack(f'<{2 + count}H', 4 + 2 * count, offset, *(layout.get(i, 0) for i in range(count)))
        pad = -len(vtable) % 4
        self.data += vtable + bytes(pad)
        at = len(self.data)
        self.data += struct.pack('<i', len(vtable) + pad) + bytes(offset - 4)
        for number, (width, value) in fields.items():
            if width:
                self.data[at + layout[number] : at + layout[number] + width] = int(value).to_bytes(width, 'little')
        for number, (width, value) in fields.items():
            if not width:
                field = at + layout[number]
                struct.pack_into('<I', self.data, field, self._place(value) - field)
        return at

    def finish(self, root: dict[int, tuple[int, object]]) -> bytes:
        struct.pack_into('<I', self.data, 0, self.table(root))
        return bytes(self.data)


class AirpTest(unittest.TestCase):
    def test_render_state(self):
        color0 = {0: (2, 80), 2: (1, 1), 6: (1, 5), 5: (1, 5)}
        color1 = {0: (2, 55), 1: (1, 8), 2: (1, 1), 6: (1, 1)}
        vertex = {0: (0, [{0: (1, 29), 2: (4, 1)}, {0: (1, 27), 1: (4, 8), 2: (4, 1)}]), 1: (0, [{}, {2: (8, 16)}])}
        targets = {9: (0, [color0, color1]), 10: (2, 252), 4: (4, 1)}
        state = {
            0: (0, 'quad_vertex'),
            1: (0, '__air_resolved__::tinted_0'),
            2: (0, {1: (0, vertex), 20: (0, {0: (0, ['__air_resolved__::fetch_0'])})}),
            3: (0, targets),
        }
        buffer = FlatBuffer(b'AIRP').finish({1: (1, 1), 2: (1, 1), 3: (0, state)})
        archive = airp.Archive.__new__(airp.Archive)
        archive.source, archive.owner, archive.hashes = '/x/archive.metallib', 'X.framework', {}
        archive.descriptors = buffer
        archive.specialized = {'tinted': gpubin.Specialization('tint_fragment', ((3, 53, b'\1'), (0, 50, b'\2\0')))}
        (p,) = archive.pipelines()
        self.assertEqual(
            p.line(),
            'R ok=1 label=- samples=1 topo=0 ds=252/0 c0=80:15:1:1:5:0:1:5:0 c1=55:8:1:1:1:0:1:0:0'
            ' a0=29:0:1:16:1:1 a1=27:8:1:16:1:1 | v quad_vertex  | f tint_fragment #0:50:0200 #3:53:01 | vl fetch  | ',
        )

    @staticmethod
    def _tag(fourcc: bytes, payload: bytes) -> bytes:
        return fourcc + struct.pack('<H', len(payload)) + payload

    def _mini_metallib(
        self,
        entries: list[tuple[str, int, bytes, bytes | None]],
        airc: bytes = b'',
    ) -> bytes:
        listing = bytearray(struct.pack('<I', len(entries)))
        for name, ftype, fhash, base_hash in entries:
            e = bytearray(4)
            e += self._tag(b'ALIS' if base_hash is not None else b'NAME', name.encode() + b'\0')
            e += self._tag(b'TYPE', bytes([ftype]))
            e += self._tag(b'HASH', fhash)
            if base_hash is not None:
                e += self._tag(b'SPCI', b'\0' + base_hash)
            e += b'ENDT'
            struct.pack_into('<I', e, 0, len(e))
            listing += e
        head = bytearray(0x58)
        head[0:4] = b'MTLB'
        struct.pack_into('<Q', head, 0x18, len(head))
        body = bytes(head) + bytes(listing) + airc
        struct.pack_into('<Q', head, 0x10, len(body))
        return bytes(head) + bytes(listing) + airc

    def _air_binary(
        self,
        metallibs: list[bytes],
        modules: list[tuple[bytes, int]],
        descriptors: list[bytes],
        objects: list[tuple[int, int, int]],
        object_indices: list[tuple[int, int]] = (),
    ) -> bytes:
        note_names = ['AIR_METALLIB', 'AIR_MODULE', 'AIR_DESCRIPTOR', 'AIR_OBJECT']
        if object_indices:
            note_names.append('AIR_OBJECT_INDEX')
        hdr_size = 32 + 40 * len(note_names)
        data = bytearray(hdr_size)
        note_hdr_offs = {}
        for name in note_names:
            note_hdr_offs[name] = len(data)
            data += bytes(16)

        def append_aligned(blob: bytes) -> int:
            data.extend(bytes(-len(data) % 16))
            off = len(data)
            data.extend(blob)
            return off

        ml_locs = [(append_aligned(m), len(m)) for m in metallibs]
        desc_locs = [(append_aligned(d), len(d)) for d in descriptors]

        ml_table = b''.join(struct.pack('<16sQQQ', bytes(16), off, sz, 0) for off, sz in ml_locs)
        mod_table = b''.join(struct.pack('<32sII', fhash, ml_idx, 0) for fhash, ml_idx in modules)
        desc_table = b''.join(struct.pack('<32sQQQ', bytes(32), off, sz, 16) for off, sz in desc_locs)
        obj_table = b''.join(struct.pack('<9I', idx, didx, 0, 0, 0, 0, 0, 0, fl) for idx, didx, fl in objects)
        oi_table = b''.join(struct.pack('<6I', m0, m1, 0, 0, 0, 0) for m0, m1 in object_indices)

        tables = {
            'AIR_METALLIB': (append_aligned(ml_table), len(metallibs)),
            'AIR_MODULE': (append_aligned(mod_table), len(modules)),
            'AIR_DESCRIPTOR': (append_aligned(desc_table), len(descriptors)),
            'AIR_OBJECT': (append_aligned(obj_table), len(objects)),
        }
        if object_indices:
            tables['AIR_OBJECT_INDEX'] = (append_aligned(oi_table), len(object_indices))

        struct.pack_into(
            '<8I', data, 0, gpubin.MACHO, gpubin.APPLE_GPU, 0, 13, len(note_names), 40 * len(note_names), 0, 0
        )
        at = 32
        for name in note_names:
            t_off, t_cnt = tables[name]
            struct.pack_into('<QQ', data, note_hdr_offs[name], t_off, t_cnt)
            owner = name.encode().ljust(16, b'\0')
            struct.pack_into('<2I16sQQ', data, at, gpubin.LC_NOTE, 40, owner, note_hdr_offs[name], 16)
            at += 40
        return bytes(data)

    def test_lc_note_anonymous_airc_specializations_for_compute_and_render(self):
        base_k = b'\x11' * 32
        spec_k0, spec_k1 = b'\x12' * 32, b'\x13' * 32
        base_v, base_f = b'\x21' * 32, b'\x22' * 32
        spec_f0, spec_f1 = b'\x23' * 32, b'\x24' * 32

        airc_k0 = FlatBuffer(b'AIRC').finish(
            {2: (0, {0: (0, 'k_down'), 2: (0, [{0: (2, 0), 1: (1, 53), 2: (0, b'\x00')}])})}
        )
        airc_k1 = FlatBuffer(b'AIRC').finish(
            {2: (0, {0: (0, 'k_down'), 2: (0, [{0: (2, 0), 1: (1, 53), 2: (0, b'\x01')}])})}
        )
        airc_f0 = FlatBuffer(b'AIRC').finish(
            {2: (0, {0: (0, 'f_cube'), 2: (0, [{0: (2, 6), 1: (1, 53), 2: (0, b'\x00')}])})}
        )
        airc_f1 = FlatBuffer(b'AIRC').finish(
            {2: (0, {0: (0, 'f_cube'), 2: (0, [{0: (2, 6), 1: (1, 53), 2: (0, b'\x01')}])})}
        )

        ml_base = self._mini_metallib([('v_quad', 0, base_v, None), ('k_plain', 2, b'\x14' * 32, None)])
        ml_k0 = self._mini_metallib([('k_down', 2, base_k, None), ('__k_down_1', 2, spec_k0, base_k)], airc_k0)
        ml_k1 = self._mini_metallib([('k_down', 2, base_k, None), ('__k_down_1', 2, spec_k1, base_k)], airc_k1)
        ml_f0 = self._mini_metallib([('f_cube', 1, base_f, None), ('__f_cube_1', 1, spec_f0, base_f)], airc_f0)
        ml_f1 = self._mini_metallib([('f_cube', 1, base_f, None), ('__f_cube_1', 1, spec_f1, base_f)], airc_f1)

        desc_k = FlatBuffer(b'AIRP').finish({1: (1, 1), 2: (1, 2), 3: (0, {0: (0, 'k_down')})})
        desc_plain = FlatBuffer(b'AIRP').finish({1: (1, 1), 2: (1, 2), 3: (0, {0: (0, 'k_plain')})})
        desc_r = FlatBuffer(b'AIRP').finish(
            {
                1: (1, 1),
                2: (1, 1),
                3: (
                    0,
                    {
                        0: (0, '__air_resolved__::v_quad_0'),
                        1: (0, '__air_resolved__::f_cube_0'),
                        3: (0, {9: (0, [{0: (2, 80)}])}),
                    },
                ),
            }
        )

        binary = self._air_binary(
            metallibs=[ml_base, ml_k0, ml_k1, ml_f0, ml_f1],
            modules=[(base_v, 0), (b'\x14' * 32, 0), (spec_k0, 1), (spec_k1, 2), (spec_f0, 3), (spec_f1, 4)],
            descriptors=[desc_k, desc_plain, desc_r],
            objects=[(2, 0, 0), (3, 0, 0), (1, 1, 0), (0, 2, 4), (1, 2, 4), (2, 2, 4), (3, 2, 4)],
            object_indices=[(0, 4), (4, 0), (0, 5), (5, 0)],
        )
        archive = airp.Archive(binary, '/x/binaryArchive.g12p', 'X.framework')
        lines = sorted(p.line() for p in archive.pipelines())
        self.assertEqual(
            lines,
            [
                'C ok=1 form=d opt=0 max=0 tgm=0 label=- | k k_down #0:53:00 | ',
                'C ok=1 form=d opt=0 max=0 tgm=0 label=- | k k_down #0:53:01 | ',
                'C ok=1 form=d opt=0 max=0 tgm=0 label=- | k k_plain  | ',
                'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0 | v v_quad  | f f_cube #6:53:00 | ',
                'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0 | v v_quad  | f f_cube #6:53:01 | ',
            ],
        )
        self.assertEqual(archive.base_hash(Function('k_down')), base_k)
        self.assertEqual(archive.base_hash(Function('f_cube')), base_f)


class DescTest(unittest.TestCase):
    @staticmethod
    def _table(fields: dict[int, bytes]) -> bytes:
        return bytes([len(fields)]) + b''.join(bytes([n, len(v)]) + v for n, v in fields.items())

    def test_render_state(self):
        # sections: 0 libraries, 1-6 empty, 7 one render state
        function = struct.pack('<4I', 2, 16, 12, 1) + b'card_vertex\0'
        fragment = struct.pack('<4I', 2, 16, 12, 1) + b'card_fragment\0'
        color = self._table({0: struct.pack('<I', 0), 1: struct.pack('<I', 80), 2: struct.pack('<I', 1)})
        colors = struct.pack('<2I', 1, 8) + color
        fixed = 1 + 6 * 5
        pad = -fixed % 4
        vertex_at = fixed + pad
        fragment_at = vertex_at + len(function)
        colors_at = fragment_at + len(fragment)
        state = self._table(
            {
                1: struct.pack('<I', vertex_at),
                2: struct.pack('<I', fragment_at),
                8: struct.pack('<I', colors_at),
                9: struct.pack('<I', 252),
                0: struct.pack('<I', colors_at + len(colors)),
            }
        )
        state += b'\0' * pad + function + fragment + colors + b'Card\0'
        library = struct.pack('<2I', 1, 8) + b'default.metallib\0'
        sections = (
            [struct.pack('<2I', 1, 8) + library] + [struct.pack('<I', 0)] * 6 + [struct.pack('<2I', 1, 8) + state]
        )
        data = bytearray(struct.pack('<I', len(sections)) + bytes(4 * len(sections)))
        for i, section in enumerate(sections):
            data += b'\0' * (-len(data) % 4)
            struct.pack_into('<I', data, 4 + 4 * i, len(data))
            data += section
        (p,) = desc.Desc(bytes(data), '/x/Card.pipelinelib/pipelines.desc', 'X.framework').pipelines()
        self.assertEqual(
            p.line(),
            'R ok=1 label=Card samples=1 topo=0 ds=252/0 c0=80:15:1:1:0:0:1:0:0 | v card_vertex  | f card_fragment  | ',
        )


class RequiredTest(unittest.TestCase):
    def test_a_function_lacking_a_required_constant_is_marked(self):
        libraries = declared.Libraries.__new__(declared.Libraries)
        libraries.by_hash, libraries.constant_names = {}, {}
        libraries.by_name = {'sun_fsh': ['/L/default.metallib']}
        libraries.required = {'/L/default.metallib': {'sun_fsh': (Declared('red', 16, 7, True),)}}
        given = Function('sun_fsh', constants=[Constant(7, None, 16, bytes(2))])
        lacking = Function('sun_fsh', constants=[Constant(8, None, 16, bytes(2))])
        for f in (given, lacking):
            self.assertTrue(libraries.place(f, '/L/archive.metallib'))
        self.assertFalse(given.lacks_required)
        self.assertTrue(lacking.lacks_required)


class ModelTest(unittest.TestCase):
    def test_constants_by_index_then_name_at_their_types_size(self):
        f = Function('f', '/L/default.metallib', [Constant(None, 'b', 53, b'\1'), Constant(2, None, 50, b'\3')])
        self.assertEqual(f.stage(), 'f lib=/L/default.metallib #2:50:0300 b:53:01')

    def test_families(self):
        self.assertFalse(Pipeline('render', '', '', families=frozenset({1004})).for_device())
        self.assertTrue(Pipeline('render', '', '', excluded_families=frozenset({1004})).for_device())


if __name__ == '__main__':
    unittest.main()
