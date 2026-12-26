"""Transitions between the platforms of bazel/platforms.

kernel_transition moves a dependency to //bazel/platforms:ios_kernel_arm64 (the kernel cc toolchain) and remembers the
platforms it came from in //bazel/platforms:outer; outer_transition moves back to exactly those, so what the kernel's
compiles read from the rest of the build (XNU's headers, generated headers) is the same configured target, at the same
paths, as what the rest of the build uses: XNU is configured (and built) once.

macos_user_transition moves a dependency to //bazel/platforms:macos_user_arm64: a host twin of iOS user-space code (the
Apple toolchain's macOS recipe), not the host's.
"""

KERNEL_PLATFORM = "//bazel/platforms:ios_kernel_arm64"
IOS_USER_PLATFORM = "//bazel/platforms:ios_arm64"
MACOS_USER_PLATFORM = "//bazel/platforms:macos_user_arm64"
_PLATFORMS = "//command_line_option:platforms"
_FEATURES = "//command_line_option:features"
_COMPILATION_MODE = "//command_line_option:compilation_mode"
_OUTER = "//bazel/platforms:outer"
_UBSAN = "//bazel/toolchains/kernel:signed_overflow_ubsan"
_AUTO_VAR_INIT = "//bazel/toolchains/kernel:auto_var_init_zero"
_IOS_BINARY_FEATURE = "ios_binary_cc"

# Stands for "no --platforms" (the host platform) in _OUTER.
_HOST = "-"

def _kernel_impl(settings, _attr):
    outer = settings[_OUTER]
    if not outer:
        outer = ",".join([str(p) for p in settings[_PLATFORMS]]) or _HOST
    return {_PLATFORMS: [str(Label(KERNEL_PLATFORM))], _OUTER: outer}

kernel_transition = transition(implementation = _kernel_impl, inputs = [_PLATFORMS, _OUTER], outputs = [_PLATFORMS, _OUTER])

def _ios_user_impl(settings, _attr):
    outer = settings[_OUTER]
    if not outer:
        outer = ",".join([str(p) for p in settings[_PLATFORMS]]) or _HOST
    features = list(settings[_FEATURES])
    if _IOS_BINARY_FEATURE not in features:
        features.append(_IOS_BINARY_FEATURE)
    return {
        _PLATFORMS: [str(Label(IOS_USER_PLATFORM))],
        _OUTER: outer,
        _FEATURES: features,
    }

ios_user_transition = transition(
    implementation = _ios_user_impl,
    inputs = [_PLATFORMS, _OUTER, _FEATURES],
    outputs = [_PLATFORMS, _OUTER, _FEATURES],
)

def _outer_impl(settings, _attr):
    outer = settings[_OUTER]
    features = [f for f in settings[_FEATURES] if f != _IOS_BINARY_FEATURE]
    platforms = settings[_PLATFORMS] if not outer else ([] if outer == _HOST else outer.split(","))
    return {
        _PLATFORMS: platforms,
        _OUTER: "",
        _FEATURES: features,
        _UBSAN: False,
        _AUTO_VAR_INIT: False,
    }

outer_transition = transition(
    implementation = _outer_impl,
    inputs = [_PLATFORMS, _OUTER, _FEATURES],
    outputs = [_PLATFORMS, _OUTER, _FEATURES, _UBSAN, _AUTO_VAR_INIT],
)

def _firmware_impl(_settings, _attr):
    return {
        _PLATFORMS: [],
        _COMPILATION_MODE: "fastbuild",
        _FEATURES: [],
        _OUTER: "",
        "//bazel:profile": "debug",
        "//bazel:diagnostics": True,
        "//bazel:stats_sched": False,
        "//bazel:stats_power": False,
        "//bazel:stats_frame": False,
        "//bazel:stats_gpu": False,
        "//bazel:prof_gpu": False,
        "//bazel:stats_io": False,
        "//ipsw:kind": "21H461",
        "//kernel:vm_page_size": "16k",
        "//kernel:kprof": False,
        "//kernel:recorder": False,
        _UBSAN: False,
        _AUTO_VAR_INIT: False,
    }

firmware_transition = transition(
    implementation = _firmware_impl,
    inputs = [],
    outputs = [
        _PLATFORMS,
        _COMPILATION_MODE,
        _FEATURES,
        _OUTER,
        "//bazel:profile",
        "//bazel:diagnostics",
        "//bazel:stats_sched",
        "//bazel:stats_power",
        "//bazel:stats_frame",
        "//bazel:stats_gpu",
        "//bazel:prof_gpu",
        "//bazel:stats_io",
        "//ipsw:kind",
        "//kernel:vm_page_size",
        "//kernel:kprof",
        "//kernel:recorder",
        _UBSAN,
        _AUTO_VAR_INIT,
    ],
)

def _macos_user_impl(_settings, _attr):
    return {_PLATFORMS: [str(Label(MACOS_USER_PLATFORM))]}

macos_user_transition = transition(implementation = _macos_user_impl, inputs = [], outputs = [_PLATFORMS])
