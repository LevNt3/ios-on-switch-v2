"""nvk_rust_sysroot: Rust 1.96.1 sysroot and rules_rust toolchains for Mesa/NVK.

No loads: keeps the 680 MB repository contents cache key independent of gpu/deps.bzl and repos.bzl edits.
"""

_RUST_DIST = "https://static.rust-lang.org/dist/2026-06-30/"

# (archive, component directory inside it, sha256): channel-rust-1.96.1.toml's xz_hash values.
RUST_COMPONENTS = [
    ("rustc-1.96.1-aarch64-apple-darwin", "rustc", "9b548f0665f85f3c7fd45165611e3dea79f048c69d163be193986310d204fc2c"),
    ("cargo-1.96.1-aarch64-apple-darwin", "cargo", "2f43d75e9ad3febae5022c6f295cf93b74131cfdb1293a83e291f878ea9585a0"),
    ("rust-std-1.96.1-aarch64-apple-darwin", "rust-std-aarch64-apple-darwin", "0d433a74c303febc915f8fa1091ef166445706461d0c96984ecb7303aa8208f5"),
    ("rust-std-1.96.1-aarch64-apple-ios", "rust-std-aarch64-apple-ios", "2e37eef9c15ed9d73c6967965183d119609bf621c2394f71e3344428a0cb4742"),
    ("rust-src-1.96.1", "rust-src", "b343b6553bc772225f6a2b5be5055017f29794dcf4e08020366b27a0a40fc1c2"),
    # Mesa's generators and bindgen format the Rust they write with it; the format reaches the binary through
    # panic locations (line numbers), so it is part of the toolchain.
    ("rustfmt-1.96.1-aarch64-apple-darwin", "rustfmt-preview", "ed0cc9d72c04e7c3c4b7a82ab7f1ce5e33132017d062d8f9be6adf6472e8f165"),
]

_ALL_FILES = """\
package(default_visibility = ["//visibility:public"])

filegroup(
    name = "all",
    srcs = glob(["**"], exclude = ["BUILD.bazel", "REPO.bazel", "WORKSPACE", "WORKSPACE.bazel"]),
)
"""

# Rust 1.96.1 as rules_rust toolchains, chosen where //bazel/rust:toolchain_version is 1.96.1 (NVK's Rust, through
# third_party/mesa/bazel/defs.bzl's mesa_platform). Built here rather than by rules_rust's own repository_set because
# the standard library's sources (rust-src) must be in the sysroot rustc is given: with them rustc names the std code
# it instantiates in NAK by its real path (lib/rustlib/src/rust/library/...), which --remap-path-prefix spells as the
# rustup path main's dylib carries; without them those panic locations read /rustc/<commit>/library/....
_RUST_TOOLCHAINS = """
load("@rules_rust//rust:toolchain.bzl", "rust_stdlib_filegroup", "rust_toolchain")

exports_files(["bin/rustc", "bin/cargo", "bin/rustfmt", "bin/rustdoc"])

# rustfmt (the wrapper, the real one and its empty config) and the compiler libraries it loads (@rpath ../lib).
filegroup(
    name = "rustfmt",
    srcs = ["bin/rustfmt", "bin/rustfmt-real", "rustfmt.toml"] + glob(["lib/*.dylib"]),
)

filegroup(
    name = "rustc_lib",
    srcs = glob([
        "lib/*.dylib*",
        "lib/rustlib/aarch64-apple-darwin/codegen-backends/*.dylib",
        "lib/rustlib/aarch64-apple-darwin/lib/*.dylib*",
        "lib/rustlib/aarch64-apple-darwin/lib/*.rmeta",
    ], allow_empty = True),
)

filegroup(
    name = "cargo_host_toolchain",
    srcs = [
        "bin/cargo",
        "bin/rustc",
        ":rustc_lib",
    ] + glob([
        "lib/rustlib/aarch64-apple-darwin/**",
    ], allow_empty = True),
)

[rust_stdlib_filegroup(
    name = "rust_std-" + triple,
    srcs = glob([
        "lib/rustlib/{}/lib/*.rlib".format(triple),
        "lib/rustlib/{}/lib/*.rmeta".format(triple),
        "lib/rustlib/{}/lib/*.dylib*".format(triple),
        "lib/rustlib/{}/lib/*.a".format(triple),
        "lib/rustlib/{}/lib/self-contained/**".format(triple),
        "lib/rustlib/src/rust/**",
    ], allow_empty = True),
) for triple in ("aarch64-apple-darwin", "aarch64-apple-ios")]

[rust_toolchain(
    name = "rust_toolchain-" + triple,
    binary_ext = "",
    cargo = "bin/cargo",
    default_edition = "2021",
    dylib_ext = ".dylib",
    exec_triple = "aarch64-apple-darwin",
    rust_doc = "bin/rustdoc",
    rust_std = ":rust_std-" + triple,
    rustc = "bin/rustc",
    rustc_lib = ":rustc_lib",
    rustfmt = "bin/rustfmt",
    staticlib_ext = ".a",
    stdlib_linkflags = ["-lSystem", "-lresolv"],
    target_triple = triple,
    version = "1.96.1",
) for triple in ("aarch64-apple-darwin", "aarch64-apple-ios")]

[toolchain(
    name = "rust-" + triple,
    exec_compatible_with = ["@platforms//cpu:aarch64", "@platforms//os:osx"],
    target_compatible_with = ["@platforms//cpu:aarch64", os],
    target_settings = ["@@//bazel/rust:toolchain_1.96.1"],
    toolchain = ":rust_toolchain-" + triple,
    toolchain_type = "@rules_rust//rust:toolchain",
) for triple, os in (("aarch64-apple-darwin", "@platforms//os:osx"), ("aarch64-apple-ios", "@platforms//os:ios"))]
"""

# rustfmt takes the first rustfmt.toml above its working directory. In a sandbox that is wherever the output base lives:
# one below this checkout found its rustfmt.toml (max_width 120), so the generated Rust NAK compiles, the panic line
# numbers in NVK, and with them NVK's LC_UUID and pipeline cache UUID (every seed record's identity) depended on where
# the output base was. Every Mesa generator now formats with the defaults, as an output base outside the tree did.
_RUSTFMT_WRAPPER = """#!/bin/sh
here=$(dirname "$0")
exec "$here/rustfmt-real" --config-path "$here/../rustfmt.toml" "$@"
"""

def _rust_sysroot_impl(rctx):
    pending = []
    for archive, component, sha256 in RUST_COMPONENTS:
        tmp = "_downloads/{}.tar.xz".format(archive)
        token = rctx.download(
            url = _RUST_DIST + archive + ".tar.xz",
            output = tmp,
            sha256 = sha256,
            block = False,
        )
        pending.append((token, tmp, archive + "/" + component))
    for token, tmp, strip in pending:
        token.wait()
        rctx.extract(archive = tmp, stripPrefix = strip)
    rctx.delete("_downloads")
    rctx.rename("bin/rustfmt", "bin/rustfmt-real")
    rctx.file("bin/rustfmt", _RUSTFMT_WRAPPER, executable = True)
    rctx.file("rustfmt.toml", "")
    rctx.file("BUILD.bazel", _ALL_FILES + _RUST_TOOLCHAINS)
    return rctx.repo_metadata(reproducible = True)

nvk_rust_sysroot = repository_rule(implementation = _rust_sysroot_impl)
