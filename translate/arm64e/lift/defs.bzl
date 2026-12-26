"""Hermetic, Bazel-cached ARM64e -> LLVM IR -> Cortex-A57 lifting rules."""

load("//translate/arm64e/native:defs.bzl", "a64x_dsc_splice", "a64x_dsc_splice_bundle", "a64x_exec_proxy")

_ENV = {
    "LANG": "C",
    "LC_ALL": "C",
    "TZ": "UTC",
}

_LIFT_COMPILE_CMD = """\
set -e
"$1" --spec "$2" --out "$3"
"$4" -passes="default<O3>" -mcpu=cortex-a57 -mattr=-lse,-fullfp16,-pauth "$3" -o "$5"
"$6" -mtriple=arm64-apple-ios17.0 -mcpu=cortex-a57 -mattr=-lse,-fullfp16,-pauth -O3 -filetype=obj "$5" -o "$7"
"""

def _a64x_llvm_lift_impl(ctx):
    spec = ctx.file.spec
    base = ctx.attr.lift_name or ctx.label.name
    ll = ctx.actions.declare_file(base + ".ll")
    opt_bc = ctx.actions.declare_file(base + ".opt.bc")
    obj = ctx.actions.declare_file(base + ".o")

    args = ctx.actions.args()
    args.add(ctx.executable._lifter)
    args.add(spec)
    args.add(ll)
    args.add(ctx.executable._opt)
    args.add(opt_bc)
    args.add(ctx.executable._llc)
    args.add(obj)

    ctx.actions.run_shell(
        command = _LIFT_COMPILE_CMD,
        arguments = [args],
        inputs = [spec],
        tools = [ctx.executable._lifter, ctx.executable._opt, ctx.executable._llc],
        outputs = [ll, opt_bc, obj],
        env = _ENV,
        mnemonic = "A64LiftCompile",
        progress_message = "Lifting and compiling ARM64e function %{input}",
    )

    return [
        DefaultInfo(files = depset([obj])),
        OutputGroupInfo(
            ll = depset([ll]),
            opt_bc = depset([opt_bc]),
            obj = depset([obj]),
        ),
    ]

_a64x_llvm_lift = rule(
    implementation = _a64x_llvm_lift_impl,
    doc = "Lift one pinned ARM64e function spec to SSA LLVM IR, optimize with opt -O3, and emit a Cortex-A57 Mach-O .o.",
    attrs = {
        "lift_name": attr.string(),
        "spec": attr.label(mandatory = True, allow_single_file = [".lift"]),
        "_lifter": attr.label(default = "//translate/arm64e/lift:a64lift", executable = True, cfg = "exec"),
        "_opt": attr.label(default = "@llvm//:bin/opt", allow_single_file = True, executable = True, cfg = "exec"),
        "_llc": attr.label(default = "@llvm//:bin/llc", allow_single_file = True, executable = True, cfg = "exec"),
    },
)

def a64x_llvm_lift(name, visibility = None, **kwargs):
    """Lift and compile one pinned ARM64e function spec in the canonical exec configuration."""
    impl_name = name + "_exec"
    _a64x_llvm_lift(
        name = impl_name,
        lift_name = name,
        visibility = ["//visibility:private"],
        **kwargs
    )
    a64x_exec_proxy(
        name = name,
        actual = ":" + impl_name,
        visibility = visibility,
    )

def a64x_llvm_lift_unit(name, functions):
    """Lift a group of same-region functions into one a64x_dsc_splice unit.

    Args:
        name: Splice unit name.
        functions: List of dicts with keys: name, spec, dylib, va, stock_word, obj_sym.
    """
    objs = []
    entries = []
    for fn in functions:
        lift_name = name + "_" + fn["name"]
        a64x_llvm_lift(
            name = lift_name,
            spec = fn["spec"],
        )
        objs.append(":" + lift_name)
        entries.append("{} - {} {} {}".format(
            fn["dylib"],
            fn["va"],
            fn["stock_word"],
            fn["obj_sym"],
        ))

    a64x_dsc_splice(
        name = name,
        extra_objs = objs,
        entries = entries,
    )

def a64x_llvm_lift_bundle(name, unit_groups):
    """Build per-framework lifted splice units and merge them into one .a64xsplice bundle.

    Args:
        name: Output bundle target name.
        unit_groups: Dict mapping unit_name -> list of function descriptors.
    """
    unit_labels = []
    for unit_name in sorted(unit_groups.keys()):
        a64x_llvm_lift_unit(
            name = unit_name,
            functions = unit_groups[unit_name],
        )
        unit_labels.append(":" + unit_name)

    a64x_dsc_splice_bundle(
        name = name,
        units = unit_labels,
    )
