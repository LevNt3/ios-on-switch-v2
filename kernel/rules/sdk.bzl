"""What code linked into the kernel compiles against: the kernel SDK's provider (made by kernel/rules/xnu.bzl xnu_sdk
for each vendored XNU, selected by //kernel:sdk) and generated headers as CcInfo for the kernel's cc targets.

The kernel's compiles run in the kernel configuration (bazel/platforms:ios_kernel_arm64); these rules hand them files
built in the configuration they came from (bazel/platforms/transitions.bzl outer_transition), so each is built once and
every path is the one the link and the earlier flows used.
"""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")
load("//bazel/platforms:transitions.bzl", "outer_transition")
load(":layout.bzl", "KERNEL_PACKAGE", "OLD_TREE", "TREE_ROOT")

OuterBinDirInfo = provider(
    doc = "The outer configuration's bin directory path (without depending on XNU actions or sources).",
    fields = {"bin_dir": "ctx.bin_dir.path in the outer configuration"},
)

def _outer_bin_dir_impl(ctx):
    return [OuterBinDirInfo(bin_dir = ctx.bin_dir.path)]

outer_bin_dir = rule(
    implementation = _outer_bin_dir_impl,
    doc = "Reports ctx.bin_dir.path in the configuration it is analyzed in (used via outer_transition).",
)

KernelSdkInfo = provider(
    doc = "The kernel SDK's files and paths, as the kernel toolchain's flags name them.",
    fields = {
        "headers": "depset of files: XNU's object root's and SDK root's headers, each its own artifact (so .d files " +
                   "prune a compile's inputs to the headers it includes)",
        "obj_dir": "exec path of XNU's object root (kernel/xnu-<version>/obj: EXPORT_HDRS, <CONFIG>_ARM64_BCM2837/...)",
        "kernel_config": "XNU's kernel configuration these headers are for: DEVELOPMENT (//bazel:debug) or RELEASE " +
                         "(//bazel:release); the recipes' must match",
        "sdkroot_dir": "exec path of the kernel SDK root (Kernel.framework, usr/local/include, ...)",
        "objroot": "the object root's spelling in what the build ships (make's ios-obj in the kernel tree's build/)",
        "fakeroot": "the SDK root's spelling in what the build ships (the kernel tree's .cache/fakeroot)",
        "bin_dir": "the bin directory these were built in",
        "xnu_root": "exec path of the XNU source (kernel/xnu-<version>)",
        "tree": "where the kernel tree's sources are (kernel/rules/layout.bzl TREE_ROOT; \"\" = the repository root)",
        "package": "the package of the kernel's generated files (its build/ holds them)",
    },
)

def _sdk_paths_impl(ctx):
    version = ctx.attr._xnu_version[BuildSettingInfo].value
    kernel_config = "RELEASE" if ctx.attr._profile[BuildSettingInfo].value == "release" else "DEVELOPMENT"
    outer = ctx.attr._outer[0] if type(ctx.attr._outer) == "list" else ctx.attr._outer
    bin_dir = outer[OuterBinDirInfo].bin_dir
    package_dir = "kernel/xnu-" + version
    obj_dir = "{}/{}/obj".format(bin_dir, package_dir)
    sdkroot_dir = obj_dir + "/sdkroot"
    return [KernelSdkInfo(
        headers = depset(),
        obj_dir = obj_dir,
        kernel_config = kernel_config,
        sdkroot_dir = sdkroot_dir,
        objroot = "{}/{}/build/xnu/ios-obj".format(bin_dir, OLD_TREE),
        fakeroot = "{}/{}/.cache/fakeroot".format(bin_dir, OLD_TREE),
        bin_dir = bin_dir,
        xnu_root = package_dir,
        tree = TREE_ROOT,
        package = KERNEL_PACKAGE,
    )]

kernel_sdk_paths = rule(
    implementation = _sdk_paths_impl,
    doc = "Lightweight KernelSdkInfo (paths only, no XNU pass/source graph) for kernel_cc_toolchain_config.",
    attrs = {
        "_outer": attr.label(default = "//kernel:outer_bin_dir", providers = [OuterBinDirInfo], cfg = outer_transition),
        "_profile": attr.label(default = "//bazel:profile"),
        "_xnu_version": attr.label(default = "//kernel:xnu_version"),
        "_allowlist_function_transition": attr.label(default = "@bazel_tools//tools/allowlists/function_transition_allowlist"),
    },
    provides = [KernelSdkInfo],
)

def _outer_headers_impl(ctx):
    files = depset(transitive = [t[DefaultInfo].files for t in ctx.attr.srcs])
    return [
        DefaultInfo(files = files),
        CcInfo(compilation_context = cc_common.create_compilation_context(headers = files)),
    ]

outer_headers = rule(
    implementation = _outer_headers_impl,
    doc = "Generated headers (and .incbin inputs) built in the outer configuration, as CcInfo headers for kernel cc " +
          "targets: one build of each, at the path the earlier flows used.",
    attrs = {
        "srcs": attr.label_list(allow_files = True, cfg = outer_transition),
        "_allowlist_function_transition": attr.label(default = "@bazel_tools//tools/allowlists/function_transition_allowlist"),
    },
)
