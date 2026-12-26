import re
import sys
from pathlib import Path

_DEFLATE_HELPER = """
static block_state dispatch_deflate_func(uint8_t id, deflate_state *s, int flush) {
    switch (id) {
    case 0: return deflate_stored(s, flush);
    case 1: return deflate_quick(s, flush);
    case 2: return deflate_fast(s, flush);
    case 3: return deflate_medium(s, flush);
    default: return deflate_slow(s, flush);
    }
}
"""

_DEFLATE_FUNCS = (
    'deflate_stored',
    'deflate_quick',
    'deflate_fast',
    'deflate_medium',
    'deflate_slow',
)

_OLD_TREE_DESCS = """static const static_tree_desc  static_l_desc =
{static_ltree, extra_lbits, LITERALS+1, L_CODES, MAX_BITS};

static const static_tree_desc  static_d_desc =
{static_dtree, extra_dbits, 0,          D_CODES, MAX_BITS};

static const static_tree_desc  static_bl_desc =
{(const ct_data *)0, extra_blbits, 0,   BL_CODES, MAX_BL_BITS};"""

_NEW_TREE_DESCS = """static static_tree_desc resolve_stat_desc(const static_tree_desc *tag) {
    uintptr_t k = (uintptr_t)tag;
    if (k == 1) return (static_tree_desc){static_ltree, extra_lbits, LITERALS+1, L_CODES, MAX_BITS};
    if (k == 2) return (static_tree_desc){static_dtree, extra_dbits, 0, D_CODES, MAX_BITS};
    return (static_tree_desc){(const ct_data *)0, extra_blbits, 0, BL_CODES, MAX_BL_BITS};
}"""


def _split_args(argv: list[str]) -> tuple[dict[str, Path], dict[str, Path]]:
    if '--' not in argv:
        raise SystemExit('usage: zlib_ng_gen SRCS... -- OUTS...')
    sep = argv.index('--')
    srcs = {Path(p).name: Path(p) for p in argv[:sep]}
    outs = {Path(p).name: Path(p) for p in argv[sep + 1 :]}
    return srcs, outs


def _write(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding='utf-8')


def _transform_deflate(src: str) -> str:
    src = src.replace('    compress_func func;\n} config;', '    uint8_t func_id;\n} config;')
    for idx, fn in enumerate(_DEFLATE_FUNCS):
        src = src.replace(f', {fn}}}', f', {idx}}}')
    src = src.replace('/* rank Z_BLOCK', f'{_DEFLATE_HELPER}\n/* rank Z_BLOCK', 1)
    src = src.replace('    compress_func func;\n', '    uint8_t func;\n')
    src = src.replace('configuration_table[s->level].func;', 'configuration_table[s->level].func_id;')
    src = src.replace('func != configuration_table[level].func', 'func != configuration_table[level].func_id')
    return src.replace(
        '(*(configuration_table[s->level].func))(s, flush)',
        'dispatch_deflate_func(configuration_table[s->level].func_id, s, flush)',
    )


def _transform_trees(tsrc: str) -> str:
    if _OLD_TREE_DESCS not in tsrc:
        raise SystemExit('static_tree_desc definitions not found in trees.c')
    tsrc = tsrc.replace(_OLD_TREE_DESCS, _NEW_TREE_DESCS, 1)
    tsrc = tsrc.replace('&static_l_desc', '(const static_tree_desc *)(uintptr_t)1')
    tsrc = tsrc.replace('&static_d_desc', '(const static_tree_desc *)(uintptr_t)2')
    tsrc = tsrc.replace('&static_bl_desc', '(const static_tree_desc *)(uintptr_t)3')
    tsrc = tsrc.replace(
        'const ct_data *stree  = desc->stat_desc->static_tree;\n    int elems             = desc->stat_desc->elems;',
        'static_tree_desc sd   = resolve_stat_desc(desc->stat_desc);\n'
        '    const ct_data *stree  = sd.static_tree;\n'
        '    int elems             = sd.elems;',
    )
    return tsrc.replace(
        'const ct_data *stree    = desc->stat_desc->static_tree;\n'
        '    const int *extra        = desc->stat_desc->extra_bits;\n'
        '    int base                = desc->stat_desc->extra_base;\n'
        '    unsigned int max_length = desc->stat_desc->max_length;',
        'static_tree_desc sd     = resolve_stat_desc(desc->stat_desc);\n'
        '    const ct_data *stree    = sd.static_tree;\n'
        '    const int *extra        = sd.extra_bits;\n'
        '    int base                = sd.extra_base;\n'
        '    unsigned int max_length = sd.max_length;',
    )


def main() -> None:
    srcs, outs = _split_args(sys.argv[1:])

    zlib_h = srcs['zlib.h.in'].read_text(encoding='utf-8').replace('@ZLIB_SYMBOL_PREFIX@', '')
    _write(outs['zlib.h'], zlib_h)

    zconf_h = (
        srcs['zconf.h.in']
        .read_text(encoding='utf-8')
        .replace('@ZLIB_SYMBOL_PREFIX@', '')
        .replace('#ifdef Z_HAVE_UNISTD_H', '#if 1')
    )
    _write(outs['zconf.h'], zconf_h)

    outs['zlib_name_mangling.h'].parent.mkdir(parents=True, exist_ok=True)
    outs['zlib_name_mangling.h'].write_bytes(srcs['zlib_name_mangling.h.empty'].read_bytes())

    zutil_h = (
        srcs['zutil.h']
        .read_text(encoding='utf-8')
        .replace(
            'extern z_const char * const PREFIX(z_errmsg)[10];',
            'extern char *switch_z_errmsg(int err);',
        )
    )
    zutil_h = re.sub(r'#define ERR_MSG\(err\) .*', '#define ERR_MSG(err) switch_z_errmsg(err)', zutil_h)
    _write(outs['zutil.h'], zutil_h)

    _write(outs['deflate_noptr.c'], _transform_deflate(srcs['deflate.c'].read_text(encoding='utf-8')))
    _write(outs['trees_noptr.c'], _transform_trees(srcs['trees.c'].read_text(encoding='utf-8')))


if __name__ == '__main__':
    main()
