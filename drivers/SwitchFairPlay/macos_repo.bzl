"""fairplay_macos_repository: macOS 27 (26A434) FairPlay binaries and precomputed Store profile.

Runs //drivers/SwitchFairPlay/modern/cmd/fetch-assets with Bazel's hermetic Go SDK and the pinned Unicorn 2.1.4 wheel
so none of the Apple binaries or generated Store profile pages live in git. Everything produced is verified against its
pinned size and sha256 before returning reproducible metadata for Bazel's repository contents cache.

No loads of pins.bzl: everything this file loads is part of the repository contents cache key.
"""

load("@go_host_compatible_sdk_label//:defs.bzl", "HOST_COMPATIBLE_SDK")

_BUILD = """\
package(default_visibility = ["//visibility:public"])

exports_files([
{exports}])
"""

_EXTRACT_UNICORN = """\
import hashlib, pathlib, sys, zipfile
wheel_path, member, dest_path, expected_sha = sys.argv[1:]
with zipfile.ZipFile(wheel_path) as zf:
    data = zf.read(member)
digest = hashlib.sha256(data).hexdigest()
if digest != expected_sha:
    sys.exit(f"{member}: sha256 {digest}, expected {expected_sha}")
dest = pathlib.Path(dest_path)
dest.parent.mkdir(parents=True, exist_ok=True)
dest.write_bytes(data)
dest.chmod(0o755)
"""

_VERIFY_OUTPUTS = """\
import hashlib, json, os, pathlib, sys
repo_root = pathlib.Path(sys.argv[1])
expected = json.loads(sys.argv[2])
for rel, spec in sorted(expected.items()):
    path = repo_root / rel
    if not path.is_file():
        sys.exit(f"missing generated file: {rel}")
    data = path.read_bytes()
    if "size" in spec and len(data) != spec["size"]:
        sys.exit(f"{rel}: size {len(data)}, expected {spec['size']}")
    digest = hashlib.sha256(data).hexdigest()
    if digest != spec["sha256"]:
        sys.exit(f"{rel}: sha256 {digest}, expected {spec['sha256']}")
    os.chmod(path, 0o644)
"""

def _fail(rctx, result, what):
    if result.return_code:
        fail("{}: {} failed:\n{}{}".format(rctx.name, what, result.stdout[-4000:], result.stderr[-4000:]))

def _host_key(rctx):
    os_name = rctx.os.name.lower()
    if os_name.startswith("mac os"):
        goos = "darwin"
    elif os_name.startswith("linux"):
        goos = "linux"
    else:
        fail("{}: unsupported host OS {}".format(rctx.name, rctx.os.name))
    arch = rctx.os.arch.lower()
    if arch in ("aarch64", "arm64"):
        goarch = "arm64"
    elif arch in ("amd64", "x86_64"):
        goarch = "amd64"
    else:
        fail("{}: unsupported host architecture {}".format(rctx.name, rctx.os.arch))
    return goos + "/" + goarch

def _fairplay_macos_repository_impl(rctx):
    python = str(rctx.path(rctx.attr._python))
    go_root = rctx.path(rctx.attr._go_root).dirname
    go_bin = str(go_root.get_child("bin").get_child("go"))
    mod_dir = str(rctx.path(rctx.attr._go_mod).dirname)

    for watched in rctx.attr._watched:
        rctx.watch(watched)

    wheels = json.decode(rctx.attr.unicorn_wheels)
    host_key = _host_key(rctx)
    if host_key not in wheels:
        fail("{}: no pinned Unicorn wheel for {}".format(rctx.name, host_key))
    wheel = wheels[host_key]

    rctx.report_progress("fetching pinned Unicorn runtime ({})".format(host_key))
    wheel_path = "tmp/unicorn.whl"
    rctx.download(
        url = wheel["url"],
        output = wheel_path,
        sha256 = wheel["archive_sha256"],
    )
    unicorn_dest = "tmp/tmp/ipadecrypt/unicorn/{}/{}/{}".format(
        wheel["version"],
        wheel["library_sha256"],
        wheel["filename"],
    )
    _fail(
        rctx,
        rctx.execute(
            [python, "-c", _EXTRACT_UNICORN, wheel_path, wheel["member"], unicorn_dest, wheel["library_sha256"]],
            timeout = 120,
            quiet = True,
        ),
        "extracting Unicorn runtime",
    )

    repo_root = str(rctx.path("."))
    tmp_root = str(rctx.path("tmp"))
    rctx.report_progress("fetching macOS 27 FairPlay assets and generating Store profile")
    result = rctx.execute(
        [
            go_bin,
            "run",
            "-mod=readonly",
            "./cmd/fetch-assets",
            "-cache-out",
            repo_root + "/cache",
            "-profile-go",
            repo_root + "/data_generated.go",
            "-profile-json",
            repo_root + "/cache/store-profile.json",
        ],
        timeout = 1800,
        working_directory = mod_dir,
        environment = {
            "CGO_ENABLED": "0",
            "GOCACHE": tmp_root + "/gocache",
            "GOMODCACHE": tmp_root + "/gomod",
            "GOPROXY": "https://proxy.golang.org,direct",
            "GOROOT": str(go_root),
            "GOTOOLCHAIN": "local",
            "GOWORK": "off",
            "HOME": tmp_root + "/home",
            "TMPDIR": tmp_root + "/tmp",
        },
        quiet = False,
    )
    _fail(rctx, result, "fetching macOS FairPlay assets")

    expected = {}
    cache_pins = json.decode(rctx.attr.cache_pins)
    for name, spec in cache_pins.items():
        expected["cache/" + name] = spec
    expected["data_generated.go"] = {"sha256": rctx.attr.profile_go_sha256}
    expected["cache/store-profile.json"] = {"sha256": rctx.attr.profile_json_sha256}

    _fail(
        rctx,
        rctx.execute(
            [python, "-c", _VERIFY_OUTPUTS, repo_root, json.encode(expected)],
            timeout = 120,
            quiet = True,
        ),
        "verifying extracted macOS FairPlay assets",
    )

    # Go marks module cache directories read-only; make tmp writable before removing it.
    rctx.execute(["/bin/chmod", "-R", "u+w", tmp_root], timeout = 60, quiet = True)
    rctx.delete("tmp")

    exports = sorted(expected.keys())
    rctx.file(
        "BUILD.bazel",
        _BUILD.format(exports = "".join(['    "{}",\n'.format(path) for path in exports])),
    )
    return rctx.repo_metadata(reproducible = True)

fairplay_macos_repository = repository_rule(
    implementation = _fairplay_macos_repository_impl,
    doc = "Pinned macOS 27 (26A434) FairPlay cache binaries and generated Store profile.",
    attrs = {
        "cache_pins": attr.string(mandatory = True, doc = "JSON: cache filename -> {size, sha256}"),
        "profile_go_sha256": attr.string(mandatory = True),
        "profile_json_sha256": attr.string(mandatory = True),
        "unicorn_wheels": attr.string(mandatory = True, doc = "JSON: goos/goarch -> pinned wheel descriptor"),
        "_python": attr.label(default = Label("@python_3_13_host//:python")),
        "_go_root": attr.label(default = HOST_COMPATIBLE_SDK.same_package_label("ROOT")),
        "_go_mod": attr.label(default = Label("//drivers/SwitchFairPlay/modern:go.mod")),
        "_watched": attr.label_list(default = [
            Label("//drivers/SwitchFairPlay/modern:go.mod"),
            Label("//drivers/SwitchFairPlay/modern:go.sum"),
            Label("//drivers/SwitchFairPlay/modern/cmd/fetch-assets:main.go"),
            Label("//drivers/SwitchFairPlay/modern/internal/sap/assets:assets.go"),
            Label("//drivers/SwitchFairPlay/modern/internal/sap/assets:remote.go"),
            Label("//drivers/SwitchFairPlay/modern/internal/sap/assets:store.go"),
            Label("//drivers/SwitchFairPlay/modern/internal/store/profilegen:emit.go"),
            Label("//drivers/SwitchFairPlay/modern/internal/store/profilegen:version.go"),
        ]),
    },
)
