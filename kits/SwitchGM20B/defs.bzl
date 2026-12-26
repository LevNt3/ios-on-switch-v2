"""What a kernel driver adds to use kits/SwitchGM20B (the kernel toolchain passes no cc_library include paths, and
NVIDIA's class headers include "nvtypes.h" from Mesa's headers directory, not their own), and the capability table
generator's inputs."""

SWITCH_GM20B_INCLUDES = ["-I", "third_party/mesa/src/nouveau/headers"]

_CLASSES = "//third_party/mesa/src/nouveau/headers:nvidia/classes/"

# The NVIDIA headers the kit's umbrella headers take, from Mesa's vendored copy.
SWITCH_GM20B_MESA_HEADERS = [
    "//third_party/mesa/src/nouveau/headers:drf.h",
    "//third_party/mesa/src/nouveau/headers:nvtypes.h",
] + [_CLASSES + c + ".h" for c in [
    "cl902d",
    "cl906f",
    "cla140",
    "clb06f",
    "clb0b5",
    "clb197",
    "clb197tex",
    "clb1c0",
    "clb1c0qmd",
]]

# What gen_caps.py reads to generate SwitchGM20BCaps.h / gm20b_caps.json (without HWTest Swift sources, so Swift edits
# never invalidate codegen).
SWITCH_GM20B_CAPS_CODEGEN_INPUTS = [
    "//kits/SwitchGM20B:caps/features.tsv",
    "//kits/SwitchGM20B:caps/formats.tsv",
    "//kits/SwitchGM20B:caps/limits.tsv",
    "//kits/SwitchGM20B:caps/methods.tsv",
    "//kits/SwitchGM20B:SwitchGM20BTegra.h",
    "//third_party/mesa/src/nouveau/nil:nil_formats.csv",
    "//third_party/mesa/src/nouveau/nil:nil_format_table_gen.py",
    "//third_party/mesa/src/util/format:u_format.yaml",
] + SWITCH_GM20B_MESA_HEADERS + [_CLASSES + c + ".h" for c in ["cl9097", "cl9097tex", "clb097", "clb097tex"]]

# Full validation inputs including the HW Test sources whose test ids rows may name (for caps_test and caps_report).
SWITCH_GM20B_CAPS_INPUTS = SWITCH_GM20B_CAPS_CODEGEN_INPUTS + [
    "//apps/hwtest:test_sources",
]

def _gm20b_caps_gen_impl(ctx):
    tables_dir = ctx.file.tables_anchor.dirname
    args = ctx.actions.args()
    args.add("--tables", tables_dir)
    args.add("--classes", ctx.file.classes_anchor.dirname)
    args.add("--tegra", ctx.file.tegra)
    args.add("--nil-csv", ctx.file.nil_csv)
    args.add("--nil-gen", ctx.file.nil_gen)
    args.add("--u-format", ctx.file.u_format)
    args.add("--skip-hwtest-check")
    args.add("--out-h", ctx.outputs.out_h)
    args.add("--out-json", ctx.outputs.out_json)
    ctx.actions.run(
        executable = ctx.executable._gen_caps,
        arguments = [args],
        inputs = depset(
            ctx.files.tables + [
                ctx.file.tegra,
                ctx.file.nil_csv,
                ctx.file.nil_gen,
                ctx.file.u_format,
            ] + ctx.files.class_headers,
        ),
        outputs = [ctx.outputs.out_h, ctx.outputs.out_json],
        mnemonic = "SwitchGM20BCaps",
        progress_message = "Generating SwitchGM20BCaps.h",
    )

    stamp = ctx.actions.declare_file(ctx.label.name + ".hwtest_validated")
    val_args = ctx.actions.args()
    val_args.add("--tables", tables_dir)
    val_args.add("--check-hwtest-only")
    val_args.add_all(ctx.files.hwtest_sources, before_each = "--hwtest-source")
    val_args.add("--out-stamp", stamp)
    ctx.actions.run(
        executable = ctx.executable._gen_caps,
        arguments = [val_args],
        inputs = depset(ctx.files.tables + ctx.files.hwtest_sources),
        outputs = [stamp],
        mnemonic = "SwitchGM20BCapsHwtestCheck",
        progress_message = "Checking SwitchGM20B capability table HWTest IDs",
    )
    return [
        DefaultInfo(files = depset([ctx.outputs.out_h, ctx.outputs.out_json])),
        OutputGroupInfo(_validation = depset([stamp])),
    ]

gm20b_caps_gen = rule(
    implementation = _gm20b_caps_gen_impl,
    attrs = {
        "tables": attr.label_list(mandatory = True, allow_files = [".tsv"]),
        "tables_anchor": attr.label(mandatory = True, allow_single_file = [".tsv"]),
        "classes_anchor": attr.label(mandatory = True, allow_single_file = [".h"]),
        "class_headers": attr.label_list(mandatory = True, allow_files = [".h"]),
        "tegra": attr.label(mandatory = True, allow_single_file = [".h"]),
        "nil_csv": attr.label(mandatory = True, allow_single_file = [".csv"]),
        "nil_gen": attr.label(mandatory = True, allow_single_file = [".py"]),
        "u_format": attr.label(mandatory = True, allow_single_file = [".yaml"]),
        "hwtest_sources": attr.label_list(mandatory = True, allow_files = True),
        "out_h": attr.output(mandatory = True),
        "out_json": attr.output(mandatory = True),
        "_gen_caps": attr.label(default = "//kits/SwitchGM20B:gen_caps", executable = True, cfg = "exec"),
    },
)

def _gm20b_methods_gen_impl(ctx):
    args = ctx.actions.args()
    args.add("--classes", ctx.file.classes_anchor.dirname)
    args.add("--class-parser", ctx.file.class_parser)
    args.add("--tegra", ctx.file.tegra)
    args.add("--limits", ctx.file.limits)
    args.add("--out", ctx.outputs.out)
    ctx.actions.run(
        executable = ctx.executable._gen_methods,
        arguments = [args],
        inputs = depset([ctx.file.class_parser, ctx.file.tegra, ctx.file.limits] + ctx.files.class_headers),
        outputs = [ctx.outputs.out],
        mnemonic = "SwitchGM20BMethods",
        progress_message = "Generating SwitchGM20BMethods.h",
    )
    return [DefaultInfo(files = depset([ctx.outputs.out]))]

gm20b_methods_gen = rule(
    implementation = _gm20b_methods_gen_impl,
    attrs = {
        "classes_anchor": attr.label(mandatory = True, allow_single_file = [".h"]),
        "class_headers": attr.label_list(mandatory = True, allow_files = [".h"]),
        "class_parser": attr.label(mandatory = True, allow_single_file = [".py"]),
        "tegra": attr.label(mandatory = True, allow_single_file = [".h"]),
        "limits": attr.label(mandatory = True, allow_single_file = [".tsv"]),
        "out": attr.output(mandatory = True),
        "_gen_methods": attr.label(default = "//kits/SwitchGM20B:gen_methods", executable = True, cfg = "exec"),
    },
)
