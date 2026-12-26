"""src/nouveau/headers/meson.build's per-class generators, as it loops over nv_classes: one mesa_codegen per output.

  nv_push_<cl>.h/.c              class_parser.py (the C push-method helpers), --prev-in-h the latest earlier class
                                 of the same kind (the last two hex digits)
  nv_push_class_dump.h           nv_push_class_dump_h.py over every class
  nvh_classes_<cl>.rs, _mthd.rs  class_parser.py for NVK's Rust (nvidia_headers)
  nvh_classes_<cl>_qmd.rs        struct_parser.py, for a compute class (…c0) with a QMD header
  nvh_classes_<cl>_tex.rs        struct_parser.py, for a 3D class (…97)
  nvh_classes_<cl>_sph.rs        struct_parser.py, for a class with a shader program header
  lib.rs                         lib_rs_gen.py over all of the Rust modules, in meson's order, then `extra_rs`

The Rust ones run rustfmt 1.96.1 (util.write_template_rs; without it they are left unformatted, and the line numbers
reach the binary through panic locations). All generators execute once in exec configuration and symlink into each
target configuration.
"""

load(":defs.bzl", "mesa_codegen")

def _prev(classes, cl):
    prev = None
    for p in classes:
        if p == cl:
            break
        if p[-2:] == cl[-2:]:
            prev = p
    return prev

def _header(cl):
    return "nvidia/classes/{}.h".format(cl)

def nvidia_class_generators(name, classes, qmd_headers, sph_headers, extra_rs):
    """Every per-class generator of meson.build, plus the filegroups the rest of the package takes."""
    headers = []
    for cl in classes:
        prev = _prev(classes, cl)
        prev_srcs = [_header(prev)] if prev else []
        prev_args = ["--prev-in-h", "{in:" + prev + ".h}"] if prev else []
        h_out = "nv_push_{}.h".format(cl)
        c_out = "nv_push_{}.c".format(cl)
        mesa_codegen(
            name = "nv_push_{}_h".format(cl),
            tool = ":class_parser",
            srcs = [_header(cl)] + prev_srcs,
            outs = [h_out, c_out],
            args = ["--in-h", "{in:" + cl + ".h}"] + prev_args + ["--out-h", "{out:" + h_out + "}", "--out-c", "{out:" + c_out + "}"],
        )
        headers.append(h_out)

    mesa_codegen(
        name = "nv_push_class_dump_h_gen",
        tool = ":nv_push_class_dump_h",
        outs = ["nv_push_class_dump.h"],
        args = ["--classes", " ".join(classes) + " ", "--out-h", "{out:nv_push_class_dump.h}"],
    )
    headers.append("nv_push_class_dump.h")
    native.filegroup(name = name, srcs = headers)

    rs = []
    for cl in classes:
        out = "nvh_classes_{}.rs".format(cl)
        mesa_codegen(
            name = "nvh_classes_{}_rs".format(cl),
            tool = ":class_parser",
            srcs = [_header(cl)],
            outs = [out],
            args = ["--in-h", "{in:" + cl + ".h}", "--out-rs", "{out:" + out + "}"],
            use_rustfmt = True,
        )
        rs.append(out)
        prev = _prev(classes, cl)
        mthd = "nvh_classes_{}_mthd.rs".format(cl)
        prev_args = ["--prev-in-h", "{in:" + prev + ".h}"] if prev else []
        mesa_codegen(
            name = "nvh_classes_{}_mthd_rs".format(cl),
            tool = ":class_parser",
            srcs = [_header(cl)] + ([_header(prev)] if prev else []),
            outs = [mthd],
            args = ["--in-h", "{in:" + cl + ".h}"] + prev_args + ["--out-rs-mthd", "{out:" + mthd + "}"],
            use_rustfmt = True,
        )
        rs.append(mthd)
        for kind, present in (
            ("qmd", cl.endswith("c0") and "nvidia/classes/{}qmd.h".format(cl) in qmd_headers),
            ("tex", cl.endswith("97")),
            ("sph", "nvidia/classes/{}sph.h".format(cl) in sph_headers),
        ):
            if not present:
                continue
            src = "nvidia/classes/{}{}.h".format(cl, kind)
            out = "nvh_classes_{}_{}.rs".format(cl, kind)
            mesa_codegen(
                name = "nvh_classes_{}_{}_rs".format(cl, kind),
                tool = ":struct_parser",
                srcs = [src],
                outs = [out],
                args = ["--in-h", "{in:" + cl + kind + ".h}", "--out-rs", "{out:" + out + "}"],
                use_rustfmt = True,
            )
            rs.append(out)
    rs = rs + extra_rs
    # lib_rs_gen.py uses only the module basenames, so lib.rs runs in exec config in parallel with all class generators.
    mesa_codegen(
        name = "lib_rs",
        tool = ":lib_rs_gen",
        outs = ["lib.rs"],
        args = ["--out-rs", "{out:lib.rs}"] + rs,
        use_rustfmt = True,
    )
    native.filegroup(name = "nvidia_headers_rs_srcs", srcs = ["lib.rs"] + rs)
