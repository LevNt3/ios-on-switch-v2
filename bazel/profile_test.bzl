"""Analysis tests of SWITCH_DEBUG, SWITCH_METAL_PROBES, and optimization/LTO flags on user-space compiles."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("//gpu:defs.bzl", "metal_plugin")
load("//kernel/rules:package.bzl", "ios_binary")

def _expect(env, mnemonic, wanted, expected_flags = [], forbidden_flags = [], expected_probes = None):
    actions = [a for a in analysistest.target_actions(env) if a.mnemonic == mnemonic]
    asserts.true(env, len(actions) > 0, "no {} action".format(mnemonic))
    for action in actions:
        found = [a for a in action.argv if a.startswith("-DSWITCH_DEBUG")]
        asserts.equals(env, [wanted], found, "{}'s SWITCH_DEBUG".format(mnemonic))
        if expected_probes != None:
            probes = [a for a in action.argv if a.startswith("-DSWITCH_METAL_PROBES")]
            asserts.equals(env, [expected_probes], probes, "{}'s SWITCH_METAL_PROBES".format(mnemonic))
        for flag in expected_flags:
            asserts.true(env, flag in action.argv, "{} missing {}".format(mnemonic, flag))
        for flag in forbidden_flags:
            asserts.false(env, flag in action.argv, "{} has forbidden {}".format(mnemonic, flag))

def _make(
        mnemonic,
        profile,
        wanted,
        diagnostics = True,
        metal_probes = False,
        expected_flags = [],
        forbidden_flags = [],
        expected_probes = None,
        link_mnemonic = "MetalPluginLink",
        link_flags = [],
        expect_strip = None):
    def impl(ctx):
        env = analysistest.begin(ctx)
        _expect(env, mnemonic, wanted, expected_flags, forbidden_flags, expected_probes)
        if link_flags:
            links = [a for a in analysistest.target_actions(env) if a.mnemonic == link_mnemonic]
            asserts.equals(env, 1, len(links), "one {} action".format(link_mnemonic))
            for flag in link_flags:
                asserts.true(env, flag in links[0].argv, "{} missing {}".format(link_mnemonic, flag))
        if expect_strip != None:
            signs = [a for a in analysistest.target_actions(env) if a.mnemonic == "IosStripAndSign"]
            asserts.equals(env, 1, len(signs), "one IosStripAndSign action")
            # run_shell argv: [bash, -c, cmd, "", linked, out, do_strip, strip_bin, ...]
            asserts.equals(env, "1" if expect_strip else "0", signs[0].argv[6], "IosStripAndSign strip flag")
        return analysistest.end(env)

    settings = {
        str(Label("//bazel:profile")): profile,
        str(Label("//bazel:diagnostics")): diagnostics,
        str(Label("//gpu:metal_probes")): metal_probes,
    }
    return analysistest.make(impl, config_settings = settings)

_PLUGIN_OPT_FLAGS = ["-O3", "-fno-math-errno", "-fno-trapping-math", "-flto=thin"]
_PLUGIN_FORBIDDEN_FLAGS = ["-O2", "-ffast-math", "-ffinite-math-only"]
_PLUGIN_LINK_FLAGS = ["-O3", "-flto=thin"]

_IOS_BASE_FLAGS = ["-fno-math-errno", "-fno-trapping-math"]

_ios_debug_test = _make(
    "CppCompile",
    "debug",
    "-DSWITCH_DEBUG=1",
    expected_flags = _IOS_BASE_FLAGS + ["-O3", "-flto=thin"],
    forbidden_flags = ["-DNDEBUG", "-fno-rtti", "-O2"],
    link_mnemonic = "IosBinaryLink",
    link_flags = ["-O3", "-flto=thin"],
    expect_strip = False,
)
_ios_release_test = _make(
    "CppCompile",
    "release",
    "-DSWITCH_DEBUG=0",
    expected_flags = _IOS_BASE_FLAGS + ["-O3", "-flto", "-DNDEBUG"],
    forbidden_flags = ["-flto=thin", "-fno-rtti", "-O2"],
    link_mnemonic = "IosBinaryLink",
    link_flags = ["-O3", "-flto"],
    expect_strip = True,
)
_ios_no_diagnostics_test = _make(
    "CppCompile",
    "debug",
    "-DSWITCH_DEBUG=0",
    diagnostics = False,
    expected_flags = _IOS_BASE_FLAGS + ["-O3", "-flto=thin"],
    forbidden_flags = ["-DNDEBUG", "-fno-rtti"],
    link_mnemonic = "IosBinaryLink",
    link_flags = ["-O3", "-flto=thin"],
    expect_strip = False,
)
_ios_o2_upgrade_test = _make(
    "CppCompile",
    "debug",
    "-DSWITCH_DEBUG=1",
    expected_flags = ["-O3", "-Wall"],
    forbidden_flags = ["-O2"],
    link_mnemonic = "IosBinaryLink",
    link_flags = ["-O3"],
)
_ios_os_preserved_test = _make(
    "CppCompile",
    "debug",
    "-DSWITCH_DEBUG=1",
    expected_flags = ["-Os", "-Wall"],
    forbidden_flags = ["-O3", "-O2"],
    link_mnemonic = "IosBinaryLink",
    link_flags = ["-Os"],
)
_ios_objcxx_no_rtti_test = _make(
    "ObjcxxCompile",
    "debug",
    "-DSWITCH_DEBUG=1",
    expected_flags = _IOS_BASE_FLAGS + ["-O3", "-fno-rtti", "-fobjc-arc"],
    forbidden_flags = ["-frtti"],
)
_ios_objcxx_frtti_test = _make(
    "ObjcxxCompile",
    "debug",
    "-DSWITCH_DEBUG=1",
    expected_flags = _IOS_BASE_FLAGS + ["-O3", "-frtti"],
    forbidden_flags = ["-fno-rtti"],
)
_plugin_debug_test = _make(
    "ObjcxxCompile",
    "debug",
    "-DSWITCH_DEBUG=1",
    expected_flags = _PLUGIN_OPT_FLAGS,
    forbidden_flags = _PLUGIN_FORBIDDEN_FLAGS,
    expected_probes = "-DSWITCH_METAL_PROBES=0",
    link_flags = _PLUGIN_LINK_FLAGS,
)
_plugin_debug_probes_test = _make(
    "ObjcxxCompile",
    "debug",
    "-DSWITCH_DEBUG=1",
    metal_probes = True,
    expected_flags = _PLUGIN_OPT_FLAGS,
    forbidden_flags = _PLUGIN_FORBIDDEN_FLAGS,
    expected_probes = "-DSWITCH_METAL_PROBES=1",
)
_plugin_release_test = _make(
    "ObjcxxCompile",
    "release",
    "-DSWITCH_DEBUG=0",
    metal_probes = True,
    expected_flags = _PLUGIN_OPT_FLAGS + ["-DNDEBUG"],
    forbidden_flags = _PLUGIN_FORBIDDEN_FLAGS,
    expected_probes = "-DSWITCH_METAL_PROBES=0",
    link_flags = _PLUGIN_LINK_FLAGS,
)
_plugin_no_diagnostics_test = _make(
    "ObjcxxCompile",
    "debug",
    "-DSWITCH_DEBUG=0",
    diagnostics = False,
    metal_probes = True,
    expected_flags = _PLUGIN_OPT_FLAGS,
    forbidden_flags = _PLUGIN_FORBIDDEN_FLAGS,
    expected_probes = "-DSWITCH_METAL_PROBES=0",
)

def profile_tests(name, source, objcxx_source):
    """The tests, as one test_suite.

    Args:
        name: the test_suite's name.
        source: any C source (only analysed, never compiled).
        objcxx_source: any .mm source (only analysed, never compiled).
    """
    ios_binary(
        name = name + "_ios_binary",
        srcs = [source],
        out = name + "/ios_binary",
        tags = ["manual"],
    )
    ios_binary(
        name = name + "_ios_o2",
        srcs = [source],
        out = name + "/ios_o2",
        copts = ["-O2", "-Wall"],
        tags = ["manual"],
    )
    ios_binary(
        name = name + "_ios_os",
        srcs = [source],
        out = name + "/ios_os",
        copts = ["-Os", "-Wall"],
        tags = ["manual"],
    )
    ios_binary(
        name = name + "_ios_objcxx",
        srcs = [objcxx_source],
        out = name + "/ios_objcxx",
        copts = ["-fobjc-arc"],
        tags = ["manual"],
    )
    ios_binary(
        name = name + "_ios_objcxx_frtti",
        srcs = [objcxx_source],
        out = name + "/ios_objcxx_frtti",
        copts = ["-frtti"],
        tags = ["manual"],
    )
    native.genrule(
        name = name + "_stub",
        outs = [name + "/stub.a"],
        cmd = ": > $@",
        tags = ["manual"],
    )
    metal_plugin(
        name = name + "_plugin",
        srcs = [objcxx_source],
        compile = ":" + name + "_stub",
        tags = ["manual"],
        translate = ":" + name + "_stub",
    )
    tests = {
        "_ios_binary_debug": (_ios_debug_test, "_ios_binary"),
        "_ios_binary_release": (_ios_release_test, "_ios_binary"),
        "_ios_binary_no_diagnostics": (_ios_no_diagnostics_test, "_ios_binary"),
        "_ios_binary_o2_upgrade": (_ios_o2_upgrade_test, "_ios_o2"),
        "_ios_binary_os_preserved": (_ios_os_preserved_test, "_ios_os"),
        "_ios_binary_objcxx_no_rtti": (_ios_objcxx_no_rtti_test, "_ios_objcxx"),
        "_ios_binary_objcxx_frtti": (_ios_objcxx_frtti_test, "_ios_objcxx_frtti"),
        "_plugin_debug": (_plugin_debug_test, "_plugin"),
        "_plugin_debug_probes": (_plugin_debug_probes_test, "_plugin"),
        "_plugin_release": (_plugin_release_test, "_plugin"),
        "_plugin_no_diagnostics": (_plugin_no_diagnostics_test, "_plugin"),
    }
    for suffix, (test, target) in tests.items():
        test(name = name + suffix, target_under_test = ":" + name + target)
    native.test_suite(
        name = name,
        tests = [name + suffix for suffix in tests],
    )
