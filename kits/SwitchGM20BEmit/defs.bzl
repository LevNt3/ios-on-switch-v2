"""Mesa's generated push helpers for GM20B's classes, and what a kernel driver adds to use the kit.

Each class's nv_push_<cl>.h is Mesa's class_parser.py output (mesa_gen/, unchanged, for Mesa's own sources built on
the host) and that output made kernel-safe (gen/, mesa/kernel_safe_push_header.py) for everything else."""

load("//kits/SwitchGM20B:defs.bzl", "SWITCH_GM20B_INCLUDES")

_MESA_HEADERS = "//third_party/mesa/src/nouveau/headers"

# The kit's sources, for user space (:emit) and the kernel's compile check alike.
EMIT_SOURCES = [
    "SwitchGM20BEmit2D.c",
    "SwitchGM20BEmit3D.c",
    "SwitchGM20BEmitBarrier.c",
    "SwitchGM20BEmitDecompress.c",
    "SwitchGM20BEmitIterated.c",
    "SwitchGM20BEmitPredicate.c",
    "SwitchGM20BEmitRaster.c",
    "SwitchGM20BEmitReport.c",
    "mesa/nouveau_copy_rect.c",
]

# GM20B's own engine classes (kernel-safe + Mesa copies) vs the Fermi/Turing classes Mesa's MME builder/simulator name.
GM20B_PUSH_CLASSES = ["clb197", "clb1c0", "clb0b5", "cl902d", "cla140", "clb06f", "cl906f"]
MME_PUSH_CLASSES = ["cl9097", "clc597"]
PUSH_CLASSES = GM20B_PUSH_CLASSES + MME_PUSH_CLASSES

# Mesa's MME builder and simulator, built for the host (Mesa's own targets build only in NVK's configuration), and the
# headers they include.
MESA_MME = "//third_party/mesa/src/nouveau/mme:"
MESA_MME_SOURCES = [MESA_MME + f for f in ["mme_fermi.c", "mme_fermi_builder.c", "mme_tu104.c", "mme_tu104_builder.c"]]
MESA_MME_HEADERS = [MESA_MME + f + ".h" for f in [
    "mme_bitpack_helpers",
    "mme_builder",
    "mme_fermi",
    "mme_fermi_builder",
    "mme_fermi_sim",
    "mme_sim",
    "mme_tu104",
    "mme_tu104_builder",
    "mme_value",
]] + ["//third_party/mesa/src/util:" + f + ".h" for f in [
    "bitpack_helpers",
    "bitscan",
    "detect_arch",
    "detect_cc",
    "enum_operators",
    "macros",
    "u_endian",
    "u_math",
]] + [
    "//third_party/mesa:include/c99_compat.h",
    "//third_party/mesa:include/no_extern_c.h",
    "//third_party/mesa/src/nouveau/headers:nv_device_info.h",
    "//third_party/mesa/src/nouveau/headers:nvidia/classes/cl9097.h",
    "//third_party/mesa/src/nouveau/headers:nvidia/classes/clc597.h",
    "//third_party/mesa/src/nouveau/headers:nvidia/classes/clcd97.h",
]
MESA_MME_COPTS = [
    "-Ithird_party/mesa/src",
    "-Ithird_party/mesa/include",
    "-Ithird_party/mesa/src/nouveau/headers",
    "-Ithird_party/mesa/src/nouveau/headers/nvidia/classes",
    "-Ithird_party/mesa/src/nouveau/mme",
    "-I$(GENDIR)/kits/SwitchGM20BEmit/mesa_gen",
    "-DHAVE_FUNC_ATTRIBUTE_UNUSED",
    "-Wno-unused-parameter",
    "-Wno-sign-compare",
    "-Wno-missing-field-initializers",
    "-Wno-unused-function",
]

# The kernel toolchain passes no cc_library include paths: a kernel driver names them.
SWITCH_GM20B_EMIT_INCLUDES = SWITCH_GM20B_INCLUDES + [
    "-I",
    "kits/SwitchGM20BEmit",
    "-I",
    "kits/SwitchGM20BEmit/mesa",
    "-I",
    "$(GENDIR)/kits/SwitchGM20BEmit/gen",
]

def _push_header_impl(ctx):
    outputs = []
    args = ctx.actions.args()
    args.add("--in-h", ctx.file.src)
    if ctx.outputs.out_mesa:
        args.add("--out-mesa", ctx.outputs.out_mesa)
        outputs.append(ctx.outputs.out_mesa)
    if ctx.outputs.out_safe:
        args.add("--out-safe", ctx.outputs.out_safe)
        outputs.append(ctx.outputs.out_safe)
    if ctx.outputs.out_c:
        args.add("--out-c", ctx.outputs.out_c)
        outputs.append(ctx.outputs.out_c)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [ctx.file.src],
        outputs = outputs,
        mnemonic = "SwitchGM20BPushHeader",
        progress_message = "Generating push header for {}".format(ctx.file.src.basename),
    )
    return [DefaultInfo(files = depset(outputs))]

_push_header = rule(
    implementation = _push_header_impl,
    attrs = {
        "src": attr.label(mandatory = True, allow_single_file = [".h"]),
        "out_mesa": attr.output(),
        "out_safe": attr.output(),
        "out_c": attr.output(),
        "_tool": attr.label(default = "//kits/SwitchGM20BEmit:kernel_safe_push_header", executable = True, cfg = "exec"),
    },
)

def push_headers(name, gm20b_classes = GM20B_PUSH_CLASSES, mme_classes = MME_PUSH_CLASSES):
    """`name`: GM20B kernel-safe headers (gen/); `name`_mesa: Mesa headers (mesa_gen/); `nv_push_cl9097_dump`: cl9097 dump .c."""
    safe, pristine = [], []
    for cl in gm20b_classes:
        mesa_out = "mesa_gen/nv_push_{}.h".format(cl)
        safe_out = "gen/nv_push_{}.h".format(cl)
        _push_header(
            name = "nv_push_{}_gen".format(cl),
            src = "{}:nvidia/classes/{}.h".format(_MESA_HEADERS, cl),
            out_mesa = mesa_out,
            out_safe = safe_out,
        )
        safe.append(safe_out)
        pristine.append(mesa_out)
    for cl in mme_classes:
        mesa_out = "mesa_gen/nv_push_{}.h".format(cl)
        out_c = "mesa_gen/dump/nv_push_{}.c".format(cl) if cl == "cl9097" else None
        _push_header(
            name = "nv_push_{}_gen".format(cl),
            src = "{}:nvidia/classes/{}.h".format(_MESA_HEADERS, cl),
            out_mesa = mesa_out,
            out_c = out_c,
        )
        pristine.append(mesa_out)
    native.filegroup(name = name, srcs = safe)
    native.filegroup(name = name + "_mesa", srcs = pristine)
    if "cl9097" in mme_classes:
        native.filegroup(
            name = "nv_push_cl9097_dump",
            srcs = ["mesa_gen/dump/nv_push_cl9097.c"],
        )

def _gm20b_macros_gen_impl(ctx):
    ctx.actions.run(
        executable = ctx.executable._gen_macros,
        arguments = [ctx.outputs.out.path],
        outputs = [ctx.outputs.out],
        mnemonic = "SwitchGM20BMacros",
        progress_message = "Generating SwitchGM20BMacros.h",
    )
    return [DefaultInfo(files = depset([ctx.outputs.out]))]

gm20b_macros_gen = rule(
    implementation = _gm20b_macros_gen_impl,
    attrs = {
        "out": attr.output(mandatory = True),
        "_gen_macros": attr.label(default = "//kits/SwitchGM20BEmit:gen_macros", executable = True, cfg = "exec"),
    },
)

def _gm20b_context_gen_impl(ctx):
    args = ctx.actions.args()
    args.add("--table", ctx.file.table)
    args.add("--macros", ctx.file.macros)
    args.add("--classes", ctx.file.classes_anchor.dirname)
    args.add("--out", ctx.outputs.out)
    ctx.actions.run(
        executable = ctx.executable._gen_context,
        arguments = [args],
        inputs = depset([ctx.file.table, ctx.file.macros] + ctx.files.class_headers),
        outputs = [ctx.outputs.out],
        mnemonic = "SwitchGM20BContext",
        progress_message = "Generating SwitchGM20BContext.h",
    )
    return [DefaultInfo(files = depset([ctx.outputs.out]))]

gm20b_context_gen = rule(
    implementation = _gm20b_context_gen_impl,
    attrs = {
        "table": attr.label(mandatory = True, allow_single_file = [".tsv"]),
        "macros": attr.label(mandatory = True, allow_single_file = [".txt"]),
        "classes_anchor": attr.label(mandatory = True, allow_single_file = [".h"]),
        "class_headers": attr.label_list(mandatory = True, allow_files = [".h"]),
        "out": attr.output(mandatory = True),
        "_gen_context": attr.label(default = "//kits/SwitchGM20BEmit:gen_context", executable = True, cfg = "exec"),
    },
)
