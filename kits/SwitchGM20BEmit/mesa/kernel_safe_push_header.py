"""Generate Mesa's nv_push_cl*.h and make it safe for the kernel in one process.

class_parser.py's output is used unchanged: its push helpers stay byte for byte. Stdio, util/macros.h and the
method-dump declarations (FILE *, nv_push_cl*.c) go, and the class header is named from Mesa's headers directory
(SWITCH_GM20B_INCLUDES). Its users see it as a system header, as Mesa's build has it.
"""

import argparse
import os
import re
import sys

import class_parser
import util


def kernel_safe(text: str, class_header: str) -> str:
    replacements = [
        ('#include <assert.h>\n', ''),
        ('#include <stdio.h>\n', ''),
        ('#include "util/macros.h"\n', '#include "nv_push_compat.h"\n'),
        (f'#include "{class_header}"\n', f'#include "nvidia/classes/{class_header}"\n'),
    ]
    for old, new in replacements:
        if old not in text:
            sys.exit(f"kernel_safe_push_header: Mesa's generated header has no {old.strip()!r}")
        text = text.replace(old, new)
    dumps = re.compile(
        r'\nconst char \*P_PARSE_\w+_MTHD\(uint16_t idx\) ATTRIBUTE_COLD;\n'
        r'void P_DUMP_\w+_MTHD_DATA\(FILE \*fp, uint16_t idx, uint32_t data,\n'
        r'\s+const char \*prefix\) ATTRIBUTE_COLD;\n'
    )
    text, count = dumps.subn('\n', text)
    if count != 1:
        sys.exit("kernel_safe_push_header: Mesa's generated header's dump declarations changed")
    guard = 'SWITCH_NV_PUSH_' + class_header.removesuffix('.h').upper() + '_H'
    return f'#ifndef {guard}\n#define {guard}\n#pragma clang system_header\n{text}#endif\n'


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument('--in-h', required=True)
    parser.add_argument('--out-mesa')
    parser.add_argument('--out-safe')
    parser.add_argument('--out-c')
    args = parser.parse_args()

    clheader = os.path.basename(args.in_h)
    nvcl = class_parser.nvcl_for_filename(clheader)
    with open(args.in_h, encoding='utf-8') as f:
        version, methods = class_parser.parse_header(nvcl, f)

    environment = {
        'clheader': clheader,
        'nvcl': nvcl,
        'version': version,
        'methods': list(methods.values()),
        'prev_mod': None,
        'prev_methods': {},
        'prev_nvcl': None,
        'any_method_removed': False,
        'to_camel': class_parser.to_camel,
        'bs': '\\',
        'header': os.path.basename(args.out_mesa) if args.out_mesa else f'nv_push_{clheader}',
    }

    rendered_h = class_parser.TEMPLATE_H.render(**environment)
    if args.out_mesa:
        with open(args.out_mesa, 'w', encoding='utf-8') as f:
            f.write(rendered_h)
    if args.out_safe:
        with open(args.out_safe, 'w', encoding='utf-8') as f:
            f.write(kernel_safe(rendered_h, clheader))
    if args.out_c:
        util.write_template(args.out_c, class_parser.TEMPLATE_C, environment)


if __name__ == '__main__':
    main()
