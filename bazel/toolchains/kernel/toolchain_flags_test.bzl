"""Analysis tests for kernel toolchain flags: release hygiene, opt-in UBSan/auto-var-init, and release LTO."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("@rules_cc//cc:cc_library.bzl", "cc_library")

def _make(profile, expected = [], forbidden = [], forbidden_prefixes = [], ubsan = False, auto_var_init = False):
    def impl(ctx):
        env = analysistest.begin(ctx)
        actions = [a for a in analysistest.target_actions(env) if a.mnemonic == "CppCompile"]
        asserts.true(env, len(actions) > 0, "no CppCompile action")
        for action in actions:
            for flag in expected:
                asserts.true(env, flag in action.argv, "CppCompile missing {}".format(flag))
            for flag in forbidden:
                asserts.false(env, flag in action.argv, "CppCompile has forbidden {}".format(flag))
            for prefix in forbidden_prefixes:
                matched = [a for a in action.argv if a.startswith(prefix)]
                asserts.equals(env, [], matched, "CppCompile has forbidden prefix {}".format(prefix))
        return analysistest.end(env)

    return analysistest.make(impl, config_settings = {
        "//command_line_option:platforms": [str(Label("//bazel/platforms:ios_kernel_arm64"))],
        str(Label("//bazel/platforms:outer")): "-",
        str(Label("//bazel:profile")): profile,
        str(Label("//bazel/toolchains/kernel:signed_overflow_ubsan")): ubsan,
        str(Label("//bazel/toolchains/kernel:auto_var_init_zero")): auto_var_init,
    })

_cxx_debug_default_test = _make(
    "debug",
    forbidden_prefixes = ["-fsanitize", "-ftrivial-auto-var-init"],
)

_cxx_debug_ubsan_test = _make(
    "debug",
    expected = ["-fsanitize=signed-integer-overflow"],
    forbidden_prefixes = ["-ftrivial-auto-var-init"],
    ubsan = True,
)

_cxx_debug_auto_var_init_test = _make(
    "debug",
    expected = ["-ftrivial-auto-var-init=zero"],
    forbidden_prefixes = ["-fsanitize"],
    auto_var_init = True,
)

_cxx_release_test = _make(
    "release",
    expected = ["-fno-lto", "-UBUILT_LTO"],
    forbidden = [
        "IOMATCHDEBUG=1",
        "IOALLOCDEBUG=1",
        "OSALLOCDEBUG=1",
        "-DIOMATCHDEBUG=1",
        "-DIOALLOCDEBUG=1",
        "-DOSALLOCDEBUG=1",
    ],
    forbidden_prefixes = ["-fsanitize", "-ftrivial-auto-var-init"],
    ubsan = True,
)

_bsd_c_release_lto_test = _make(
    "release",
    expected = ["-flto=full"],
    forbidden = ["-fno-lto", "-UBUILT_LTO"],
    forbidden_prefixes = ["-fsanitize", "-ftrivial-auto-var-init"],
)

_cxx_release_lto_test = _make(
    "release",
    expected = ["-flto=full"],
    forbidden = [
        "-fno-lto",
        "-UBUILT_LTO",
        "IOMATCHDEBUG=1",
        "IOALLOCDEBUG=1",
        "OSALLOCDEBUG=1",
        "-DIOMATCHDEBUG=1",
        "-DIOALLOCDEBUG=1",
        "-DOSALLOCDEBUG=1",
    ],
    forbidden_prefixes = ["-fsanitize", "-ftrivial-auto-var-init"],
)

_cxx_debug_lto_optin_test = _make(
    "debug",
    forbidden = ["-flto=full", "-fno-lto"],
    forbidden_prefixes = ["-fsanitize", "-ftrivial-auto-var-init"],
)

def toolchain_flags_tests(name, cxx_source, c_source):
    """Analysis test_suite verifying kernel toolchain codegen, sanitizer, and LTO flags.

    Args:
        name: test_suite name.
        cxx_source: any .cpp source (only analysed, never compiled).
        c_source: any .c source (only analysed, never compiled).
    """
    cc_library(
        name = name + "_cxx",
        srcs = [cxx_source],
        tags = ["manual"],
    )
    cc_library(
        name = name + "_cxx_lto",
        srcs = [cxx_source],
        features = ["-kernel_nolto"],
        tags = ["manual"],
    )
    cc_library(
        name = name + "_bsd_c",
        srcs = [c_source],
        features = [
            "-kernel_osfmk_c",
            "kernel_bsd_c",
        ],
        tags = ["manual"],
    )
    tests = {
        "_cxx_debug_default": (_cxx_debug_default_test, "_cxx"),
        "_cxx_debug_ubsan": (_cxx_debug_ubsan_test, "_cxx"),
        "_cxx_debug_auto_var_init": (_cxx_debug_auto_var_init_test, "_cxx"),
        "_cxx_release": (_cxx_release_test, "_cxx"),
        "_cxx_release_lto": (_cxx_release_lto_test, "_cxx_lto"),
        "_cxx_debug_lto_optin": (_cxx_debug_lto_optin_test, "_cxx_lto"),
        "_bsd_c_release_lto": (_bsd_c_release_lto_test, "_bsd_c"),
    }
    for suffix, (test, target) in tests.items():
        test(name = name + suffix, target_under_test = ":" + name + target)
    native.test_suite(
        name = name,
        tests = [name + suffix for suffix in tests],
    )
