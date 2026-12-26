def _metal_abi_header_impl(ctx):
    ctx.actions.run(
        executable = ctx.executable._gen,
        arguments = [ctx.file.src.path, ctx.outputs.out.path],
        inputs = [ctx.file.src],
        outputs = [ctx.outputs.out],
        mnemonic = "MetalABIHeader",
        progress_message = "Generating MetalABI.h for {}".format(ctx.file.src.basename),
    )
    return [DefaultInfo(files = depset([ctx.outputs.out]))]

metal_abi_header = rule(
    implementation = _metal_abi_header_impl,
    attrs = {
        "src": attr.label(mandatory = True, allow_single_file = [".json"]),
        "out": attr.output(mandatory = True),
        "_gen": attr.label(default = ":gen", executable = True, cfg = "exec"),
    },
)
