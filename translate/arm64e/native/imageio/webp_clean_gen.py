import re
import sys
from pathlib import Path

_INIT_NEON_RE = re.compile(r'\nextern void (?:WebP|VP8)\w*Init\w*NEON\(void\);')
_PRED_ADD_RE = re.compile(r'VP8LPredictorsAdd_C\[([^\]]+)\]\(')


def _split_args(argv: list[str]) -> tuple[list[Path], dict[str, Path]]:
    if '--' not in argv:
        raise SystemExit('usage: webp_clean_gen SRCS... -- OUTS...')
    sep = argv.index('--')
    srcs = [Path(p) for p in argv[:sep]]
    outs = {Path(p).name: Path(p) for p in argv[sep + 1 :]}
    return srcs, outs


def _clean_source(src_path: Path) -> str:
    text = src_path.read_text(encoding='utf-8')
    match = _INIT_NEON_RE.search(text)
    if not match:
        raise SystemExit(f'InitNEON not found in {src_path}')
    suffix = '\n#endif\n#endif\n' if src_path.name == 'upsampling_neon.c' else '\n#endif\n'
    cleaned = text[: match.start()] + suffix
    if src_path.name == 'lossless_neon.c':
        cleaned = _PRED_ADD_RE.sub(r'switch_vp8l_pred_add_c(\1, ', cleaned)
    return cleaned


def main() -> None:
    srcs, outs = _split_args(sys.argv[1:])
    for src_path in srcs:
        out_name = f'{src_path.stem}_clean.c'
        if out_name not in outs:
            raise SystemExit(f'missing output {out_name} for {src_path}')
        out_path = outs[out_name]
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(_clean_source(src_path), encoding='utf-8')


if __name__ == '__main__':
    main()
