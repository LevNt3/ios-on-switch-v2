"""The shader seed's host tools: built here (seed_tools), or the release's prebuilt ones (a filegroup of the same
files below one directory), and the tar the release ships them as (tools_archive).

The seed's steps take only the tools' files they run (seed_tool_files): a raw pack generator edit changes the tools'
raw/ and MANIFEST.json, which no shader compile reads.
"""

load("@rules_pkg//pkg:mappings.bzl", "pkg_attributes", "pkg_files", "strip_prefix")
load("@rules_pkg//pkg:tar.bzl", "pkg_tar")

_DARWIN = {"requires-darwin": ""}

def _ipsw_kind_transition_impl(_settings, attr):
    return {"//ipsw:kind": attr.kind}

_ipsw_kind_transition = transition(
    implementation = _ipsw_kind_transition_impl,
    inputs = [],
    outputs = ["//ipsw:kind"],
)

def _ipsw_tool_impl(ctx):
    return [DefaultInfo(files = depset([ctx.files.tool[0]]))]

# Re-applies //ipsw:kind after cfg = "exec" clears target-scoped flags, so directpack and native-seed keep canonical
# exec-rooted output paths across debug/release while still compiling for the selected IPSW kind.
ipsw_tool = rule(
    implementation = _ipsw_tool_impl,
    attrs = {
        "kind": attr.string(mandatory = True),
        "tool": attr.label(mandatory = True, allow_single_file = True, cfg = _ipsw_kind_transition),
    },
)

SeedToolsInfo = provider(
    doc = "The shader tools' files, each on its own: what a seed step runs, without the rest of the tools.",
    fields = {
        "manifest": "MANIFEST.json (the stack key)",
        "raw": "the pack's tools, one file each",
        "raw_dir": "the directory holding them",
    },
)

def root_of(files, marker):
    """The directory holding `marker` among `files`: a tree artifact, or a filegroup's files below one directory."""
    for f in files:
        if f.basename == marker:
            return f.dirname
    trees = [f for f in files if f.is_directory]
    if len(trees) != 1:
        fail("expected one directory, or files including {}".format(marker))
    return trees[0].path

def seed_tool_files(target):
    """SeedToolsInfo of the local tools, or of the release's (a filegroup with MANIFEST.json at its root)."""
    if SeedToolsInfo in target:
        return target[SeedToolsInfo]
    files = target[DefaultInfo].files.to_list()
    root = root_of(files, "MANIFEST.json")
    manifest = [f for f in files if f.dirname == root and f.basename == "MANIFEST.json"]
    if not manifest:
        fail("the shader tools have no MANIFEST.json")
    return SeedToolsInfo(
        manifest = manifest[0],
        raw = [f for f in files if f.dirname == root + "/raw"],
        raw_dir = root + "/raw",
    )

def raw_tool_files(tools, names):
    """The files of SeedToolsInfo `tools`' raw tools named `names`; fails when one is missing."""
    found = {f.basename: f for f in tools.raw if f.basename in names}
    missing = [n for n in names if n not in found]
    if missing:
        fail("the raw tools have no " + ", ".join(missing))
    return [found[n] for n in names]

def _seed_tools_impl(ctx):
    directpack = ctx.files.directpack[0]
    native_seed = ctx.files.native_seed[0]
    mock_iokit = ctx.files.mock_iokit[0]
    context_state = ctx.files.context_state[0]

    context_log = ctx.actions.declare_file(ctx.attr.name + "_context/context.log")
    ctx.actions.run_shell(
        command = 'DYLD_LIBRARY_PATH="$(dirname "$2")" "$1" > "$3"',
        arguments = [context_state.path, mock_iokit.path, context_log.path],
        inputs = [context_state, mock_iokit],
        outputs = [context_log],
        mnemonic = "SeedToolsContext",
        progress_message = "Running GM20B context init through nvdec",
        execution_requirements = _DARWIN,
    )

    raw_items = [
        ("directpack", directpack, True),
        ("native-seed", native_seed, True),
        ("libmock_iokit.dylib", mock_iokit, True),
        ("own.metallib", ctx.file.own_metallib, False),
        ("context.log", context_log, False),
    ]
    raw = []
    raw_exec = []
    raw_data = []
    for filename, src, is_exec in raw_items:
        link = ctx.actions.declare_file(ctx.attr.name + "_raw/" + filename)
        ctx.actions.symlink(output = link, target_file = src, is_executable = is_exec)
        raw.append(link)
        if filename.endswith((".metallib", ".json")):
            raw_data.append(link)
        else:
            raw_exec.append(link)
    raw_dir = raw[0].dirname

    manifest = ctx.actions.declare_file(ctx.attr.name + "_manifest/MANIFEST.json")
    ctx.actions.run_shell(
        command = 'printf \'{\\n "format": 1,\\n "stack": "%s"\\n}\\n\' "$(/usr/bin/tr -d \'[:space:]\' < "$1")" > "$2"',
        arguments = [ctx.file.stack.path, manifest.path],
        inputs = [ctx.file.stack],
        outputs = [manifest],
        mnemonic = "SeedToolsManifest",
        progress_message = "Writing shader tools MANIFEST.json",
    )

    out = ctx.actions.declare_directory(ctx.attr.name)
    ctx.actions.run_shell(
        command = """\
set -euo pipefail
out=$1
manifest=$2
shift 2
mkdir -p "$out/raw"
cp "$manifest" "$out/MANIFEST.json"
chmod 0644 "$out/MANIFEST.json"
for src in "$@"; do
  name=$(basename "$src")
  dst="$out/raw/$name"
  cp -c "$src" "$dst" 2>/dev/null || cp "$src" "$dst"
  case "$name" in
    *.metallib|*.json) chmod 0644 "$dst" ;;
    *) chmod 0755 "$dst" ;;
  esac
done
""",
        arguments = [out.path, manifest.path] + [f.path for f in raw],
        inputs = [manifest] + raw,
        outputs = [out],
        mnemonic = "SeedToolsLayout",
        progress_message = "Laying out the shader tools",
    )
    return [
        DefaultInfo(files = depset([out])),
        SeedToolsInfo(manifest = manifest, raw = raw, raw_dir = raw_dir),
        OutputGroupInfo(
            manifest = depset([manifest]),
            raw_exec = depset(raw_exec),
            raw_data = depset(raw_data),
        ),
    ]

seed_tools = rule(
    implementation = _seed_tools_impl,
    doc = """The host tools the seed runs (directpack and native-seed over the translation and the stage compile, the mock
    GM20B, own.metallib, the context init) and MANIFEST.json (the stack key), as one directory: the release ships it
    prebuilt.""",
    attrs = {
        "directpack": attr.label(mandatory = True, allow_single_file = True, cfg = "exec"),
        "native_seed": attr.label(mandatory = True, allow_single_file = True, cfg = "exec"),
        "mock_iokit": attr.label(mandatory = True, allow_single_file = True, cfg = "exec"),
        "own_metallib": attr.label(mandatory = True, allow_single_file = True, cfg = "exec"),
        "context_state": attr.label(mandatory = True, allow_single_file = True, cfg = "exec"),
        "stack": attr.label(mandatory = True, allow_single_file = True, doc = "the driver's stack key"),
    },
)

def tools_archive(name, tools, **kwargs):
    """The tools directory as a deterministic tar (mtime 0, owner 0:0): the release asset."""
    native.filegroup(
        name = name + "_manifest_fg",
        srcs = [tools],
        output_group = "manifest",
    )
    native.filegroup(
        name = name + "_raw_exec_fg",
        srcs = [tools],
        output_group = "raw_exec",
    )
    native.filegroup(
        name = name + "_raw_data_fg",
        srcs = [tools],
        output_group = "raw_data",
    )
    pkg_files(
        name = name + "_manifest_files",
        srcs = [":" + name + "_manifest_fg"],
        attributes = pkg_attributes(mode = "0644"),
        strip_prefix = strip_prefix.files_only(),
    )
    pkg_files(
        name = name + "_raw_exec_files",
        srcs = [":" + name + "_raw_exec_fg"],
        attributes = pkg_attributes(mode = "0755"),
        prefix = "raw",
        strip_prefix = strip_prefix.files_only(),
    )
    pkg_files(
        name = name + "_raw_data_files",
        srcs = [":" + name + "_raw_data_fg"],
        attributes = pkg_attributes(mode = "0644"),
        prefix = "raw",
        strip_prefix = strip_prefix.files_only(),
    )
    pkg_tar(
        name = name,
        srcs = [
            ":" + name + "_manifest_files",
            ":" + name + "_raw_exec_files",
            ":" + name + "_raw_data_files",
        ],
        mtime = 0,
        owner = "0.0",
        portable_mtime = False,
        **kwargs
    )
