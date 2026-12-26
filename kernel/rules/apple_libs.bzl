"""Rules for Apple OSS components built alongside XNU: IOStorageFamily headers, corecrypto, and libpthread."""

load("@xcode//:defs.bzl", "MACOSX_SDK")
load(":common.bzl", "PATH_ROOT_ATTR", "XCODE_ATTRS", "run_tool", "setting", "workspace_root")

def _storage_abi_headers_impl(ctx):
    root = workspace_root(ctx.attr.source)
    outs = []
    for f in ctx.files.source:
        if f.extension == "h" and f.dirname == root:
            out = ctx.actions.declare_file(ctx.attr.out_dir + "/IOKit/storage/" + f.basename)
            ctx.actions.symlink(output = out, target_file = f)
            outs.append(out)
    tc = ctx.actions.declare_symlink(ctx.attr.out_dir + "/TargetConditionals.h")
    ctx.actions.symlink(output = tc, target_path = MACOSX_SDK + "/usr/include/TargetConditionals.h")
    outs.append(tc)
    return [DefaultInfo(files = depset(outs))]

storage_abi_headers = rule(
    implementation = _storage_abi_headers_impl,
    doc = "Zero-spawn symlinks for IOStorageFamily headers (IOKit/storage/*.h) and macOS SDK TargetConditionals.h.",
    attrs = {
        "out_dir": attr.string(default = "build/storage-abi/include"),
        "source": attr.label(mandatory = True, allow_files = True),
    },
)

def _corecrypto_resources(_os_name, _inputs_size):
    return {"cpu": 4}

def _kernel_corecrypto_impl(ctx):
    plain_symbols = ctx.actions.declare_file(ctx.attr.out_archive + ".plain-symbols.json")
    out_archive = ctx.actions.declare_file(ctx.attr.out_archive)
    out_header = ctx.actions.declare_file(ctx.attr.out_header)
    source_root = workspace_root(ctx.attr.source)
    path_root = setting(ctx, "_path_root")

    # Pass 1 depends only on the kernel headers and @corecrypto (not XNU's symbol list), so it compiles in
    # parallel with XNU and stays cached when XNU symbols change.
    run_tool(
        ctx,
        ctx.attr._tool,
        [
            "--xcode-env=" + ctx.file._xcode_env.path,
            "--source=" + source_root,
            "--sdkroot=" + ctx.file.sdkroot.path,
            "--path-root=" + path_root,
            "--jobs=4",
            "--pass1-symbols=" + plain_symbols.path,
        ],
        depset([ctx.file.sdkroot] + ctx.files.source),
        [plain_symbols],
        "KernelCorecryptoPlain",
        "Compiling corecrypto 2023 (plain pass, symbol discovery)",
        resource_set = _corecrypto_resources,
    )
    run_tool(
        ctx,
        ctx.attr._tool,
        [
            "--xcode-env=" + ctx.file._xcode_env.path,
            "--source=" + source_root,
            "--sdkroot=" + ctx.file.sdkroot.path,
            "--kernel-names=" + ctx.file.kernel_names.path,
            "--plain-symbols=" + plain_symbols.path,
            "--out=" + out_archive.path,
            "--namespace-header=" + out_header.path,
            "--path-root=" + path_root,
            "--jobs=4",
        ],
        depset([ctx.file.sdkroot, ctx.file.kernel_names, plain_symbols] + ctx.files.source),
        [out_archive, out_header],
        "KernelCorecrypto",
        "Compiling corecrypto 2023 for the kernel (namespaced)",
        resource_set = _corecrypto_resources,
    )
    return [DefaultInfo(files = depset([out_archive, out_header]))]

kernel_corecrypto = rule(
    implementation = _kernel_corecrypto_impl,
    doc = "Namespaced corecrypto kernel archive, split into XNU-independent Pass 1 and symbol-namespaced Pass 2.",
    attrs = XCODE_ATTRS | PATH_ROOT_ATTR | {
        "kernel_names": attr.label(mandatory = True, allow_single_file = True),
        "out_archive": attr.string(mandatory = True),
        "out_header": attr.string(mandatory = True),
        "sdkroot": attr.label(mandatory = True, allow_single_file = True),
        "source": attr.label(mandatory = True, allow_files = True),
        "_tool": attr.label(default = "//tools/kernel:corecrypto", executable = True, cfg = "exec"),
    },
)

def _kernel_libpthread_impl(ctx):
    out_archive = ctx.actions.declare_file(ctx.attr.out_archive)
    out_bootstrap = ctx.actions.declare_file(ctx.attr.out_bootstrap)
    run_tool(
        ctx,
        ctx.attr._tool,
        [
            "--xcode-env=" + ctx.file._xcode_env.path,
            "--source=" + workspace_root(ctx.attr.source),
            "--sdkroot=" + ctx.file.sdkroot.path,
            "--kernel-names=" + ctx.file.kernel_names.path,
            "--bootstrap=" + ctx.file.bootstrap.path,
            "--out=" + out_archive.path,
            "--bootstrap-out=" + out_bootstrap.path,
            "--path-root=" + setting(ctx, "_path_root"),
            "--bin-dir=" + ctx.bin_dir.path,
            "--config=" + ctx.attr.config,
        ],
        depset([ctx.file.sdkroot, ctx.file.bootstrap, ctx.file.kernel_names] + ctx.files.source),
        [out_archive, out_bootstrap],
        "KernelLibpthread",
        "Compiling libpthread-519.120.4's kernel component",
    )
    return [DefaultInfo(files = depset([out_archive, out_bootstrap]))]

kernel_libpthread = rule(
    implementation = _kernel_libpthread_impl,
    doc = "libpthread_kernel.a and source_pthread_bootstrap.o compiled against the selected XNU SDK.",
    attrs = XCODE_ATTRS | PATH_ROOT_ATTR | {
        "bootstrap": attr.label(mandatory = True, allow_single_file = True),
        "config": attr.string(default = "DEVELOPMENT", values = ["DEVELOPMENT", "RELEASE"]),
        "kernel_names": attr.label(mandatory = True, allow_single_file = True),
        "out_archive": attr.string(mandatory = True),
        "out_bootstrap": attr.string(mandatory = True),
        "sdkroot": attr.label(mandatory = True, allow_single_file = True),
        "source": attr.label(mandatory = True, allow_files = True),
        "_tool": attr.label(default = "//tools/kernel:libpthread", executable = True, cfg = "exec"),
    },
)
