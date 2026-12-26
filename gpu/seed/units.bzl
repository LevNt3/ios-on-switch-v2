"""Semantic library domains and compilation units for metal_seed and seed_pipeline_pack.

This file is the single source of truth for partitioning crawled `.metallib` Files in Starlark
and routing corpus/plan lines in Python (via the JSON written by `write_domains_spec`).
"""

# Ordered (domain, prefixes) for crawled tree/root/ paths (leading '/').
# First matching prefix wins, so specific MPS subframeworks precede `mps_other`.
DOMAIN_RULES = [
    ("quartzcore", [
        "/System/Library/Frameworks/QuartzCore.framework/",
    ]),
    ("renderbox", [
        "/System/Library/PrivateFrameworks/RenderBox.framework/",
        "/System/Library/PrivateFrameworks/IconRendering.framework/",
    ]),
    ("mps_nn", [
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNeuralNetwork.framework/",
    ]),
    ("mps_image", [
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSImage.framework/",
    ]),
    ("mps_core", [
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSCore.framework/",
    ]),
    ("mps_ndarray", [
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNDArray.framework/",
    ]),
    ("mps_other", [
        "/System/Library/Frameworks/MetalPerformanceShaders.framework/",
    ]),
    ("espresso", [
        "/System/Library/PrivateFrameworks/Espresso.framework/",
    ]),
    ("gess_mlx", [
        "/System/Library/PrivateFrameworks/GESS.framework/",
    ]),
    ("coreimage", [
        "/System/Library/Frameworks/CoreImage.framework/",
        "/System/Library/CoreImage/",
    ]),
    ("vectorkit", [
        "/System/Library/PrivateFrameworks/VectorKit.framework/",
    ]),
    ("video", [
        "/System/Library/VideoProcessors/",
        "/System/Library/PrivateFrameworks/CMImaging.framework/",
        "/System/Library/Frameworks/VideoToolbox.framework/",
        "/System/Library/PrivateFrameworks/CinematicUtil.framework/",
        "/System/Library/PrivateFrameworks/CinematicCommunication.framework/",
    ]),
    ("ui_posters", [
        "/System/Library/Frameworks/PencilKit.framework/",
        "/System/Library/PrivateFrameworks/PhotosUICore.framework/",
        "/System/Library/PrivateFrameworks/NanoUniverse.framework/",
        "/System/Library/PrivateFrameworks/UIKitCore.framework/",
        "/System/Library/Frameworks/SwiftUI.framework/",
        "/System/Library/PrivateFrameworks/WatchFacesWallpaperSupport.framework/",
        "/System/Library/ExtensionKit/",
        "/private/var/staged_system_apps/",
    ]),
    ("graphics_3d", [
        "/System/Library/PrivateFrameworks/AvatarKit.framework/",
        "/System/Library/PrivateFrameworks/VFX.framework/",
        "/System/Library/PrivateFrameworks/CoreRE.framework/",
        "/System/Library/SubFrameworks/ShaderGraph.framework/",
        "/System/Library/Frameworks/SceneKit.framework/",
        "/System/Library/Frameworks/ModelIO.framework/",
        "/System/Library/PrivateFrameworks/GPUToolsReplay.framework/",
        "/System/Library/Frameworks/Metal.framework/",
    ]),
]

APP_PREFIXES = [
    "/Applications/Switch",
]

OTHER_STRIP_PREFIXES = [
    "/System/Library/Frameworks/",
    "/System/Library/PrivateFrameworks/",
    "/System/Library/SubFrameworks/",
    "/System/Library/CoreServices/",
    "/System/Library/Extensions/",
    "/System/Library/AccessibilityBundles/",
    "/System/Library/NanoTimeKit/FaceBundles/",
    "/System/Library/ScreenCaptureKitMetal/",
    "/System/Library/VideoDecoders/",
    "/Applications/",
    "/usr/libexec/",
]

ROOT_DOMAINS = [d for d, _ in DOMAIN_RULES] + ["other_a_m", "other_n_z"]

_CRAWL_DOMAINS = ROOT_DOMAINS + ["device_data"]

# (domain, unit_prefix, count)
_PACK_LAYOUT = [
    ("quartzcore_hot", "ca_hot", 4),
    ("quartzcore_manifest", "ca_manifest", 2),
    ("quartzcore", "ca", 128),
    ("renderbox_hot", "rb_hot", 2),
    ("renderbox", "rb", 32),
    ("mps_nn", "mps_nn", 1),
    ("mps_image", "mps_image", 1),
    ("mps_core", "mps_core", 1),
    ("mps_ndarray", "mps_ndarray", 1),
    ("mps_other", "mps_other", 1),
    ("espresso", "espresso", 1),
    ("gess_mlx", "gess_mlx", 1),
    ("coreimage", "coreimage", 1),
    ("vectorkit", "vectorkit", 1),
    ("video", "video", 1),
    ("ui_posters", "ui_posters", 1),
    ("graphics_3d", "graphics_3d", 1),
    ("other_a_m", "other_a_m", 1),
    ("other_n_z", "other_n_z", 1),
    ("device_data", "device_data", 1),
    ("apps", "apps", 1),
    ("own", "own", 1),
]

_SEED_LAYOUT = [
    ("quartzcore", "qc", 24),
    ("renderbox", "rb", 24),
    ("mps_nn", "mps_nn", 6),
    ("mps_image", "mps_image", 6),
    ("mps_core", "mps_core", 2),
    ("mps_ndarray", "mps_ndarray", 4),
    ("mps_other", "mps_other", 2),
    ("espresso", "espresso", 8),
    ("gess_mlx", "gess_mlx", 8),
    ("coreimage", "coreimage", 4),
    ("vectorkit", "vectorkit", 2),
    ("video", "video", 6),
    ("ui_posters", "ui_posters", 4),
    ("graphics_3d", "graphics_3d", 6),
    ("other_a_m", "other_a_m", 6),
    ("other_n_z", "other_n_z", 4),
    ("device_data", "device_data", 2),
]

def _pad(i, width):
    return ("000" + str(i))[-width:]

def _unit_names(prefix, count):
    if count == 1:
        return [prefix]
    width = 3 if count >= 100 else 2
    return ["{}_{}".format(prefix, _pad(i, width)) for i in range(count)]

def _sort_letter(device_path):
    for prefix in OTHER_STRIP_PREFIXES:
        if device_path.startswith(prefix):
            rest = device_path[len(prefix):]
            return rest[0].lower() if rest else "z"
    for part in device_path.split("/"):
        if part:
            return part[0].lower()
    return "z"

def classify_root_path(device_path):
    """Classify a device filesystem path (leading '/') into its semantic library domain."""
    for prefix in APP_PREFIXES:
        if device_path.startswith(prefix):
            return "apps"
    for domain, prefixes in DOMAIN_RULES:
        for prefix in prefixes:
            if device_path.startswith(prefix):
                return domain
    ch = _sort_letter(device_path)
    if ch >= "a" and ch <= "m":
        return "other_a_m"
    return "other_n_z"

def partition_crawl_files(crawl_files, base_root):
    """Partition @ipsw//:crawl_tree Files into per-domain depsets; every file goes to exactly one domain."""
    prefix = base_root + "/"
    buckets = {d: [] for d in _CRAWL_DOMAINS}
    assigned = 0
    for f in crawl_files:
        if not f.path.startswith(prefix):
            fail("crawl file outside base_root {}: {}".format(base_root, f.path))
        rel = f.path[len(prefix):]
        if rel.startswith("root/"):
            device_path = "/" + rel[len("root/"):]
            domain = classify_root_path(device_path)
            if domain not in buckets:
                fail("crawl tree root/ file classified to non-crawl domain {}: {}".format(domain, device_path))
            buckets[domain].append(f)
            assigned += 1
        elif rel.startswith("data/"):
            buckets["device_data"].append(f)
            assigned += 1
        else:
            fail("unexpected file outside root/ or data/ in crawl tree: " + f.path)
    if assigned != len(crawl_files):
        fail("crawl file partition count mismatch: {} != {}".format(assigned, len(crawl_files)))
    return {d: depset(files) for d, files in buckets.items()}

def _expand_layout(layout):
    units = []
    for domain, prefix, count in layout:
        for name in _unit_names(prefix, count):
            units.append(struct(name = name, domain = domain))
    return units

def pack_units(has_embedded):
    """Ordered list of struct(name, domain) for seed_pipeline_pack."""
    layout = list(_PACK_LAYOUT)
    if has_embedded:
        layout.append(("embedded", "embedded", 1))
    layout.append(("cross_lib", "cross_lib", 1))
    return _expand_layout(layout)

def seed_units(has_apps, has_embedded):
    """Ordered list of struct(name, domain) for metal_seed."""
    layout = list(_SEED_LAYOUT)
    if has_apps:
        layout.append(("apps", "apps", 2))
    if has_embedded:
        layout.append(("embedded", "embedded", 1))
    layout.append(("cross_lib", "cross_lib", 1))
    return _expand_layout(layout)

def domains_spec_dict(kind, has_apps = False, has_embedded = False):
    """Return the JSON-serializable spec shared with Python plan.py / pack_split.py."""
    if kind == "pack":
        units = pack_units(has_embedded)
    elif kind == "seed":
        units = seed_units(has_apps, has_embedded)
    else:
        fail("unknown domains spec kind: " + kind)
    domain_units = {}
    for u in units:
        if u.domain not in domain_units:
            domain_units[u.domain] = []
        domain_units[u.domain].append(u.name)
    return {
        "kind": kind,
        "rules": [{"domain": d, "prefixes": p} for d, p in DOMAIN_RULES],
        "app_prefixes": APP_PREFIXES,
        "other_strip_prefixes": OTHER_STRIP_PREFIXES,
        "domain_units": domain_units,
        "units": [{"name": u.name, "domain": u.domain} for u in units],
    }

def seed_view(ctx, crawl, unit, store_by_domain):
    """Build the minimal per-domain library view for a metal_seed compilation unit."""
    domain = unit.domain
    store = store_by_domain[domain]
    if domain == "quartzcore":
        return struct(
            name = unit.name,
            domain = domain,
            root = crawl.base_root,
            overlay_roots = [],
            files = depset([crawl.qc]),
            store = store,
            use_embedded = False,
        )
    if domain == "device_data":
        return struct(
            name = unit.name,
            domain = domain,
            root = None,
            overlay_roots = [],
            files = depset([crawl.qc] + ctx.files.device_libraries, transitive = [crawl.domain_files["device_data"]]),
            store = store,
            use_embedded = False,
        )
    if domain == "apps":
        return struct(
            name = unit.name,
            domain = domain,
            root = None,
            overlay_roots = [r + "/root" for r in crawl.app_roots],
            files = depset([crawl.qc], transitive = [crawl.app_files]),
            store = store,
            use_embedded = False,
        )
    if domain == "embedded":
        return struct(
            name = unit.name,
            domain = domain,
            root = None,
            overlay_roots = [],
            files = depset([crawl.qc] + ctx.files.embedded, transitive = [crawl.embedded_files]),
            store = store,
            use_embedded = True,
        )
    if domain == "cross_lib":
        return struct(
            name = unit.name,
            domain = domain,
            root = crawl.base_root,
            overlay_roots = [r + "/root" for r in crawl.app_roots],
            files = depset([crawl.qc] + ctx.files.device_libraries + ctx.files.embedded, transitive = [crawl.files]),
            store = store,
            use_embedded = True,
        )
    return struct(
        name = unit.name,
        domain = domain,
        root = crawl.base_root,
        overlay_roots = [],
        files = depset([crawl.qc], transitive = [crawl.domain_files[domain]]),
        store = store,
        use_embedded = False,
    )

def pack_view(crawl, unit):
    """Build the minimal per-domain library view for a seed_pipeline_pack probe unit."""
    domain = unit.domain
    if domain in ("quartzcore", "quartzcore_hot", "quartzcore_manifest"):
        return struct(
            name = unit.name,
            domain = domain,
            root = crawl.base_root,
            overlay_roots = [],
            embedded_roots = [],
            tree_data_root = None,
            files = depset([crawl.qc]),
            qc = crawl.qc,
            is_own = False,
            use_device_libraries = False,
        )
    if domain == "own":
        return struct(
            name = unit.name,
            domain = domain,
            root = None,
            overlay_roots = [],
            embedded_roots = [],
            tree_data_root = None,
            files = depset([crawl.qc]),
            qc = crawl.qc,
            is_own = True,
            use_device_libraries = False,
        )
    if domain == "apps":
        return struct(
            name = unit.name,
            domain = domain,
            root = None,
            overlay_roots = crawl.app_roots,
            embedded_roots = [],
            tree_data_root = None,
            files = depset([crawl.qc], transitive = [crawl.app_files]),
            qc = crawl.qc,
            is_own = False,
            use_device_libraries = False,
        )
    if domain == "embedded":
        return struct(
            name = unit.name,
            domain = domain,
            root = None,
            overlay_roots = [],
            embedded_roots = crawl.embedded_roots,
            tree_data_root = None,
            files = depset([crawl.qc], transitive = [crawl.embedded_files]),
            qc = crawl.qc,
            is_own = False,
            use_device_libraries = False,
        )
    if domain == "device_data":
        return struct(
            name = unit.name,
            domain = domain,
            root = None,
            overlay_roots = [],
            embedded_roots = [],
            tree_data_root = crawl.base_root + "/data",
            files = depset([crawl.qc], transitive = [crawl.domain_files["device_data"]]),
            qc = crawl.qc,
            is_own = False,
            use_device_libraries = True,
        )
    if domain == "cross_lib":
        return struct(
            name = unit.name,
            domain = domain,
            root = crawl.base_root,
            overlay_roots = crawl.app_roots,
            embedded_roots = crawl.embedded_roots,
            tree_data_root = crawl.base_root + "/data",
            files = depset([crawl.qc], transitive = [crawl.files]),
            qc = crawl.qc,
            is_own = False,
            use_device_libraries = True,
        )
    crawl_domain = "renderbox" if domain == "renderbox_hot" else domain
    return struct(
        name = unit.name,
        domain = domain,
        root = crawl.base_root,
        overlay_roots = [],
        embedded_roots = [],
        tree_data_root = None,
        files = depset([crawl.qc], transitive = [crawl.domain_files[crawl_domain]]),
        qc = crawl.qc,
        is_own = False,
        use_device_libraries = False,
    )

def write_domains_spec(ctx, out, kind, has_apps = False, has_embedded = False):
    """Write the Starlark-owned domains spec JSON to `out`."""
    ctx.actions.write(
        output = out,
        content = json.encode_indent(domains_spec_dict(kind, has_apps = has_apps, has_embedded = has_embedded)) + "\n",
    )
    return out

def _domains_spec_file_impl(ctx):
    out = ctx.actions.declare_file(ctx.attr.name + ".json")
    write_domains_spec(ctx, out, ctx.attr.kind, has_apps = ctx.attr.has_apps, has_embedded = ctx.attr.has_embedded)
    return [DefaultInfo(files = depset([out]))]

domains_spec_file = rule(
    implementation = _domains_spec_file_impl,
    attrs = {
        "kind": attr.string(mandatory = True, values = ["pack", "seed"]),
        "has_apps": attr.bool(default = False),
        "has_embedded": attr.bool(default = False),
    },
)

def _domains_parity_file_impl(ctx):
    out = ctx.actions.declare_file(ctx.attr.name + ".json")
    mapping = {path: classify_root_path(path) for path in ctx.attr.paths}
    ctx.actions.write(output = out, content = json.encode_indent(mapping) + "\n")
    return [DefaultInfo(files = depset([out]))]

domains_parity_file = rule(
    implementation = _domains_parity_file_impl,
    attrs = {
        "paths": attr.string_list(mandatory = True),
    },
)
