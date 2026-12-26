"""The tools Mesa's NVK build runs that are not Mesa (the `mesa_tools` module extension in MODULE.bazel), each pinned by
sha256. Mesa itself is vendored (third_party/mesa), as are the crates of its meson wraps (third_party/mesa/subprojects).

@nvk_rust        Rust 1.96.1 (the rustc NVK has been built with, commit 31fca3adb): rustc, cargo, rustfmt, rust-std for
                 aarch64-apple-darwin and aarch64-apple-ios, rust-src, merged into one sysroot, and rules_rust toolchains
                 over it for //bazel/rust:toolchain_version = 1.96.1 (MODULE.bazel registers them).
@nvk_bindgen_src / @nvk_cbindgen_src  bindgen-cli 0.73.2 and cbindgen 0.29.4 from crates.io, with every crate of
                 their own Cargo.lock vendored (built by //third_party/mesa/bazel:bindgen and :cbindgen).
"""

load("//gpu:deps.bzl", "lock_packages")
load(":rust_repo.bzl", "nvk_rust_sysroot")

CARGO_TOOLS = {
    "nvk_bindgen_src": ("bindgen-cli", "0.73.2", "5622e043625b6d1f32c84f53699690a44d1419e657879de26eb252699f5ebb7c"),
    "nvk_cbindgen_src": ("cbindgen", "0.29.4", "2ecb53484c9c167ba674026b656d8a27d7657a58e6066aa902bfb1a4aa00ae20"),
}

_ALL_FILES = """\
package(default_visibility = ["//visibility:public"])

filegroup(
    name = "all",
    srcs = glob(["**"], exclude = ["BUILD.bazel", "REPO.bazel", "WORKSPACE", "WORKSPACE.bazel"]),
)
"""

def _cargo_tool_source_impl(rctx):
    crate, version, sha256 = rctx.attr.crate, rctx.attr.version, rctx.attr.sha256
    rctx.download_and_extract(
        url = "https://static.crates.io/crates/{}/{}-{}.crate".format(crate, crate, version),
        sha256 = sha256,
        stripPrefix = "{}-{}".format(crate, version),
        output = "src",
        type = "tar.gz",
    )
    pending = []
    for package in lock_packages(rctx.read("src/Cargo.lock")):
        if package.get("source", "") != "registry+https://github.com/rust-lang/crates.io-index":
            continue
        name, pkg_version, checksum = package["name"], package["version"], package["checksum"]
        tmp = "_downloads/{}-{}.tar.gz".format(name, pkg_version)
        token = rctx.download(
            url = "https://static.crates.io/crates/{}/{}-{}.crate".format(name, name, pkg_version),
            output = tmp,
            sha256 = checksum,
            block = False,
        )
        pending.append((token, tmp, name, pkg_version, checksum))
    for token, tmp, name, pkg_version, checksum in pending:
        token.wait()
        directory = "vendor/{}-{}".format(name, pkg_version)
        rctx.extract(
            archive = tmp,
            stripPrefix = "{}-{}".format(name, pkg_version),
            output = directory,
        )
        rctx.file(directory + "/.cargo-checksum.json", json.encode({"files": {}, "package": checksum}))
    rctx.delete("_downloads")
    rctx.file("BUILD.bazel", _ALL_FILES + """
# {crate} {version} and the {count} crates of its Cargo.lock.
exports_files(["src/Cargo.toml"])
""".format(crate = crate, version = version, count = len(pending)))

    # Pinned downloads only: the repository contents cache shares this across output bases and worktrees.
    return rctx.repo_metadata(reproducible = True)

cargo_tool_source = repository_rule(
    implementation = _cargo_tool_source_impl,
    attrs = {
        "crate": attr.string(mandatory = True),
        "sha256": attr.string(mandatory = True),
        "version": attr.string(mandatory = True),
    },
)

def _mesa_tools_impl(module_ctx):
    nvk_rust_sysroot(name = "nvk_rust")
    for name, (crate, version, sha256) in CARGO_TOOLS.items():
        cargo_tool_source(name = name, crate = crate, version = version, sha256 = sha256)
    return module_ctx.extension_metadata(reproducible = True)

mesa_tools = module_extension(implementation = _mesa_tools_impl)
