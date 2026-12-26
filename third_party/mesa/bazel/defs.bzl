"""Mesa's NVK build in Bazel, the way meson builds it (third_party/mesa/meson.build and its subdirectories):

  mesa_cc_library   one meson static_library's objects: cc_library with exactly meson's compile flags for that target
                    (mesa_args), one action per source, so an edit recompiles that file only
  mesa_codegen      platform-independent generator executed once in exec configuration and symlinked into each target
  mesa_bindgen      bindgen invocation taking only subsystem headers, no inline shell boilerplate
  mesa_platform     the transition into the configuration NVK builds in: the iOS or macOS user platform and Rust 1.96.1
  cargo_tool        bindgen and cbindgen (host tools, from their own Cargo.lock)

Paths: Mesa's sources are third_party/mesa/<path>; what meson writes to its build directory, Bazel writes to
$(BINDIR)/third_party/mesa/<the same path> (every generator's outputs are declared in the package of the meson.build
that makes them), so meson's include directories translate one for one. Strings that reach the binary keep meson's
spelling: __FILE__ of a source is ../mesa/<path> and of a generated file <path> (-fmacro-prefix-map), as in the
meson build directory next to the source tree that main's dylibs were built in.
"""

load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@xcode//:defs.bzl", "IPHONEOS_SDK", "MACOSX_SDK")
load("//kernel/rules:common.bzl", "XCODE_EXECUTION")
load(":flags.bzl", "MESA_CPP_ARGS", "MESA_C_ARGS", "MESA_PRE_ARGS")

MESA = "third_party/mesa"

# Mesa's targets only build in NVK's configuration (mesa_platform: a :user platform); `bazel build //...` in the host
# configuration skips them. Its tools (the generators' py_binary targets, the proc-macros) build for the host.
MESA_ONLY = ["//bazel/platforms:user"]

# Mesa's own files in a package: never ios-on-switch-lmao's to format or lint (lint_files(dirs = [], exclude = ...)).
MESA_LINT_EXCLUDE = [
    "*.c",
    "*.cc",
    "*.cpp",
    "*.h",
    "*.hpp",
    "*.inc",
    "*.json",
    "*.m",
    "*.md",
    "*.mm",
    "*.py",
    "*.rs",
    "*.sh",
    "*.toml",
    ".clang-format",
    ".clang-tidy",
]

# What the generators' Python imports beyond the standard library.
MESA_PY_DEPS = [
    "@switch_pypi//mako",
    "@switch_pypi//pyyaml",
]

# meson's buildtype and b_ndebug arguments, which it puts after a target's include directories and visibility: the
# debug profile is today's NVK (buildtype=release, b_ndebug=true, no LTO; //bazel:profile); release adds full LTO.
_HEAD = {
    "c": ["-DNDEBUG", "-Wall", "-Winvalid-pch", "-std=c11", "-O3"],
    "cxx": ["-DNDEBUG", "-Wall", "-Winvalid-pch", "-std=c++17", "-O3"],
}

_PROFILE = select({
    "//bazel:release": ["-flto"],
    "//conditions:default": [],
})

# The iOS cross file's c_args (after the project's c_args).
_CROSS_C = select({
    "//third_party/mesa/bazel:ios": ["-Wno-error=incompatible-function-pointer-types"],
    "//conditions:default": [],
})

# __FILE__ as meson's build directory spelled it.
_PREFIX_MAPS = [
    "-fmacro-prefix-map={}/=../mesa/".format(MESA),
    "-fmacro-prefix-map=$(BINDIR)/{}/=".format(MESA),
]

def _shell(flag):
    """copts are Bourne-tokenized: quote a flag that carries quotes (-DPACKAGE_VERSION="27.0.0-devel")."""
    if '"' in flag or "'" in flag or " " in flag:
        return "'" + flag.replace("'", "'\\''") + "'"
    return flag

def _include(directory):
    """The -I for one of meson's include directories.

    Args:
        directory: "src/util" a source directory, "gen:src/util" a build one ("gen:" the build root), "." Mesa's
            root, "execroot:" the execution root.

    Returns:
        The flag.
    """
    if directory == "execroot:":
        return "-I."
    if directory.startswith("gen:"):
        path = directory[len("gen:"):]
        return "-I$(BINDIR)/{}{}".format(MESA, "/" + path if path else "")
    return "-I{}{}".format(MESA, "" if directory == "." else "/" + directory)

def mesa_args(lang, include_dirs, hidden = True, pre = True, proj = True, extra = []):
    """One meson target's compile arguments for one language, in meson's order.

    Args:
        lang: "c" or "cxx".
        include_dirs: the target's include directories in meson's order (see _include; not `includes`, which
            buildifier would sort).
        hidden: gnu_symbol_visibility: 'hidden' (-fvisibility=hidden).
        pre: the project's pre_args (MESA_PRE_ARGS).
        proj: the project's c_args/cpp_args (MESA_C_ARGS / MESA_CPP_ARGS) and, for C on iOS, the cross file's c_args.
        extra: the target's own arguments (c_args/cpp_args, its dependencies' compile_args), or a dict of them by
            platform ("ios", "macos") where the two builds differ.

    Returns:
        The arguments, a list (or a list with select()s).
    """
    head = [_include(d) for d in include_dirs]
    if hidden:
        head.append("-fvisibility=hidden")
    args = [_shell(f) for f in head + _HEAD[lang]] + _PROFILE
    if pre:
        args = args + [_shell(f) for f in MESA_PRE_ARGS]
    if proj:
        args = args + (MESA_C_ARGS if lang == "c" else MESA_CPP_ARGS)
        if lang == "c":
            args = args + _CROSS_C
    if type(extra) == "dict":
        extra = select({
            "//third_party/mesa/bazel:ios": [_shell(f) for f in extra["ios"]],
            "//conditions:default": [_shell(f) for f in extra["macos"]],
        })
    else:
        extra = [_shell(f) for f in extra]
    return args + extra + _PREFIX_MAPS

def mesa_cc_library(name, sources, c_args = [], cpp_args = [], headers = "//third_party/mesa:headers", deps = [], **kwargs):
    """One of meson's static_library targets: its objects, one action each, and its archive.

    Args:
        name: meson's library name (the archive is lib<name>.a).
        sources: its sources in meson's archive member order, which is link order (`sources`, not `srcs`, which
            buildifier would sort).
        c_args: mesa_args("c", ...).
        cpp_args: mesa_args("cxx", ...).
        headers: subsystem header library (//third_party/mesa:headers_*).
        deps: extra header dependencies.
        **kwargs: other cc_library attributes.
    """
    cc_library(
        name = name,
        srcs = sources,
        conlyopts = c_args,
        cxxopts = cpp_args,
        deps = ([headers] if headers else []) + deps,
        linkstatic = True,
        # Mesa's own code: never ios-on-switch-lmao's to lint (clang-tidy skips no-lint targets).
        tags = ["no-lint"],
        target_compatible_with = MESA_ONLY,
        **kwargs
    )

def _mesa_file_impl(ctx):
    out = ctx.outputs.out
    ctx.actions.symlink(output = out, target_file = ctx.file.src)
    return [DefaultInfo(files = depset([out]))]

_mesa_file = rule(
    implementation = _mesa_file_impl,
    doc = "Symlink `src` to `out` in this package's output directory with zero subprocess spawns.",
    attrs = {
        "out": attr.output(mandatory = True),
        "src": attr.label(mandatory = True, allow_single_file = True),
    },
)

def mesa_file(**kwargs):
    """A file symlinked where meson's build directory has it, only in NVK's configuration."""
    _mesa_file(target_compatible_with = MESA_ONLY, **kwargs)

_MesaCodegenInfo = provider(fields = ["files_by_name"])

def _resolve_input(key, files):
    matches = [f for f in files if f.short_path.endswith("/" + key) or f.short_path == key] if "/" in key else [f for f in files if f.basename == key]
    if len(matches) != 1:
        fail("mesa_codegen: input token '{}' matched {} files: {}".format(key, len(matches), [f.short_path for f in matches]))
    return matches[0].path

def _expand_token(arg, srcs, out_map):
    if arg.startswith("{in:") and arg.endswith("}"):
        return _resolve_input(arg[4:-1], srcs)
    if arg.startswith("{out:") and arg.endswith("}"):
        key = arg[5:-1]
        if key not in out_map:
            fail("mesa_codegen: unknown output token '{}' (outputs: {})".format(key, out_map.keys()))
        return out_map[key].path
    return arg

def _mesa_codegen_exec_impl(ctx):
    files_by_name = {}
    outputs = []
    for name in ctx.attr.out_names:
        f = ctx.actions.declare_file("_exec/" + name)
        files_by_name[name] = f
        outputs.append(f)

    expanded = [_expand_token(a, ctx.files.srcs, files_by_name) for a in ctx.attr.args]
    env = dict(ctx.attr.env)
    tools = []
    if ctx.attr.use_rustfmt:
        tools = ctx.files._rustfmt + [ctx.file._rustfmt_bin]
        env["PATH"] = ctx.file._rustfmt_bin.dirname + ":/usr/bin:/bin"

    if ctx.attr.stdout_out:
        out_file = files_by_name[ctx.attr.stdout_out]
        ctx.actions.run_shell(
            command = '"$1" "${@:3}" > "$2"',
            arguments = [ctx.executable.tool.path, out_file.path] + expanded,
            inputs = ctx.files.srcs,
            tools = [ctx.executable.tool] + tools,
            outputs = outputs,
            env = env,
            mnemonic = "MesaCodegen",
            progress_message = "Generating {}".format(", ".join(ctx.attr.out_names)),
        )
    else:
        ctx.actions.run(
            executable = ctx.executable.tool,
            arguments = expanded,
            inputs = ctx.files.srcs,
            tools = tools,
            outputs = outputs,
            env = env,
            mnemonic = "MesaCodegen",
            progress_message = "Generating {}".format(", ".join(ctx.attr.out_names)),
        )
    return [
        DefaultInfo(files = depset(outputs)),
        _MesaCodegenInfo(files_by_name = files_by_name),
    ]

_mesa_codegen_exec = rule(
    implementation = _mesa_codegen_exec_impl,
    attrs = {
        "tool": attr.label(mandatory = True, executable = True, cfg = "exec"),
        "srcs": attr.label_list(allow_files = True),
        "out_names": attr.string_list(mandatory = True),
        "args": attr.string_list(),
        "stdout_out": attr.string(),
        "env": attr.string_dict(),
        "use_rustfmt": attr.bool(),
        "_rustfmt": attr.label(default = "//third_party/mesa/bazel:rustfmt"),
        "_rustfmt_bin": attr.label(default = "@nvk_rust//:bin/rustfmt", allow_single_file = True),
    },
)

def _mesa_codegen_link_impl(ctx):
    exec_files = ctx.attr.exec_gen[_MesaCodegenInfo].files_by_name
    for name, out in zip(ctx.attr.out_names, ctx.outputs.outs):
        ctx.actions.symlink(output = out, target_file = exec_files[name])
    return [DefaultInfo(files = depset(ctx.outputs.outs))]

_mesa_codegen_link = rule(
    implementation = _mesa_codegen_link_impl,
    attrs = {
        "exec_gen": attr.label(mandatory = True, cfg = "exec", providers = [_MesaCodegenInfo]),
        "out_names": attr.string_list(mandatory = True),
        "outs": attr.output_list(mandatory = True),
    },
)

def mesa_codegen(name, tool, outs, srcs = [], args = [], stdout_out = "", env = {}, use_rustfmt = False):
    """Run a platform-independent Mesa generator once in exec configuration and symlink outputs into target bin_dir."""
    _mesa_codegen_exec(
        name = name + "_exec",
        tool = tool,
        srcs = srcs,
        out_names = outs,
        args = args,
        stdout_out = stdout_out,
        env = env,
        use_rustfmt = use_rustfmt,
        tags = ["manual"],
    )
    _mesa_codegen_link(
        name = name,
        exec_gen = ":" + name + "_exec",
        out_names = outs,
        outs = outs,
        target_compatible_with = MESA_ONLY,
    )

def _bindgen_include(directory, bin_dir):
    if directory.startswith("gen:"):
        path = directory[len("gen:"):]
        return "-I{}/{}{}".format(bin_dir, MESA, "/" + path if path else "")
    return "-I{}{}".format(MESA, "" if directory == "." else "/" + directory)

def _mesa_bindgen_impl(ctx):
    out_rs = ctx.outputs.out_rs
    outputs = [out_rs]
    args = ctx.actions.args()
    args.add(ctx.file.header)
    args.add("--output", out_rs)
    args.add_all(ctx.attr.bindgen_args)
    if ctx.outputs.out_c:
        args.add("--experimental")
        args.add("--wrap-static-fns")
        args.add("--wrap-static-fns-path", ctx.outputs.out_c)
        outputs.append(ctx.outputs.out_c)
    args.add("--rust-target", "1.96.1")
    args.add("--rust-edition", "2021")
    args.add("--")
    if ctx.attr.is_ios:
        args.add("--target=aarch64-apple-ios")
    args.add("-DNDEBUG")
    args.add_all(MESA_PRE_ARGS)
    bin_dir = ctx.bin_dir.path
    for d in ctx.attr.include_dirs:
        args.add(_bindgen_include(d, bin_dir))
    args.add_all(ctx.attr.extra_clang_args)
    args.add("-std=c11")

    sdk_flags = (
        "--target=arm64-apple-ios17.0 -isysroot " + IPHONEOS_SDK if ctx.attr.is_ios else "--target=arm64-apple-macosx14.0 -isysroot " + MACOSX_SDK
    )
    env = {
        "LIBCLANG_PATH": ctx.file._libclang_dylib.dirname,
        "PATH": ctx.file._rustfmt_bin.dirname + ":/usr/bin:/bin",
        "BINDGEN_EXTRA_CLANG_ARGS": sdk_flags,
    }
    ctx.actions.run(
        executable = ctx.executable._bindgen,
        arguments = [args],
        inputs = depset([ctx.file.header, ctx.file._xcode_identity] + ctx.files.hdrs),
        tools = ctx.files._libclang + [ctx.file._libclang_dylib] + ctx.files._rustfmt + [ctx.file._rustfmt_bin],
        outputs = outputs,
        env = env,
        mnemonic = "MesaBindgen",
        progress_message = "Generating Rust bindings {}".format(out_rs.basename),
        execution_requirements = XCODE_EXECUTION,
    )
    return [DefaultInfo(files = depset(outputs))]

_mesa_bindgen = rule(
    implementation = _mesa_bindgen_impl,
    attrs = {
        "header": attr.label(mandatory = True, allow_single_file = [".h"]),
        "hdrs": attr.label_list(allow_files = True),
        "out_rs": attr.output(mandatory = True),
        "out_c": attr.output(),
        "bindgen_args": attr.string_list(),
        "include_dirs": attr.string_list(),
        "extra_clang_args": attr.string_list(),
        "is_ios": attr.bool(mandatory = True),
        "_bindgen": attr.label(default = "//third_party/mesa/bazel:bindgen", executable = True, cfg = "exec"),
        "_libclang": attr.label(default = "//third_party/mesa/bazel:libclang"),
        "_libclang_dylib": attr.label(default = "@llvm//:lib/libclang.dylib", allow_single_file = True),
        "_rustfmt": attr.label(default = "//third_party/mesa/bazel:rustfmt"),
        "_rustfmt_bin": attr.label(default = "@nvk_rust//:bin/rustfmt", allow_single_file = True),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

def mesa_bindgen(name, header, out_rs, out_c = None, hdrs = [], bindgen_args = [], include_dirs = [], extra_clang_args = []):
    """Generate Rust bindings with bindgen using only the declared subsystem headers."""
    _mesa_bindgen(
        name = name,
        header = header,
        hdrs = hdrs,
        out_rs = out_rs,
        out_c = out_c,
        bindgen_args = bindgen_args,
        include_dirs = include_dirs,
        extra_clang_args = extra_clang_args,
        is_ios = select({
            "//third_party/mesa/bazel:ios": True,
            "//conditions:default": False,
        }),
        target_compatible_with = MESA_ONLY,
    )

# --- The configuration NVK builds in -----------------------------------------------------------------------------

_PLATFORMS = "//command_line_option:platforms"
_COMPILATION_MODE = "//command_line_option:compilation_mode"
_PROFILE_FLAG = "//bazel:profile"
_RUST = "//bazel/rust:toolchain_version"

MESA_PLATFORMS = {
    "ios": "//bazel/platforms:ios_arm64",
    "macos": "//bazel/platforms:macos_user_arm64",
}

def _mesa_platform_impl(settings, attr):
    is_host = attr.platform == "macos"
    return {
        _PLATFORMS: [str(Label(MESA_PLATFORMS[attr.platform]))],
        _RUST: "1.96.1",
        _PROFILE_FLAG: "debug" if is_host else settings[_PROFILE_FLAG],
        _COMPILATION_MODE: "opt" if is_host else settings[_COMPILATION_MODE],
    }

mesa_platform = transition(
    implementation = _mesa_platform_impl,
    inputs = [_PROFILE_FLAG, _COMPILATION_MODE],
    outputs = [_PLATFORMS, _RUST, _PROFILE_FLAG, _COMPILATION_MODE],
)

def _mesa_files_impl(ctx):
    files = depset(transitive = [t[DefaultInfo].files for t in ctx.attr.srcs])
    return [DefaultInfo(files = files, runfiles = ctx.runfiles(transitive_files = files))]

_mesa_files = rule(
    implementation = _mesa_files_impl,
    doc = "`srcs` built for `platform` (ios or macos) in NVK's configuration: its files.",
    attrs = {
        "platform": attr.string(mandatory = True, values = MESA_PLATFORMS.keys()),
        "srcs": attr.label_list(cfg = mesa_platform, allow_files = True),
    },
)

_mesa_exec_files = rule(
    implementation = _mesa_files_impl,
    attrs = {
        "srcs": attr.label_list(cfg = "exec", allow_files = True),
    },
)

def mesa_files(name, platform, srcs, **kwargs):
    """`srcs` built for `platform` (ios or macos) in NVK's configuration: its files."""
    if platform == "macos":
        inner = name + "_macos_exec"
        tags = list(kwargs.get("tags", []))
        if "manual" not in tags:
            tags.append("manual")
        _mesa_files(
            name = inner,
            platform = platform,
            srcs = srcs,
            tags = tags,
            testonly = kwargs.get("testonly", False),
            visibility = ["//visibility:private"],
        )
        _mesa_exec_files(name = name, srcs = [":" + inner], **kwargs)
        return
    _mesa_files(name = name, platform = platform, srcs = srcs, **kwargs)

# --- Host tools ----------------------------------------------------------------------------------------------------

def _cargo_tool_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name)
    rustc = ctx.file._rustc
    cargo = ctx.file._cargo
    src = ctx.file.manifest.dirname
    vendor = src.rpartition("/")[0] + "/vendor"
    ctx.actions.run_shell(
        command = """\
set -e
here=$PWD
export CARGO_HOME=$here/{out}.cargo-home RUSTC=$here/{rustc} PATH=/usr/bin:/bin
export RUSTFLAGS="--remap-path-prefix=$here=."
export DEVELOPER_DIR=$(sed -n 's/^DEVELOPER_DIR=//p' {xcode_env})
cd {src}
$here/{cargo} build --release --offline --locked --bin {bin} --target-dir $here/{out}.target \\
  --config 'source.crates-io.replace-with="vendored"' --config "source.vendored.directory=\\"$here/{vendor}\\""
cp $here/{out}.target/release/{bin} $here/{out}
rm -rf $here/{out}.target $here/{out}.cargo-home
""".format(
            out = out.path,
            rustc = rustc.path,
            cargo = cargo.path,
            src = src,
            vendor = vendor,
            bin = ctx.attr.bin,
            xcode_env = ctx.file._xcode_env.path,
        ),
        inputs = ctx.files.srcs + ctx.files._rust + [ctx.file._xcode_env, ctx.file._xcode_identity],
        outputs = [out],
        mnemonic = "CargoTool",
        progress_message = "Building {} with cargo (offline, its own Cargo.lock)".format(ctx.attr.bin),
        execution_requirements = XCODE_EXECUTION,
    )
    return [DefaultInfo(files = depset([out]), executable = out)]

cargo_tool = rule(
    implementation = _cargo_tool_impl,
    doc = "A crates.io binary built by Rust 1.96.1's cargo from a vendored source repository (repos.bzl).",
    executable = True,
    attrs = {
        "bin": attr.string(mandatory = True),
        "manifest": attr.label(mandatory = True, allow_single_file = True, doc = "its src/Cargo.toml"),
        "srcs": attr.label(mandatory = True, doc = "the repository's :all"),
        "_cargo": attr.label(default = "@nvk_rust//:bin/cargo", allow_single_file = True),
        "_rust": attr.label(default = "@nvk_rust//:cargo_host_toolchain"),
        "_rustc": attr.label(default = "@nvk_rust//:bin/rustc", allow_single_file = True),
        "_xcode_env": attr.label(default = "@xcode//:xcode.env", allow_single_file = True),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)
