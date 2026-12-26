"""The IPSWs' members, fetched by HTTP range request (no full IPSW download), one set per IPSW kind (pins.bzl).

Each member of each pinned kind is its own repository (@ipsw_<kind>_<role>), so building something that needs the
16 MB kernelcache never fetches the 5 GB OS image. Bazel downloads exactly the member's stored bytes with a `Range`
header and checks them against the pinned sha256, which puts them in the repository cache (content-addressed, shared
by every output base). The member repositories are reproducible, so the repository contents cache keeps each one once
and every output base's external/ holds a symlink to it.

A stored member (the OS dmg) is used as fetched. A deflated one is inflated by a build action (ipsw_inflate,
//ipsw:inflate) that checks the content against its pin; only the deflated bytes live in the repository cache. An Apple
Encrypted Archive (iOS 26 and later: OS.dmg.aea, the SystemOS cryptex) is decrypted the same way (ipsw_aea_decrypt) with
its pinned aea_key.

@ipsw is the hub the build names members by: @ipsw//:<role> (kernelcache, os, system_cryptex, ...) is the member of
the kind --//ipsw:kind selects (a select() over //ipsw:<kind>). //ipsw:current gives rules the
selected kind's identity and derived pins (IpswInfo). Nothing outside pins.bzl names a build or a member file.

@ipsw//:crawl_tree, :crawl_inventory and :crawl_qc are the selected kind's Metal libraries, crawled once per pin by a
repository (@ipsw_<kind>_crawl, gpu/seed/crawl.bzl) that keeps the crawl and not the images: the shader seed reads
them, so building it never needs the OS image or the cryptexes.
"""

load("@bazel_skylib//lib:selects.bzl", "selects")
load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo", "string_flag")
load("//gpu/seed:crawl.bzl", "QUARTZCORE", "shader_crawl_repository")
load(":member.bzl", "ipsw_member")
load(":os_files.bzl", "os_files_repository")
load(":pins.bzl", "DEFAULT_KIND", "IPSWS")

# Members above this are inflated only on demand (the SD install): they stay out of `bazel build //...`.
_LARGE = 256 << 20

# The members a crawl reads, and what the hub names of a crawl repository.
_CRAWLED = ("os", "system_cryptex", "app_cryptex")
_CRAWL_TARGETS = {
    "crawl_inventory": ":inventory.json",
    "crawl_qc": ":tree/" + QUARTZCORE,
    "crawl_tree": ":tree",
}
_OS_FILES_TARGETS = {
    "os_installd": ":files/usr/libexec/installd",
    "os_migration_files": ":migration_files",
    "os_system_version": ":files/System/Library/CoreServices/SystemVersion.plist",
}
_LAUNCHD_CATALOG_TARGETS = {
    "os_launchd_catalog": ":files/System/Library/xpc/launchd.plist",
    "os_launchd_catalog_signature": ":files/System/Library/xpc/launchd.plist.sig",
}

def pinned_kinds():
    return [kind for kind, ipsw in IPSWS.items() if ipsw.get("members")]

def _filename(pin):
    return pin["member"].split("/")[-1]

def _ipsw_hub_impl(rctx):
    lines = ['package(default_visibility = ["//visibility:public"])', ""]
    for role, by_kind in sorted(json.decode(rctx.attr.members).items()):
        lines.append("alias(")
        lines.append('    name = "{}",'.format(role))
        lines.append("    actual = select({")
        for kind, actual in sorted(by_kind.items()):
            lines.append('        "@@//ipsw:{}": "{}",'.format(kind, actual))
        lines.append("    }),")
        lines.append(")")
        lines.append("")

    # The deflated members' stored bytes, by kind, for //ipsw's inflate actions.
    for name, actual in sorted(rctx.attr.stored.items()):
        lines.append('alias(name = "{}", actual = "{}")'.format(name, actual))
    for name, target in sorted(_CRAWL_TARGETS.items()):
        lines.append("")
        lines.append("alias(")
        lines.append('    name = "{}",'.format(name))
        lines.append("    actual = select({")
        for kind, repo in sorted(rctx.attr.crawls.items()):
            actual = "@{}//{}".format(repo, target) if repo else "@@//ipsw:{}_unpinned".format(kind)
            lines.append('        "@@//ipsw:{}": "{}",'.format(kind, actual))
        lines.append("    }),")
        lines.append(")")
    for name, target in sorted(_OS_FILES_TARGETS.items()):
        lines.append("")
        lines.append("alias(")
        lines.append('    name = "{}",'.format(name))
        lines.append("    actual = select({")
        for kind, repo in sorted(rctx.attr.os_files.items()):
            actual = "@{}//{}".format(repo, target) if repo else "@@//ipsw:{}_unpinned".format(kind)
            lines.append('        "@@//ipsw:{}": "{}",'.format(kind, actual))
        lines.append("    }),")
        lines.append(")")
    for name, target in sorted(_LAUNCHD_CATALOG_TARGETS.items()):
        lines.append("")
        lines.append("alias(")
        lines.append('    name = "{}",'.format(name))
        lines.append("    actual = select({")
        for kind, repo in sorted(rctx.attr.launchd_catalogs.items()):
            actual = "@{}//{}".format(repo, target) if repo else "@@//ipsw:{}_unpinned".format(kind)
            lines.append('        "@@//ipsw:{}": "{}",'.format(kind, actual))
        lines.append("    }),")
        lines.append(")")
    rctx.file("BUILD.bazel", "\n".join(lines) + "\n")
    return rctx.repo_metadata(reproducible = True)

_ipsw_hub = repository_rule(
    implementation = _ipsw_hub_impl,
    attrs = {
        "members": attr.string(doc = "JSON: role -> {kind -> label of its file}"),
        "stored": attr.string_dict(doc = "stored_<kind>_<role> -> the deflated member's stored bytes"),
        "crawls": attr.string_dict(doc = "kind -> its crawl repository, or empty where the kind lacks a crawled member"),
        "os_files": attr.string_dict(doc = "kind -> its os_files repository, or empty where unpinned"),
        "launchd_catalogs": attr.string_dict(doc = "kind -> its os_files repository when it pins launchd_catalog, else empty"),
    },
)

def _ipsw_extension_impl(module_ctx):
    roles = {}
    for ipsw in IPSWS.values():
        for role in ipsw.get("members", {}):
            roles[role] = {}
    stored = {}
    for kind, ipsw in IPSWS.items():
        for role in roles:
            pin = ipsw.get("members", {}).get(role)
            if not pin:
                # A declared slot, or a kind without this member: analysis of anything that reads it fails, with why.
                roles[role][kind] = "@@//ipsw:{}_unpinned".format(kind)
                continue
            repo = "ipsw_{}_{}".format(kind, role)
            ipsw_member(
                name = repo,
                url = ipsw["url"],
                member = pin["member"],
                byte_range = "{}-{}".format(pin["offset"], pin["offset"] + pin["stored_size"] - 1),
                output = "stored.deflate" if pin["deflated"] else _filename(pin),
                sha256 = pin["sha256"],
            )
            if pin["deflated"]:
                roles[role][kind] = "@@//ipsw:{}_{}".format(kind, role)
                stored["stored_{}_{}".format(kind, role)] = "@{}//:stored.deflate".format(repo)
            elif pin.get("aea_key"):
                roles[role][kind] = "@@//ipsw:{}_{}".format(kind, role)
                stored["stored_{}_{}".format(kind, role)] = "@{}//:{}".format(repo, _filename(pin))
            else:
                roles[role][kind] = "@{}//:{}".format(repo, _filename(pin))
    crawls = {}
    os_files = {}
    launchd_catalogs = {}
    for kind, ipsw in IPSWS.items():
        members = ipsw.get("members", {})
        crawls[kind] = ""
        os_files[kind] = ""
        launchd_catalogs[kind] = ""
        if members.get("os") and ipsw.get("volumes", {}).get("os_volume_uuid"):
            derived = ipsw.get("derived", {})
            os_files[kind] = "ipsw_{}_os_files".format(kind)
            if derived.get("launchd_catalog_sha256"):
                launchd_catalogs[kind] = os_files[kind]
            os_files_repository(
                name = os_files[kind],
                url = ipsw["url"],
                pin = json.encode(members["os"]),
                build = ipsw["build"],
                volume_uuid = ipsw["volumes"]["os_volume_uuid"],
                launchd_catalog_sha256 = derived.get("launchd_catalog_sha256", ""),
                launchd_catalog_signature_sha256 = derived.get("launchd_catalog_signature_sha256", ""),
            )
        if [role for role in _CRAWLED if not members.get(role)]:
            continue
        crawls[kind] = "ipsw_{}_crawl".format(kind)
        shader_crawl_repository(
            name = crawls[kind],
            url = ipsw["url"],
            pins = json.encode({role: members[role] for role in _CRAWLED}),
        )
    _ipsw_hub(
        name = "ipsw",
        members = json.encode(roles),
        stored = stored,
        crawls = crawls,
        os_files = os_files,
        launchd_catalogs = launchd_catalogs,
    )
    return module_ctx.extension_metadata(reproducible = True)

ipsw = module_extension(implementation = _ipsw_extension_impl)

def ipsw_member_label(kind, role):
    """The file of a stored (not deflated) member of a pinned kind, for repository rules (which cannot select())."""
    pin = IPSWS[kind]["members"][role]
    if pin["deflated"] or pin.get("aea_key"):
        fail("{} {} is deflated or encrypted: only a build action makes its content".format(kind, role))
    return Label("@@+ipsw+ipsw_{}_{}//:{}".format(kind, role, _filename(pin)))

# --- The kind, and what rules read of it ----------------------------------------------------------------------------

_UNPINNED = ("IPSW kind {kind} is declared in ipsw/pins.bzl but not pinned (or lacks this member): " +
             "bazel run //ipsw:pin -- --kind=<its build> --replace={kind} <ipsw url> <product> <device class>")

IpswInfo = provider(
    doc = "The selected IPSW kind: its identity (pins.bzl, without the members) and derived pins.",
    fields = {
        "kind": "the kind's name (its build)",
        "build": "ProductBuildVersion",
        "version": "ProductVersion",
        "product": "the product type the members are for",
        "device_class": "the build identity's device class",
        "derived": "dict: the pins of what the build derives from the members",
        "pins": "the kind's pins.bzl entry without derived (what //install checks Preboot copies against)",
    },
)

def _ipsw_info_impl(ctx):
    kind = ctx.attr._kind[BuildSettingInfo].value
    ipsw = IPSWS[kind]
    if not ipsw.get("members"):
        fail(_UNPINNED.format(kind = kind))
    return [IpswInfo(
        kind = kind,
        build = ipsw["build"],
        version = ipsw["version"],
        product = ipsw["product"],
        device_class = ipsw["device_class"],
        derived = ipsw.get("derived", {}),
        pins = {k: v for k, v in ipsw.items() if k != "derived"},
    )]

ipsw_info = rule(
    implementation = _ipsw_info_impl,
    doc = "IpswInfo of the kind --//ipsw:kind selects.",
    attrs = {"_kind": attr.label(default = "//ipsw:kind")},
)

def _ipsw_unpinned_impl(ctx):
    fail(_UNPINNED.format(kind = ctx.attr.kind))

_ipsw_unpinned = rule(implementation = _ipsw_unpinned_impl, attrs = {"kind": attr.string()})

# inflate.py: inflating on one core, hashing and writing on another.
def _inflate_resources(_os, _inputs):
    return {"cpu": 2, "memory": 512}

def _ipsw_exec_proxy_impl(ctx):
    return [DefaultInfo(files = ctx.attr.actual[DefaultInfo].files)]

# Target-scoped flags (//bazel:*, //ipsw:kind) and --compilation_mode must not split multi-gigabyte IPSW member
# caches across debug/release/measure configs. Concrete per-kind rules carry no select() on //ipsw:kind, so
# cfg = "exec" gives one canonical exec_darwin_arm64-opt-exec output path across every configuration and worktree.
_ipsw_exec_proxy = rule(
    implementation = _ipsw_exec_proxy_impl,
    attrs = {
        "actual": attr.label(cfg = "exec", mandatory = True),
    },
)

def _ipsw_inflate_impl(ctx):
    out_dir = ctx.attr.out_dir or ctx.label.name
    out = ctx.actions.declare_file(out_dir + "/" + ctx.attr.filename)
    ctx.actions.run(
        executable = ctx.executable._inflate,
        arguments = [ctx.file.src.path, out.path, ctx.attr.content_sha256],
        inputs = [ctx.file.src],
        outputs = [out],
        mnemonic = "IpswInflate",
        progress_message = "Inflating the IPSW's " + ctx.attr.filename,
        resource_set = _inflate_resources,
    )
    return [DefaultInfo(files = depset([out]))]

_ipsw_inflate = rule(
    implementation = _ipsw_inflate_impl,
    doc = "A deflated IPSW member's content (<out_dir>/<filename>), checked against its content sha256.",
    attrs = {
        "out_dir": attr.string(),
        "src": attr.label(mandatory = True, allow_single_file = True, doc = "the member's stored (deflated) bytes"),
        "filename": attr.string(mandatory = True),
        "content_sha256": attr.string(mandatory = True),
        "_inflate": attr.label(default = "//ipsw:inflate", executable = True, cfg = "exec"),
    },
)

def ipsw_inflate(name, visibility = None, tags = None, **kwargs):
    """A deflated IPSW member's content (<name>/<filename>), evaluated in the canonical exec configuration."""
    impl_name = name + "_exec"
    _ipsw_inflate(
        name = impl_name,
        out_dir = name,
        tags = ["manual"],
        visibility = ["//visibility:private"],
        **kwargs
    )
    _ipsw_exec_proxy(
        name = name,
        actual = ":" + impl_name,
        tags = tags,
        visibility = visibility,
    )

def _ipsw_aea_decrypt_impl(ctx):
    out_dir = ctx.attr.out_dir or ctx.label.name
    out = ctx.actions.declare_file(out_dir + "/" + ctx.attr.filename)
    ctx.actions.run_shell(
        command = """\
set -eu
/usr/bin/aea decrypt -i "$1" -o "$2" -key-value "$3"
got=$(/usr/bin/openssl dgst -sha256 -r "$2" | /usr/bin/awk '{print $1}')
if [ "$got" != "$4" ]; then
    echo "$2: decrypted content is $got, pinned $4" >&2
    rm -f "$2"
    exit 1
fi
""",
        arguments = [ctx.file.src.path, out.path, ctx.attr.key, ctx.attr.content_sha256],
        inputs = [ctx.file.src],
        outputs = [out],
        mnemonic = "IpswAeaDecrypt",
        progress_message = "Decrypting the IPSW's " + ctx.attr.filename,
        resource_set = _inflate_resources,
        execution_requirements = {"requires-darwin": ""},
    )
    return [DefaultInfo(files = depset([out]))]

_ipsw_aea_decrypt = rule(
    implementation = _ipsw_aea_decrypt_impl,
    doc = "An AEA member's content (<out_dir>/<filename>), decrypted by /usr/bin/aea and checked against its content sha256.",
    attrs = {
        "out_dir": attr.string(),
        "content_sha256": attr.string(mandatory = True),
        "filename": attr.string(mandatory = True),
        "key": attr.string(mandatory = True, doc = "aea decrypt's -key-value"),
        "src": attr.label(mandatory = True, allow_single_file = True, doc = "the member's stored archive"),
    },
)

def ipsw_aea_decrypt(name, visibility = None, tags = None, **kwargs):
    """An AEA member's content (<name>/<filename>), evaluated in the canonical exec configuration without Python deps."""
    impl_name = name + "_exec"
    _ipsw_aea_decrypt(
        name = impl_name,
        out_dir = name,
        tags = ["manual"],
        visibility = ["//visibility:private"],
        **kwargs
    )
    _ipsw_exec_proxy(
        name = name,
        actual = ":" + impl_name,
        tags = tags,
        visibility = visibility,
    )

def kinds_where(field, value):
    """The kinds whose pins.bzl entry has field == value.

    Args:
        field: a key of a kind's entry ("ios", "xnu").
        value: the value it must have.

    Returns:
        The kinds, sorted.
    """
    return sorted([kind for kind, ipsw in IPSWS.items() if ipsw.get(field) == value])

def ios_version(kind):
    """The kind's iOS major version (pins.bzl's ios).

    Args:
        kind: an IPSW kind.

    Returns:
        The version, an int.
    """
    return int(IPSWS[kind]["ios"])

def kernel_virt_base(kind):
    """The kind's pinned kernel_virt_base (pins.bzl's derived): the prelinked kernel's lowest segment, as hex.

    Args:
        kind: an IPSW kind.

    Returns:
        The base, a "0x..." string.
    """
    base = IPSWS[kind].get("derived", {}).get("kernel_virt_base")
    if not base:
        fail("IPSW kind {} has no derived kernel_virt_base in ipsw/pins.bzl".format(kind))
    return base

def os_volume_uuid(kind):
    """The kind's System volume UUID (pins.bzl's "volumes"): what /chosen/root-matching names.

    Args:
        kind: an IPSW kind.

    Returns:
        The UUID, upper case.
    """
    volumes = IPSWS[kind].get("volumes")
    if not volumes:
        fail("IPSW kind {} has no \"volumes\" in ipsw/pins.bzl".format(kind))
    return volumes["os_volume_uuid"].upper()

# Where the image builder stages the cryptex images on Preboot (tools/install/stages.py STAGING).
_CRYPTEX_STAGING = "/private/preboot/Switch-Staging/"

def _ipsw_volumes_header_impl(ctx):
    kind = ctx.attr.kind or ctx.attr._kind[BuildSettingInfo].value
    volumes = IPSWS[kind].get("volumes")
    if not volumes:
        fail("IPSW kind {} has no \"volumes\" in ipsw/pins.bzl".format(kind))
    lines = ["// IPSW kind {}'s build and volumes (ipsw/pins.bzl), as the image builder lays them out.".format(kind)]
    lines += ctx.attr.lines
    lines.append("#define SWITCH_IPSW_BUILD \"{}\"".format(IPSWS[kind]["build"]))

    # The preprocessor cannot compare strings: per-kind data selects on these.
    lines.append("#define SWITCH_IPSW_KIND_{} 1".format(IPSWS[kind]["build"]))
    lines.append("#define SWITCH_IPSW_DEVICE_{} 1".format(IPSWS[kind]["device_class"].upper()))
    for macro, key in (
        ("SWITCH_OS_VOLUME_UUID", "os_volume_uuid"),
        ("SWITCH_SYSTEM_CRYPTEX_UUID", "system_cryptex_uuid"),
        ("SWITCH_APP_CRYPTEX_UUID", "app_cryptex_uuid"),
    ):
        lines.append("#define {} \"{}\"".format(macro, volumes[key].upper()))
    for macro, key in (
        ("SWITCH_SYSTEM_CRYPTEX_IMAGE", "system_cryptex_image"),
        ("SWITCH_APP_CRYPTEX_IMAGE", "app_cryptex_image"),
    ):
        lines.append("#define {} \"{}{}\"".format(macro, _CRYPTEX_STAGING, volumes[key]))
    ctx.actions.write(ctx.outputs.out, "\n".join(lines) + "\n")

ipsw_volumes_header = rule(
    implementation = _ipsw_volumes_header_impl,
    doc = "A C header naming the selected kind's build (SWITCH_IPSW_BUILD; SWITCH_IPSW_KIND_<build> and " +
          "SWITCH_IPSW_DEVICE_<DEVICE CLASS> as 1 for #if), System volume and cryptexes " +
          "(SWITCH_OS_VOLUME_UUID, SWITCH_{SYSTEM,APP}_CRYPTEX_{UUID,IMAGE}): what the kernel finds and mounts at boot.",
    attrs = {
        "out": attr.output(mandatory = True),
        "lines": attr.string_list(doc = "lines written before the volumes'"),
        "kind": attr.string(doc = "this kind's header instead of the selected kind's (host tests of each kind)"),
        "_kind": attr.label(default = "//ipsw:kind"),
    },
)

def config_setting_any(name, settings, visibility):
    """A config_setting matching any of settings.

    Args:
        name: the setting's name.
        settings: one or more labels of config_settings.
        visibility: its visibility.
    """
    if len(settings) == 1:
        native.alias(name = name, actual = settings[0], visibility = visibility)
    else:
        selects.config_setting_group(name = name, match_any = settings, visibility = visibility)

def ipsw_kinds():  # buildifier: disable=unnamed-macro
    """The kind flag and what selects on it, in //ipsw.

    A config_setting per kind and per iOS major (ios<major>), the deflated members inflated (<kind>_<role>), the
    unpinned stand-ins (<kind>_unpinned) and :current (IpswInfo).
    """
    string_flag(
        name = "kind",
        build_setting_default = DEFAULT_KIND,
        scope = "target",
        values = list(IPSWS),
        visibility = ["//visibility:public"],
    )
    roles = {role: True for ipsw in IPSWS.values() for role in ipsw.get("members", {})}
    for kind, ipsw in IPSWS.items():
        native.config_setting(
            name = kind,
            flag_values = {":kind": kind},
            visibility = ["//visibility:public"],
        )
        if [role for role in roles if role not in ipsw.get("members", {})] or not ipsw.get("derived", {}).get("launchd_catalog_sha256"):
            # What @ipsw//:<role> selects for a declared slot (or a kind without that member): analysis fails with
            # the pin command. Manual, so `bazel build //...` does not analyze it.
            _ipsw_unpinned(name = kind + "_unpinned", kind = kind, tags = ["manual"], visibility = ["//visibility:public"])
        for role, pin in ipsw.get("members", {}).items():
            if pin.get("aea_key"):
                ipsw_aea_decrypt(
                    name = "{}_{}".format(kind, role),
                    src = "@ipsw//:stored_{}_{}".format(kind, role),
                    filename = _filename(pin).removesuffix(".aea"),
                    key = pin["aea_key"],
                    content_sha256 = pin["content_sha256"],
                    tags = ["manual"],
                    visibility = ["//visibility:public"],
                )
                continue
            if not pin["deflated"]:
                continue
            large = pin["stored_size"] > _LARGE
            ipsw_inflate(
                name = "{}_{}".format(kind, role),
                src = "@ipsw//:stored_{}_{}".format(kind, role),
                filename = _filename(pin),
                content_sha256 = pin["content_sha256"],
                # Only the SD install reads the large ones: `bazel build //...` leaves them alone.
                tags = ["manual"] if large else [],
                visibility = ["//visibility:public"],
            )
    for major in sorted({ipsw["ios"]: True for ipsw in IPSWS.values() if ipsw.get("ios")}):
        config_setting_any(
            name = "ios" + major,
            settings = [":" + kind for kind in kinds_where("ios", major)],
            visibility = ["//visibility:public"],
        )
    ipsw_info(name = "current", visibility = ["//visibility:public"])
