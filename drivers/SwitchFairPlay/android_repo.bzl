"""fairplay_android_repository: Apple Music Android ARM64 libraries fetched by HTTP range request.

Downloads only the three pinned lib/arm64-v8a/*.so ZIP members from Apple's CDN via Range requests with
`Accept-Encoding: identity` (Apple's Daiquiri CDN slices gzip-encoded responses when `Accept-Encoding: gzip` is sent,
which breaks Bazel's built-in downloader on byte ranges). Each compressed member is verified against its pinned
stored_sha256, inflated, and verified against content_sha256 before returning reproducible metadata for Bazel's
repository contents cache.

No loads: everything this file loads is part of the repository contents cache key.
"""

_BUILD = """\
package(default_visibility = ["//visibility:public"])

exports_files([
{exports}])
"""

_FETCH_AND_INFLATE = """\
import hashlib, json, pathlib, sys, urllib.request, zlib

url = sys.argv[1]
members = json.loads(sys.argv[2])
out_dir = pathlib.Path(sys.argv[3])

for name, pin in sorted(members.items()):
    first = pin["offset"]
    last = first + pin["stored_size"] - 1
    req = urllib.request.Request(
        url,
        headers={
            "Accept-Encoding": "identity",
            "Range": f"bytes={first}-{last}",
        },
    )
    with urllib.request.urlopen(req, timeout=120) as resp:
        if resp.status != 206:
            sys.exit(f"{name}: expected HTTP 206, got {resp.status}")
        stored = resp.read()
    if len(stored) != pin["stored_size"]:
        sys.exit(f"{name}: stored size {len(stored)}, expected {pin['stored_size']}")
    stored_digest = hashlib.sha256(stored).hexdigest()
    if stored_digest != pin["stored_sha256"]:
        sys.exit(f"{name}: stored sha256 {stored_digest}, expected {pin['stored_sha256']}")
    inflater = zlib.decompressobj(-15)
    raw = inflater.decompress(stored) + inflater.flush()
    if not inflater.eof or len(raw) != pin["content_size"]:
        sys.exit(f"{name}: inflated size {len(raw)} (eof {inflater.eof}), expected {pin['content_size']}")
    content_digest = hashlib.sha256(raw).hexdigest()
    if content_digest != pin["content_sha256"]:
        sys.exit(f"{name}: content sha256 {content_digest}, expected {pin['content_sha256']}")
    (out_dir / name).write_bytes(raw)
"""

def _fail(rctx, result, what):
    if result.return_code:
        fail("{}: {} failed:\n{}{}".format(rctx.name, what, result.stdout[-4000:], result.stderr[-4000:]))

def _fairplay_android_repository_impl(rctx):
    python = str(rctx.path(rctx.attr._python))
    members = json.decode(rctx.attr.members)
    names = sorted(members.keys())
    rctx.report_progress("fetching {} Android Apple Music libraries".format(len(names)))
    result = rctx.execute(
        [python, "-c", _FETCH_AND_INFLATE, rctx.attr.url, rctx.attr.members, str(rctx.path("."))],
        timeout = 300,
        quiet = True,
    )
    _fail(rctx, result, "fetching Android FairPlay libraries")
    rctx.file(
        "BUILD.bazel",
        _BUILD.format(exports = "".join(['    "{}",\n'.format(name) for name in names])),
    )
    return rctx.repo_metadata(reproducible = True)

fairplay_android_repository = repository_rule(
    implementation = _fairplay_android_repository_impl,
    doc = "Pinned ARM64 libraries extracted by HTTP range request from Apple Music's Android APK.",
    attrs = {
        "url": attr.string(mandatory = True),
        "members": attr.string(mandatory = True, doc = "JSON: filename -> {offset, stored_size, stored_sha256, content_size, content_sha256}"),
        "_python": attr.label(default = Label("@python_3_13_host//:python")),
    },
)
