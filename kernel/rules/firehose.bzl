"""XNU's libfirehose_kernel.a and firehose_buffer_private.h, built from libdispatch with xcodebuild.

The SDK root itself is kernel/xnu-<version>:sdkroot (kernel/rules/xnu.bzl), one directory of it the tree's fakeroot_headers."""

load(":common.bzl", "PATH_ROOT_ATTR", "XCODE_ATTRS", "run_tool", "setting", "workspace_root")

def _xnu_dir(target):
    """The XNU tree's exec path: a vendored tree's package (kernel/xnu-<version>), or an external repository's root."""
    return target.label.workspace_root or target.label.package

def _kernel_firehose_impl(ctx):
    out_lib = ctx.actions.declare_file(ctx.attr.out + "/usr/local/lib/kernel/libfirehose_kernel.a")
    out_header = ctx.actions.declare_file(ctx.attr.out + "/usr/local/include/kernel/os/firehose_buffer_private.h")
    log = ctx.actions.declare_file(ctx.attr.out + ".log")
    sdkroot = ctx.file.sdkroot
    run_tool(
        ctx,
        ctx.attr._firehose,
        [
            "--xcode-env",
            ctx.file._xcode_env.path,
            "--libdispatch",
            workspace_root(ctx.attr.libdispatch),
            "--xnu",
            _xnu_dir(ctx.attr.xnu),
            "--sdkroot",
            sdkroot.path,
            "--out-lib",
            out_lib.path,
            "--out-header",
            out_header.path,
            "--log",
            log.path,
            "--path-root",
            setting(ctx, "_path_root"),
        ],
        depset([sdkroot] + ctx.files.libdispatch + ctx.files.xnu),
        [out_lib, out_header, log],
        "KernelFirehose",
        "Building libfirehose_kernel.a (xcodebuild)",
    )
    return [
        DefaultInfo(files = depset([out_lib, out_header])),
        OutputGroupInfo(lib = depset([out_lib]), header = depset([out_header])),
    ]

kernel_firehose = rule(
    implementation = _kernel_firehose_impl,
    doc = "libfirehose_kernel.a and firehose_buffer_private.h built against the kernel SDK root.",
    attrs = XCODE_ATTRS | PATH_ROOT_ATTR | {
        "out": attr.string(default = ".cache/fakeroot"),
        "sdkroot": attr.label(mandatory = True, allow_single_file = True),
        "xnu": attr.label(mandatory = True),
        "libdispatch": attr.label(default = "@libdispatch//:all"),
        "_firehose": attr.label(default = "//tools/kernel:firehose", executable = True, cfg = "exec"),
    },
)
