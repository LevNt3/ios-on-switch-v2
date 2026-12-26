"""The GPU bundle's external inputs (MODULE.bazel `gpu` extension).

@gpu_device_data  what only a Switch makes (precompile/harvest.py --pack): the Metal libraries Core Image compiled
               there and the compiler's replies that made them (the frontend's msl/ cache, which the seed carries so
               no process compiles Core Image's sources on first use), one tar pinned by sha256 (DEVICE_DATA), fetched
               into the repository
               cache once from ~/Library/Application Support/switch-ios/gpu-device-data/ (or
               $SWITCH_HOME/gpu-device-data/), where harvest.py --pack writes it; never from a checkout. Empty on a
               machine that has never harvested a console (CI, anyone else's Mac): the seed is made without it.
"""

# @gpu_device_data: the tar harvest.py --pack wrote (<state dir>/gpu-device-data/<file>), by its sha256. Without the tar
# the seed lacks the corpus lines of Core Image's device-compiled kernels, which the device compiles on first use.
DEVICE_DATA = {
    "file": "m2v-device-15a8018125e4fec3.tar",
    "sha256": "15a8018125e4fec3be68057d5d7bac1963f71a4849b0168f0094e566e6108aa3",
}

# --- Cargo.lock reading (third_party/mesa/bazel/repos.bzl vendors bindgen's and cbindgen's crates with it) ---------

def lock_packages(text):
    """The [[package]] tables of a Cargo.lock as dicts of their string keys."""
    packages, current = [], None
    for line in text.splitlines():
        line = line.strip()
        if line == "[[package]]":
            current = {}
            packages.append(current)
        elif line.startswith("[") and line != "[[package]]":
            current = None
        elif current != None and " = \"" in line:
            key, _, value = line.partition(" = ")
            current[key] = value.strip('"')
    return packages

# --- @gpu_device_data ----------------------------------------------------------------------------------------------

def state_dir(rctx):
    """Where the tools keep what is not the repository's: ~/Library/Application Support/switch-ios, or $SWITCH_HOME."""
    return rctx.getenv("SWITCH_HOME") or rctx.getenv("HOME", "") + "/Library/Application Support/switch-ios"

def _device_data_impl(rctx):
    found = False
    if DEVICE_DATA:
        # Only a repository cache miss reads the file (the first fetch on a machine): from the tools' state directory,
        # where harvest.py --pack writes it, never from a checkout. The device's data is Apple-derived (Core Image's
        # compiled kernels), so it stays out of the repository, like the IPSW.
        where = state_dir(rctx) + "/gpu-device-data/" + DEVICE_DATA["file"]
        fetched = rctx.download_and_extract(
            url = "file://" + where.replace(" ", "%20"),
            sha256 = DEVICE_DATA["sha256"],
            type = "tar",
            allow_fail = True,
        )
        found = fetched.success
        if not found:
            rctx.watch(where)

            # buildifier: disable=print
            print("@gpu_device_data: {} is in neither the repository cache nor {}; the seed is made without a console's data".format(
                DEVICE_DATA["file"],
                where,
            ))
    rctx.file("BUILD.bazel", """\
package(default_visibility = ["//visibility:public"])

# {file} (sha256 {sha256}): precompile/harvest.py --pack of the device's m2v caches.
filegroup(
    name = "libraries",
    srcs = glob(["data/**"], allow_empty = True),
)

filegroup(
    name = "replies",
    srcs = glob(["msl/**"], allow_empty = True),
)
""".format(**(DEVICE_DATA or {"file": "no device data", "sha256": "none"})))

    # A download pinned by sha256 is shared across output bases by the repository contents cache; an empty one is not,
    # and watches the tar's path, so a tar that turns up later is fetched.
    return rctx.repo_metadata(reproducible = found)

device_data = repository_rule(implementation = _device_data_impl)

# --- The extension -------------------------------------------------------------------------------------------------

def _gpu_impl(module_ctx):
    device_data(name = "gpu_device_data")
    return module_ctx.extension_metadata(reproducible = True)

gpu = module_extension(implementation = _gpu_impl)
