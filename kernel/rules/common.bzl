"""Shared plumbing for the kernel rules: the tools (py_binary targets on the hermetic Python), the Xcode host input,
the path settings that keep sandbox paths out of the outputs."""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")

PY_TOOLCHAIN = "@rules_python//python:toolchain_type"

# Every action that runs an Xcode tool: macOS only, here or on a Mac remote worker with the same Xcode at the same path
# (the exec platform's "xcode" property; the action key includes @xcode//:identity).
XCODE_EXECUTION = {"requires-darwin": ""}

def python(ctx):
    runtime = ctx.toolchains[PY_TOOLCHAIN].py3_runtime
    return struct(interpreter = runtime.interpreter, files = runtime.files)

def setting(ctx, attr):
    return getattr(ctx.attr, attr)[BuildSettingInfo].value

def workspace_root(target):
    """`external/<canonical repo name>` of a target in an external repository ("" for the main repository)."""
    return target.label.workspace_root

XCODE_ATTRS = {
    "_xcode_env": attr.label(default = "@xcode//:xcode.env", allow_single_file = True),
    "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
}

PATH_ROOT_ATTR = {
    "_path_root": attr.label(default = "//kernel/rules:path_root"),
}

def run_tool(
        ctx,
        tool,
        arguments,
        inputs,
        outputs,
        mnemonic,
        progress,
        execution_requirements = None,
        env = None,
        xcode = True,
        tools = None,
        resource_set = None):
    """Runs an executable tool target (a py_binary).

    xcode = False for a tool that runs nothing of Xcode's: its action then takes no Xcode input and runs without one.
    """
    kwargs = {}
    if resource_set != None:
        kwargs["resource_set"] = resource_set
    ctx.actions.run(
        executable = tool[DefaultInfo].files_to_run,
        arguments = arguments,
        inputs = depset([ctx.file._xcode_env, ctx.file._xcode_identity], transitive = [inputs]) if xcode else inputs,
        tools = tools or [],
        outputs = outputs,
        mnemonic = mnemonic,
        progress_message = progress,
        execution_requirements = execution_requirements or (XCODE_EXECUTION if xcode else {}),
        env = env or {},
        **kwargs
    )
