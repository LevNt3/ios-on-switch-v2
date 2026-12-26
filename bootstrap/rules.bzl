"""Build the adapted package manager and hook engine, then assemble one Data seed."""

LAUNCHCTL_ROOT = Label("@bootstrap_launchctl//:Info.plist").workspace_root

BootstrapDevelopmentInfo = provider(
    doc = "The signed development debs and their record.json.",
    fields = {
        "record": "File: record.json describing the development packages and SSH metadata",
        "packages": "dict[str, File]: package name -> its declared .deb File",
    },
)

def _root(files, suffix):
    candidates = [file for file in files if file.path.endswith(suffix)]
    if not candidates:
        fail("missing source marker ending in " + suffix)
    marker = sorted([(len(file.path), file.path) for file in candidates])[0][1]
    return marker[:-len(suffix)].rstrip("/")

def _source_impl(ctx):
    out = ctx.actions.declare_directory(ctx.label.name)
    args = ctx.actions.args()
    args.add("--source", _root(ctx.files.srcs, "/" + ctx.attr.project + ".xcodeproj/project.pbxproj"))
    args.add("--xcode-env", ctx.file._xcode_env)
    args.add("--out", out.path)
    inputs = ctx.files.srcs + [ctx.file._xcode_env, ctx.file._xcode_identity]
    for target, name in ctx.attr.dependencies.items():
        files = target.files.to_list()
        args.add("--dependency", name + "=" + _root(files, "/Package.swift"))
        inputs += files
    ctx.actions.run(
        executable = ctx.executable.tool,
        arguments = [args],
        inputs = inputs,
        outputs = [out],
        # SwiftPM runs manifests in its own macOS sandbox.
        execution_requirements = {"requires-darwin": "", "no-sandbox": ""},
        mnemonic = "BootstrapSources",
        progress_message = "Building " + ctx.attr.project + " for the Switch rootless bootstrap",
    )
    return [DefaultInfo(files = depset([out]))]

xcode_source_product = rule(
    implementation = _source_impl,
    attrs = {
        "srcs": attr.label(allow_files = True, mandatory = True),
        "project": attr.string(mandatory = True),
        "dependencies": attr.label_keyed_string_dict(),
        "tool": attr.label(executable = True, cfg = "exec", mandatory = True),
        "_xcode_env": attr.label(default = "@xcode//:xcode.env", allow_single_file = True),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

def _payload_impl(ctx):
    base_tar = ctx.actions.declare_file(ctx.label.name + ".base.tar")
    base_provenance = ctx.actions.declare_file(ctx.label.name + ".base-provenance.json")
    args = ctx.actions.args()
    args.add("base")
    args.add("--base", ctx.file.base)
    args.add("--sources", ctx.file.sources)
    args.add("--zstd-lib", ctx.file._zstd)
    args.add("--out-tar", base_tar)
    args.add("--out-provenance", base_provenance)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [ctx.file.base, ctx.file.sources, ctx.file._zstd],
        outputs = [base_tar, base_provenance],
        execution_requirements = {"requires-darwin": ""},
        mnemonic = "BootstrapBase",
        progress_message = "Signing the pinned Procursus bootstrap base",
    )

    sileo_deb = ctx.actions.declare_file(ctx.label.name + ".packages/sileo.deb")
    args = ctx.actions.args()
    args.add("sileo-deb")
    args.add("--sileo-deb", ctx.file.sileo_deb)
    args.add("--sileo-built", ctx.file.sileo_built.path)
    args.add("--out", sileo_deb)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [ctx.file.sileo_deb, ctx.file.sileo_built],
        outputs = [sileo_deb],
        execution_requirements = {"requires-darwin": ""},
        mnemonic = "BootstrapSileoDeb",
        progress_message = "Signing and packaging Sileo for the bootstrap",
    )

    ellekit_deb = ctx.actions.declare_file(ctx.label.name + ".packages/ellekit.deb")
    args = ctx.actions.args()
    args.add("ellekit-deb")
    args.add("--built", ctx.file.built.path)
    args.add("--out", ellekit_deb)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [ctx.file.built],
        outputs = [ellekit_deb],
        execution_requirements = {"requires-darwin": ""},
        mnemonic = "BootstrapEllekitDeb",
        progress_message = "Signing and packaging ElleKit for the bootstrap",
    )

    uikittools_deb = ctx.actions.declare_file(ctx.label.name + ".packages/uikittools.deb")
    args = ctx.actions.args()
    args.add("uikittools-deb")
    args.add("--base-tar", base_tar)
    args.add("--uicache", ctx.file.uicache)
    args.add("--sbreload", ctx.file.sbreload)
    args.add("--out", uikittools_deb)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [base_tar, ctx.file.uicache, ctx.file.sbreload],
        outputs = [uikittools_deb],
        mnemonic = "BootstrapUikittoolsDeb",
        progress_message = "Packaging uikittools for the bootstrap",
    )

    launchctl_deb = ctx.actions.declare_file(ctx.label.name + ".packages/launchctl.deb")
    args = ctx.actions.args()
    args.add("launchctl-deb")
    args.add("--base-tar", base_tar)
    args.add("--launchctl", ctx.file.launchctl)
    args.add("--launchctl-license", ctx.file._launchctl_license)
    args.add("--out", launchctl_deb)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [base_tar, ctx.file.launchctl, ctx.file._launchctl_license],
        outputs = [launchctl_deb],
        mnemonic = "BootstrapLaunchctlDeb",
        progress_message = "Packaging launchctl for the bootstrap",
    )

    out = ctx.actions.declare_file(ctx.label.name + ".tar")
    manifest = ctx.actions.declare_file(ctx.label.name + ".manifest.json")
    args = ctx.actions.args()
    args.add("merge")
    args.add("--base-tar", base_tar)
    args.add("--base-provenance", base_provenance)
    args.add("--sources", ctx.file.sources)
    args.add("--sileo-deb", sileo_deb)
    args.add("--ellekit-deb", ellekit_deb)
    args.add("--uikittools-deb", uikittools_deb)
    args.add("--launchctl-deb", launchctl_deb)
    args.add("--out", out)
    args.add("--manifest", manifest)
    merge_inputs = [base_tar, base_provenance, ctx.file.sources, sileo_deb, ellekit_deb, uikittools_deb, launchctl_deb]
    if ctx.attr.development:
        dev = ctx.attr.development[BootstrapDevelopmentInfo]
        args.add("--development", dev.record)
        merge_inputs.append(dev.record)
        for pkg_name in sorted(dev.packages):
            deb = dev.packages[pkg_name]
            args.add("--development-deb", pkg_name + "=" + deb.path)
            merge_inputs.append(deb)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = merge_inputs,
        outputs = [out, manifest],
        mnemonic = "BootstrapPayload",
        progress_message = "Assembling the rootless Sileo bootstrap",
    )

    return [
        DefaultInfo(files = depset([out])),
        OutputGroupInfo(
            manifest = depset([manifest]),
            packages = depset([sileo_deb, ellekit_deb, uikittools_deb, launchctl_deb]),
            managed_sileo = depset([sileo_deb]),
            managed_ellekit = depset([ellekit_deb]),
            managed_uikittools = depset([uikittools_deb]),
            managed_launchctl = depset([launchctl_deb]),
        ),
    ]

bootstrap_payload = rule(
    implementation = _payload_impl,
    attrs = {
        "base": attr.label(allow_single_file = True, mandatory = True),
        "sileo_built": attr.label(allow_single_file = True, mandatory = True),
        "sileo_deb": attr.label(allow_single_file = True, mandatory = True),
        "built": attr.label(allow_single_file = True, mandatory = True),
        "development": attr.label(providers = [BootstrapDevelopmentInfo]),
        "uicache": attr.label(default = "//drivers/SwitchAppRegistration:switch-appregd", allow_single_file = True),
        "sbreload": attr.label(default = "//bootstrap/respring:sbreload", allow_single_file = True),
        "launchctl": attr.label(default = "//bootstrap/launchctl:launchctl", allow_single_file = True),
        "_launchctl_license": attr.label(default = "@bootstrap_launchctl//:LICENSE", allow_single_file = True),
        "sources": attr.label(default = "//bootstrap:sources.json", allow_single_file = True),
        "_zstd": attr.label(default = "//bootstrap:zstd", allow_single_file = True, cfg = "exec"),
        "_tool": attr.label(default = "//bootstrap:assemble", executable = True, cfg = "exec"),
    },
)

_UPSTREAM_DEVELOPMENT_PACKAGES = ["openssh-client", "openssh-sftp-server", "openssh-server", "top"]
DEVELOPMENT_PACKAGES = ["openssh-client", "openssh-sftp-server", "openssh-server", "switch-ssh", "top"]

def _development_impl(ctx):
    upstream_sources = {
        "openssh-client": ctx.file.openssh_client,
        "openssh-sftp-server": ctx.file.openssh_sftp_server,
        "openssh-server": ctx.file.openssh_server,
        "top": ctx.file.top,
    }
    upstream_debs = {
        name: ctx.actions.declare_file(ctx.label.name + "." + name + ".deb")
        for name in _UPSTREAM_DEVELOPMENT_PACKAGES
    }
    upstream_record = ctx.actions.declare_file(ctx.label.name + ".upstream.json")
    args = ctx.actions.args()
    args.add("upstream")
    for name in _UPSTREAM_DEVELOPMENT_PACKAGES:
        args.add("--" + name, upstream_sources[name])
        args.add("--out-" + name, upstream_debs[name])
    args.add("--zstd-lib", ctx.file._zstd)
    args.add("--record", upstream_record)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = list(upstream_sources.values()) + [ctx.file._zstd],
        outputs = list(upstream_debs.values()) + [upstream_record],
        execution_requirements = {"requires-darwin": ""},
        mnemonic = "BootstrapDevelopmentUpstream",
        progress_message = "Signing pinned upstream development SSH and top packages",
    )

    switch_ssh_deb = ctx.actions.declare_file(ctx.label.name + ".switch-ssh.deb")
    record = ctx.actions.declare_file(ctx.label.name + ".record.json")
    args = ctx.actions.args()
    args.add("switch-ssh")
    args.add("--wrapper", ctx.file.wrapper)
    args.add("--switch-threads", ctx.file.switch_threads)
    args.add("--switch-ctl", ctx.file.switch_ctl)
    args.add("--upstream-record", upstream_record)
    args.add("--out-deb", switch_ssh_deb)
    args.add("--out-record", record)
    ctx.actions.run(
        executable = ctx.executable._tool,
        arguments = [args],
        inputs = [ctx.file.wrapper, ctx.file.switch_threads, ctx.file.switch_ctl, upstream_record],
        outputs = [switch_ssh_deb, record],
        execution_requirements = {"requires-darwin": ""},
        mnemonic = "BootstrapDevelopmentSwitchSsh",
        progress_message = "Packaging switch-ssh development integration",
    )

    all_debs = dict(upstream_debs)
    all_debs["switch-ssh"] = switch_ssh_deb
    groups = {name.replace("-", "_"): depset([deb]) for name, deb in all_debs.items()}
    groups["packages"] = depset(list(all_debs.values()) + [record])
    return [
        DefaultInfo(files = depset(list(all_debs.values()) + [record])),
        BootstrapDevelopmentInfo(record = record, packages = all_debs),
        OutputGroupInfo(**groups),
    ]

bootstrap_development = rule(
    implementation = _development_impl,
    attrs = {
        "openssh_client": attr.label(allow_single_file = True, mandatory = True),
        "openssh_sftp_server": attr.label(allow_single_file = True, mandatory = True),
        "openssh_server": attr.label(allow_single_file = True, mandatory = True),
        "top": attr.label(allow_single_file = True, mandatory = True),
        "wrapper": attr.label(default = "//bootstrap:switch-sshd.sh", allow_single_file = True),
        "switch_threads": attr.label(default = "//bootstrap/threads:switch-threads", allow_single_file = True),
        "switch_ctl": attr.label(default = "//bootstrap/ctl:switch-ctl", allow_single_file = True),
        "_zstd": attr.label(default = "//bootstrap:zstd", allow_single_file = True, cfg = "exec"),
        "_tool": attr.label(default = "//bootstrap:development_tool", executable = True, cfg = "exec"),
    },
)
