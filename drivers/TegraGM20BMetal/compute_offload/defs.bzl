"""Metal shader compilation helpers for compute_offload."""

load("//gpu:metal.bzl", "embed_binary_header", "metal_library")

def amx_metallib(name, src, sdk, metal_flags, out_metallib, out_header):
    """Compile a .metal file to <name>_metallib and embed it in <name>_header."""
    metal_library(
        name = name + "_metallib",
        srcs = [src],
        copts = metal_flags,
        out = out_metallib,
        sdk = sdk,
    )
    embed_binary_header(
        name = name + "_header",
        out = out_header,
        src = ":" + name + "_metallib",
        symbol = "kSwitchAmxMetallib",
    )
    native.filegroup(
        name = name,
        srcs = [
            ":" + name + "_header",
            ":" + name + "_metallib",
        ],
    )
