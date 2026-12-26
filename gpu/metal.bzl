"""Deterministic Metal shader compilation (metal_library) and C byte-array embedding (embed_binary_header)."""

load("@xcode//:defs.bzl", "DEVELOPER_DIR")
load("//kernel/rules:common.bzl", "XCODE_EXECUTION")

_METAL_ENV = {
    "DEVELOPER_DIR": DEVELOPER_DIR,
    "LANG": "C",
    "LC_ALL": "C",
    "PATH": "/usr/bin:/bin",
    "TZ": "UTC",
}

# Read from stdin so the Metal frontend records the execroot-relative path from -main-file-name instead of the
# sandbox or remote worker directory.
_COMPILE_CMD = """\
set -euo pipefail
src=$1
shift
work=$(/usr/bin/mktemp -d)
trap 'rm -rf "$work"' EXIT
export HOME="$work" TMPDIR="$work"
{ printf '#line 1 "%s"\\n' "$src"; cat "$src"; } | /usr/bin/xcrun "$@" -Xclang -main-file-name -Xclang "$src" -iquote "$(dirname "$src")" -x metal -
"""

_LINK_CMD = """\
set -euo pipefail
work=$(/usr/bin/mktemp -d)
trap 'rm -rf "$work"' EXIT
export HOME="$work" TMPDIR="$work"
/usr/bin/xcrun "$@"
"""

def _metal_library_impl(ctx):
    sdk = ctx.attr.sdk
    include_flags = []
    pkg = ctx.label.package
    for inc in ctx.attr.includes:
        if inc == ".":
            path = pkg if pkg else "."
        else:
            path = (pkg + "/" + inc) if pkg else inc
        include_flags += ["-I", path]

    airs = []
    for i, src in enumerate(ctx.files.srcs):
        stem = src.basename[:-len(".metal")] if src.basename.endswith(".metal") else src.basename
        air = ctx.actions.declare_file("{}_airs/{}_{}.air".format(ctx.attr.name, i, stem))
        args = ctx.actions.args()
        args.add(src)
        args.add("-sdk", sdk)
        args.add("metal", "-c")
        args.add_all(include_flags)
        args.add_all(ctx.attr.copts)
        args.add_all(ctx.attr.per_file_copts.get(src.basename, []))
        args.add("-o", air)
        ctx.actions.run_shell(
            command = _COMPILE_CMD,
            arguments = [args],
            inputs = [src, ctx.file._xcode_identity] + ctx.files.hdrs,
            outputs = [air],
            env = _METAL_ENV,
            mnemonic = "MetalCompile",
            progress_message = "Compiling Metal shader %s (%s)" % (src.short_path, sdk),
            execution_requirements = XCODE_EXECUTION,
        )
        airs.append(air)

    out_name = ctx.attr.out or (ctx.attr.name + ".metallib")
    metallib = ctx.actions.declare_file(out_name)
    link_args = ctx.actions.args()
    link_args.add("-sdk", sdk)
    link_args.add("metallib")
    link_args.add_all(airs)
    link_args.add("-o", metallib)
    ctx.actions.run_shell(
        command = _LINK_CMD,
        arguments = [link_args],
        inputs = airs + [ctx.file._xcode_identity],
        outputs = [metallib],
        env = _METAL_ENV,
        mnemonic = "MetallibLink",
        progress_message = "Linking Metal library %s (%s)" % (metallib.short_path, sdk),
        execution_requirements = XCODE_EXECUTION,
    )
    return [
        DefaultInfo(files = depset([metallib])),
        OutputGroupInfo(airs = depset(airs)),
    ]

metal_library = rule(
    implementation = _metal_library_impl,
    attrs = {
        "srcs": attr.label_list(mandatory = True, allow_files = [".metal"]),
        "hdrs": attr.label_list(allow_files = True),
        "includes": attr.string_list(),
        "sdk": attr.string(default = "iphoneos", values = ["iphoneos", "macosx"]),
        "copts": attr.string_list(),
        "per_file_copts": attr.string_list_dict(),
        "out": attr.string(),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

def _embed_binary_header_impl(ctx):
    out = ctx.actions.declare_file(ctx.attr.out)
    ctx.actions.run_shell(
        command = """\
set -euo pipefail
{
  printf '// Generated; do not edit.\\n'
  printf '#pragma once\\n'
  printf 'static const unsigned char %s[] = {\\n' "$2"
  /usr/bin/xxd -i < "$1"
  printf '};\\n'
} > "$3"
""",
        arguments = [ctx.file.src.path, ctx.attr.symbol, out.path],
        inputs = [ctx.file.src],
        outputs = [out],
        mnemonic = "EmbedBinaryHeader",
        progress_message = "Embedding %s as %s" % (ctx.file.src.short_path, out.short_path),
    )
    return [DefaultInfo(files = depset([out]))]

embed_binary_header = rule(
    implementation = _embed_binary_header_impl,
    attrs = {
        "src": attr.label(mandatory = True, allow_single_file = True),
        "symbol": attr.string(mandatory = True),
        "out": attr.string(mandatory = True),
    },
)
