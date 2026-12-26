"""The kernel's C/C++/assembly toolchain (https://bazel.build/tutorials/ccp-toolchain-config): Xcode's Apple clang (the
build's one host input; XNU needs Apple clang's builtins and the kernel must stay bit-identical) with exactly the flags
XNU's own compile records give code linked into the kernel (recipes.bzl), as features:

  kernel_<recipe>           the recipe's flags: kernel_iokit_cxx (C++, default) and kernel_osfmk_c (C, default), or one of
                            kernel_iokit_cxx_generic / kernel_bsd_c / kernel_mockfs_c / kernel_freestanding_c /
                            kernel_plain_c chosen by a target's features (kernel_driver does that); recipes of one language
                            exclude each other (provides)
  apple_clang_only          (default) the flags only Apple clang takes or only code generation needs: off for clang-tidy
  kernel_warnings           (default) the drivers' -W set on C++ (kernel/rules/kernel.bzl DRIVER_WARNINGS)
  kernel_plain_asm          (default) .S/.s: Xcode clang for iOS 17 against the iPhoneOS SDK, nothing from XNU

Every path in a flag is execution-root relative; -fmacro-prefix-map/-fdebug-prefix-map make the strings that reach the
objects (__FILE__, DWARF) the ones the CMake flow and the earlier Bazel flow produced from absolute paths: the patched
XNU as <root>/out/native-a57/root-v1/tree/.cache/xnu-work, build outputs as <root>/<package path>, sources as
<root>/<path>. (Apple clang resolves macro maps by the most specific prefix and debug maps by the last match.)
"""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("@rules_cc//cc:action_names.bzl", "ACTION_NAMES")
load(
    "@rules_cc//cc:cc_toolchain_config_lib.bzl",
    "action_config",
    "env_entry",
    "env_set",
    "feature",
    "feature_set",
    "flag_group",
    "flag_set",
    "tool",
)
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/toolchains:cc_toolchain_config_info.bzl", "CcToolchainConfigInfo")
load("@xcode//:defs.bzl", "DEVELOPER_DIR", "IPHONEOS_SDK", "XCODE_TOOLCHAIN")
load("//bazel/toolchains:common.bzl", "apple_env_set", "compile_io_and_archiver_features", "user_compile_flags_feature")
load("//kernel/rules:layout.bzl", "compat_prefix_maps")
load("//kernel/rules:sdk.bzl", "KernelSdkInfo")
load(":recipes.bzl", "DEVELOPMENT_RECIPES", "RELEASE_RECIPES")
load(":recipes_12377.bzl", DEVELOPMENT_RECIPES_12377 = "DEVELOPMENT_RECIPES", RELEASE_RECIPES_12377 = "RELEASE_RECIPES")

# Per XNU: its recipes by kernel config, the iOS target its plain C and assembly build for, and what pins the core.
# At an iOS 26+ target Apple clang's arm64 is an A12 (LSE, LDAPR, FP16); -mcpu=cortex-a57 keeps the code ARMv8.0.
XNU_TARGETS = {
    "10063.141.1": struct(
        recipes = {"DEVELOPMENT": DEVELOPMENT_RECIPES, "RELEASE": RELEASE_RECIPES},
        ios_min = "17.0",
        cpu = ["-mcpu=cortex-a57"],
    ),
    "12377.121.6": struct(
        recipes = {"DEVELOPMENT": DEVELOPMENT_RECIPES_12377, "RELEASE": RELEASE_RECIPES_12377},
        ios_min = "26.0",
        cpu = ["-mcpu=cortex-a57"],
    ),
}

PATH_ROOT = "/switch-ios"

# Where the CMake flow kept the patched XNU checkout: the XNU source's spelling in every __FILE__.
XNU_SPELLING = PATH_ROOT + "/out/native-a57/root-v1/tree/.cache/xnu-work"

# The XNU source's spelling in debug information: where the @xnu repository (the patched tarball) had it.
XNU_REPOSITORY = "external/+http_archive+xnu"

# cmake/Drivers.cmake SWITCH_DRIVER_WARNINGS: what every IOKit C++ driver adds to the kernel's flags.
DRIVER_WARNINGS = [
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wno-unused-parameter",
    "-Wno-c99-designator",
    "-Wno-reorder-init-list",
    "-Wno-deprecated-enum-enum-conversion",
    "-Wno-unnecessary-virtual-specifier",
]

_CXX = [ACTION_NAMES.cpp_compile]
_C = [ACTION_NAMES.c_compile]
_ASM = [ACTION_NAMES.assemble, ACTION_NAMES.preprocess_assemble]
_COMPILE = _C + _CXX + _ASM

# Which language each recipe compiles; the defaults.
_LANGUAGE = {
    "iokit_cxx": "cxx",
    "iokit_cxx_generic": "cxx",
    "osfmk_c": "c",
    "bsd_c": "c",
    "mockfs_c": "c",
    "freestanding_c": "c",
}
_DEFAULTS = ["iokit_cxx", "osfmk_c"]

# C recipes whose objects never pass through Mach-O-only SwitchABI bindings/vtable checks or late llvm-objcopy staging,
# so they keep XNU's release LTO bitcode (resolved by RELEASE_LINK's -Wl,-object_path_lto). freestanding_c is excluded
# because TegraGM20B_cc's C objects are passed to //drivers/TegraVIC:original_bindings (Mach-O SwitchABI parser).
_RELEASE_LTO_RECIPES = ("bsd_c", "mockfs_c")

_RELEASE_FORBIDDEN_DEFINES = ("IOMATCHDEBUG", "IOALLOCDEBUG", "OSALLOCDEBUG")

def _flags(values):
    return [flag_group(flags = values)] if values else []

def _drop_defines(values, names):
    out = []
    skip = False
    for i, value in enumerate(values):
        if skip:
            skip = False
            continue
        if value == "-D" and i + 1 < len(values) and values[i + 1].partition("=")[0] in names:
            skip = True
            continue
        if value.startswith("-D") and len(value) > 2 and value[2:].partition("=")[0] in names:
            continue
        out.append(value)
    return out

def _filter_apple_flags(values, keep_ubsan, keep_auto_var_init):
    out = []
    for value in values:
        if not keep_ubsan and value.startswith("-fsanitize"):
            continue
        if not keep_auto_var_init and value.startswith("-ftrivial-auto-var-init"):
            continue
        out.append(value)
    return out

def _impl(ctx):
    sdk = ctx.attr.sdk[KernelSdkInfo]
    places = {
        "{xnu_obj}": sdk.obj_dir,
        "{fakeroot}": sdk.sdkroot_dir,
        "{xnu}": sdk.xnu_root,
        # "{tree}/x" is x below the kernel tree (the repository root since the layout move).
        "{tree}/": sdk.tree + "/" if sdk.tree else "",
    }

    def expand(values):
        out = []
        for value in values:
            for key, path in places.items():
                value = value.replace(key, path)
            out.append(value)
        return out

    # XNU's object root and SDK root (each file its own artifact under kernel/xnu-<version>/obj) keep the spellings
    # they had as make's trees in the kernel package (sdk.objroot, sdk.fakeroot), and XNU's source the spellings it had
    # as the @xnu repository: XNU_SPELLING in __FILE__, external/+http_archive+xnu in debug information.
    objroot_relative = sdk.objroot[len(sdk.bin_dir) + 1:]
    fakeroot_relative = sdk.fakeroot[len(sdk.bin_dir) + 1:]
    macro_maps = ["-fmacro-prefix-map={}/={}/{}/".format(d, PATH_ROOT, d) for d in ctx.attr.source_roots + ["external"]] + [
        "-fmacro-prefix-map={}={}".format(sdk.xnu_root, XNU_SPELLING),
        "-fmacro-prefix-map={}={}".format(sdk.bin_dir, PATH_ROOT),
        "-fmacro-prefix-map={}={}/{}".format(sdk.obj_dir, PATH_ROOT, objroot_relative),
        "-fmacro-prefix-map={}={}/{}".format(sdk.sdkroot_dir, PATH_ROOT, fakeroot_relative),
    ]
    debug_maps = ["-fdebug-prefix-map={}/={}/{}/".format(d, PATH_ROOT, d) for d in ctx.attr.source_roots + ["external", "bazel-out"]]
    compat_macro, compat_debug = compat_prefix_maps(sdk.bin_dir)

    # Debug maps go by the last match: the SDK root (inside the object root) after it, XNU's source after the source
    # roots.
    debug_maps += compat_debug + [
        "-fdebug-prefix-map={}={}/{}".format(sdk.obj_dir, PATH_ROOT, sdk.objroot),
        "-fdebug-prefix-map={}={}/{}".format(sdk.sdkroot_dir, PATH_ROOT, sdk.fakeroot),
        "-fdebug-prefix-map={}={}/{}".format(sdk.xnu_root, PATH_ROOT, XNU_REPOSITORY),
    ]
    maps = macro_maps + compat_macro + debug_maps

    features = [
        feature(name = "no_legacy_features", enabled = True),
        feature(name = "apple_clang_only", enabled = True),
        feature(name = "kernel_env", enabled = True, env_sets = [apple_env_set(_COMPILE + [ACTION_NAMES.cpp_link_static_library])]),
        # Default-on guard keeping Mach-O objects for SwitchABI/late-checked targets; non-ABI kexts disable it
        # (`-kernel_nolto`) to keep XNU's release -flto=full bitcode. Present in DEVELOPMENT as a no-op feature.
        feature(name = "kernel_nolto", enabled = True),
    ]

    # Another config's recipes on the SDK's headers would compile drivers against that kernel's structure layouts.
    config = "RELEASE" if ctx.attr._profile[BuildSettingInfo].value == "release" else "DEVELOPMENT"
    if sdk.kernel_config != config:
        fail("{}: the {} recipes against the {} SDK ({}): the profile and the SDK's XNU config disagree".format(
            ctx.label,
            config,
            sdk.kernel_config,
            ctx.attr.sdk.label,
        ))
    target = XNU_TARGETS[ctx.attr._xnu_version[BuildSettingInfo].value]
    if config not in target.recipes:
        fail("{}: no {} recipes for XNU {}".format(ctx.label, config, ctx.attr._xnu_version[BuildSettingInfo].value))
    keep_ubsan = config == "DEVELOPMENT" and ctx.attr._signed_overflow_ubsan[BuildSettingInfo].value
    keep_auto_var_init = ctx.attr._auto_var_init_zero[BuildSettingInfo].value
    recipes = target.recipes[config]
    for name, recipe in recipes.items():
        language = _LANGUAGE[name]
        actions = _CXX if language == "cxx" else _C
        recipe_flags = _drop_defines(recipe.flags, _RELEASE_FORBIDDEN_DEFINES) if config == "RELEASE" else recipe.flags
        recipe_apple = _filter_apple_flags(recipe.apple, keep_ubsan, keep_auto_var_init)
        features.append(feature(
            name = "kernel_" + name,
            enabled = name in _DEFAULTS,
            provides = ["kernel_{}_recipe".format(language)],
            flag_sets = [flag_set(actions = actions, flag_groups = _flags(
                expand(recipe_flags) + maps + ["-fdebug-compilation-dir=" + recipe.debug_dir],
            ))],
        ))
        features.append(feature(
            name = "kernel_{}_apple".format(name),
            enabled = True,
            requires = [feature_set(features = ["kernel_" + name, "apple_clang_only"])],
            flag_sets = [flag_set(actions = actions, flag_groups = _flags(expand(recipe_apple)))],
        ))
        has_lto = bool([f for f in recipe_flags + recipe_apple if f.startswith("-flto")])
        has_built_lto = any([f.startswith("BUILT_LTO") or f.startswith("-DBUILT_LTO") for f in recipe_flags + recipe_apple])
        nolto_flags = (["-fno-lto"] if has_lto else []) + (["-UBUILT_LTO"] if has_lto or has_built_lto else [])
        if nolto_flags and name not in _RELEASE_LTO_RECIPES:
            # Objects of iokit_cxx/osfmk_c/freestanding_c drivers stay Mach-O unless the target opts into release LTO
            # with `-kernel_nolto`: SwitchABI bindings/vtable checks and late-object llvm-objcopy require Mach-O.
            features.append(feature(
                name = "kernel_{}_nolto".format(name),
                enabled = True,
                requires = [feature_set(features = ["kernel_" + name, "kernel_nolto"])],
                flag_sets = [flag_set(actions = actions, flag_groups = _flags(nolto_flags))],
            ))

    # cmake/XnuRecipes.cmake switch_compile_command: `xcrun --sdk iphoneos clang -arch arm64 -mkernel ...` (link stubs).
    features.append(feature(
        name = "kernel_plain_c",
        provides = ["kernel_c_recipe"],
        flag_sets = [flag_set(actions = _C, flag_groups = _flags(
            ["-mkernel", "-miphoneos-version-min=" + target.ios_min, "-Os"] + target.cpu + maps,
        ))],
        env_sets = [env_set(actions = _C, env_entries = [env_entry("SDKROOT", IPHONEOS_SDK)])],
    ))
    features.append(feature(
        name = "kernel_plain_c_apple",
        enabled = True,
        requires = [feature_set(features = ["kernel_plain_c", "apple_clang_only"])],
        flag_sets = [flag_set(actions = _C, flag_groups = _flags(["-arch", "arm64"]))],
    ))

    # The XNU the kernel is built from (//kernel:xnu_version) as a macro, for code that differs per version:
    # #if XNU_10063_141_1.
    features.append(feature(
        name = "xnu_version_macro",
        enabled = True,
        flag_sets = [flag_set(actions = _COMPILE, flag_groups = _flags(
            ["-DXNU_{}=1".format(ctx.attr._xnu_version[BuildSettingInfo].value.replace(".", "_"))],
        ))],
    ))

    # 16 KiB VM pages over the 4 KiB granule (//kernel:vm_page_size=16k). The 4k kernel gets no flag at all, so its
    # compiles stay what they were before the setting existed.
    if ctx.attr._vm_page_size[BuildSettingInfo].value == "16k":
        features.append(feature(
            name = "vm_16k_pages_macro",
            enabled = True,
            flag_sets = [flag_set(actions = _COMPILE, flag_groups = _flags(["-DSWITCH_VM_16K_PAGES=1"]))],
        ))

    # cc_library defines, which no_legacy_features would drop: a driver package's build settings reach the compiles of
    # every driver that names its headers (drivers/SwitchUSB:hdrs). Nothing else on the kernel side has defines.
    features.append(feature(
        name = "preprocessor_defines",
        enabled = True,
        flag_sets = [flag_set(actions = _COMPILE, flag_groups = [flag_group(
            flags = ["-D%{preprocessor_defines}"],
            iterate_over = "preprocessor_defines",
        )])],
    ))

    # PLAIN_ASM: bindings, firmware .incbin units.
    features.append(feature(
        name = "kernel_plain_asm",
        enabled = True,
        flag_sets = [flag_set(actions = _ASM, flag_groups = _flags(
            ["-target", "arm64-apple-ios" + target.ios_min, "-isysroot", IPHONEOS_SDK, "-Werror"] + target.cpu + maps,
        ))],
    ))

    features += [
        feature(
            name = "kernel_warnings",
            enabled = True,
            flag_sets = [flag_set(actions = _CXX, flag_groups = _flags(DRIVER_WARNINGS))],
        ),
        user_compile_flags_feature(_COMPILE),
        # After recipe and user flags: Apple clang's -march=armv8-a strips +crc even when -mcpu=cortex-a57 follows it,
        # so C/C++ passes -march=armv8-a+crc explicitly. Assembly keeps only -mcpu=cortex-a57 for +aes/+sha2.
        feature(
            name = "kernel_cpu",
            enabled = True,
            requires = [feature_set(features = ["apple_clang_only"])],
            flag_sets = [
                flag_set(actions = _C + _CXX, flag_groups = _flags(target.cpu + ["-march=armv8-a+crc"])),
                flag_set(actions = _ASM, flag_groups = _flags(target.cpu)),
            ],
        ),
    ] + compile_io_and_archiver_features(_COMPILE)

    clang = tool(path = XCODE_TOOLCHAIN + "/clang")
    action_configs = [
        action_config(action_name = name, enabled = True, tools = [clang])
        for name in _COMPILE
    ] + [
        action_config(
            action_name = ACTION_NAMES.cpp_link_static_library,
            enabled = True,
            tools = [tool(path = XCODE_TOOLCHAIN + "/ar")],
        ),
    ]
    return cc_common.create_cc_toolchain_config_info(
        ctx = ctx,
        toolchain_identifier = "switch-kernel",
        host_system_name = "aarch64-apple-darwin",
        target_system_name = "arm64-apple-ios17.0-kernel",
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

kernel_cc_toolchain_config = rule(
    implementation = _impl,
    doc = "The kernel's CcToolchainConfigInfo: Apple clang with XNU's recipes as features.",
    attrs = {
        "sdk": attr.label(mandatory = True, providers = [KernelSdkInfo], doc = "the kernel SDK (//kernel:sdk)"),
        "_auto_var_init_zero": attr.label(default = "//bazel/toolchains/kernel:auto_var_init_zero"),
        "_profile": attr.label(default = "//bazel:profile"),
        "_signed_overflow_ubsan": attr.label(default = "//bazel/toolchains/kernel:signed_overflow_ubsan"),
        "_vm_page_size": attr.label(default = "//kernel:vm_page_size"),
        "_xnu_version": attr.label(default = "//kernel:xnu_version"),
        "source_roots": attr.string_list(
            mandatory = True,
            doc = "the main repository's top-level directories kernel sources live in (their strings get <root>/)",
        ),
    },
    provides = [CcToolchainConfigInfo],
)
