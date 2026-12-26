"""ipsw_member: one pinned IPSW member fetched by HTTP Range request into the repository cache.

No loads: Bazel's repo_contents_cache hashes the transitive .bzl load graph of the file defining repository_rule,
so keeping ipsw_member separate from ipsw/ipsw.bzl prevents edits to ipsw/pins.bzl, ipsw/os_files.bzl or
gpu/seed/crawl.bzl from invalidating multi-gigabyte IPSW member repositories.
"""

_STORED_BUILD = """\
exports_files([{name}], visibility = ["//visibility:public"])
"""

def _ipsw_member_impl(rctx):
    first, last = rctx.attr.byte_range.split("-")
    rctx.report_progress("{} (bytes {})".format(rctx.attr.member, rctx.attr.byte_range))
    rctx.download(
        url = rctx.attr.url,
        output = rctx.attr.output,
        sha256 = rctx.attr.sha256,
        headers = {"Range": ["bytes={}-{}".format(first, last)]},
    )
    rctx.file("BUILD.bazel", _STORED_BUILD.format(name = repr(rctx.attr.output)))

    # download() copies the cached member into the repository (only download_and_extract hardlinks). On APFS the copy is
    # a clone, but a clone per output base stops sharing blocks once its repository cache entry is replaced; the
    # contents cache holds one clone, and every output base links to it.
    return rctx.repo_metadata(reproducible = True)

ipsw_member = repository_rule(
    implementation = _ipsw_member_impl,
    attrs = {
        "url": attr.string(mandatory = True),
        "member": attr.string(mandatory = True),
        "byte_range": attr.string(mandatory = True, doc = "first-last byte of the stored member in the IPSW"),
        "output": attr.string(mandatory = True, doc = "the member's file name, or stored.deflate"),
        "sha256": attr.string(mandatory = True, doc = "of the stored bytes"),
    },
)
