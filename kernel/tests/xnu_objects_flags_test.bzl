"""Analysis tests for XNU xnu_objects compile flags (owner_header injection and RELEASE debug-define stripping)."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")

_FORBIDDEN_RELEASE_DEFINES = ("IOMATCHDEBUG", "IOALLOCDEBUG", "OSALLOCDEBUG")

def _has_define(argv, names):
    for i, arg in enumerate(argv):
        if arg == "-D" and i + 1 < len(argv) and argv[i + 1].partition("=")[0] in names:
            return argv[i + 1]
        if arg.startswith("-D") and len(arg) > 2 and arg[2:].partition("=")[0] in names:
            return arg
    return None

def _has_owner_include(argv):
    for i, arg in enumerate(argv):
        if arg == "-include" and i + 1 < len(argv) and argv[i + 1].endswith("/owner/owner-data-volume.h"):
            return True
    return False

def _make_release_hygiene_test(kind):
    def impl(ctx):
        env = analysistest.begin(ctx)
        actions = [a for a in analysistest.target_actions(env) if a.mnemonic == "CppCompile"]
        asserts.true(env, len(actions) > 0, "no CppCompile actions")
        for action in actions:
            found = _has_define(action.argv, _FORBIDDEN_RELEASE_DEFINES)
            asserts.equals(env, None, found, "RELEASE CppCompile has forbidden define {}".format(found))
        return analysistest.end(env)

    return analysistest.make(impl, config_settings = {
        str(Label("//bazel:profile")): "release",
        str(Label("//ipsw:kind")): kind,
    })

def _make_vm_shared_region_test(kind, profile, expected_flags):
    def impl(ctx):
        env = analysistest.begin(ctx)
        matches = [
            a
            for a in analysistest.target_actions(env)
            if a.mnemonic == "CppCompile" and any([arg.endswith("/osfmk/vm/vm_shared_region.c") for arg in a.argv])
        ]
        asserts.equals(env, 1, len(matches), "expected exactly one CppCompile action for vm_shared_region.c")
        argv = matches[0].argv
        asserts.true(env, _has_owner_include(argv), "vm_shared_region.c missing -include .../owner/owner-data-volume.h")
        for flag in expected_flags:
            asserts.true(env, flag in argv, "vm_shared_region.c missing {}".format(flag))
        return analysistest.end(env)

    return analysistest.make(impl, config_settings = {
        str(Label("//bazel:profile")): profile,
        str(Label("//ipsw:kind")): kind,
    })

_release_hygiene_17_test = _make_release_hygiene_test("21H461")
_release_hygiene_27_test = _make_release_hygiene_test("24B119")

_vm_shared_region_17_debug_test = _make_vm_shared_region_test("21H461", "debug", ["-Wno-sign-conversion"])
_vm_shared_region_17_release_test = _make_vm_shared_region_test("21H461", "release", ["-Wno-sign-conversion"])
_vm_shared_region_27_debug_test = _make_vm_shared_region_test("24B119", "debug", ["VM_UNSAFE_TYPES", "-Wno-sign-conversion"])
_vm_shared_region_27_release_test = _make_vm_shared_region_test("24B119", "release", ["VM_UNSAFE_TYPES", "-Wno-sign-conversion"])

def xnu_objects_flags_tests(name):
    """Analysis test_suite covering XNU xnu_objects compile flags across both XNU versions and profiles.

    Args:
        name: test_suite name.
    """
    cases = {
        "_iokit_17_release": (_release_hygiene_17_test, "//kernel/xnu-10063.141.1/iokit:objects"),
        "_libkern_17_release": (_release_hygiene_17_test, "//kernel/xnu-10063.141.1/libkern:objects"),
        "_iokit_27_release": (_release_hygiene_27_test, "//kernel/xnu-12377.121.6/iokit:objects"),
        "_libkern_27_release": (_release_hygiene_27_test, "//kernel/xnu-12377.121.6/libkern:objects"),
        "_vm_shared_region_17_debug": (_vm_shared_region_17_debug_test, "//kernel/xnu-10063.141.1/osfmk:objects"),
        "_vm_shared_region_17_release": (_vm_shared_region_17_release_test, "//kernel/xnu-10063.141.1/osfmk:objects"),
        "_vm_shared_region_27_debug": (_vm_shared_region_27_debug_test, "//kernel/xnu-12377.121.6/osfmk:objects"),
        "_vm_shared_region_27_release": (_vm_shared_region_27_release_test, "//kernel/xnu-12377.121.6/osfmk:objects"),
    }
    for suffix, (test_rule, target) in cases.items():
        test_rule(name = name + suffix, target_under_test = target)
    native.test_suite(
        name = name,
        tests = [name + suffix for suffix in cases],
    )
