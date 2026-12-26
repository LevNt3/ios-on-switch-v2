"""Assemble directrun, linkcheck, neutral_compute, libmock_iokit.dylib, and their metallibs into one directory."""

def _direct_runner_impl(ctx):
    out = ctx.actions.declare_directory(ctx.attr.name)
    entries = [
        ("directrun", ctx.file.directrun, "0755"),
        ("linkcheck", ctx.file.linkcheck, "0755"),
        ("neutral_compute", ctx.file.neutral_compute, "0755"),
        ("libmock_iokit.dylib", ctx.file.mock_iokit, "0755"),
        ("exec.metallib", ctx.file.exec_metallib, "0644"),
        ("linked-caller.metallib", ctx.file.linked_caller_metallib, "0644"),
        ("linked-callee.metallib", ctx.file.linked_callee_metallib, "0644"),
        ("neutral.metallib", ctx.file.neutral_metallib, "0644"),
        ("grouped-pointer.metallib", ctx.file.grouped_pointer_metallib, "0644"),
    ]
    args = ctx.actions.args()
    args.add(out.path)
    inputs = []
    for name, f, mode in entries:
        args.add(name)
        args.add(f)
        args.add(mode)
        inputs.append(f)
    ctx.actions.run_shell(
        command = """\
set -euo pipefail
out=$1
shift
mkdir -p "$out"
while [ "$#" -gt 0 ]; do
  name=$1; src=$2; mode=$3; shift 3
  cp -c "$src" "$out/$name" 2>/dev/null || cp "$src" "$out/$name"
  chmod "$mode" "$out/$name"
done
""",
        arguments = [args],
        inputs = inputs,
        outputs = [out],
        mnemonic = "DirectRunnerLayout",
        progress_message = "Laying out the direct compile's runner",
    )
    return [DefaultInfo(files = depset([out]), runfiles = ctx.runfiles([out]))]

direct_runner = rule(
    implementation = _direct_runner_impl,
    doc = "directrun, linkcheck, neutral_compute, libmock_iokit.dylib, and their metallibs as one directory.",
    attrs = {
        "directrun": attr.label(mandatory = True, allow_single_file = True),
        "linkcheck": attr.label(mandatory = True, allow_single_file = True),
        "neutral_compute": attr.label(mandatory = True, allow_single_file = True),
        "mock_iokit": attr.label(mandatory = True, allow_single_file = True),
        "exec_metallib": attr.label(mandatory = True, allow_single_file = True),
        "linked_caller_metallib": attr.label(mandatory = True, allow_single_file = True),
        "linked_callee_metallib": attr.label(mandatory = True, allow_single_file = True),
        "neutral_metallib": attr.label(mandatory = True, allow_single_file = True),
        "grouped_pointer_metallib": attr.label(mandatory = True, allow_single_file = True),
    },
)
