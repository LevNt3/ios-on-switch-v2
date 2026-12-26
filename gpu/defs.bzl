"""Rules for the TegraGM20B Metal bundle (gpu/BUILD.bazel). Each step of the old build-tegra-gm20b-metal.py is one
action with declared inputs, so Bazel reruns only what an edit reaches:

  rustc per crate (iOS translation: bazel/rust) -> clang++ (each object) -> link -> m2v check/strip/sign/trust cache

The shader seed and the pack are gpu/seed's.
"""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load("@rules_cc//cc:find_cc_toolchain.bzl", "find_cc_toolchain", "use_cc_toolchain")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@xcode//:defs.bzl", "DEVELOPER_DIR", "MACOSX_SDK", "XCODE_TOOLCHAIN")
load("//bazel:profile.bzl", "METAL_STATS_ATTR", "PROFILE_ATTR", "metal_stats_defines", "switch_debug_define")
load("//bazel/platforms:transitions.bzl", "outer_transition")
load("//gpu/seed:defs.bzl", "SeedInfo")
load("//ipsw:ipsw.bzl", "IpswInfo")
load("//kernel/rules:common.bzl", "XCODE_EXECUTION")
load("//kernel/rules:layout.bzl", "MOVED_ROOTS", "OLD_TREE", "TREE_ROOT")

_XCODE_ENV = {
    "DEVELOPER_DIR": DEVELOPER_DIR,
    "LANG": "C",
    "LC_ALL": "C",
    "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
    "TZ": "UTC",
    "ZERO_AR_DATE": "1",
}

_XCODE = {
    "_xcode_env": attr.label(default = "@xcode//:xcode.env", allow_single_file = True),
    "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
}

_IOS_PLATFORM = "//bazel/platforms:ios_arm64"
_PLATFORMS = "//command_line_option:platforms"
_OUTER = "//bazel/platforms:outer"
_HOST = "-"

def _ios_user_impl(settings, _attr):
    outer = settings[_OUTER]
    if not outer:
        outer = ",".join([str(p) for p in settings[_PLATFORMS]]) or _HOST
    return {_PLATFORMS: [str(Label(_IOS_PLATFORM))], _OUTER: outer}

_ios_user_transition = transition(
    implementation = _ios_user_impl,
    inputs = [_PLATFORMS, _OUTER],
    outputs = [_PLATFORMS, _OUTER],
)

# --- Xcode clang: objects and the plugin link --------------------------------------------------------------------

# -fno-objc-msgsend-selector-stubs: ld's own objc_msgSend selector stubs (its default "fast" __objc_stubs, which the
# old build had) come out in a different order in about half of all links (measured: 2 outputs in 10 links), so the
# plugin's CDHash, and with it the trust cache and the kernel window, changed on every build. Classic call sites
# (selector loaded inline, objc_msgSend through __stubs) take the same instructions per message and link identically
# (10 of 10), at +10 KB of __text.
_PLUGIN_CFLAGS = [
    "-O3",
    "-fno-math-errno",
    "-fno-trapping-math",
    "-flto=thin",
    "-g",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-fno-stack-protector",
    "-fvisibility=hidden",
    "-fvisibility-inlines-hidden",
    "-fno-rtti",
    "-std=c++17",
    "-fobjc-arc",
    "-Wno-deprecated-declarations",
    "-fno-objc-msgsend-selector-stubs",
    "-ffile-compilation-dir=/switch-ios",
] + [
    # The sources are compiled by their execution-root-relative path (src.path), which the line tables' directories
    # and __FILE__ keep relative: those get the old spelling too.
    "-ffile-prefix-map={r}={o}/{r}".format(r = r, o = OLD_TREE)
    for r in MOVED_ROOTS
    if TREE_ROOT != OLD_TREE
]

_PLUGIN_EXPORTS = [
    "_OBJC_CLASS_$_TegraGM20BMetalDevice",
    "_OBJC_METACLASS_$_TegraGM20BMetalDevice",
    "_switch_shader_compiler_main",
]

_OUTPUT_SPELLING = "bazel-out/bin"

def _compiled_objects(outputs):
    return outputs.objects if outputs.objects else outputs.pic_objects

def _plugin_objects(ctx, cc_toolchain, features, name, stack):
    """Each unit of the plugin compiled on its own (objects in link order), with `stack` compiled as a tiny TU."""
    is_release = ctx.attr._profile[BuildSettingInfo].value == "release"
    hdrs = [f for t in ctx.attr.hdrs for f in t.files.to_list()]
    include_markers = [f for t in ctx.attr.include_markers for f in t.files.to_list()]
    headers = hdrs + include_markers

    # A generated header's path names its configuration's output directory, which a platform suffix or a transition
    # (the release catalog's) renames: __FILE__ and the line tables spell every output root one way, so the objects
    # are the same bytes in every configuration.
    roots = {ctx.bin_dir.path: None} | {f.root.path: None for f in headers if f.root.path}
    sorted_roots = sorted(roots)
    output_maps = ["-ffile-prefix-map={}={}".format(r, _OUTPUT_SPELLING) for r in sorted_roots]

    includes = []
    for r in sorted_roots:
        includes += ["-I", r]
    for marker in include_markers:
        includes += ["-I", marker.dirname]

    probes_on = (
        not is_release and
        ctx.attr._diagnostics[BuildSettingInfo].value and
        ctx.attr._metal_probes[BuildSettingInfo].value
    )
    defines = [switch_debug_define(ctx), "-DSWITCH_METAL_PROBES={}".format(1 if probes_on else 0)] + metal_stats_defines(ctx)

    mm_cflags = list(_PLUGIN_CFLAGS) + ["-fno-exceptions"] + (["-DNDEBUG"] if is_release else [])
    cxx_cflags = [
        f
        for f in _PLUGIN_CFLAGS
        if f not in ("-fobjc-arc", "-fno-objc-msgsend-selector-stubs")
    ] + ["-fno-exceptions"] + (["-DNDEBUG"] if is_release else [])
    # The C units are kits/SwitchGM20BEmit's emitters: their asserts are Mesa's debug checks, off as in Mesa's
    # release builds rather than new ways for a render server to abort.
    c_cflags = [
        f
        for f in _PLUGIN_CFLAGS
        if f not in ("-std=c++17", "-fobjc-arc", "-fvisibility-inlines-hidden", "-fno-rtti", "-fno-objc-msgsend-selector-stubs")
    ] + ["-std=c11", "-DNDEBUG"]

    compilation_context = cc_common.create_compilation_context(headers = depset(headers))
    common_flags = output_maps + includes + defines

    # TegraGM20BMetalDevice is the bundle's principal class; its TU keeps default visibility and retains the
    # ObjcxxCompile mnemonic inspected by //bazel:profile_test.
    principal_srcs = [s for s in ctx.files.srcs if s.basename == "TegraGM20BMetalPlugin.mm"]
    other_mm_srcs = [s for s in ctx.files.srcs if s.basename != "TegraGM20BMetalPlugin.mm"]

    obj_by_src = {}
    if principal_srcs:
        target_flags = cc_common.get_memory_inefficient_command_line(
            feature_configuration = features,
            action_name = ACTION_NAMES.objcpp_compile,
            variables = cc_common.empty_variables(),
        )
        compile_env = cc_common.get_environment_variables(
            feature_configuration = features,
            action_name = ACTION_NAMES.objcpp_compile,
            variables = cc_common.empty_variables(),
        )
        principal_cflags = [f for f in mm_cflags if f != "-fvisibility=hidden"]
        for src in principal_srcs:
            obj = ctx.actions.declare_file("%s_objs/%s.o" % (name, src.basename))
            args = ctx.actions.args()
            args.add_all(target_flags)
            args.add_all(principal_cflags)
            args.add_all(common_flags)
            args.add("-x", "objective-c++")
            args.add("-c", src)
            args.add("-o", obj)
            ctx.actions.run(
                executable = XCODE_TOOLCHAIN + "/clang++",
                arguments = [args],
                inputs = depset([src] + headers, transitive = [cc_toolchain.all_files]),
                outputs = [obj],
                env = compile_env,
                mnemonic = "ObjcxxCompile",
                progress_message = "Compiling %s" % src.short_path,
                execution_requirements = XCODE_EXECUTION,
            )
            obj_by_src[src.path] = obj

    if other_mm_srcs:
        _, mm_out = cc_common.compile(
            name = name + "_mm",
            actions = ctx.actions,
            feature_configuration = features,
            cc_toolchain = cc_toolchain,
            srcs = other_mm_srcs,
            user_compile_flags = mm_cflags + common_flags,
            compilation_contexts = [compilation_context],
            language = "objc",
        )
        for src, obj in zip(other_mm_srcs, _compiled_objects(mm_out)):
            obj_by_src[src.path] = obj

    objects = [obj_by_src[src.path] for src in ctx.files.srcs]

    if ctx.files.cc_srcs:
        _, cxx_out = cc_common.compile(
            name = name + "_cxx",
            actions = ctx.actions,
            feature_configuration = features,
            cc_toolchain = cc_toolchain,
            srcs = ctx.files.cc_srcs,
            user_compile_flags = cxx_cflags + common_flags,
            compilation_contexts = [compilation_context],
        )
        objects += list(_compiled_objects(cxx_out))

    if ctx.files.c_srcs:
        _, c_out = cc_common.compile(
            name = name + "_c",
            actions = ctx.actions,
            feature_configuration = features,
            cc_toolchain = cc_toolchain,
            srcs = ctx.files.c_srcs,
            user_compile_flags = c_cflags + common_flags,
            compilation_contexts = [compilation_context],
        )
        objects += list(_compiled_objects(c_out))

    stack_cpp = ctx.actions.declare_file(name + "_stack_key.cpp")
    if stack:
        ctx.actions.run_shell(
            inputs = [stack],
            outputs = [stack_cpp],
            arguments = [stack.path, stack_cpp.path],
            command = 'printf \'#include <stdint.h>\\nextern "C" const uint64_t kTegraStackKey = 0x%sull;\\n\' "$(/usr/bin/tr -d \'[:space:]\' < "$1")" > "$2"',
            mnemonic = "TegraStackKeySrc",
            progress_message = "Generating %s" % stack_cpp.short_path,
        )
    else:
        ctx.actions.write(stack_cpp, '#include <stdint.h>\nextern "C" const uint64_t kTegraStackKey = 0ull;\n')

    _, stack_out = cc_common.compile(
        name = name + "_stack_key",
        actions = ctx.actions,
        feature_configuration = features,
        cc_toolchain = cc_toolchain,
        srcs = [stack_cpp],
        user_compile_flags = cxx_cflags + output_maps,
    )
    objects += list(_compiled_objects(stack_out))

    return objects

def _frameworks(ctx):
    frameworks = []
    for framework in ctx.attr.frameworks:
        frameworks += ["-framework", framework]
    return frameworks

def _metal_plugin_impl(ctx):
    is_release = ctx.attr._profile[BuildSettingInfo].value == "release"
    cc_toolchain = find_cc_toolchain(ctx)
    features = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = cc_toolchain,
        requested_features = ctx.features,
        unsupported_features = ctx.disabled_features,
    )
    stack = ctx.files.stack[0] if ctx.files.stack else None
    objects = _plugin_objects(ctx, cc_toolchain, features, ctx.attr.name, stack)
    out = ctx.actions.declare_file(ctx.attr.name + "/TegraGM20BMetal")
    frameworks = _frameworks(ctx)

    link_action = ACTION_NAMES.cpp_link_dynamic_library
    clangxx = cc_common.get_tool_for_action(feature_configuration = features, action_name = link_action)
    link_env = cc_common.get_environment_variables(
        feature_configuration = features,
        action_name = link_action,
        variables = cc_common.empty_variables(),
    )
    link_target_flags = cc_common.get_memory_inefficient_command_line(
        feature_configuration = features,
        action_name = link_action,
        variables = cc_common.empty_variables(),
    )

    lto_dir = ctx.actions.declare_directory(ctx.attr.name + "/lto")
    link_flags = [
        "-bundle",
        "-O3",
        "-flto=thin",
        "-Wl,-object_path_lto," + lto_dir.path,
        "-Wl,-deduplicate",
        "-Wl,-dead_strip",
        "-Wl,-oso_prefix,.",
        "-lobjc",
    ]
    link_inputs = list(objects) + [ctx.file.translate, ctx.file.compile]
    link_outputs = [out, lto_dir]
    dsym_inputs = list(objects) + [ctx.file.translate, ctx.file.compile, out, lto_dir]
    if is_release:
        exports = ctx.actions.declare_file(ctx.attr.name + "/TegraGM20BMetal.exports")
        ctx.actions.write(exports, "".join([s + "\n" for s in _PLUGIN_EXPORTS]))
        link_flags += [
            "-Wl,-exported_symbols_list," + exports.path,
        ]
        link_inputs.append(exports)

    link_args = ctx.actions.args()
    link_args.add_all(link_target_flags)
    link_args.add_all(link_flags)
    link_args.add_all(objects)
    link_args.add(ctx.file.translate)
    link_args.add(ctx.file.compile)
    link_args.add_all(frameworks)
    link_args.add_all(ctx.attr.linkopts)
    link_args.add("-o", out)
    ctx.actions.run(
        executable = clangxx,
        arguments = [link_args],
        inputs = depset(link_inputs, transitive = [cc_toolchain.all_files]),
        outputs = link_outputs,
        env = link_env,
        mnemonic = "MetalPluginLink",
        progress_message = "Linking the TegraGM20BMetal plugin",
        execution_requirements = XCODE_EXECUTION,
    )

    dsym = ctx.actions.declare_directory(ctx.attr.name + "/TegraGM20BMetal.dSYM")
    dsym_args = ctx.actions.args()
    dsym_args.add("--oso-prepend-path=.")
    dsym_args.add(out)
    dsym_args.add("-o", dsym.path)
    ctx.actions.run(
        executable = XCODE_TOOLCHAIN + "/dsymutil",
        arguments = [dsym_args],
        inputs = depset(dsym_inputs, transitive = [cc_toolchain.all_files]),
        outputs = [dsym],
        env = link_env,
        mnemonic = "Dsymutil",
        progress_message = "Writing the plugin's dSYM",
        execution_requirements = XCODE_EXECUTION,
    )
    return [
        DefaultInfo(files = depset([out])),
        OutputGroupInfo(debug = depset([dsym]), objects = depset(objects)),
    ]

_PLUGIN_ATTRS = PROFILE_ATTR | METAL_STATS_ATTR | {
    "srcs": attr.label_list(mandatory = True, allow_files = [".mm"], doc = "Objective-C++ units, in link order"),
    "cc_srcs": attr.label_list(allow_files = [".cpp"], doc = "C++ units, linked after srcs"),
    "c_srcs": attr.label_list(allow_files = [".c"], doc = "C units, linked after cc_srcs"),
    "hdrs": attr.label_list(allow_files = True, cfg = outer_transition),
    "include_markers": attr.label_list(allow_files = True, cfg = outer_transition, doc = "one file per -I directory, in order"),
    "frameworks": attr.string_list(default = ["Foundation", "Metal", "IOSurface"]),
    "linkopts": attr.string_list(doc = "added to the link"),
    "_metal_probes": attr.label(default = "//gpu:metal_probes"),
}

metal_plugin = rule(
    implementation = _metal_plugin_impl,
    cfg = _ios_user_transition,
    attrs = _PLUGIN_ATTRS | {
        "stack": attr.label(allow_single_file = True, cfg = outer_transition, doc = "the driver's stack key (kTegraStackKey)"),
        "translate": attr.label(mandatory = True, allow_single_file = True, doc = "the translation's static library"),
        "compile": attr.label(mandatory = True, allow_single_file = True, doc = "the stage compile's object (NAK)"),
    },
    toolchains = use_cc_toolchain(),
    fragments = ["cpp"],
)

# --- The driver's stack key --------------------------------------------------------------------------------

_CrateSourcesInfo = provider(
    doc = "What a crate graph is compiled from: each crate's and build script's sources and compile data.",
    fields = {"files": "depset of File"},
)

_CRATE_EDGES = ("deps", "proc_macro_deps", "script")

def _crate_sources_impl(_target, ctx):
    files = []
    for name in ("srcs", "compile_data", "data"):
        files += getattr(ctx.rule.files, name, [])
    transitive = []
    for name in _CRATE_EDGES:
        edge = getattr(ctx.rule.attr, name, None)
        for dep in (edge if type(edge) == "list" else [edge] if edge else []):
            if _CrateSourcesInfo in dep:
                transitive.append(dep[_CrateSourcesInfo].files)
    return [_CrateSourcesInfo(files = depset(files, transitive = transitive))]

_crate_sources = aspect(
    implementation = _crate_sources_impl,
    attr_aspects = list(_CRATE_EDGES),
)

# A file by its path below the tree, never File.path: a generated file's names its configuration's output directory.
def _hashed_as(f):
    return "{}={}".format(f.short_path, f.path)

def _short_path(f):
    return f.short_path

_C_EXTENSIONS = ("h", "hh", "hpp", "c", "cc", "cpp", "m", "mm")

# The preprocessor of each kind of unit, as the shader tools compile it (pack/make_pack.py build)
_UNITS = {
    "c": (XCODE_TOOLCHAIN + "/clang", ["-isysroot", MACOSX_SDK, "-x", "c", "-std=c11"]),
    "cpp": (XCODE_TOOLCHAIN + "/clang++", ["-isysroot", MACOSX_SDK, "-x", "c++", "-std=c++17"]),
    "mm": (XCODE_TOOLCHAIN + "/clang++", ["-isysroot", MACOSX_SDK, "-x", "objective-c++", "-std=c++17", "-fobjc-arc"]),
}

# Each unit's includes with the hashed C-family files its only inputs: a header outside them is not found and the build fails.
def _includes_checked(ctx):
    headers = [f for f in ctx.files.srcs if f.extension in _C_EXTENSIONS] + [ctx.file.metal_abi]
    includes = []
    for marker in ctx.files.include_markers + [ctx.file.metal_abi]:
        includes += ["-I", marker.dirname]
    checked = []
    for src in ctx.files.srcs:
        if src.extension not in _UNITS:
            continue
        tool, flags = _UNITS[src.extension]
        out = ctx.actions.declare_file("{}_includes/{}.d".format(ctx.attr.name, src.short_path))
        args = ctx.actions.args()
        args.add_all(flags)
        args.add_all(includes)
        args.add("-MM")
        args.add("-MF", out)
        args.add(src)
        ctx.actions.run(
            executable = tool,
            arguments = [args],
            inputs = [src, ctx.file._xcode_identity] + headers,
            outputs = [out],
            env = _XCODE_ENV,
            mnemonic = "GM20BStackIncludes",
            progress_message = "Checking that %s includes only the stack key's files" % src.short_path,
            execution_requirements = XCODE_EXECUTION,
        )
        checked.append(out)
    return checked

def _stack_key_impl(ctx):
    out = ctx.actions.declare_file(ctx.attr.name + ".txt")
    files = depset(
        ctx.files.srcs + ctx.files.readers + [ctx.file.metal_abi, ctx.file.compile],
        transitive = [ctx.attr.bridge[_CrateSourcesInfo].files],
    )
    args = ctx.actions.args()
    args.use_param_file("@%s", use_always = True)
    args.set_param_file_format("multiline")
    args.add("--ipsw", ctx.attr.ipsw[IpswInfo].build)
    args.add("--out", out)
    args.add_all(files, map_each = _hashed_as, before_each = "--file")
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = files,
        outputs = [out],
        mnemonic = "GM20BStack",
        progress_message = "Hashing the driver's stack key",
    )
    listing = ctx.actions.declare_file(ctx.attr.name + ".inputs")
    names = ctx.actions.args()
    names.set_param_file_format("multiline")
    names.add_all(files, map_each = _short_path)
    ctx.actions.write(listing, names)
    return [
        DefaultInfo(files = depset([out])),
        OutputGroupInfo(inputs = depset([listing]), _validation = depset(_includes_checked(ctx))),
    ]

stack_key = rule(
    implementation = _stack_key_impl,
    doc = """The driver's stack key (tools/gpu/stack_key.py): what its records are made and read by.

    srcs and readers, by path and bytes, with the stage compile's object, MetalABI.h, every crate the direct compile's
    translation compiles (native_metal_translate's graph: sources, compile data and build scripts) and the IPSW build. Each C, C++ and Objective-C++ unit of srcs
    is checked to include only srcs and MetalABI.h; the hashed files' paths are the output group `inputs`.""",
    attrs = {
        "srcs": attr.label_list(
            mandatory = True,
            allow_files = True,
            doc = "what records, pack entries and native records are made by",
        ),
        "readers": attr.label_list(allow_files = True, doc = "files that only read the records the device made"),
        "bridge": attr.label(mandatory = True, aspects = [_crate_sources], doc = "the translation's crate (its graph)"),
        "include_markers": attr.label_list(allow_files = True, doc = "one file per -I directory of srcs' units"),
        "metal_abi": attr.label(mandatory = True, allow_single_file = True, doc = "the IPSW kind's MetalABI.h"),
        "compile": attr.label(mandatory = True, allow_single_file = True, doc = "the stage compile's iOS object"),
        "ipsw": attr.label(default = "//ipsw:current", providers = [IpswInfo]),
        "_tool": attr.label(default = "//tools/gpu:stack_key", executable = True, cfg = "exec"),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

# --- The signed bundle and its trust cache -----------------------------------------------------------------------

def _metal_bundle_impl(ctx):
    bundle = ctx.actions.declare_directory("TegraGM20BMetal.bundle")
    trustcache = ctx.actions.declare_file("TegraGM20BMetal.trustcache")
    trust_json = ctx.actions.declare_file("trust.json")
    args = ctx.actions.args()
    args.add("--xcode-env", ctx.file._xcode_env)
    args.add("--plugin", ctx.file.plugin)
    args.add("--stack", ctx.file.stack)
    args.add("--translate-header", ctx.file.translate_header)
    args.add("--bundle", bundle.path)
    args.add("--trustcache", trustcache)
    args.add("--trust-json", trust_json)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [
            ctx.file.plugin,
            ctx.file.stack,
            ctx.file.translate_header,
            ctx.file._xcode_env,
            ctx.file._xcode_identity,
        ],
        outputs = [bundle, trustcache, trust_json],
        mnemonic = "MetalBundle",
        progress_message = "Signing TegraGM20BMetal.bundle and writing its trust cache",
        execution_requirements = XCODE_EXECUTION,
    )
    return [
        DefaultInfo(files = depset([bundle, trustcache, trust_json])),
        OutputGroupInfo(bundle = depset([bundle]), trustcache = depset([trustcache]), trust_json = depset([trust_json])),
    ]

metal_bundle = rule(
    implementation = _metal_bundle_impl,
    attrs = _XCODE | {
        "plugin": attr.label(mandatory = True, allow_single_file = True),
        "stack": attr.label(mandatory = True, allow_single_file = True, doc = "the driver's stack key, into Info.plist"),
        "translate_header": attr.label(
            mandatory = True,
            allow_single_file = True,
            doc = "the translation's C entry points: the only nmb_ functions the plugin may hold",
        ),
        "_tool": attr.label(default = "//tools/gpu:bundle", executable = True, cfg = "exec"),
    },
)

# --- The directory deploy stages ---------------------------------------------------------------------------------

def _gpu_tree_impl(ctx):
    out = ctx.actions.declare_directory(ctx.attr.name)
    bundle = [f for f in ctx.files.bundle if f.is_directory][0]
    args = ctx.actions.args()
    args.add("--bundle", bundle.path)
    args.add("--trustcache", ctx.file.trustcache)
    args.add("--trust-json", ctx.file.trust_json)
    args.add("--out", out.path)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [bundle, ctx.file.trustcache, ctx.file.trust_json],
        outputs = [out],
        mnemonic = "GpuTree",
        progress_message = "Laying out the GPU bundle directory",
    )
    return [DefaultInfo(files = depset([out]))]

gpu_tree = rule(
    implementation = _gpu_tree_impl,
    attrs = {
        "bundle": attr.label(mandatory = True),
        "trustcache": attr.label(mandatory = True, allow_single_file = True),
        "trust_json": attr.label(mandatory = True, allow_single_file = True),
        "_tool": attr.label(default = "//tools/gpu:assemble", executable = True, cfg = "exec"),
    },
)

# --- What deploy stages: a manifest over the outputs, nothing copied ----------------------------------------------

def _rlocation(ctx, f):
    return f.short_path[3:] if f.short_path.startswith("../") else ctx.workspace_name + "/" + f.short_path

def _gpu_stage_impl(ctx):
    seed = ctx.attr.seed[SeedInfo]
    base = [f for f in ctx.files.base if f.is_directory][0]

    # Three independent partial manifests so updating replies, raw pack, or native pack never re-hashes the others.
    parts = []
    for suffix, flag, tree, label in (
        (".stage.replies", "--seed", seed.replies, "shader compiler replies"),
        (".stage.raw", "--raw", ctx.file.raw, "raw pipeline pack"),
        (".stage.native", "--native", seed.native, "native shader seed"),
    ):
        part = ctx.actions.declare_file(ctx.attr.name + suffix)
        args = ctx.actions.args()
        args.add("--part")
        args.add(flag, tree.path)
        args.add(flag + "-rlocation", _rlocation(ctx, tree))
        args.add("--out", part)
        ctx.actions.run(
            executable = ctx.executable._tool,
            arguments = [args],
            inputs = [tree],
            outputs = [part],
            mnemonic = "GpuStageSeed",
            progress_message = "Listing the {} for the Data volume".format(label),
        )
        parts.append(part)

    manifest = ctx.actions.declare_file(ctx.attr.name + ".stage")
    args = ctx.actions.args()
    args.add("--self", _rlocation(ctx, manifest))
    args.add("--base", base.path)
    args.add("--base-rlocation", _rlocation(ctx, base))
    args.add_all(parts, before_each = "--from-part")
    args.add("--out", manifest)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [base] + parts,
        outputs = [manifest],
        mnemonic = "GpuStageManifest",
        progress_message = "Listing the GPU bundle, the shader seed and the pack for the Data volume",
    )
    files = [manifest, base, seed.replies, seed.native, ctx.file.raw]

    # The same files copied out, at their paths below the Data volume: only for what takes the tree whole (a release
    # asset), so a deploy, which reads the runfiles, never copies the seed and the pack.
    tree = ctx.actions.declare_directory(ctx.attr.name + ".tree")
    args = ctx.actions.args()
    args.add("--tree", manifest)
    for directory in (base, seed.replies, ctx.file.raw, seed.native):
        args.add("--root", "{}={}".format(_rlocation(ctx, directory), directory.path))
    args.add("--out", tree.path)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = files,
        outputs = [tree],
        mnemonic = "GpuStageTree",
        progress_message = "Copying the GPU stage into a tree",
    )
    return [
        DefaultInfo(files = depset([manifest]), runfiles = ctx.runfiles(files = files)),
        OutputGroupInfo(tree = depset([tree])),
    ]

gpu_stage = rule(
    implementation = _gpu_stage_impl,
    doc = """The file deploy's stager syncs the Data volume to (tools/gpu/stage_format.py): every file, its sha256 and
    where it is in the runfiles, and the preferences merged there. Output group `tree`: the stage tree, every file at its
    path below the Data volume with the same records in its gpu.stage.""",
    attrs = {
        "base": attr.label(mandatory = True, doc = "//gpu:base: the signed bundle"),
        "seed": attr.label(mandatory = True, providers = [SeedInfo]),
        "raw": attr.label(mandatory = True, allow_single_file = True, doc = "the pack's directory"),
        "_tool": attr.label(default = "//tools/gpu:stage_manifest", executable = True, cfg = "exec"),
    },
)
