#!/usr/bin/env python3
import sys, collections, bisect, json, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from kcinfo import KC, decode8
import paths
def build_extents(kc):
    segs_of = {}
    ext = []
    for n, vm, fo in kc.entries:
        segs = kc.entry_segs(fo)
        segs_of[n] = segs
        for s in segs:
            if s["size"] and s["name"] != "__LINKEDIT":
                ext.append((s["va"], s["va"] + s["size"], n, s["name"]))
    ext.sort()
    return segs_of, ext


def run(kc, roots, cuts, out_path=None, segs_of=None, ext=None, quiet=False):
    present_roots = [r for r in roots if r in kc.plist]
    sel, ifaces, codeless = kc.closure(present_roots, set(cuts))
    if segs_of is None or ext is None:
        segs_of, ext = build_extents(kc)
    starts = [e[0] for e in ext]

    def owner(a):
        i = bisect.bisect_right(starts, a) - 1
        return ext[i] if i >= 0 and a < ext[i][1] else None

    cnt = collections.Counter()
    fmts = collections.Counter()
    kt = collections.Counter()
    other = collections.Counter()
    nfix = 0
    if quiet:
        for site, tgt in kc.fixup_targets().items():
            o = owner(site)
            if not o or o[2] not in sel:
                continue
            t = owner(tgt)
            if t and t[2] == "com.apple.kernel":
                kt[tgt] += 1
    else:
        for site, raw, fmt in kc.fixups_all():
            nfix += 1
            fmts[fmt] += 1
            o = owner(site)
            if not o or o[2] not in sel:
                continue
            f = decode8(raw)
            tgt = kc.base + f["target"]
            t = owner(tgt)
            if t and t[2] == o[2]:
                kind = "self"
            elif t and t[2] == "com.apple.kernel":
                kind = "kernel"
                kt[tgt] += 1
            elif t and t[2] in sel:
                kind = "other selected kext"
            else:
                kind = "unselected"
                other[(o[2], t[2] if t else None)] += 1
            cnt[(kind, bool(f["auth"]))] += 1
    if not quiet:
        print("closure with main's cuts:", len(sel))
        print(sorted(sel))
        print("fixups total", nfix, dict(fmts))
        for k, v in sorted(cnt.items()):
            print("  ", k, v)
        print("distinct kernel targets", len(kt))
        for k, v in other.most_common(30):
            print("  unselected:", k, v)
    cl = {
        "selected": sorted(sel),
        "interfaces": sorted(ifaces),
        "codeless": sorted(codeless),
        "kernel_targets": sorted(kt),
    }
    if out_path is not None:
        with open(out_path, "w") as f:
            json.dump(cl, f, indent=0)
    return cl, segs_of, ext


def main():
    roots, cuts, _ = paths.prelink_lists()
    kc = KC(sys.argv[1])
    run(kc, roots, cuts, out_path=paths.work("closure.json"))


if __name__ == "__main__":
    main()
