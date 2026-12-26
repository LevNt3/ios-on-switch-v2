"""Bare-metal AArch64 IRAM stub build rule for //tools/emu."""

load("@xcode//:defs.bzl", "DEVELOPER_DIR", "XCODE_TOOLCHAIN")

def _regwrite_bin_impl(ctx):
    obj = ctx.actions.declare_file(ctx.label.name + ".o")
    elf = ctx.actions.declare_file(ctx.label.name + ".elf")
    out = ctx.outputs.out
    ctx.actions.run(
        executable = XCODE_TOOLCHAIN + "/clang",
        arguments = ["--target=aarch64-none-elf", "-c", ctx.file.src.path, "-o", obj.path],
        inputs = [ctx.file.src, ctx.file._xcode_identity],
        outputs = [obj],
        env = {"DEVELOPER_DIR": DEVELOPER_DIR},
        mnemonic = "RegwriteAssemble",
        progress_message = "Assembling %s" % ctx.file.src.short_path,
        execution_requirements = {"requires-darwin": ""},
    )
    ctx.actions.run(
        executable = ctx.executable._lld,
        arguments = ["-Ttext=0x40010000", "-e", "_start", obj.path, "-o", elf.path],
        inputs = [obj],
        outputs = [elf],
        mnemonic = "RegwriteLink",
        progress_message = "Linking %s" % elf.short_path,
    )
    ctx.actions.run(
        executable = ctx.executable._objcopy,
        arguments = ["-O", "binary", elf.path, out.path],
        inputs = [elf],
        outputs = [out],
        mnemonic = "RegwriteObjcopy",
        progress_message = "Extracting %s" % out.short_path,
    )
    return [DefaultInfo(files = depset([out]))]

regwrite_bin = rule(
    implementation = _regwrite_bin_impl,
    attrs = {
        "src": attr.label(mandatory = True, allow_single_file = True),
        "out": attr.output(mandatory = True),
        "_lld": attr.label(default = "@llvm//:bin/ld.lld", allow_single_file = True, executable = True, cfg = "exec"),
        "_objcopy": attr.label(default = "@llvm//:bin/llvm-objcopy", allow_single_file = True, executable = True, cfg = "exec"),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)
