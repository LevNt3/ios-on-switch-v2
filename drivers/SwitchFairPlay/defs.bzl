load("//kernel/rules:common.bzl", "XCODE_ATTRS", "run_tool")

def _fairplay_dylib_impl(ctx):
    out = ctx.actions.declare_file(ctx.attr.out)
    args = [
        ctx.file.src.path,
        out.path,
        "--install-name",
        ctx.attr.install_name,
        "--shim-dylib",
        ctx.attr.shim,
        "--platform",
        "ios",
        "--sha256",
        ctx.attr.sha256,
        "--codesign",
        "--sign-identifier",
        ctx.attr.sign_identifier,
    ]
    ctx.actions.run(
        executable = ctx.executable._converter,
        arguments = args,
        inputs = [ctx.file.src],
        outputs = [out],
        mnemonic = "FairPlayELF",
        progress_message = "Converting " + ctx.attr.out,
        execution_requirements = {"requires-darwin": "1"},
    )
    return [DefaultInfo(files = depset([out]))]

_fairplay_dylib = rule(
    implementation = _fairplay_dylib_impl,
    attrs = {
        "src": attr.label(allow_single_file = [".so"], mandatory = True),
        "out": attr.string(mandatory = True),
        "install_name": attr.string(mandatory = True),
        "shim": attr.string(mandatory = True),
        "sha256": attr.string(mandatory = True),
        "sign_identifier": attr.string(mandatory = True),
        "_converter": attr.label(
            default = "//drivers/SwitchFairPlay:elf2macho",
            executable = True,
            cfg = "exec",
        ),
    },
    toolchains = ["@rules_python//python:toolchain_type"],
)

def fairplay_dylib(name, **kwargs):
    _fairplay_dylib(name = name, **kwargs)

def _modern_adi_transition_impl(settings, attr):
    return {"//command_line_option:platforms": ["//bazel/platforms:ios_arm64"]}

modern_adi_transition = transition(
    implementation = _modern_adi_transition_impl,
    inputs = [],
    outputs = ["//command_line_option:platforms"],
)

def _modern_adi_impl(ctx):
    source = ctx.file.backend
    out = ctx.actions.declare_file(ctx.attr.out)
    args = ["--xcode-env", ctx.file._xcode_env.path, "--out", out.path]
    inputs = [source]
    if ctx.attr.sign_identifier:
        args += ["--sign-identifier", ctx.attr.sign_identifier]
    if ctx.file.entitlements:
        args += ["--entitlements", ctx.file.entitlements.path]
        inputs.append(ctx.file.entitlements)
    run_tool(
        ctx,
        ctx.attr._ios_sign,
        args + [source.path],
        depset(inputs),
        [out],
        "ModernADI",
        "Signing the ModernADI helper",
    )
    return [DefaultInfo(files = depset([out]))]

modern_adi = rule(
    implementation = _modern_adi_impl,
    attrs = XCODE_ATTRS | {
        "backend": attr.label(allow_single_file = True, cfg = modern_adi_transition, mandatory = True),
        "entitlements": attr.label(allow_single_file = True),
        "out": attr.string(mandatory = True),
        "sign_identifier": attr.string(),
        "_ios_sign": attr.label(default = "//tools/kernel:ios_sign", executable = True, cfg = "exec"),
    },
    cfg = modern_adi_transition,
)
