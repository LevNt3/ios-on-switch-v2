#!/usr/bin/env python3
"""QuartzCore 27's backdrop capture by compute: the states of its kernel, from the layer states a device draws.

CA::OGL::MetalContext::capture_backdrop_surface_compute (24B119 0x184494d00) draws a capture with one kernel, in a
state of the context's own spec with some of it cleared (state_under). get_compute_pipeline_descriptor (0x18449e254)
makes that state: the kernel specialized by the spec's fragment constants (create_function_constants, whatever function
draws the spec) and a boolean for each flag of the capture, named "Kbd", a letter a flag set, "_", the fragment spec's
name.

usage: cacapture.py <qc-<build>.json> <kernel corpus> <out> <names>...
       writes the corpus's line of the kernel in every state a capture asks for under the layer states named
"""

import itertools
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import caname
import caspec
import caspec27

KERNEL = 'backdrop_capture_compute_tile_lph'
FLAGS = (
    ('s', 'fc_single_quad_backdrop'),
    ('d', 'fc_backdrop_downsample'),
    ('e', 'fc_backdrop_edge_clear'),
    ('m', 'fc_debug_backdrop_magenta'),
)
# Every set of flags a capture draws with: the debug option's magenta apart
LETTERS = tuple(''.join(c) for n in range(4) for c in itertools.combinations('sde', n))
# The fragment flags a capture keeps of the context's spec (the spec's word and 0x90673fff, its flags byte and 0xf):
# it clears the others, the vertex layout and S, and takes no mask image
KEEPS = frozenset('hxupes')
# The constants of a fragment function the kernel does not declare
_FRAGMENT_ONLY = frozenset(
    ('fc_framebuffer_fetch', 'fc_attachment_count', 'fc_perspective', *(f'fc_has_attachment_{k}' for k in range(3)))
)


def state_under(tables: caspec27.Tables27, layer: str, letters: str = '') -> str:
    """Give the name of the state a capture with the flags `letters` asks for where the context draws `layer`."""
    s = caspec27.decode(tables, layer)
    s.L = s.S = 0
    s.flags &= KEEPS
    for image in s.images:
        image.M = -1
    return f'Kbd{letters}_' + caname.encode(tables, s).partition('_')[2]


def constants(tables: caspec27.Tables27, name: str) -> list[caspec.Const] | None:
    """Give the kernel's constants in its state `name`, None where `name` is not such a state's."""
    head, underscore, fragment = name.partition('_')
    letters = head[3:]
    if not underscore or not head.startswith('Kbd') or [f for f, _ in FLAGS if f in letters] != list(letters):
        return None
    s = caspec27.Spec(tables.none)
    caspec27._decode_fragment(tables, s, fragment, 0)
    spec = [
        *caspec27._shader_constants(tables, s),
        *caspec27._image_constants(tables, s, 0),
        *caspec27._image_constants(tables, s, 1),
    ]
    flags = [caspec._const(constant, caspec.BOOL, letter in letters) for letter, constant in FLAGS]
    return [c for c in spec if c[0] not in _FRAGMENT_ONLY] + flags


def line(tables: caspec27.Tables27, shape: str, name: str) -> str:
    """Give the kernel's corpus line `shape` (its threads, imageblock and textures) in the state `name`."""
    head, state, stage, tail = shape.split(' | ')
    made = ' '.join(f'{k}:{t}:{v}' for k, t, v in sorted(constants(tables, name)))
    state = re.sub(r'label=\S+', f'label=com.apple.coreanimation.{name}', state)
    return ' | '.join((head, state, ' '.join(stage.split()[:3]) + ' ' + made, tail))


def states_under(tables: caspec27.Tables27, layers: list[str]) -> list[str]:
    """Give every state a capture asks for under `layers`, each once."""
    return sorted({state_under(tables, layer, letters) for layer in layers for letters in LETTERS})


def main() -> None:
    tables = caspec.Tables(sys.argv[1]).v27
    with open(sys.argv[2]) as f:
        (shape,) = (text.rstrip('\n') for text in f if f' | k {KERNEL} ' in text)
    layers = []
    for path in sys.argv[4:]:
        with open(path) as f:
            layers += [text.strip() for text in f if text.strip()]
    kernels: dict[str, str] = {}
    for name in states_under(tables, layers):
        made = line(tables, shape, name)
        # states that differ in what the kernel takes no constant for (the attachment count) are one kernel
        kernels.setdefault(made.partition(' | k ')[2], made)
    with open(sys.argv[3], 'w') as out:
        out.writelines(made + '\n' for made in kernels.values())


if __name__ == '__main__':
    main()
