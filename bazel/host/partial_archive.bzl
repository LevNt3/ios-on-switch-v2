"""partial_archive: download a pinned tar archive and unpack only the requested paths.

No loads: keeps the repository contents cache key independent of unrelated Starlark files.
"""

def _partial_archive_impl(rctx):
    archive = "archive.tar"
    rctx.download(
        url = rctx.attr.urls,
        output = archive,
        sha256 = rctx.attr.sha256,
    )
    prefix = rctx.attr.strip_prefix.rstrip("/")
    strip = len([p for p in prefix.split("/") if p]) if prefix else 0
    members = [(prefix + "/" + p) if prefix else p for p in rctx.attr.paths]
    cmd = ["/usr/bin/tar", "-xf", archive]
    if strip:
        cmd.append("--strip-components={}".format(strip))
    cmd.extend(members)
    result = rctx.execute(cmd, timeout = 300)
    rctx.delete(archive)
    if result.return_code:
        fail("{}: tar extract failed:\n{}{}".format(rctx.name, result.stdout[-2000:], result.stderr[-2000:]))
    rctx.file("BUILD.bazel", rctx.attr.build_file_content)
    return rctx.repo_metadata(reproducible = True)

partial_archive = repository_rule(
    implementation = _partial_archive_impl,
    doc = "Download a pinned tar archive and unpack only `paths` (below `strip_prefix`), reproducible.",
    attrs = {
        "urls": attr.string_list(mandatory = True),
        "sha256": attr.string(mandatory = True),
        "strip_prefix": attr.string(default = ""),
        "paths": attr.string_list(mandatory = True, doc = "Paths below strip_prefix to extract."),
        "build_file_content": attr.string(mandatory = True),
    },
)
