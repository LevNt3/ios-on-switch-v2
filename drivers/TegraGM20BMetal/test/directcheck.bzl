"""Assemble the native record comparison tool and its corpus/pack runfiles."""

load("//gpu/seed:crawl.bzl", "QUARTZCORE")
load("//gpu/seed:defs.bzl", "CrawlInfo")
load("//gpu/seed:tools.bzl", "raw_tool_files", "seed_tool_files")
load("//ipsw:ipsw.bzl", "IpswInfo")

def _crawl_root(crawl):
    """The short path of the directory holding the crawl's root/ and data/."""
    return crawl.qc.short_path.removesuffix("/" + QUARTZCORE)

def _overlay_roots(crawl):
    return [f.short_path + "/root" for f in crawl.app_files.to_list()]

def _directcheck_impl(ctx):
    tools = seed_tool_files(ctx.attr.tools)
    crawl = ctx.attr.crawl[CrawlInfo]
    raw_deps = raw_tool_files(tools, ["libmock_iokit.dylib", "own.metallib"])
    out = ctx.actions.declare_directory(ctx.attr.name)
    ctx.actions.run_shell(
        command = """\
set -euo pipefail
out=$1
bin=$2
mock=$3
own=$4
mkdir -p "$out"
cp -c "$bin" "$out/directcheck" 2>/dev/null || cp "$bin" "$out/directcheck"
chmod 0755 "$out/directcheck"
cp -c "$mock" "$out/libmock_iokit.dylib" 2>/dev/null || cp "$mock" "$out/libmock_iokit.dylib"
chmod 0755 "$out/libmock_iokit.dylib"
cp -c "$own" "$out/own.metallib" 2>/dev/null || cp "$own" "$out/own.metallib"
chmod 0644 "$out/own.metallib"
""",
        arguments = [out.path, ctx.file.directcheck_bin.path, raw_deps[0].path, raw_deps[1].path],
        inputs = [ctx.file.directcheck_bin] + raw_deps,
        outputs = [out],
        mnemonic = "DirectcheckLayout",
        progress_message = "Laying out directcheck",
    )
    pack = ctx.files.pack
    corpora = [f for f in ctx.attr.pack[OutputGroupInfo].report.to_list() if f.extension == "log"]
    inputs = ctx.actions.declare_file(ctx.attr.name + ".json")
    ctx.actions.write(inputs, json.encode({
        "tools": out.short_path,
        "pack": pack[0].short_path + "/pack.bin",
        "corpora": [f.short_path for f in corpora],
        "qc": crawl.qc.short_path,
        "lib_root": _crawl_root(crawl) + "/root",
        "overlay_roots": _overlay_roots(crawl),
    }))
    runfiles = ctx.runfiles(files = [out, inputs, crawl.qc] + pack + corpora, transitive_files = crawl.files)
    return [
        DefaultInfo(files = depset([inputs]), runfiles = runfiles),
        OutputGroupInfo(native_tools = depset([out])),
    ]

gm20b_directcheck = rule(
    implementation = _directcheck_impl,
    doc = "directcheck and its inputs, as one JSON file whose runfiles hold them.",
    attrs = {
        "ipsw": attr.label(default = "//ipsw:current", providers = [IpswInfo]),
        "directcheck_bin": attr.label(
            default = "//drivers/TegraGM20BMetal:directcheck_bin",
            allow_single_file = True,
        ),
        "tools": attr.label(mandatory = True, doc = "the shader tools the pack was made with (//gpu/seed:tools)"),
        "crawl": attr.label(mandatory = True, providers = [CrawlInfo]),
        "pack": attr.label(mandatory = True, providers = [OutputGroupInfo], doc = "//gpu/seed:pack"),
    },
)
