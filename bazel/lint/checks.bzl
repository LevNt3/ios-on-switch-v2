"""Format and lint checks over lint_files() groups, and the formatter that fixes what they check.

    lint_test(name, srcs, checks)    a test: every file of srcs a check applies to passes it. Batched per directory and
                                     check (chunked at 48 files) so edits re-check only the changed directory while
                                     avoiding thousands of tiny shell spawns.
    format_runner(name, srcs)        `bazel run`: formats srcs in the working copy (or only the paths given as
                                     arguments), with the same tools, versions and configs the checks use.

The tools and their configs are declared inputs. SwiftLint's SourceKit comes from the pinned Xcode host input.
"""

load("@xcode//:defs.bzl", "DEVELOPER_DIR")

C_FAMILY = ["c", "cc", "cpp", "h", "hpp", "inc", "m", "mm"]
STARLARK_NAMES = ["BUILD", "BUILD.bazel", "MODULE.bazel", "REPO.bazel"]
_BATCH_SIZE = 48

def _is_starlark(f):
    return f.basename in STARLARK_NAMES or f.basename.endswith(".BUILD.bazel") or f.extension == "bzl"

def _is_c(f):
    return f.extension in C_FAMILY

def _is_py(f):
    return f.extension == "py"

def _is_sh(f):
    return f.extension == "sh"

def _is_rs(f):
    return f.extension == "rs"

def _is_md(f):
    return f.extension == "md"

def _is_swift(f):
    return f.extension == "swift"

def _is_github_yaml(f):
    return f.extension in ("yml", "yaml") and f.short_path.startswith(".github/")

def _is_data(f):
    return f.extension in ("json", "toml") or _is_github_yaml(f)

def _is_workflow(f):
    return _is_github_yaml(f) and f.short_path.startswith(".github/workflows/")

# Shell house style (shfmt): 4-space indent, case bodies indented, binary operators may start a line. Giving shfmt
# its style flags also makes it ignore any .editorconfig it would otherwise pick up.
SHFMT_STYLE = ["-i", "4", "-ci", "-bn"]

def _clang_format_configs(directory, configs):
    """The .clang-format files clang-format can reach from directory: every one in a directory above it."""
    reachable = []
    for c in configs:
        cdir = c.path.rpartition("/")[0]  # "" for the repository root's
        if not cdir or directory == cdir or directory.startswith(cdir + "/"):
            reachable.append(c)
    return reachable

def _rust_group(f):
    """Crate/package boundary for sibling .rs files so rustfmt can follow `mod` without pulling the whole repo."""
    parts = f.short_path.split("/")
    if len(parts) >= 4 and parts[0] == "third_party" and parts[1] == "m2v" and parts[2] == "crates":
        return "/".join(parts[:4])
    if len(parts) >= 2 and parts[0] == "kits" and parts[1] == "SwitchRefusal":
        return "kits/SwitchRefusal"
    return f.dirname

def _tools(ctx):
    rustfmt_attr = getattr(ctx.attr, "tool_rustfmt", None) or getattr(ctx.attr, "_rustfmt", None)
    rustfmt = rustfmt_attr[platform_common.ToolchainInfo] if rustfmt_attr else None
    exe = ctx.executable
    fl = ctx.file
    return struct(
        clang_format = getattr(exe, "tool_clang_format", None) or getattr(exe, "_clang_format", None),
        ruff = getattr(exe, "tool_ruff", None) or getattr(exe, "_ruff", None),
        buildifier = getattr(exe, "tool_buildifier", None) or getattr(exe, "_buildifier", None),
        shfmt = getattr(exe, "tool_shfmt", None) or getattr(exe, "_shfmt", None),
        shellcheck = getattr(exe, "tool_shellcheck", None) or getattr(exe, "_shellcheck", None),
        rumdl = getattr(exe, "tool_rumdl", None) or getattr(exe, "_rumdl", None),
        dprint = getattr(exe, "tool_dprint", None) or getattr(exe, "_dprint", None),
        dprint_plugins = getattr(ctx.files, "cfg_dprint_plugins", None) or getattr(ctx.files, "_dprint_plugins", []),
        actionlint = getattr(exe, "tool_actionlint", None) or getattr(exe, "_actionlint", None),
        rustfmt = rustfmt.rustfmt if rustfmt else None,
        rustfmt_files = rustfmt.all_files if rustfmt else depset(),
        ruff_config = getattr(fl, "cfg_ruff", None) or getattr(fl, "_ruff_config", None),
        buildifier_config = getattr(fl, "cfg_buildifier", None) or getattr(fl, "_buildifier_config", None),
        buildifier_tables = getattr(fl, "cfg_buildifier_tables", None) or getattr(fl, "_buildifier_tables", None),
        rumdl_config = getattr(fl, "cfg_rumdl", None) or getattr(fl, "_rumdl_config", None),
        dprint_config = getattr(fl, "cfg_dprint", None) or getattr(fl, "_dprint_config", None),
        rustfmt_config = getattr(fl, "cfg_rustfmt", None) or getattr(fl, "_rustfmt_config", None),
        shellcheck_config = getattr(fl, "cfg_shellcheck", None) or getattr(fl, "_shellcheck_config", None),
        swift_format = getattr(exe, "tool_swift_format", None) or getattr(exe, "_swift_format", None),
        swift_format_config = getattr(fl, "cfg_swift_format", None) or getattr(fl, "_swift_format_config", None),
        swift_lint = getattr(exe, "tool_swift_lint", None),
        swift_lint_config = getattr(fl, "cfg_swift_lint", None),
        xcode = getattr(fl, "cfg_xcode", None),
    )

# Each check returns (argv, extra_inputs, tools, transitive_tools) for a batch of files in one directory.
def _check_clang_format(t, batch, directory, ctx_files):
    argv = [t.clang_format.path, "--style=file", "--fallback-style=none", "--dry-run", "-Werror"] + [f.path for f in batch]
    return argv, _clang_format_configs(directory, ctx_files.clang_format_configs), [t.clang_format], []

def _check_ruff_format(t, batch, _dir, _):
    argv = [t.ruff.path, "format", "--check", "--diff", "--no-cache", "--config", t.ruff_config.path] + [f.path for f in batch]
    return argv, [t.ruff_config], [t.ruff], []

def _check_ruff(t, batch, _dir, _):
    argv = [t.ruff.path, "check", "--no-cache", "--output-format=concise", "--config", t.ruff_config.path] + [f.path for f in batch]
    return argv, [t.ruff_config], [t.ruff], []

# buildifier never reorders a list here (.buildifier-tables.json, which .buildifier.json adds): list order is meaning in
# this repository (a kernel_driver's srcs are its link order, an archive's members its member order, include paths
# their search order). The format check and the formatter run with -lint=off: formatting only, never a lint fix.
def _check_buildifier_format(t, batch, _dir, _):
    argv = [t.buildifier.path, "-mode=check", "-lint=off", "-config=" + t.buildifier_config.path] + [f.path for f in batch]
    return argv, [t.buildifier_config, t.buildifier_tables], [t.buildifier], []

def _check_buildifier(t, batch, _dir, _):
    argv = [t.buildifier.path, "-mode=check", "-lint=warn", "-config=" + t.buildifier_config.path] + [f.path for f in batch]
    return argv, [t.buildifier_config, t.buildifier_tables], [t.buildifier], []

def _check_shfmt(t, batch, _dir, _):
    return [t.shfmt.path, "-d"] + SHFMT_STYLE + [f.path for f in batch], [], [t.shfmt], []

def _check_shellcheck(t, batch, _dir, _):
    # The repository's .shellcheckrc only, never a ~/.shellcheckrc.
    argv = [t.shellcheck.path, "--rcfile", t.shellcheck_config.path, "--format=gcc"] + [f.path for f in batch]
    return argv, [t.shellcheck_config], [t.shellcheck], []

def _check_rustfmt(t, batch, group, ctx_files):
    # Every .rs of the same crate/package is an input so rustfmt can follow `mod` declarations without pulling the whole repo.
    argv = [t.rustfmt.path, "--check", "--config-path", t.rustfmt_config.path] + [f.path for f in batch]
    siblings = ctx_files.rust_groups.get(group, []) + ctx_files.rust_modules
    return argv, [t.rustfmt_config] + siblings, [t.rustfmt], [t.rustfmt_files]

def _check_rumdl(t, batch, _dir, _):
    # --quiet: no summary line, which holds the run's duration.
    argv = [t.rumdl.path, "check", "--no-cache", "--quiet", "--color", "never", "--config", t.rumdl_config.path] + [f.path for f in batch]
    return argv, [t.rumdl_config], [t.rumdl], []

def _check_rumdl_format(t, batch, _dir, _):
    argv = [t.rumdl.path, "fmt", "--check", "--no-cache", "--quiet", "--color", "never", "--config", t.rumdl_config.path] + [f.path for f in batch]
    return argv, [t.rumdl_config], [t.rumdl], []

# actionlint checks the local actions and reusable workflows a workflow uses only inside a Git work tree, so the check
# gives the sandbox an empty .git; it runs the pinned shellcheck on the run: scripts.
def _check_actionlint(t, batch, _dir, ctx_files):
    argv = ["/bin/sh", "-c", 'mkdir -p .git && exec "$0" "$@"', t.actionlint.path, "-no-color", "-pyflakes="]
    argv.append("-shellcheck=" + t.shellcheck.path)
    argv.extend(["-config-file=" + c.path for c in ctx_files.github_yaml if c.short_path == ".github/actionlint.yaml"])
    return argv + [f.path for f in batch], ctx_files.github_yaml, [t.actionlint, t.shellcheck], []

def _check_dprint(t, batch, _dir, _):
    # dprint takes the plugins after the files and needs a writable cache dir inside the sandbox.
    argv = ["/bin/sh", "-c", 'export DPRINT_CACHE_DIR="$PWD/.dprint-cache"; mkdir -p "$DPRINT_CACHE_DIR"; "$@"; rc=$?; rm -rf "$DPRINT_CACHE_DIR"; exit $rc', "--", t.dprint.path, "check", "--config", t.dprint_config.path]
    argv.extend([f.path for f in batch])
    argv.append("--plugins")
    argv.extend([p.path for p in t.dprint_plugins])
    return argv, [t.dprint_config] + t.dprint_plugins, [t.dprint], []

def _check_swift_format(t, batch, _dir, _):
    argv = [t.swift_format.path, "--lint", "--cache", "ignore", "--symlinks", "follow", "--config", t.swift_format_config.path] + [f.path for f in batch]
    return argv, [t.swift_format_config], [t.swift_format], []

def _check_swift_lint(t, batch, _dir, _):
    argv = [t.swift_lint.path, "lint", "--strict", "--quiet", "--no-cache", "--config", t.swift_lint_config.path] + [f.path for f in batch]
    return argv, [t.swift_lint_config, t.xcode], [t.swift_lint], []

CHECKS = {
    "actionlint": (_is_workflow, _check_actionlint),
    "buildifier": (_is_starlark, _check_buildifier),
    "buildifier_format": (_is_starlark, _check_buildifier_format),
    "clang_format": (_is_c, _check_clang_format),
    "dprint": (_is_data, _check_dprint),
    "ruff": (_is_py, _check_ruff),
    "ruff_format": (_is_py, _check_ruff_format),
    "rumdl": (_is_md, _check_rumdl),
    "rumdl_format": (_is_md, _check_rumdl_format),
    "rustfmt": (_is_rs, _check_rustfmt),
    "shellcheck": (_is_sh, _check_shellcheck),
    "shfmt": (_is_sh, _check_shfmt),
    "swiftformat": (_is_swift, _check_swift_format),
    "swift_lint": (_is_swift, _check_swift_lint),
}

# Which tool/config attrs each check needs (so lint_test only pulls requested tools, e.g. //:format_test never fetches @swiftlint).
_CHECK_DEPS = {
    "actionlint": ("tool_actionlint", "tool_shellcheck"),
    "buildifier": ("tool_buildifier", "cfg_buildifier", "cfg_buildifier_tables"),
    "buildifier_format": ("tool_buildifier", "cfg_buildifier", "cfg_buildifier_tables"),
    "clang_format": ("tool_clang_format",),
    "dprint": ("tool_dprint", "cfg_dprint", "cfg_dprint_plugins"),
    "ruff": ("tool_ruff", "cfg_ruff"),
    "ruff_format": ("tool_ruff", "cfg_ruff"),
    "rumdl": ("tool_rumdl", "cfg_rumdl"),
    "rumdl_format": ("tool_rumdl", "cfg_rumdl"),
    "rustfmt": ("tool_rustfmt", "cfg_rustfmt"),
    "shellcheck": ("tool_shellcheck", "cfg_shellcheck"),
    "shfmt": ("tool_shfmt",),
    "swiftformat": ("tool_swift_format", "cfg_swift_format"),
    "swift_lint": ("tool_swift_lint", "cfg_swift_lint", "cfg_xcode"),
}

_ALL_TOOL_DEFAULTS = {
    "tool_actionlint": "@actionlint//:actionlint",
    "tool_buildifier": "@buildifier//file",
    "cfg_buildifier": "//:.buildifier.json",
    "cfg_buildifier_tables": "//:.buildifier-tables.json",
    "tool_clang_format": "@llvm//:bin/clang-format",
    "tool_dprint": "@dprint//:dprint",
    "cfg_dprint": "//:dprint.json",
    "cfg_dprint_plugins": ["@dprint_plugin_json//file", "@dprint_plugin_toml//file", "@dprint_plugin_yaml//file"],
    "tool_ruff": "@ruff//:ruff",
    "cfg_ruff": "//:ruff.toml",
    "tool_rumdl": "@rumdl//:rumdl",
    "cfg_rumdl": "//:.rumdl.toml",
    "tool_rustfmt": "@rules_rust//rust/toolchain:current_rustfmt_toolchain",
    "cfg_rustfmt": "//:rustfmt.toml",
    "tool_shellcheck": "@shellcheck//:shellcheck",
    "cfg_shellcheck": "//:.shellcheckrc",
    "tool_shfmt": "@shfmt//file",
    "tool_swift_format": "@swiftformat//:swiftformat",
    "cfg_swift_format": "//:.swiftformat",
    "tool_swift_lint": "@swiftlint//:swiftlint",
    "cfg_swift_lint": "//:.swiftlint.yml",
    "cfg_xcode": "@xcode//:identity",
}

# Runs the check; its report is empty when it passes and holds the tool's output when it fails. The action itself
# always succeeds, so `bazel build //...` never stops on a finding and the test lists every finding at once. sed makes
# the paths relative to the workspace, not the sandbox (bash 3.2's ${out//pattern/} is quadratic in the output).
_RUN = """\
report="$1"; shift
log="$report.log"
if "$@" > "$log" 2>&1; then
    : > "$report"
else
    rc=$?
    sed "s|$PWD/||g" "$log" > "$report"
    [ -s "$report" ] || echo "(no output)" > "$report"
    echo "exit $rc: $*" >> "$report"
fi
rm -f "$log"
"""

_TEST = """\
#!/bin/bash
# {name}: {file_count} files across {batch_count} batches ({checks}).
failed=0
exempt="$(grep -v '^#' {exempt} 2> /dev/null | grep -v '^[[:space:]]*$' || true)"
if [ -n "$exempt" ]; then
    echo "Exempt entries in {exempt} are non-empty; format those files and clear {exempt}:"
    echo "$exempt"
    failed=$((failed + 1))
fi
while IFS=$'\\t' read -r report label; do
    if [ -s "$report" ]; then
        cat "$report"
        echo
        failed=$((failed + 1))
    fi
done < {manifest}
if [ "$failed" -ne 0 ]; then
    echo "{name}: $failed of {batch_count} batches failed. \\`bazel run //:format\\` fixes formatting."
    exit 1
fi
echo "{name}: {file_count} files ({batch_count} batches) passed."
"""

def _lint_test_impl(ctx):
    t = _tools(ctx)
    files = [f for f in ctx.files.srcs if f.is_source]
    rust_groups = {}
    for f in files:
        if _is_rs(f):
            rust_groups.setdefault(_rust_group(f), []).append(f)
    ctx_files = struct(
        clang_format_configs = [f for f in files if f.basename == ".clang-format"],
        rust_groups = rust_groups,
        rust_modules = ctx.files.rust_modules,
        github_yaml = [f for f in files if _is_github_yaml(f)],
    )
    reports = []
    file_count = 0
    for check in ctx.attr.checks:
        if check not in CHECKS:
            fail("unknown check {} (known: {})".format(check, ", ".join(sorted(CHECKS))))
        applies, command = CHECKS[check]
        grouped = {}
        for f in files:
            if not applies(f):
                continue
            key = _rust_group(f) if check == "rustfmt" else f.dirname
            grouped.setdefault(key, []).append(f)
        for group in sorted(grouped):
            group_files = sorted(grouped[group], key = lambda f: f.short_path)
            for idx in range(0, len(group_files), _BATCH_SIZE):
                batch = group_files[idx:idx + _BATCH_SIZE]
                file_count += len(batch)
                argv, extra_inputs, tool_files, transitive_tools = command(t, batch, group, ctx_files)
                safe_group = group if group else "_root"
                suffix = "" if idx == 0 and len(group_files) <= _BATCH_SIZE else ".{}".format(idx // _BATCH_SIZE)
                report = ctx.actions.declare_file("{}/{}/{}{}.report".format(ctx.label.name, check, safe_group, suffix))
                env = {"NO_COLOR": "1"}
                exec_reqs = {}
                if check == "swift_lint":
                    env["DEVELOPER_DIR"] = DEVELOPER_DIR
                    exec_reqs["requires-darwin"] = ""
                ctx.actions.run_shell(
                    command = _RUN,
                    arguments = [report.path] + argv,
                    inputs = depset(batch + extra_inputs),
                    tools = depset(tool_files, transitive = transitive_tools),
                    outputs = [report],
                    mnemonic = "Lint" + "".join([p.capitalize() for p in check.split("_")]),
                    progress_message = "{} %{{label}}: {} ({} files)".format(check, safe_group, len(batch)),
                    env = env,
                    execution_requirements = exec_reqs,
                )
                reports.append((report, "{}:{}".format(check, safe_group)))
    manifest = ctx.actions.declare_file(ctx.label.name + ".reports")
    ctx.actions.write(manifest, "".join([r.short_path + "\t" + lbl + "\n" for r, lbl in reports]))
    script = ctx.actions.declare_file(ctx.label.name + ".sh")
    exempt = ctx.file.exempt
    ctx.actions.write(script, _TEST.format(
        name = ctx.label.name,
        file_count = file_count,
        batch_count = len(reports),
        checks = ", ".join(ctx.attr.checks),
        manifest = manifest.short_path,
        exempt = exempt.short_path if exempt else "/dev/null",
    ), is_executable = True)
    runfiles = [manifest] + [r for r, _ in reports] + ([exempt] if exempt else [])
    return [DefaultInfo(executable = script, runfiles = ctx.runfiles(files = runfiles))]

_OPTIONAL_TOOL_ATTRS = {
    "tool_actionlint": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "tool_buildifier": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "cfg_buildifier": attr.label(allow_single_file = True),
    "cfg_buildifier_tables": attr.label(allow_single_file = True),
    "tool_clang_format": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "tool_dprint": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "cfg_dprint": attr.label(allow_single_file = True),
    "cfg_dprint_plugins": attr.label_list(allow_files = True),
    "tool_ruff": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "cfg_ruff": attr.label(allow_single_file = True),
    "tool_rumdl": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "cfg_rumdl": attr.label(allow_single_file = True),
    "tool_rustfmt": attr.label(cfg = "exec"),
    "cfg_rustfmt": attr.label(allow_single_file = True),
    "tool_shellcheck": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "cfg_shellcheck": attr.label(allow_single_file = True),
    "tool_shfmt": attr.label(executable = True, cfg = "exec", allow_single_file = True),
    "tool_swift_format": attr.label(executable = True, cfg = "exec"),
    "cfg_swift_format": attr.label(allow_single_file = True),
    "tool_swift_lint": attr.label(executable = True, cfg = "exec"),
    "cfg_swift_lint": attr.label(allow_single_file = True),
    "cfg_xcode": attr.label(allow_single_file = True),
}

_lint_test = rule(
    implementation = _lint_test_impl,
    doc = "Checks every file of srcs (lint_files() groups) that the named checks apply to; see CHECKS.",
    attrs = dict(_OPTIONAL_TOOL_ATTRS, **{
        "checks": attr.string_list(mandatory = True, doc = "names from CHECKS"),
        "exempt": attr.label(allow_single_file = True, doc = "workspace paths, one a line, whose checks must fail"),
        "rust_modules": attr.label_list(allow_files = [".rs"], doc = "files outside srcs that a Rust file of srcs declares as a module, which rustfmt reads but does not check"),
        "srcs": attr.label_list(allow_files = True, mandatory = True, doc = "lint_files() groups"),
    }),
    test = True,
)

def lint_test(name, srcs, checks, **kwargs):
    """Macro attaching only the lint/format tool labels required by `checks`."""
    needed = {}
    for check in checks:
        if check not in _CHECK_DEPS:
            fail("unknown check {} (known: {})".format(check, ", ".join(sorted(_CHECK_DEPS))))
        for dep in _CHECK_DEPS[check]:
            needed[dep] = _ALL_TOOL_DEFAULTS[dep]
    _lint_test(name = name, srcs = srcs, checks = checks, **dict(needed, **kwargs))

# The formatters in fix mode, each over its files (relative to the workspace root, the working directory).
_FORMAT = """\
#!/bin/bash
# Formats the files `bazel run {label}` was built with, in place. With arguments, only those files and the files
# under those directories. (/bin/bash is 3.2 on macOS: no set -u with empty arrays, no namerefs, no mapfile.)
set -eo pipefail
runfiles="$PWD"
CLANG_FORMAT="$runfiles/{clang_format}"
RUFF="$runfiles/{ruff}"
BUILDIFIER="$runfiles/{buildifier}"
SHFMT="$runfiles/{shfmt}"
RUSTFMT="$runfiles/{rustfmt}"
RUMDL="$runfiles/{rumdl}"
DPRINT="$runfiles/{dprint}"
DPRINT_PLUGINS=({dprint_plugins})
SWIFT_FORMAT="$runfiles/{swift_format}"
export DPRINT_CACHE_DIR="$(mktemp -d)" NO_COLOR=1
trap 'rm -rf "$DPRINT_CACHE_DIR"' EXIT
cd "$BUILD_WORKSPACE_DIRECTORY"
ARGS=("$@")

pick() {{
    # The files of the named list, limited to the command line's paths when there are any (bash 3.2: no namerefs).
    local f a
    eval 'set -- "${{'"$1"'[@]}}"'
    for f in "$@"; do
        if [ "${{#ARGS[@]}}" -eq 0 ]; then echo "$f"; continue; fi
        for a in "${{ARGS[@]}}"; do
            a="${{a%/}}"
            if [ "$f" = "$a" ] || [ "${{f#"$a"/}}" != "$f" ]; then echo "$f"; break; fi
        done
    done
}}

run() {{
    # run NAME LIST COMMAND...: COMMAND FILE... over the picked files of LIST, four batches at a time (a shared machine).
    local name="$1" list="$2" files
    shift 2
    files="$(pick "$list")"
    [ -n "$files" ] || return 0
    printf '%s\\n' "$files" | tr '\\n' '\\0' | xargs -0 -n 64 -P 4 "$@"
    echo "{label}: $name: $(printf '%s\\n' "$files" | wc -l | tr -d ' ') files"
}}

C_FILES=({c_files})
PY_FILES=({py_files})
STARLARK_FILES=({starlark_files})
SH_FILES=({sh_files})
RS_FILES=({rs_files})
MD_FILES=({md_files})
DATA_FILES=({data_files})
SWIFT_FILES=({swift_files})

run clang-format C_FILES "$CLANG_FORMAT" -i --style=file --fallback-style=none
run ruff PY_FILES "$RUFF" format --quiet --no-cache --config ruff.toml
run buildifier STARLARK_FILES "$BUILDIFIER" -mode=fix -lint=off -config=.buildifier.json
run shfmt SH_FILES "$SHFMT" -w {shfmt_style}
run rustfmt RS_FILES "$RUSTFMT" --config-path rustfmt.toml
run rumdl MD_FILES "$RUMDL" fmt --no-cache --silent --color never --config .rumdl.toml
run SwiftFormat SWIFT_FILES "$SWIFT_FORMAT" --quiet --cache ignore --symlinks follow --config .swiftformat
# dprint takes the plugins after the files.
run dprint DATA_FILES bash -c 'exec "$0" fmt --config dprint.json "$@" --plugins '"${{DPRINT_PLUGINS[*]}}" "$DPRINT"
"""

def _quote(paths):
    return " ".join(["'{}'".format(p) for p in paths])

def _format_runner_impl(ctx):
    t = _tools(ctx)
    files = [f for f in ctx.files.srcs if f.is_source]
    script = ctx.actions.declare_file(ctx.label.name + ".sh")
    rlocation = lambda f: f.short_path
    ctx.actions.write(script, _FORMAT.format(
        label = str(ctx.label),
        clang_format = rlocation(t.clang_format),
        ruff = rlocation(t.ruff),
        buildifier = rlocation(t.buildifier),
        shfmt = rlocation(t.shfmt),
        rustfmt = rlocation(t.rustfmt),
        rumdl = rlocation(t.rumdl),
        dprint = rlocation(t.dprint),
        dprint_plugins = " ".join(['"$runfiles/{}"'.format(rlocation(p)) for p in t.dprint_plugins]),
        shfmt_style = " ".join(SHFMT_STYLE),
        swift_format = rlocation(t.swift_format),
        c_files = _quote([f.short_path for f in files if _is_c(f)]),
        py_files = _quote([f.short_path for f in files if _is_py(f)]),
        starlark_files = _quote([f.short_path for f in files if _is_starlark(f)]),
        sh_files = _quote([f.short_path for f in files if _is_sh(f)]),
        rs_files = _quote([f.short_path for f in files if _is_rs(f)]),
        md_files = _quote([f.short_path for f in files if _is_md(f)]),
        data_files = _quote([f.short_path for f in files if _is_data(f)]),
        swift_files = _quote([f.short_path for f in files if _is_swift(f)]),
    ), is_executable = True)
    tools = [t.clang_format, t.ruff, t.buildifier, t.shfmt, t.rustfmt, t.rumdl, t.dprint, t.swift_format] + t.dprint_plugins
    return [DefaultInfo(
        executable = script,
        runfiles = ctx.runfiles(files = tools, transitive_files = t.rustfmt_files),
    )]

_FORMAT_TOOL_ATTRS = {
    "_buildifier": attr.label(default = "@buildifier//file", executable = True, cfg = "exec", allow_single_file = True),
    "_buildifier_config": attr.label(default = "//:.buildifier.json", allow_single_file = True),
    "_buildifier_tables": attr.label(default = "//:.buildifier-tables.json", allow_single_file = True),
    "_clang_format": attr.label(default = "@llvm//:bin/clang-format", executable = True, cfg = "exec", allow_single_file = True),
    "_dprint": attr.label(default = "@dprint//:dprint", executable = True, cfg = "exec", allow_single_file = True),
    "_dprint_config": attr.label(default = "//:dprint.json", allow_single_file = True),
    "_dprint_plugins": attr.label_list(default = ["@dprint_plugin_json//file", "@dprint_plugin_toml//file", "@dprint_plugin_yaml//file"], allow_files = True),
    "_ruff": attr.label(default = "@ruff//:ruff", executable = True, cfg = "exec", allow_single_file = True),
    "_ruff_config": attr.label(default = "//:ruff.toml", allow_single_file = True),
    "_rumdl": attr.label(default = "@rumdl//:rumdl", executable = True, cfg = "exec", allow_single_file = True),
    "_rumdl_config": attr.label(default = "//:.rumdl.toml", allow_single_file = True),
    "_rustfmt": attr.label(default = "@rules_rust//rust/toolchain:current_rustfmt_toolchain", cfg = "exec"),
    "_rustfmt_config": attr.label(default = "//:rustfmt.toml", allow_single_file = True),
    "_shellcheck": attr.label(default = "@shellcheck//:shellcheck", executable = True, cfg = "exec", allow_single_file = True),
    "_shellcheck_config": attr.label(default = "//:.shellcheckrc", allow_single_file = True),
    "_shfmt": attr.label(default = "@shfmt//file", executable = True, cfg = "exec", allow_single_file = True),
    "_swift_format": attr.label(default = "@swiftformat//:swiftformat", executable = True, cfg = "exec"),
    "_swift_format_config": attr.label(default = "//:.swiftformat", allow_single_file = True),
    "_actionlint": attr.label(default = "@actionlint//:actionlint", executable = True, cfg = "exec", allow_single_file = True),
}

format_runner = rule(
    implementation = _format_runner_impl,
    doc = "`bazel run` target that formats srcs (lint_files() groups) in place.",
    attrs = dict(_FORMAT_TOOL_ATTRS, **{
        "srcs": attr.label_list(allow_files = True, mandatory = True, doc = "lint_files() groups"),
    }),
    executable = True,
)
