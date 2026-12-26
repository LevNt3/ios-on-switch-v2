"""Shared test macros for drivers/TegraGM20B/test."""

load("//bazel/testing:defs.bzl", "host_library", "host_shims", "host_test")

def _dedup(items):
    seen = {}
    out = []
    for item in items:
        if item not in seen:
            seen[item] = True
            out.append(item)
    return out

def gm20b_shims(name, headers, stubs, deps = [], **kwargs):
    """A host_shims target that also exposes gm20b_test_stubs.h to its stub header."""
    host_shims(
        name = name,
        headers = headers,
        stubs = stubs,
        deps = _dedup([":gm20b_test_stubs"] + list(deps)),
        **kwargs
    )

def gm20b_shim_table(entries):
    """Declare standard gm20b_shims targets from (name, stubs, headers) tuples."""
    for name, stubs, headers in entries:
        gm20b_shims(name = name, stubs = stubs, headers = headers)

def gm20b_stripped_source(name, src, expect):
    """Extract a driver C source without #include directives for host-stub compilation."""
    native.genrule(
        name = name,
        testonly = True,
        srcs = [src],
        outs = [name + ".h"],
        cmd = "set -e\ngrep -v '^#include' $< > $@\ngrep -q '%s' $@\n" % expect,
    )

def gm20b_awk_source(name, srcs, awk, expects = []):
    """Extract selected functions/blocks from driver source(s) into a test header."""
    input_ref = "$<" if len(srcs) == 1 else "$(SRCS)"
    checks = "".join(["\ngrep -q '%s' $@" % e for e in expects])
    native.genrule(
        name = name,
        testonly = True,
        srcs = srcs,
        outs = [name + ".h"],
        cmd = "set -e\nawk '%s' %s > $@%s\n" % (awk, input_ref, checks),
    )

def _gm20b_library_one(
        name,
        srcs = [],
        hdrs = [],
        driver_hdrs = False,
        tsan = False,
        copts = [],
        deps = [],
        sanitize = True,
        **kwargs):
    all_srcs = list(srcs)
    all_hdrs = list(hdrs)
    all_copts = list(copts)
    if driver_hdrs:
        all_hdrs.append("//drivers/TegraGM20B:driver_headers")
    if tsan:
        all_copts = all_copts + ["-fsanitize=thread"]
        sanitize = False
    host_library(
        name = name,
        srcs = _dedup(all_srcs),
        hdrs = _dedup(all_hdrs),
        copts = all_copts,
        deps = _dedup([":gm20b_test_stubs"] + list(deps)),
        sanitize = sanitize,
        **kwargs
    )

def gm20b_library(
        name,
        srcs = [],
        hdrs = [],
        driver_hdrs = False,
        tsan = False,
        tsan_copy = False,
        tsan_deps = None,
        copts = [],
        deps = [],
        sanitize = True,
        **kwargs):
    """A host_library for TegraGM20B driver units with optional driver_headers and TSan flags."""
    _gm20b_library_one(
        name = name,
        srcs = srcs,
        hdrs = hdrs,
        driver_hdrs = driver_hdrs,
        tsan = tsan,
        copts = copts,
        deps = deps,
        sanitize = sanitize,
        **kwargs
    )
    if tsan_copy:
        tsan_kwargs = {k: v for k, v in kwargs.items() if k != "visibility"}
        _gm20b_library_one(
            name = name + "_tsan",
            srcs = srcs,
            hdrs = hdrs,
            driver_hdrs = driver_hdrs,
            tsan = True,
            copts = copts,
            deps = tsan_deps if tsan_deps != None else deps,
            **tsan_kwargs
        )

def _gm20b_test_one(
        name,
        base_srcs,
        extra_srcs = [],
        driver_hdrs = False,
        backing = False,
        coherency = False,
        tsan = False,
        copts = [],
        linkopts = [],
        deps = [],
        sanitize = True,
        **kwargs):
    all_srcs = list(base_srcs) + list(extra_srcs)
    all_copts = list(copts)
    all_linkopts = list(linkopts)
    all_deps = [":gm20b_test_stubs"] + list(deps)

    if driver_hdrs:
        all_srcs.append("//drivers/TegraGM20B:driver_headers")
    if backing:
        all_srcs.append("switch_gpu_backing_fixture.h")
        all_deps = [":backing", ":coherency_kernel"] + all_deps
    elif coherency:
        all_deps = [":coherency_kernel"] + all_deps
    if tsan:
        all_copts = all_copts + ["-fsanitize=thread"]
        all_linkopts = all_linkopts + ["-fsanitize=thread"]
        sanitize = False

    host_test(
        name = name,
        srcs = _dedup(all_srcs),
        copts = all_copts,
        linkopts = all_linkopts,
        deps = _dedup(all_deps),
        sanitize = sanitize,
        **kwargs
    )

def gm20b_test(
        name,
        srcs = None,
        extra_srcs = [],
        driver_hdrs = False,
        backing = False,
        coherency = False,
        tsan = False,
        tsan_copy = False,
        tsan_deps = None,
        copts = [],
        linkopts = [],
        deps = [],
        sanitize = True,
        **kwargs):
    """A host_test for TegraGM20B units with declarative header, backing, and TSan bundles."""
    base_srcs = list(srcs) if srcs != None else [name + ".cpp"]
    _gm20b_test_one(
        name = name,
        base_srcs = base_srcs,
        extra_srcs = extra_srcs,
        driver_hdrs = driver_hdrs,
        backing = backing,
        coherency = coherency,
        tsan = tsan,
        copts = copts,
        linkopts = linkopts,
        deps = deps,
        sanitize = sanitize,
        **kwargs
    )
    if tsan_copy:
        tsan_name = name[:-5] + "_tsan_test" if name.endswith("_test") else name + "_tsan"
        _gm20b_test_one(
            name = tsan_name,
            base_srcs = base_srcs,
            extra_srcs = extra_srcs,
            driver_hdrs = driver_hdrs,
            backing = backing,
            coherency = coherency,
            tsan = True,
            copts = copts,
            linkopts = linkopts,
            deps = tsan_deps if tsan_deps != None else deps,
            **kwargs
        )

def gm20b_test_group(names, **kwargs):
    """Declare multiple gm20b_test targets sharing the same configuration."""
    for name in names:
        gm20b_test(name = name, **kwargs)
