"""Build the BCM4356A3 Cortex-M3 Bluetooth firmware island and its QEMU CPU test ELF."""

load("//bazel/platforms:transitions.bzl", "firmware_transition")

_TOOLCHAIN_ATTRS = {
    "_gcc": attr.label(
        default = "@arm_none_eabi//:bin/arm-none-eabi-gcc",
        executable = True,
        allow_single_file = True,
        cfg = "exec",
    ),
    "_objcopy": attr.label(
        default = "@arm_none_eabi//:bin/arm-none-eabi-objcopy",
        executable = True,
        allow_single_file = True,
        cfg = "exec",
    ),
    "_toolchain": attr.label(
        default = "@arm_none_eabi//:all",
        cfg = "exec",
    ),
    "_allowlist_function_transition": attr.label(
        default = "@bazel_tools//tools/allowlists/function_transition_allowlist",
    ),
}

_COMMON_CFLAGS = [
    "-mcpu=cortex-m3",
    "-mthumb",
    "-mfloat-abi=soft",
    "-Os",
    "-std=c11",
    "-ffreestanding",
    "-fno-builtin",
    "-fno-tree-loop-distribute-patterns",
    "-fno-stack-protector",
    "-fno-unwind-tables",
    "-fno-asynchronous-unwind-tables",
    "-ffunction-sections",
    "-fdata-sections",
    "-nostdlib",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-Wconversion",
    "-Wsign-conversion",
]

_COMMON_ASMFLAGS = [
    "-mcpu=cortex-m3",
    "-mthumb",
    "-mfloat-abi=soft",
    "-ffreestanding",
    "-nostdlib",
    "-Wall",
    "-Wextra",
    "-Werror",
]

def _compile_objs(ctx, c_flags, asm_flags, srcs, hdrs):
    objs = []
    for idx, src in enumerate(srcs):
        obj = ctx.actions.declare_file("{}_objs/{}_{}.o".format(ctx.label.name, idx, src.basename.rsplit(".", 1)[0]))
        args = ctx.actions.args()
        args.add_all(asm_flags if src.extension == "S" else c_flags)
        args.add("-c", src)
        args.add("-o", obj)
        ctx.actions.run(
            executable = ctx.executable._gcc,
            arguments = [args],
            inputs = [src] + hdrs,
            tools = ctx.files._toolchain,
            outputs = [obj],
            mnemonic = "BtM3Compile",
            progress_message = "Compiling " + src.short_path,
            env = {"PATH": "/usr/bin:/bin"},
        )
        objs.append(obj)
    return objs

def _link(ctx, elf, flags, objs, inputs):
    args = ctx.actions.args()
    args.add_all(flags)
    args.add_all(objs)
    args.add("-o", elf)
    ctx.actions.run(
        executable = ctx.executable._gcc,
        arguments = [args],
        inputs = inputs,
        tools = ctx.files._toolchain,
        outputs = [elf],
        mnemonic = "BtM3Link",
        env = {"PATH": "/usr/bin:/bin"},
    )

def _payload_build_impl(ctx):
    c_flags = _COMMON_CFLAGS + ["-flto"]
    objs = _compile_objs(ctx, c_flags, _COMMON_ASMFLAGS, ctx.files.srcs, ctx.files.hdrs)

    elf = ctx.actions.declare_file(ctx.label.name + ".elf")
    link_flags = _COMMON_CFLAGS + [
        "-flto",
        "-flto-partition=one",
        "-Wl,--build-id=none,--gc-sections,--fatal-warnings,--no-warn-rwx-segments",
        "-Wl,--undefined=switch_bt_early_init",
        "-Wl,--undefined=switch_bt_fw_config",
        "-T",
        ctx.file.link_script.path,
    ]
    _link(ctx, elf, link_flags, objs, objs + [ctx.file.link_script])

    binary = ctx.actions.declare_file(ctx.label.name + ".bin")
    ctx.actions.run(
        executable = ctx.executable._objcopy,
        arguments = ["-O", "binary", elf.path, binary.path],
        inputs = [elf],
        tools = ctx.files._toolchain,
        outputs = [binary],
        mnemonic = "BtM3Objcopy",
    )

    header = ctx.actions.declare_file(ctx.attr.header_name)
    ctx.actions.run(
        executable = ctx.executable._header,
        arguments = [elf.path, binary.path, header.path],
        inputs = [elf, binary],
        outputs = [header],
        mnemonic = "BtM3Header",
    )

    return [
        DefaultInfo(files = depset([header])),
        OutputGroupInfo(elf = depset([elf]), binary = depset([binary])),
    ]

_switch_bt_fw_payload_build = rule(
    implementation = _payload_build_impl,
    cfg = firmware_transition,
    attrs = _TOOLCHAIN_ATTRS | {
        "srcs": attr.label_list(allow_files = [".c", ".S"], mandatory = True),
        "hdrs": attr.label_list(allow_files = [".h"]),
        "link_script": attr.label(allow_single_file = True, mandatory = True),
        "header_name": attr.string(mandatory = True),
        "_header": attr.label(default = ":payload_header", executable = True, cfg = "exec"),
    },
)

def _payload_export_impl(ctx):
    built_header = ctx.attr.built[DefaultInfo].files.to_list()[0]
    ctx.actions.symlink(output = ctx.outputs.header, target_file = built_header)
    groups = ctx.attr.built[OutputGroupInfo]
    elf = ctx.actions.declare_file(ctx.label.name + ".elf")
    binary = ctx.actions.declare_file(ctx.label.name + ".bin")
    ctx.actions.symlink(output = elf, target_file = groups.elf.to_list()[0])
    ctx.actions.symlink(output = binary, target_file = groups.binary.to_list()[0])
    return [
        DefaultInfo(files = depset([ctx.outputs.header])),
        OutputGroupInfo(elf = depset([elf]), binary = depset([binary])),
    ]

_switch_bt_fw_payload_export = rule(
    implementation = _payload_export_impl,
    attrs = {
        "built": attr.label(mandatory = True),
        "header": attr.output(mandatory = True),
    },
)

def switch_bt_fw_payload(name, header, **kwargs):
    visibility = kwargs.pop("visibility", None)
    tags = kwargs.pop("tags", None)
    _switch_bt_fw_payload_build(
        name = name + "_built",
        header_name = name + "_built.h",
        tags = tags,
        visibility = ["//visibility:private"],
        **kwargs
    )
    _switch_bt_fw_payload_export(
        name = name,
        built = ":" + name + "_built",
        header = header,
        tags = tags,
        visibility = visibility,
    )

def _test_image_impl(ctx):
    c_flags = _COMMON_CFLAGS + ["-DSWITCH_BT_FW_TEST=1"]
    asm_flags = _COMMON_ASMFLAGS + ["-DSWITCH_BT_FW_TEST=1"]
    objs = _compile_objs(ctx, c_flags, asm_flags, ctx.files.srcs, ctx.files.hdrs)

    elf = ctx.actions.declare_file(ctx.label.name + ".elf")
    link_flags = _COMMON_CFLAGS + [
        "-Wl,--build-id=none,--gc-sections,--fatal-warnings,--no-warn-rwx-segments",
        "-T",
        ctx.file.link_script.path,
    ]
    _link(ctx, elf, link_flags, objs, objs + [ctx.file.link_script])
    return [DefaultInfo(files = depset([elf]))]

switch_bt_fw_test_image = rule(
    implementation = _test_image_impl,
    cfg = firmware_transition,
    attrs = _TOOLCHAIN_ATTRS | {
        "srcs": attr.label_list(allow_files = [".c", ".S"], mandatory = True),
        "hdrs": attr.label_list(allow_files = [".h"]),
        "link_script": attr.label(allow_single_file = True, mandatory = True),
    },
)
