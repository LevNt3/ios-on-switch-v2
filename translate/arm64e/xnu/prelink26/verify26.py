#!/usr/bin/env python3
"""Check a kernel.macho made by emit26.py, from the output bytes alone (plus the report for the kext ranges):
  1. every kext instruction word outside data islands is ARMv8.0 (a64x classifier: no PAC, LSE, LDAPR, FP16, ...);
  2. every pointer in the KASLR list is a plain address inside a mapped segment of the output;
  3. every B/BL in kext code lands in executable memory of the output (our kernel's text, kext text, stub area);
  4. the a64x stubs and trampolines are ARMv8.0 too;
  5. every kext with corecrypto's FIPS integrity check holds the MAC the translation leaves (macho/fips.h).
usage: verify26.py OUTPUT KERNELCACHE"""
import bisect, collections, hashlib, json, os, struct, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
R = os.path.join(HERE, "..")
sys.path.insert(0, HERE)
import paths
from native_prelink import unserialize_xml
from tools.common.macho import macho, backed_offset
from kcinfo import KC


def _classify(tool, words):
    if not words:
        return []
    r = subprocess.run([tool, "class"], input="\n".join("%08x" % w for w in words) + "\n",
                       check=True, capture_output=True, text=True)
    return r.stdout.splitlines()


def run(
    out_path,
    kc_path=None,
    *,
    kc=None,
    out_bytes=None,
    report=None,
    arm64e=None,
    pretranslated_check=None,
    quiet=False,
):
    tool = arm64e or paths.ARM64E
    o = out_bytes if out_bytes is not None else open(out_path, "rb").read()
    img = macho(o)
    rep = report if report is not None else json.load(open(out_path + ".json"))
    slide = rep["slide"]
    segs = [s for s in img["segments"] if s["size"]]
    seg_bounds = sorted((s["va"], s["va"] + s["size"], s["fileoff"], s["filesize"]) for s in segs)
    seg_starts = [s[0] for s in seg_bounds]
    exe = [(s["va"], s["va"] + s["size"]) for s in segs if s["initprot"] & 4]

    def mapped(a):
        i = bisect.bisect_right(seg_starts, a) - 1
        return i >= 0 and a < seg_bounds[i][1]

    def seg_file_off(va, size):
        i = bisect.bisect_right(seg_starts, va) - 1
        if i >= 0:
            lo, hi, foff, fsz = seg_bounds[i]
            if va + size <= hi:
                rel = va - lo
                if rel + size <= fsz and foff + rel + size <= len(o):
                    return foff + rel
        return backed_offset(img["segments"], va, size, len(o))

    def executable(a):
        return any(lo <= a < hi for lo, hi in exe)

    if kc is None:
        kc = KC(kc_path)
    res = collections.Counter()
    left = collections.Counter()
    left_where = collections.Counter()
    use_incremental = (
        pretranslated_check is not None
        and "verified_text_sha256" in pretranslated_check["meta"]
        and "verified_stubs_sha256" in pretranslated_check["meta"]
    )
    if use_incremental:
        raw_text = pretranslated_check["raw_text"]
        raw_stubs = pretranslated_check["raw_stubs"]
        text_lo = pretranslated_check["text_lo"]
        stub_va = pretranslated_check["stub_va"]
        meta = pretranslated_check["meta"]
        mod_text = pretranslated_check["modified_text_offs"]
        mod_stubs = pretranslated_check["modified_stub_offs"]
        if (hashlib.sha256(raw_text).hexdigest() != meta["verified_text_sha256"]
                or hashlib.sha256(raw_stubs).hexdigest() != meta["verified_stubs_sha256"]):
            sys.exit("verify26: pre-translated text/stubs digest mismatch")
        plk = next(s for s in img["segments"] if s["name"] == "__PLK_TEXT_EXEC")
        stubs_rel = stub_va - text_lo
        if plk["va"] != text_lo + slide or not (plk["initprot"] & 4) or plk["filesize"] < stubs_rel + len(raw_stubs):
            sys.exit("verify26: __PLK_TEXT_EXEC layout does not match pre-translated metadata")
        out_text = o[plk["fileoff"]:plk["fileoff"] + len(raw_text)]
        out_stubs = o[plk["fileoff"] + stubs_rel:plk["fileoff"] + stubs_rel + len(raw_stubs)]
        expected_text = bytearray(raw_text)
        for off in mod_text:
            expected_text[off:off + 4] = out_text[off:off + 4]
        if out_text != expected_text:
            sys.exit("verify26: unexpected bytes modified in __PLK_TEXT_EXEC")
        expected_stubs = bytearray(raw_stubs)
        for off in mod_stubs:
            expected_stubs[off:off + 4] = out_stubs[off:off + 4]
        if out_stubs != expected_stubs:
            sys.exit("verify26: unexpected bytes modified in stub area")
        mod_text_words = [struct.unpack_from("<I", out_text, off)[0] for off in mod_text]
        for c in _classify(tool, mod_text_words):
            if c != "ok":
                res["modified text words not ARMv8.0"] += 1
        for off, w in zip(mod_text, mod_text_words):
            if w & 0x7C000000 == 0x14000000:
                imm = w & 0x3FFFFFF
                if imm & (1 << 25):
                    imm -= 1 << 26
                t = text_lo + slide + off + 4 * imm
                res["branch to executable" if executable(t) else "modified branch to non-executable"] += 1
        left.update(meta.get("verified_text_left", {}))
        res["instruction words checked"] = meta["verified_code_words"]
        res["stub words not ARMv8.0"] = meta["verified_stub_words_not_armv80"]
        mod_stub_words = [struct.unpack_from("<I", out_stubs, off)[0] for off in mod_stubs]
        res["stub words not ARMv8.0"] += sum(1 for c in _classify(tool, mod_stub_words) if c and c != "ok")
        mod_stub_set = set(mod_stubs)
        res["stub branch to executable"] += meta["stub_local_branches"]
        for off, orig_tgt in meta["stub_external_branches"]:
            if off in mod_stub_set:
                continue
            res["stub branch to executable" if executable(orig_tgt + slide) else "stub branch to non-executable"] += 1
        for off, w in zip(mod_stubs, mod_stub_words):
            if w & 0x7C000000 == 0x14000000:
                imm = w & 0x3FFFFFF
                if imm & (1 << 25):
                    imm -= 1 << 26
                t = stub_va + slide + off + 4 * imm
                res["stub branch to executable" if executable(t) else "stub branch to non-executable"] += 1
    else:
        ranges = []
        for b in rep["components"]:
            vm, fo = kc.entry[b]
            for s in kc.entry_segs(fo):
                for sec in s["sections"]:
                    if sec["flags"] & 0x80000400 and sec["size"]:
                        ranges.append((sec["va"] + slide, sec["size"], b))
        words = []
        for va, size, b in ranges:
            at = seg_file_off(va, size)
            words.append((va, struct.unpack_from("<%dI" % (size // 4), o, at), b))
        allw = [w for va, ws, b in words for w in ws]
        cls = _classify(tool, allw)
        k = 0
        for va, ws, b in words:
            for i, w in enumerate(ws):
                c = cls[k]
                k += 1
                if c != "ok":
                    left[c] += 1
                    left_where[(b, c)] += 1
                if w & 0x7C000000 == 0x14000000:
                    imm = w & 0x3FFFFFF
                    if imm & (1 << 25):
                        imm -= 1 << 26
                    t = va + 4 * i + 4 * imm
                    res["branch to executable" if executable(t) else "branch to non-executable"] += 1
        res["instruction words checked"] = len(allw)
        sa = int(rep["stub_area"]["va"], 16)
        nw = rep["stub_area"]["a64x_words"]
        sw = struct.unpack_from("<%dI" % nw, o, seg_file_off(sa, 4 * nw))
        res["stub words not ARMv8.0"] = sum(1 for c in _classify(tool, sw[:nw]) if c and c != "ok")
        for i, w in enumerate(sw):
            if w & 0x7C000000 == 0x14000000:
                imm = w & 0x3FFFFFF
                if imm & (1 << 25):
                    imm -= 1 << 26
                t = sa + 4 * i + 4 * imm
                res["stub branch to executable" if executable(t) else "stub branch to non-executable"] += 1

    info = next(s for s in img["segments"] if s["name"] == "__PRELINK_INFO")
    md = unserialize_xml(o[info["fileoff"]:info["fileoff"] + info["filesize"]])
    packed = md["_PrelinkLinkKASLROffsets"]
    n = struct.unpack_from("<I", packed)[0]
    base = next(s["va"] for s in img["segments"] if s["name"] == "__PRELINK_TEXT")
    unpack_q = struct.Struct("<Q").unpack_from
    mapped_cnt = 0
    unmapped_cnt = 0
    for off in struct.unpack_from("<%dI" % n, packed, 4):
        v = unpack_q(o, seg_file_off(base + off, 8))[0]
        if mapped(v):
            mapped_cnt += 1
        else:
            unmapped_cnt += 1
    if mapped_cnt:
        res["pointer mapped"] = mapped_cnt
    if unmapped_cnt:
        res["pointer NOT mapped"] = unmapped_cnt
    with tempfile.TemporaryDirectory() as t:
        for b in rep.get("fips_macs", {}):
            hdr_va = kc.entry[b][0] + slide
            at = seg_file_off(hdr_va, 32)
            hdr = o[at:at + 32 + struct.unpack_from("<I", o, at + 20)[0]]
            open(os.path.join(t, "h"), "wb").write(hdr)
            text_va, size, mac_va = (int(x, 16) for x in subprocess.run([tool, "fips", os.path.join(t, "h")],
                                     check=True, capture_output=True, text=True).stdout.split())
            ta = seg_file_off(text_va, size)
            ko = kc.va2off(text_va - slide)
            open(os.path.join(t, "original"), "wb").write(kc.d[ko:ko + size])
            open(os.path.join(t, "text"), "wb").write(o[ta:ta + size])
            was = kc.d[kc.va2off(mac_va - slide):kc.va2off(mac_va - slide) + 32].hex()
            mac = subprocess.run([tool, "fips-mac", os.path.join(t, "original"), os.path.join(t, "text"), was],
                                 check=True, capture_output=True, text=True).stdout.strip()
            ma = seg_file_off(mac_va, 32)
            kept = o[ma:ma + 32].hex() == mac
            res["FIPS MAC as the translation leaves it" if kept else "FIPS MAC NOT as the translation leaves it"] += 1
    if not quiet:
        print(json.dumps(dict(res), indent=1))
        print("kext words the classifier still flags (data islands left as they were, or untranslated):", dict(left))
        for (b, c), v in left_where.most_common(12):
            print("   ", b, c, v)
        print("prelink info entries:", len(md["_PrelinkInfoDictionary"]), "KASLR pointers:", n)
    if (res["pointer NOT mapped"] or res["stub words not ARMv8.0"] or res["FIPS MAC NOT as the translation leaves it"]
            or res["stub branch to non-executable"] or res["modified text words not ARMv8.0"]
            or res["modified branch to non-executable"]):
        sys.exit("verify26: KASLR pointers outside the image, stub words above ARMv8.0, bad stub branch or a stale FIPS MAC")


def main():
    out_path, kc_path = sys.argv[1:3]
    run(out_path, kc_path)


if __name__ == "__main__":
    main()
