"""Local macros for SwitchWLAN host unit tests."""

load("//bazel/testing:defs.bzl", "host_library", "host_shims", "host_test")

IPSW_KINDS = ("21H461", "24B119")

def switch_wlan_header_test(name, hdrs, test_name = None, srcs = None, deps = [], data = [], defines = []):
    host_library(
        name = name,
        hdrs = hdrs,
        deps = deps,
    )
    host_test(
        name = test_name or ("switch_wlan_" + name + "_test"),
        srcs = srcs or ["switch_wlan_" + name + "_test.cpp"],
        data = data,
        defines = defines,
        deps = [":" + name] + deps,
    )

def switch_wlan_kind_tests(name, hdrs, test_prefix = None, srcs = None, data = [], defines = [], deps = []):
    host_library(
        name = name,
        hdrs = hdrs,
        deps = deps,
    )
    prefix = test_prefix or ("switch_wlan_" + name)
    test_srcs = srcs or [prefix + "_test.cpp"]
    for kind in IPSW_KINDS:
        host_test(
            name = "%s_%s_test" % (prefix, kind),
            srcs = test_srcs,
            data = data,
            defines = defines + ["SWITCH_IPSW_KIND_%s=1" % kind],
            deps = [":" + name] + deps,
        )

def switch_wlan_shims(name, headers, stubs, deps = [], common = True):
    host_shims(
        name = name,
        headers = headers,
        stubs = stubs,
        deps = ([":common_stubs"] if common else []) + deps,
    )
