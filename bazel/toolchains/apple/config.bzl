"""iOS and macOS user-space C/C++/Objective-C toolchains (https://bazel.build/tutorials/ccp-toolchain-config) on Xcode's
Apple clang, the build's one host input: the target and the SDK, and nothing else the toolchain adds. Every other
flag is the target's own (copts): NVK's objects take exactly meson's flags (third_party/mesa), so they come out as
meson made them.

  apple_target      (default) -target <triple> -isysroot <SDK> on every compile and link
  user_compile_flags, dependency_file (-MD -MF, which Bazel's .d pruning reads), compiler_input_flags (-c),
  compiler_output_flags (-o), archiver_flags (ar rcs, members in the target's source order)

No legacy features: no -iquote/-isystem for the execution root, no -fPIC, no -g/-O from the compilation mode, no
-D_FORTIFY_SOURCE, no -frandom-seed. Every tool runs with a fixed environment (ZERO_AR_DATE=1 makes archives and the
linker's debug map timestamp-free). Links are the rules' own (they call the dynamic-library link's tool with their own
arguments: third_party/mesa/bazel/link.bzl).
"""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load(
    "@rules_cc//cc:cc_toolchain_config_lib.bzl",
    "action_config",
    "feature",
    "feature_set",
    "flag_group",
    "flag_set",
    "tool",
)
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/toolchains:cc_toolchain_config_info.bzl", "CcToolchainConfigInfo")
load("@xcode//:defs.bzl", "DEVELOPER_DIR", "IPHONEOS_SDK", "MACOSX_SDK", "XCODE_TOOLCHAIN")
load("//bazel:profile.bzl", "PROFILE_ATTR", "switch_debug_define")
load("//bazel/toolchains:common.bzl", "apple_env_set", "compile_io_and_archiver_features", "user_compile_flags_feature")
load("//kernel/rules:layout.bzl", "compat_prefix_maps")

# The triples: iOS 17 (iPadOS 17.7.11) and, for host twins of iOS code, this Xcode's macOS SDK's default deployment
# target (what Xcode's clang picks with no -target, as meson's native builds ran it).
PLATFORMS = {
    "ios": struct(triple = "arm64-apple-ios17.0", sdk = IPHONEOS_SDK, cpu = ["-mcpu=cortex-a57"]),
    "macos": struct(triple = "arm64-apple-macosx27.2", sdk = MACOSX_SDK, cpu = []),
}

_C = [ACTION_NAMES.c_compile]
_CXX = [ACTION_NAMES.cpp_compile]
_OBJC = [ACTION_NAMES.objc_compile, ACTION_NAMES.objcpp_compile]
_ASM = [ACTION_NAMES.assemble, ACTION_NAMES.preprocess_assemble]
_COMPILE = _C + _CXX + _OBJC + _ASM
_LINK = [ACTION_NAMES.cpp_link_dynamic_library, ACTION_NAMES.cpp_link_executable]
_ARCHIVE = [ACTION_NAMES.cpp_link_static_library]

def _impl(ctx):
    platform = PLATFORMS[ctx.attr.platform]
    is_release = ctx.attr._profile[BuildSettingInfo].value == "release"
    path_root = ctx.attr._path_root[BuildSettingInfo].value
    compat_macro, compat_debug = compat_prefix_maps(ctx.bin_dir.path)
    ios_binary_flags = [
        "-fno-math-errno",
        "-fno-trapping-math",
        switch_debug_define(ctx),
        "-flto" if is_release else "-flto=thin",
    ] + (["-DNDEBUG"] if is_release else []) + [
        "-fdebug-compilation-dir=" + path_root,
        "-fmacro-prefix-map=bazel-out/={}/bazel-out/".format(path_root),
        "-fdebug-prefix-map=bazel-out/={}/bazel-out/".format(path_root),
        "-fmacro-prefix-map=external/={}/external/".format(path_root),
        "-fdebug-prefix-map=external/={}/external/".format(path_root),
    ] + compat_macro + compat_debug

    features = [
        feature(name = "no_legacy_features", enabled = True),
        feature(name = "apple_env", enabled = True, env_sets = [apple_env_set(_COMPILE + _LINK + _ARCHIVE)]),
        feature(
            name = "apple_target",
            enabled = True,
            flag_sets = [flag_set(
                actions = _COMPILE + _LINK,
                flag_groups = [flag_group(flags = ["-target", platform.triple] + platform.cpu + ["-isysroot", platform.sdk])],
            )],
        ),
        # Opt-in for ios_binary and its cc_library deps (off by default so Mesa's flags stay exact).
        feature(
            name = "ios_binary_cc",
            enabled = False,
            flag_sets = [flag_set(
                actions = _COMPILE,
                flag_groups = [
                    flag_group(flags = ios_binary_flags),
                    flag_group(
                        flags = ["-D%{preprocessor_defines}"],
                        iterate_over = "preprocessor_defines",
                        expand_if_available = "preprocessor_defines",
                    ),
                    flag_group(
                        flags = ["-iquote", "%{quote_include_paths}"],
                        iterate_over = "quote_include_paths",
                        expand_if_available = "quote_include_paths",
                    ),
                    flag_group(
                        flags = ["-I%{include_paths}"],
                        iterate_over = "include_paths",
                        expand_if_available = "include_paths",
                    ),
                    flag_group(
                        flags = ["-isystem", "%{system_include_paths}"],
                        iterate_over = "system_include_paths",
                        expand_if_available = "system_include_paths",
                    ),
                ],
            )],
        ),
        feature(
            name = "ios_binary_default_opt",
            enabled = True,
            requires = [feature_set(features = ["ios_binary_cc"])],
            flag_sets = [flag_set(actions = _COMPILE, flag_groups = [flag_group(flags = ["-O3"])])],
        ),
        user_compile_flags_feature(_COMPILE),
    ] + compile_io_and_archiver_features(_COMPILE)

    if ctx.attr.link_flags:
        features.append(feature(
            name = "platform_link_flags",
            enabled = True,
            flag_sets = [flag_set(actions = _LINK, flag_groups = [flag_group(flags = ctx.attr.link_flags)])],
        ))

    clang = tool(path = XCODE_TOOLCHAIN + "/clang")
    clangxx = tool(path = XCODE_TOOLCHAIN + "/clang++")
    action_configs = [
        action_config(action_name = name, enabled = True, tools = [clang])
        for name in _C + _OBJC + _ASM
    ] + [
        action_config(action_name = name, enabled = True, tools = [clangxx])
        for name in _CXX + _LINK
    ] + [
        action_config(action_name = name, enabled = True, tools = [tool(path = XCODE_TOOLCHAIN + "/ar")])
        for name in _ARCHIVE
    ]
    return cc_common.create_cc_toolchain_config_info(
        ctx = ctx,
        toolchain_identifier = "switch-apple-" + ctx.attr.platform,
        host_system_name = "aarch64-apple-darwin",
        target_system_name = platform.triple,
        target_cpu = "arm64",
        target_libc = "none",
        compiler = "apple-clang",
        abi_version = "none",
        abi_libc_version = "none",
        features = features,
        action_configs = action_configs,
        # Xcode (clang's resource headers, the SDKs): absolute, outside the execution root, declared by @xcode//:identity.
        cxx_builtin_include_directories = [DEVELOPER_DIR],
    )

apple_cc_toolchain_config = rule(
    implementation = _impl,
    doc = "A user-space CcToolchainConfigInfo on Xcode's Apple clang: the target and SDK, no other flags of its own.",
    attrs = PROFILE_ATTR | {
        "platform": attr.string(mandatory = True, values = PLATFORMS.keys()),
        "link_flags": attr.string_list(doc = "added to every link: the platform's own (//translate/arm64e:target.bzl)"),
        "_path_root": attr.label(default = "//kernel/rules:path_root"),
    },
    provides = [CcToolchainConfigInfo],
)
