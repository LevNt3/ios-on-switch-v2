"""extract.py's one path for function hints, over a fake kernelcache."""

import unittest

from kits.SwitchABI import extract

CODE = {0x1000: [0xD65F03C0], 0x2000: [0xB9401C00, 0xD65F03C0]}


def body(at: int, count: int) -> list[int] | None:
    return CODE[at][:count] if at in CODE else None


def find(hint: dict) -> int:
    return {'a string': 0x1000}[hint['string']]


def located(hints: dict) -> tuple[dict, dict]:
    return extract.functions(body, find, {'hints': {'functions': hints}})


class FunctionsTest(unittest.TestCase):
    def test_every_hint_kind(self):
        addresses, found = located(
            {
                'gone': 'unported',
                'direction': {'at': '0x2000', 'body': 'b9401c00 d65f03c0', 'why': 'ldr w0, [x0, #0x1c]'},
                'named': {'string': 'a string', 'up': 0},
            }
        )
        self.assertEqual(addresses, {'direction': '0x2000', 'gone': 'unported', 'named': '0x1000'})
        self.assertEqual(found['direction'], 'ldr w0, [x0, #0x1c]')
        self.assertEqual(found['named'], 'references "a string"')

    def test_other_words_are_refused(self):
        with self.assertRaises(SystemExit):
            located({'direction': {'at': '0x2000', 'body': 'b9402000', 'why': ''}})

    def test_an_address_no_function_starts_at_is_refused(self):
        with self.assertRaises(SystemExit):
            located({'direction': {'at': '0x2004', 'body': 'd65f03c0', 'why': ''}})

    def test_a_body_holding_a_bti_landing_pad_is_refused(self):
        with self.assertRaises(SystemExit) as refused:
            located({'direction': {'at': '0x2000', 'body': 'd503245f b9401c00', 'why': ''}})
        self.assertIn('BTI', str(refused.exception))

    def test_a_plain_kernelcache_reads_the_words_where_the_table_binds(self):
        words = {0x2000: 0xB9401C00, 0x2004: 0xD65F03C0}
        plain = extract.plain_body(words.__getitem__)
        self.assertEqual(plain(0x2000, 2), [0xB9401C00, 0xD65F03C0])


PURE = 0xDEAD
SUPER = [(0, 0x10, 1), (1, 0x11, 2)]


class FakeFileset:
    """A class of four slots below a superclass of two: slots 2 and 3 its own."""

    def __init__(self, added: list[tuple[int, int, int]]):
        self.classes = {'Super': {'methods': SUPER}}
        self.own = SUPER + added

    def slots(self, cls: str) -> list[tuple[int, int, int]]:
        return SUPER if cls == 'Super' else self.own


def pac(root: str) -> int:
    return extract.kernelcache.discriminator(root)


def placed(added: list[tuple[int, int, int]], hints: dict[str, str]) -> tuple[dict, list[str]]:
    interface = {
        'class': 'Own',
        'superclass': 'Super',
        'methods': {'a': {'decl': 'virtual int a()', 'pac': 'root_a'}},
    }
    _, _, named, _, errors = extract.layout(FakeFileset(added), interface, {'hints': {'layout': hints}}, PURE)
    return named, errors


class LayoutTest(unittest.TestCase):
    def test_a_slot_alone_with_the_methods_pac_is_named_by_it(self):
        self.assertEqual(placed([(2, 0x20, pac('root_a')), (3, 0x30, 7)], {}), ({2: 'a'}, []))

    def test_a_hinted_method_takes_no_other_slot_that_shares_its_pac(self):
        self.assertEqual(placed([(2, 0x20, pac('root_a')), (3, 0x30, pac('root_a'))], {'2': 'a'}), ({2: 'a'}, []))

    def test_two_slots_with_the_methods_pac_and_no_hint_are_refused(self):
        named, errors = placed([(2, 0x20, pac('root_a')), (3, 0x30, pac('root_a'))], {})
        self.assertNotIn('a', named.values())
        self.assertIn('a: slots [2, 3] all carry the PAC of root_a; a hint must place it', errors)


CONSTANT_HINT = {'value': '0x1c', 'at': '0x2000', 'word': 'b9401c00', 'why': 'ldr w0, [x0, #0x1c]'}


class PlainConstantsTest(unittest.TestCase):
    def errors(self, table_value: str, word: int = 0xB9401C00) -> list[str]:
        table = {'constants': {'count': table_value}, 'hints': {'constants': {'count': CONSTANT_HINT}}}
        return extract.plain_constant_errors({0x2000: word}.__getitem__, table)

    def test_a_matching_word_and_value_pass(self):
        self.assertEqual(self.errors('0x1c'), [])

    def test_another_word_is_refused(self):
        self.assertEqual(len(self.errors('0x1c', word=0xB9402000)), 1)

    def test_a_value_the_hint_does_not_show_is_refused(self):
        self.assertEqual(len(self.errors('0x20')), 1)


if __name__ == '__main__':
    unittest.main()
