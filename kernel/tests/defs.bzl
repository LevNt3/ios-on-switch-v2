"""Shared Starlark macros and path helpers for //kernel/tests."""

load("//bazel/testing:defs.bzl", "host_library", "host_test")

def _symlink_file_impl(ctx):
    ctx.actions.symlink(output = ctx.outputs.out, target_file = ctx.file.src)
    return [DefaultInfo(files = depset([ctx.outputs.out]))]

symlink_file = rule(
    implementation = _symlink_file_impl,
    doc = "Zero-spawn symlink to a single source file inside this package.",
    attrs = {
        "src": attr.label(mandatory = True, allow_single_file = True),
        "out": attr.output(mandatory = True),
    },
)

XNU_17 = "10063.141.1"
XNU_27 = "12377.121.6"
XNU_TREES = (("17", XNU_17), ("27", XNU_27))
XNU_VERSIONS = (("10063", XNU_17), ("12377", XNU_27))

STRICT_C11_COPTS = [
    "-std=c11",
    "-Wconversion",
    "-Wsign-conversion",
]

def xnu_17(*paths):
    """Labels under //kernel/xnu-10063.141.1/<path>."""
    return ["//kernel/xnu-{}/{}".format(XNU_17, p) for p in paths]

def xnu_27(*paths):
    """Labels under //kernel/xnu-12377.121.6/<path>."""
    return ["//kernel/xnu-{}/{}".format(XNU_27, p) for p in paths]

def xnu_both(*paths):
    """Labels under both XNU trees for each <component>:<relpath>."""
    return xnu_17(*paths) + xnu_27(*paths)

def switch_files(*paths):
    """Labels under //kernel/switch:<path>."""
    return ["//kernel/switch:" + p for p in paths]

def _hdr_rule_name(out):
    return "_hdr_" + out.replace("/", "_").replace(".", "_")

def copy_switch_header(spec, name = None):
    """Symlink a header into this package once (zero action spawn) and return its local output path.

    spec is either:
      - "switch/<name>.h" (symlinks //kernel/switch:include/switch/<name>.h -> switch/<name>.h)
      - "<dir>/<name>.h" (symlinks //kernel/switch:<dir>/<name>.h -> <dir>/<name>.h)
      - (src_label, out_path) for any explicit source label and destination path.
    """
    if type(spec) == "tuple":
        src, out = spec
    else:
        out = spec
        if out.startswith("switch/"):
            src = "//kernel/switch:include/" + out
        else:
            src = "//kernel/switch:" + out
    rule_name = name or _hdr_rule_name(out)
    if not native.existing_rule(rule_name):
        symlink_file(
            name = rule_name,
            src = src,
            out = out,
        )
    return out

def copy_switch_headers(specs):
    """Symlink a list of header specs once each and return their local output paths."""
    return [copy_switch_header(s) for s in specs]

def _resolve_switch_hdrs(specs):
    """Resolve switch_hdrs without spawns: direct labels + -I for in-place headers, symlinks only for renames."""
    srcs = []
    copts = []
    needs_local_inc = False
    needs_switch_inc = False
    needs_switch_root = False
    for spec in specs:
        if type(spec) == "tuple":
            srcs.append(copy_switch_header(spec))
            needs_local_inc = True
        elif spec.startswith("switch/"):
            srcs.append("//kernel/switch:include/" + spec)
            needs_switch_inc = True
        else:
            srcs.append("//kernel/switch:" + spec)
            needs_switch_root = True
            needs_switch_inc = True
    if needs_switch_inc:
        copts.append("-Ikernel/switch/include")
    if needs_switch_root:
        copts.append("-Ikernel/switch")
    return srcs, copts, needs_local_inc

def xnu_test(
        name,
        srcs = None,
        switch_hdrs = [],
        data = [],
        xnu_data = [],
        xnu17_data = [],
        xnu27_data = [],
        switch_data = [],
        deps = [],
        includes = None,
        copts = [],
        **kwargs):
    """Declare a kernel host_test with automatic header staging and XNU/switch data expansion."""
    hdr_srcs, hdr_copts, needs_local_inc = _resolve_switch_hdrs(switch_hdrs)
    test_srcs = hdr_srcs + (srcs if srcs != None else [name + ".cpp"])
    all_data = list(data) + switch_files(*switch_data) + xnu_both(*xnu_data) + xnu_17(*xnu17_data) + xnu_27(*xnu27_data)
    test_deps = list(deps)
    if ":test_text" not in test_deps:
        test_deps.append(":test_text")
    if includes != None:
        kwargs["includes"] = includes
    elif needs_local_inc or (srcs != None and any([s.endswith(".h") or s.startswith(":") for s in srcs])):
        kwargs["includes"] = ["."]
    all_copts = hdr_copts + list(copts)
    if all_copts:
        kwargs["copts"] = all_copts
    host_test(
        name = name,
        srcs = test_srcs,
        data = all_data,
        deps = test_deps,
        **kwargs
    )

def xnu_harness_lib(
        name,
        srcs = [],
        hdrs = [],
        switch_hdrs = [],
        strict_c11 = False,
        copts = [],
        includes = ["."],
        **kwargs):
    """Declare a host_library with optional staged switch headers and strict C11 warning flags."""
    hdr_srcs, hdr_copts, _ = _resolve_switch_hdrs(switch_hdrs)
    all_copts = hdr_copts + (STRICT_C11_COPTS if strict_c11 else []) + list(copts)
    host_library(
        name = name,
        srcs = hdr_srcs + list(srcs),
        hdrs = hdrs,
        copts = all_copts,
        includes = includes,
        **kwargs
    )

def xnu_extract_both(prefix, xnu_src, cmd, trees = XNU_TREES, **kwargs):
    """Extract a snippet from both XNU trees into <prefix>_<tag>.h ({tag} is expanded in cmd)."""
    outs = []
    for tag, version in trees:
        out = "{}_{}.h".format(prefix, tag)
        native.genrule(
            name = "{}_{}".format(prefix, tag),
            srcs = ["//kernel/xnu-{}/{}".format(version, xnu_src)],
            outs = [out],
            cmd = cmd.replace("{tag}", tag),
            **kwargs
        )
        outs.append(out)
    return outs
