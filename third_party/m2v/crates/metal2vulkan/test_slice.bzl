"""Run a slice of one compiled rust_test binary as its own Bazel test target."""

def _rust_test_slice_impl(ctx):
    binary = ctx.executable.binary
    launcher = ctx.actions.declare_file(ctx.label.name + ".sh")
    ctx.actions.write(
        output = launcher,
        content = "#!/bin/sh\nexec \"{}\" \"$@\"\n".format(binary.short_path),
        is_executable = True,
    )
    env = {k: ctx.expand_location(v, ctx.attr.data) for k, v in ctx.attr.env.items()}
    runfiles = ctx.runfiles(files = [binary] + ctx.files.data).merge_all(
        [ctx.attr.binary[DefaultInfo].default_runfiles] + [d[DefaultInfo].default_runfiles for d in ctx.attr.data],
    )
    return [
        DefaultInfo(executable = launcher, runfiles = runfiles),
        testing.TestEnvironment(env),
    ]

rust_slice_test = rule(
    implementation = _rust_test_slice_impl,
    test = True,
    attrs = {
        "binary": attr.label(mandatory = True, executable = True, cfg = "target"),
        "data": attr.label_list(allow_files = True),
        "env": attr.string_dict(),
    },
)
