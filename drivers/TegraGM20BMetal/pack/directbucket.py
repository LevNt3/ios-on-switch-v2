#!/usr/bin/env python3
"""directbucket: one bucket of the pack made directly (directpack.mm), as make_pack.py's buckets are made.

usage: directbucket.py --probe-bucket <bucket dir> --prebuilt <dir> --qc <default.metallib> [--root <dir>]
                       [--data-libs <dir>]
makes one bucket in place: records.bin (its states' and kernels' records), and bucket 0's context.log; a line's lib=
path is under --root (the crawl's root/ with the build's applications), else QuartzCore's, and a lib=data:<SHA-256>
library is --data-libs/<SHA-256>.metallib (else the crawl's data/ beside --root).

It imports none of the generator's modules: a bucket's run is a function of its states and the tools alone, and the
build keys each bucket on this file, so an edit to the pack's format, split or link reruns no bucket.
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

QC_PATH = 'System/Library/Frameworks/QuartzCore.framework/default.metallib'
# Lines the bridge's direct compile writes to stderr (NativeMetalDirect.rs translate): the build's output carries them
DIRECT_COMPILE_SAYS = 'direct compile: '


def option(name: str, required: bool = True) -> str | None:
    if name in sys.argv[1:-1]:
        return sys.argv[sys.argv.index(name) + 1]
    if required:
        sys.exit(__doc__)
    return None


def library_root(qc: Path) -> str:
    """Give the crawl root that QuartzCore's default.metallib lies in.

    Other frameworks' libraries are under the same root.
    """
    return str(qc)[: -len(QC_PATH) - 1] if str(qc).endswith(QC_PATH) else ''


def has_state_lines(corpus: Path) -> bool:
    """Whether `corpus` contains any render (R) or compute dispatch (D) state lines to compile."""
    with open(corpus) as f:
        return any(line.startswith(('R ', 'D ')) for line in f)


def bucket(tools: Path, d: Path, qc: Path, env: dict[str, str], is_own: bool | None = None) -> str:
    """Make one bucket's records directly (directpack.mm: records.bin, its states' and its dispatch shapes' kernels).

    When `is_own` holds (or legacy `bucket0` when omitted), also draws the driver's own states and copies context.log.
    """
    if is_own is None:
        is_own = d.name == 'bucket0'
    corpus = d / 'corpus.log'
    if not is_own and not has_state_lines(corpus):
        (d / 'records.bin').write_bytes(b'')
        return f'make_pack: {d.name}: empty unit, skipped directpack'
    root = env.get('PROBE_LIB_ROOT') or library_root(qc)
    env = dict(env, PROBE_LIB_ROOT=root, PROBE_DATA_LIBS=env.get('PROBE_DATA_LIBS', str(Path(root).parent / 'data')))
    cache = d / 'cache'
    said = []
    bridge_said = []

    def step(name: str, cmd: list, extra: dict[str, str], out: Path) -> None:
        shutil.rmtree(cache, ignore_errors=True)
        cache.mkdir()
        with open(out, 'w') as stdout:
            r = subprocess.run(
                [str(c) for c in cmd],
                env=dict(env, **extra),
                stdout=stdout,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
        if r.returncode:
            sys.exit(f'make_pack: {d.name} {name} failed:\n{r.stderr[-4000:]}')
        tail = [line for line in r.stderr.splitlines() if line.startswith(name.split(maxsplit=1)[0] + ':')]
        said.append(f'{name}: {tail[-1] if tail else "?"}')
        bridge_said.extend(line for line in r.stderr.splitlines() if line.startswith(DIRECT_COMPILE_SAYS))

    own = {'PROBE_OWN_LIB': str(tools / 'own.metallib')} if is_own else {}
    step('directpack', [tools / 'directpack', qc, corpus, d / 'records.bin'], own, d / 'directpack.out')
    if is_own:
        shutil.copyfile(tools / 'context.log', d / 'context.log')
    shutil.rmtree(cache, ignore_errors=True)
    return '\n'.join([f'make_pack: {d.name}: ' + '; '.join(said), *bridge_said])


def probe_env(root: Path | None = None, data_libs: Path | None = None) -> dict[str, str]:
    """Give the probe's environment: this process's, less every knob of the stack, plus the probe's own.

    PROBE_LIB_ROOT is `root` / --root and PROBE_DATA_LIBS is `data_libs` / --data-libs where named.
    """
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith(
            ('NAK_', 'NVK_', 'MESA_', 'NMB_', 'M2V_', 'METAL2VULKAN_', 'TEGRA_', 'MTL_', 'NVDEC_', 'RAWCAP_', 'PROBE_')
        )
    }
    env.update(
        NVDEC_PROBE='1',
        NVDEC_SCRUB='1',
        NVDEC_TRACE='3',
    )
    if root is not None:
        env['PROBE_LIB_ROOT'] = str(root.resolve())
    elif option('--root', False):
        env['PROBE_LIB_ROOT'] = str(Path(option('--root')).resolve())
    if data_libs is not None:
        env['PROBE_DATA_LIBS'] = str(data_libs.resolve())
    elif option('--data-libs', False):
        env['PROBE_DATA_LIBS'] = str(Path(option('--data-libs')).resolve())
    return env


def main() -> None:
    tools, bucket_dir = Path(option('--prebuilt')).resolve(), Path(option('--probe-bucket')).resolve()
    is_own: bool | None = True if '--own' in sys.argv[1:] else (False if '--no-own' in sys.argv[1:] else None)
    print(bucket(tools, bucket_dir, Path(option('--qc')).resolve(), probe_env(), is_own=is_own))


if __name__ == '__main__':
    main()
