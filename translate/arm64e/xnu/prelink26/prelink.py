#!/usr/bin/env python3
"""The kext prelink of a fileset kernelcache (iPadOS 26/27) into our 12377 kernel, split into three cacheable stages:
  * index:     ipsw kernel cpp, ipsw kernel symbolicate, and iOS 17 GOT/alias index (depends only on IPSW inputs);
  * translate: kext closure, PC-relative analysis, and arm64e kext translation (depends on kernelcache, lists, sites);
  * apply:     kernel symbol naming, pointer/branch/site/FIPS binding, and output verification (depends on our kernel).

All Python stages run in-process, parsing each kernelcache once per action.
"""

import argparse
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).absolute().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))


def symbol_set_names(plist):
    """Every name and prefix our kernel's symbol sets export (XNU's symbolsets.plist): the KPI names a kext may import."""
    sets = plistlib.loads(plist.read_bytes())['SymbolsSets']
    names = {(e.get('SymbolName') or e.get('SymbolPrefix') or '').strip() for s in sets for e in s.get('Symbols', [])}
    return sorted(n for n in names if n)


def parse_cuts(raw_cuts):
    return {(component, dependency): int(sites) for component, dependency, sites in raw_cuts}


def parse_deferred(raw_deferred):
    deferred = {}
    for component, personality in raw_deferred:
        deferred.setdefault(component, []).append(personality)
    return deferred


def run_index(args):
    import kc17
    import names as names_mod
    from kcinfo import KC

    work = Path(tempfile.mkdtemp(prefix='prelink-index-'))
    try:
        home_cpp = work / 'home-cpp'
        home_sym = work / 'home-sym'
        sym_dir = work / 'symbolicate'
        home_cpp.mkdir()
        home_sym.mkdir()
        env_cpp = dict(os.environ, HOME=str(home_cpp))
        env_sym = dict(os.environ, HOME=str(home_sym))
        signatures = args.signatures.resolve().parent.parent
        with open(args.out_cpp, 'wb') as cpp_out:
            p_cpp = subprocess.Popen(
                [str(args.ipsw), 'kernel', 'cpp', '--json', '--methods', str(args.kernelcache)],
                env=env_cpp,
                stdout=cpp_out,
            )
            p_sym = subprocess.Popen(
                [
                    str(args.ipsw),
                    'kernel',
                    'symbolicate',
                    '-q',
                    '--json',
                    '--signatures',
                    str(signatures),
                    '-o',
                    str(sym_dir),
                    str(args.kernelcache),
                ],
                env=env_sym,
            )
            kc17_idx = kc17.extract_index(str(args.kernelcache_17))
            with open(args.out_kc17, 'w') as f:
                json.dump(kc17_idx, f, indent=0)
            if getattr(args, 'out_kc26', None):
                kc26_idx = names_mod.extract_kc26_index(KC(str(args.kernelcache)))
                with open(args.out_kc26, 'w') as f:
                    json.dump(kc26_idx, f, indent=0)
            rc_cpp = p_cpp.wait()
            rc_sym = p_sym.wait()
        if rc_cpp:
            raise subprocess.CalledProcessError(rc_cpp, 'ipsw kernel cpp')
        if rc_sym:
            raise subprocess.CalledProcessError(rc_sym, 'ipsw kernel symbolicate')
        (symbols,) = sym_dir.glob('*.symbols.json')
        shutil.copyfile(symbols, args.out_symbols)
    finally:
        shutil.rmtree(work)


def run_translate(args):
    import classify
    import emit26
    import pcrel
    from kcinfo import KC

    cuts = parse_cuts(args.cut)
    kc = KC(str(args.kernelcache))
    cl, segs_of, ext = classify.run(kc, args.root, cuts, quiet=True)
    pcrel.run(kc, cl, segs_of=segs_of, ext=ext, out_path=str(args.out_closure), quiet=True)
    out_fixups = str(args.out_fixups) if getattr(args, 'out_fixups', None) else None
    emit26.translate(
        kc,
        args.root,
        cuts,
        arm64e=str(args.arm64e),
        sites_paths=[str(p) for p in args.sites],
        kind=args.kind,
        out_text=str(args.out_text),
        out_stubs=str(args.out_stubs),
        out_meta=str(args.out_meta),
        out_fixups=out_fixups,
        segs_of=segs_of,
        ext=ext,
    )


def run_apply(args):
    import emit26
    import names as names_mod
    import verify26
    from fileset import Fileset
    from kcinfo import KC

    cuts = parse_cuts(args.cut)
    deferred = parse_deferred(args.defer)
    work = Path(tempfile.mkdtemp(prefix='prelink-apply-'))
    try:
        nm_cmd = [str(args.nm), str(args.kernel)] if args.nm else ['xcrun', 'nm', str(args.kernel)]
        p_nm = subprocess.Popen(nm_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        symbolsets = work / 'symbolsets26.txt'
        symbolsets.write_text(''.join(n + '\n' for n in symbol_set_names(args.symbolsets)))
        ours_obj = Fileset(str(args.kernel))
        kc = KC(str(args.kernelcache))
        nm_out, nm_err = p_nm.communicate()
        if p_nm.returncode:
            raise subprocess.CalledProcessError(p_nm.returncode, nm_cmd, nm_out, nm_err)
        ours_nm_lines = [line for line in nm_out.splitlines() if len(line.split()) == 3]
        kc26_index_path = str(args.kc26_index) if getattr(args, 'kc26_index', None) else None
        fixups_path = str(args.translated_fixups) if getattr(args, 'translated_fixups', None) else None
        names_data = names_mod.run(
            kc,
            kc_path=str(args.kernelcache),
            ours_path=str(args.kernel),
            ours_obj=ours_obj,
            ours_nm_lines=ours_nm_lines,
            cpp_path=str(args.cpp),
            symbols_path=str(args.symbols),
            symbolsets_path=str(symbolsets),
            closure_path=str(args.closure),
            kc17_index_path=str(args.kc17_index),
            kc26_index_path=kc26_index_path,
            out_path=str(args.names),
            quiet=True,
        )
        verify_ctx = {}
        output_bytes, report = emit26.apply(
            str(args.kernel),
            kc,
            str(args.out),
            ours_nm_lines=ours_nm_lines,
            native_data=ours_obj.d,
            names_data=names_data,
            symbolsets_path=str(symbolsets),
            roots=args.root,
            cuts=cuts,
            deferred=deferred,
            arm64e=str(args.arm64e),
            slide_override=args.slide,
            sites_paths=[str(p) for p in args.sites],
            kind=args.kind,
            pretranslated=(str(args.translated_text), str(args.translated_stubs), str(args.translate_meta)),
            pretranslated_fixups_path=fixups_path,
            verify_out=verify_ctx,
            report_path=str(args.report),
        )
        verify26.run(
            str(args.out),
            kc=kc,
            out_bytes=output_bytes,
            report=report,
            arm64e=str(args.arm64e),
            pretranslated_check=verify_ctx or None,
            quiet=True,
        )
        slide = report['slide']
        if slide != args.slide:
            raise SystemExit('the kexts moved by {:#x}, the bindings assume {:#x}'.format(slide, args.slide))
    finally:
        shutil.rmtree(work)


def run_monolithic(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in (
        'kernel',
        'kernelcache',
        'kernelcache-17',
        'arm64e',
        'ipsw',
        'symbolsets',
        'signatures',
        'out',
        'report',
        'names',
    ):
        parser.add_argument('--' + name, required=True, type=Path)
    parser.add_argument('--slide', required=True, type=lambda v: int(v, 0))
    parser.add_argument('--root', required=True, action='append')
    parser.add_argument('--cut', action='append', default=[], type=lambda v: v.split('='))
    parser.add_argument('--defer', action='append', default=[], type=lambda v: v.split('='))
    parser.add_argument('--kind', required=True)
    parser.add_argument('--sites', action='append', default=[], type=Path)
    parser.add_argument('--nm', type=Path)
    parser.add_argument('--clang', type=Path)
    parser.add_argument('--macosx-sdk', type=Path)
    args = parser.parse_args(argv)
    work = Path(tempfile.mkdtemp(prefix='prelink-'))
    try:
        idx_args = argparse.Namespace(
            kernelcache=args.kernelcache,
            kernelcache_17=args.kernelcache_17,
            ipsw=args.ipsw,
            signatures=args.signatures,
            out_cpp=work / 'cpp26.json',
            out_symbols=work / 'symbols.json',
            out_kc17=work / 'kc17_index.json',
            out_kc26=work / 'kc26_index.json',
        )
        run_index(idx_args)
        tr_args = argparse.Namespace(
            kernelcache=args.kernelcache,
            arm64e=args.arm64e,
            kind=args.kind,
            sites=args.sites,
            root=args.root,
            cut=args.cut,
            out_closure=work / 'closure.json',
            out_text=work / 'translated_text.bin',
            out_stubs=work / 'translated_stubs.bin',
            out_meta=work / 'translate_meta.json',
            out_fixups=work / 'translate_fixups.bin',
        )
        run_translate(tr_args)
        ap_args = argparse.Namespace(
            kernel=args.kernel,
            kernelcache=args.kernelcache,
            arm64e=args.arm64e,
            symbolsets=args.symbolsets,
            cpp=idx_args.out_cpp,
            symbols=idx_args.out_symbols,
            kc17_index=idx_args.out_kc17,
            kc26_index=idx_args.out_kc26,
            closure=tr_args.out_closure,
            translated_text=tr_args.out_text,
            translated_stubs=tr_args.out_stubs,
            translate_meta=tr_args.out_meta,
            translated_fixups=tr_args.out_fixups,
            slide=args.slide,
            root=args.root,
            cut=args.cut,
            defer=args.defer,
            kind=args.kind,
            sites=args.sites,
            nm=args.nm,
            clang=args.clang,
            macosx_sdk=args.macosx_sdk,
            out=args.out,
            report=args.report,
            names=args.names,
        )
        run_apply(ap_args)
    finally:
        shutil.rmtree(work)


def main():
    if len(sys.argv) > 1 and sys.argv[1] in ('index', 'translate', 'apply'):
        parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
        sub = parser.add_subparsers(dest='cmd', required=True)

        p_idx = sub.add_parser('index')
        for name in ('kernelcache', 'kernelcache-17', 'ipsw', 'signatures', 'out-cpp', 'out-symbols', 'out-kc17'):
            p_idx.add_argument('--' + name, required=True, type=Path)
        p_idx.add_argument('--out-kc26', type=Path)
        p_idx.set_defaults(func=run_index)

        p_tr = sub.add_parser('translate')
        for name in ('kernelcache', 'arm64e', 'out-closure', 'out-text', 'out-stubs', 'out-meta'):
            p_tr.add_argument('--' + name, required=True, type=Path)
        p_tr.add_argument('--out-fixups', type=Path)
        p_tr.add_argument('--kind', required=True)
        p_tr.add_argument('--sites', action='append', default=[], type=Path)
        p_tr.add_argument('--root', required=True, action='append')
        p_tr.add_argument('--cut', action='append', default=[], type=lambda v: v.split('='))
        p_tr.set_defaults(func=run_translate)

        p_ap = sub.add_parser('apply')
        for name in (
            'kernel',
            'kernelcache',
            'arm64e',
            'symbolsets',
            'cpp',
            'symbols',
            'kc17-index',
            'closure',
            'translated-text',
            'translated-stubs',
            'translate-meta',
            'out',
            'report',
            'names',
        ):
            p_ap.add_argument('--' + name, required=True, type=Path)
        p_ap.add_argument('--kc26-index', type=Path)
        p_ap.add_argument('--translated-fixups', type=Path)
        p_ap.add_argument('--slide', required=True, type=lambda v: int(v, 0))
        p_ap.add_argument('--root', required=True, action='append')
        p_ap.add_argument('--cut', action='append', default=[], type=lambda v: v.split('='))
        p_ap.add_argument('--defer', action='append', default=[], type=lambda v: v.split('='))
        p_ap.add_argument('--kind', required=True)
        p_ap.add_argument('--sites', action='append', default=[], type=Path)
        p_ap.add_argument('--nm', type=Path)
        p_ap.add_argument('--clang', type=Path)
        p_ap.add_argument('--macosx-sdk', type=Path)
        p_ap.set_defaults(func=run_apply)

        args = parser.parse_args()
        args.func(args)
        return
    run_monolithic(sys.argv[1:])


if __name__ == '__main__':
    main()
