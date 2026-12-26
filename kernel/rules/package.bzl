"""The userland overlay's iOS binaries (ios_binary), compiled per-TU on //bazel/toolchains/apple:ios."""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load("@rules_cc//cc:find_cc_toolchain.bzl", "find_cc_toolchain", "use_cc_toolchain")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")
load("@xcode//:defs.bzl", "MACOSX_SDK", "XCODE_TOOLCHAIN")
load("//bazel:profile.bzl", "PROFILE_ATTR")
load("//bazel/platforms:transitions.bzl", "ios_user_transition", "outer_transition")
load(":common.bzl", "XCODE_EXECUTION")
load(":sdk.bzl", "OuterBinDirInfo")

_HDR_EXTS = {
    "h": True,
    "hh": True,
    "hpp": True,
    "hxx": True,
    "inc": True,
    "inl": True,
    "def": True,
    "tcc": True,
    "": True,
}

_TWO_ARG_LINK_FLAGS = {
    "-framework": True,
    "-weak_framework": True,
    "-reexport_framework": True,
    "-install_name": True,
    "-exported_symbols_list": True,
    "-unexported_symbols_list": True,
    "-force_load": True,
    "-rpath": True,
    "-L": True,
    "-l": True,
    "-e": True,
    "-seg1addr": True,
    "-compatibility_version": True,
    "-current_version": True,
}

_TWO_ARG_COMPILE_FLAGS = {
    "-I": True,
    "-iquote": True,
    "-isystem": True,
    "-idirafter": True,
    "-include": True,
    "-D": True,
    "-U": True,
    "-x": True,
}

_ONE_ARG_LINK_FLAGS = {
    "-dynamiclib": True,
    "-bundle": True,
    "-shared": True,
    "-dead_strip": True,
    "-ObjC": True,
    "-all_load": True,
    "-nostdlib": True,
}

_C_MIXED_TWO_ARG = {
    "-I": True,
    "-iquote": True,
    "-isystem": True,
    "-idirafter": True,
    "-D": True,
}

_ASM_TWO_ARG = {
    "-I": True,
    "-iquote": True,
    "-isystem": True,
    "-idirafter": True,
    "-D": True,
    "-U": True,
}

def _split_flags(flags):
    """Partition copts into (compile_flags, link_flags, opt_flag), upgrading -O2 to -O3."""
    compile_flags = []
    link_flags = []
    opt_flag = None
    n = len(flags)
    skip = False
    for i, f in enumerate(flags):
        if skip:
            skip = False
            continue
        if f in _TWO_ARG_LINK_FLAGS and i + 1 < n:
            link_flags.append(f)
            link_flags.append(flags[i + 1])
            skip = True
            continue
        if f == "-F" and i + 1 < n:
            compile_flags.append(f)
            compile_flags.append(flags[i + 1])
            link_flags.append(f)
            link_flags.append(flags[i + 1])
            skip = True
            continue
        if f in _TWO_ARG_COMPILE_FLAGS and i + 1 < n:
            compile_flags.append(f)
            compile_flags.append(flags[i + 1])
            skip = True
            continue
        if f in _ONE_ARG_LINK_FLAGS or f.startswith(("-Wl,", "-l", "-L")):
            link_flags.append(f)
            continue
        if f.startswith("-O"):
            norm = "-O3" if f == "-O2" else f
            compile_flags.append(norm)
            opt_flag = norm
            continue
        if f.startswith("-flto"):
            compile_flags.append(f)
            link_flags.append(f)
            continue
        compile_flags.append(f)
    return compile_flags, link_flags, opt_flag

def _filter_flags(flags, drop_objc = False, drop_cxx = False, drop_c_std = False):
    out = []
    n = len(flags)
    skip = False
    for i, f in enumerate(flags):
        if skip:
            skip = False
            continue
        if (f in _TWO_ARG_COMPILE_FLAGS or f == "-F") and i + 1 < n:
            out.append(f)
            out.append(flags[i + 1])
            skip = True
            continue
        if drop_objc and f.startswith(("-fobjc-", "-fno-objc-")):
            continue
        if drop_cxx and (f in ("-frtti", "-fno-rtti") or f.startswith(("-std=c++", "-std=gnu++"))):
            continue
        if drop_c_std and f.startswith(("-std=c", "-std=gnu")) and not f.startswith(("-std=c++", "-std=gnu++")):
            continue
        out.append(f)
    return out

def _filter_c_mixed(flags, has_cxx_std, is_release):
    """Flags for C units mixed with C++/ObjC++ sources (matching the prior c_objects() contract)."""
    out = []
    if has_cxx_std:
        out.append("-std=c11")
        if not is_release:
            out.append("-DNDEBUG")
    n = len(flags)
    skip = False
    for i, f in enumerate(flags):
        if skip:
            skip = False
            continue
        if f in _C_MIXED_TWO_ARG and i + 1 < n:
            out.append(f)
            out.append(flags[i + 1])
            skip = True
            continue
        if f.startswith(("-I", "-iquote", "-isystem", "-idirafter", "-D", "-O", "-flto")):
            out.append(f)
    return out

def _filter_asm(flags):
    out = []
    n = len(flags)
    skip = False
    for i, f in enumerate(flags):
        if skip:
            skip = False
            continue
        if f in _ASM_TWO_ARG and i + 1 < n:
            out.append(f)
            out.append(flags[i + 1])
            skip = True
            continue
        if f.startswith(("-I", "-iquote", "-isystem", "-idirafter", "-D", "-U")):
            out.append(f)
    return out

def _add_no_rtti(flags):
    if "-frtti" in flags or "-fno-rtti" in flags:
        return flags
    return ["-fno-rtti"] + flags

def _compile_objc_unit(ctx, cc_toolchain, features, action_name, mnemonic, src, idx, flags, hdrs, dep_cc):
    obj = ctx.actions.declare_file("{}_objc_objs/{}_{}.o".format(ctx.attr.name, idx, src.basename))
    compile_vars = cc_common.create_compile_variables(
        feature_configuration = features,
        cc_toolchain = cc_toolchain,
        source_file = src.path,
        output_file = obj.path,
        user_compile_flags = flags,
        include_directories = dep_cc.includes,
        quote_include_directories = depset(["."], transitive = [dep_cc.quote_includes]),
        system_include_directories = dep_cc.system_includes,
        preprocessor_defines = dep_cc.defines,
    )
    argv = cc_common.get_memory_inefficient_command_line(
        feature_configuration = features,
        action_name = action_name,
        variables = compile_vars,
    )
    env = cc_common.get_environment_variables(
        feature_configuration = features,
        action_name = action_name,
        variables = compile_vars,
    )
    tool = cc_common.get_tool_for_action(feature_configuration = features, action_name = action_name)
    ctx.actions.run(
        executable = tool,
        arguments = argv,
        inputs = depset([src] + hdrs, transitive = [dep_cc.headers, cc_toolchain.all_files]),
        outputs = [obj],
        env = env,
        mnemonic = mnemonic,
        progress_message = "Compiling " + src.short_path,
        execution_requirements = XCODE_EXECUTION,
    )
    return obj

def _ios_binary_impl(ctx):
    cc_toolchain = find_cc_toolchain(ctx)
    is_release = ctx.attr._profile[BuildSettingInfo].value == "release"
    outer_bin_target = ctx.attr._outer_bin_dir[0] if type(ctx.attr._outer_bin_dir) == "list" else ctx.attr._outer_bin_dir
    outer_bin_dir = outer_bin_target[OuterBinDirInfo].bin_dir

    def expand_flag(flag):
        return flag.replace("{tree}", ctx.label.package).replace("{bin}", outer_bin_dir)

    expanded_copts = [expand_flag(f) for f in ctx.attr.copts]
    expanded_linkopts = [expand_flag(f) for f in ctx.attr.linkopts]
    compile_flags, link_flags, opt_flag = _split_flags(expanded_copts)

    coreaudio_hdrs = []
    coreaudio_inc = []
    if ctx.attr.coreaudio_headers:
        for hdr in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
            sym = ctx.actions.declare_symlink(ctx.attr.name + "_coreaudio/CoreAudio/" + hdr)
            ctx.actions.symlink(
                output = sym,
                target_path = MACOSX_SDK + "/System/Library/Frameworks/CoreAudio.framework/Headers/" + hdr,
            )
            coreaudio_hdrs.append(sym)
        coreaudio_inc = ["-I", coreaudio_hdrs[0].dirname[:-len("/CoreAudio")]]
        compile_flags = coreaudio_inc + compile_flags

    unsupported = ["ios_binary_default_opt"] if opt_flag != None else []
    features = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = cc_toolchain,
        requested_features = ctx.features,
        unsupported_features = ctx.disabled_features + unsupported,
    )

    c_srcs, cxx_srcs, objc_srcs, objcxx_srcs, asm_srcs = [], [], [], [], []
    for src in ctx.files.srcs:
        ext = src.extension
        if ext == "c":
            c_srcs.append(src)
        elif ext in ("cpp", "cc", "cxx"):
            cxx_srcs.append(src)
        elif ext == "m":
            objc_srcs.append(src)
        elif ext == "mm":
            objcxx_srcs.append(src)
        elif ext in ("S", "s"):
            asm_srcs.append(src)
        else:
            fail("{}: unsupported source extension in {}".format(ctx.label, src.path))

    has_cxx_src = bool(cxx_srcs or objcxx_srcs)
    has_cxx_std = any([f.startswith(("-std=c++", "-std=gnu++")) for f in compile_flags])

    all_hdrs = ctx.files.hdrs + coreaudio_hdrs
    private_hdrs = [f for f in all_hdrs if f.extension in _HDR_EXTS]
    extra_inputs = [f for f in all_hdrs if f.extension not in _HDR_EXTS]

    merged_deps = cc_common.merge_cc_infos(cc_infos = [dep[CcInfo] for dep in ctx.attr.deps])
    dep_cc = merged_deps.compilation_context
    dep_contexts = [dep[CcInfo].compilation_context for dep in ctx.attr.deps]

    objects = []
    if c_srcs:
        c_flags = (
            _filter_c_mixed(compile_flags, has_cxx_std, is_release) if (has_cxx_src or has_cxx_std) else _filter_flags(compile_flags, drop_objc = True, drop_cxx = True)
        )
        _, c_outs = cc_common.compile(
            name = ctx.attr.name + "_c",
            actions = ctx.actions,
            feature_configuration = features,
            cc_toolchain = cc_toolchain,
            srcs = c_srcs,
            private_hdrs = private_hdrs,
            additional_inputs = extra_inputs,
            compilation_contexts = dep_contexts,
            user_compile_flags = c_flags,
        )
        objects += c_outs.objects

    if cxx_srcs:
        cxx_flags = _add_no_rtti(_filter_flags(compile_flags, drop_objc = True, drop_c_std = True))
        _, cxx_outs = cc_common.compile(
            name = ctx.attr.name + "_cxx",
            actions = ctx.actions,
            feature_configuration = features,
            cc_toolchain = cc_toolchain,
            srcs = cxx_srcs,
            private_hdrs = private_hdrs,
            additional_inputs = extra_inputs,
            compilation_contexts = dep_contexts,
            user_compile_flags = cxx_flags,
        )
        objects += cxx_outs.objects

    if asm_srcs:
        asm_flags = _filter_asm(compile_flags)
        _, asm_outs = cc_common.compile(
            name = ctx.attr.name + "_asm",
            actions = ctx.actions,
            feature_configuration = features,
            cc_toolchain = cc_toolchain,
            srcs = asm_srcs,
            private_hdrs = private_hdrs,
            additional_inputs = extra_inputs,
            compilation_contexts = dep_contexts,
            user_compile_flags = asm_flags,
        )
        objects += asm_outs.objects

    if objc_srcs:
        objc_flags = _filter_flags(compile_flags, drop_cxx = True)
        for idx, src in enumerate(objc_srcs):
            objects.append(_compile_objc_unit(
                ctx,
                cc_toolchain,
                features,
                ACTION_NAMES.objc_compile,
                "ObjcCompile",
                src,
                idx,
                objc_flags,
                all_hdrs,
                dep_cc,
            ))

    if objcxx_srcs:
        objcxx_flags = _add_no_rtti(_filter_flags(compile_flags, drop_c_std = True))
        offset = len(objc_srcs)
        for idx, src in enumerate(objcxx_srcs):
            objects.append(_compile_objc_unit(
                ctx,
                cc_toolchain,
                features,
                ACTION_NAMES.objcpp_compile,
                "ObjcxxCompile",
                src,
                offset + idx,
                objcxx_flags,
                all_hdrs,
                dep_cc,
            ))

    dep_link_files = []
    dep_link_flags = []
    for li in merged_deps.linking_context.linker_inputs.to_list():
        dep_link_flags += li.user_link_flags
        for lib in li.libraries:
            archive = lib.static_library or lib.pic_static_library
            if archive != None:
                dep_link_files.append(archive)
            elif lib.objects:
                dep_link_files += lib.objects
            elif lib.pic_objects:
                dep_link_files += lib.pic_objects

    link_action = ACTION_NAMES.cpp_link_executable
    link_env = cc_common.get_environment_variables(
        feature_configuration = features,
        action_name = link_action,
        variables = cc_common.empty_variables(),
    )
    target_link_flags = cc_common.get_memory_inefficient_command_line(
        feature_configuration = features,
        action_name = link_action,
        variables = cc_common.empty_variables(),
    )

    linked = ctx.actions.declare_file(ctx.attr.name + ".unstripped")
    all_link_flags = link_flags + expanded_linkopts + dep_link_flags
    has_explicit_lto = any([f.startswith("-flto") for f in all_link_flags])
    lto_link_flag = [] if has_explicit_lto else (["-flto"] if is_release else ["-flto=thin"])
    needs_hdrs_at_link = any(["sectcreate" in f or f == "-exported_symbols_list" for f in all_link_flags])

    link_args = ctx.actions.args()
    link_args.add(XCODE_TOOLCHAIN + "/clang")
    link_args.add(linked)
    link_args.add_all(target_link_flags)
    link_args.add(opt_flag or "-O3")
    link_args.add_all(lto_link_flag)
    link_args.add_all(objects)
    link_args.add_all(dep_link_files)
    link_args.add_all(all_link_flags)

    link_inputs = objects + dep_link_files + (ctx.files.hdrs if needs_hdrs_at_link else [])
    ctx.actions.run_shell(
        inputs = depset(link_inputs, transitive = [cc_toolchain.all_files]),
        outputs = [linked],
        arguments = [link_args],
        command = """set -e
clang="$1"; out="$2"; shift 2
lto="$PWD/$out.lto"
rm -rf "$lto"
trap 'rm -rf "$lto"' EXIT
"$clang" -Wl,-oso_prefix,"$PWD/" -Wl,-object_path_lto,"$lto" "$@" -o "$out"
""",
        env = link_env,
        mnemonic = "IosBinaryLink",
        progress_message = "Linking " + ctx.attr.out,
        execution_requirements = XCODE_EXECUTION,
    )

    out = ctx.actions.declare_file(ctx.attr.out)
    entitlements = ctx.files.entitlements[0] if ctx.files.entitlements else None
    sign_args = ctx.actions.args()
    sign_args.add(linked)
    sign_args.add(out)
    sign_args.add("1" if is_release else "0")
    sign_args.add(XCODE_TOOLCHAIN + "/strip")
    if ctx.attr.pagesize:
        sign_args.add("--pagesize", ctx.attr.pagesize)
    if ctx.attr.sign_identifier:
        sign_args.add("--identifier", ctx.attr.sign_identifier)
    if entitlements != None:
        sign_args.add("--entitlements", entitlements)
    sign_inputs = [linked] + ([entitlements] if entitlements != None else [])
    ctx.actions.run_shell(
        inputs = depset(sign_inputs, transitive = [cc_toolchain.all_files]),
        outputs = [out],
        arguments = [sign_args],
        command = """set -e
src="$1"; out="$2"; do_strip="$3"; strip_bin="$4"; shift 4
cp -f "$src" "$out"
chmod u+w "$out"
if [ "$do_strip" = "1" ]; then
    "$strip_bin" -x "$out"
fi
/usr/bin/codesign -f -s - "$@" "$out"
if LC_ALL=C grep -qF "$PWD" "$out"; then
    echo "$out names the execution root $PWD" >&2
    exit 1
fi
""",
        env = link_env,
        mnemonic = "IosStripAndSign",
        progress_message = "Signing " + ctx.attr.out,
        execution_requirements = XCODE_EXECUTION,
    )
    return [DefaultInfo(files = depset([out]))]

_ios_binary = rule(
    implementation = _ios_binary_impl,
    cfg = ios_user_transition,
    doc = "An ad hoc signed arm64 iOS 17 binary (the overlay's tools, plug-ins and decoders).",
    attrs = PROFILE_ATTR | {
        "out": attr.string(mandatory = True),
        "srcs": attr.label_list(allow_files = True, mandatory = True, cfg = outer_transition),
        "hdrs": attr.label_list(allow_files = True, cfg = outer_transition),
        "deps": attr.label_list(providers = [CcInfo]),
        "copts": attr.string_list(),
        "linkopts": attr.string_list(),
        "coreaudio_headers": attr.bool(),
        "sign_identifier": attr.string(),
        "entitlements": attr.label(allow_single_file = True, cfg = outer_transition),
        "pagesize": attr.string(),
        "_outer_bin_dir": attr.label(default = "//kernel:outer_bin_dir", providers = [OuterBinDirInfo], cfg = outer_transition),
        "_allowlist_function_transition": attr.label(default = "@bazel_tools//tools/allowlists/function_transition_allowlist"),
    },
    toolchains = use_cc_toolchain(),
    fragments = ["cpp"],
)

def ios_binary(name, **kwargs):
    """An ad hoc signed arm64 iOS binary, marked as built for this core where the kernel reads the marker.

    Args:
        name: the target's name.
        **kwargs: _ios_binary's attributes.
    """
    _ios_binary(name = name, **kwargs)
