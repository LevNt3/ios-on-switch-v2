"""Analysis tests of what the seed's actions are keyed on, over stand-in inputs (no IPSW is fetched)."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")
load("//gpu/seed:units.bzl", "pack_units", "seed_units")

_QC = "gpu/seed/test/crawl/tree/root/System/Library/Frameworks/QuartzCore.framework/default.metallib"
_RB = "gpu/seed/test/crawl/tree/root/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib"
_ICON = "gpu/seed/test/crawl/tree/root/System/Library/PrivateFrameworks/IconRendering.framework/default.metallib"
_GESS = "gpu/seed/test/crawl/tree/root/System/Library/PrivateFrameworks/GESS.framework/mlx.metallib"
_MPS_ND = "gpu/seed/test/crawl/tree/root/System/Library/Frameworks/MetalPerformanceShaders.framework/Frameworks/MPSNDArray.framework/default.metallib"
_ESPRESSO = "gpu/seed/test/crawl/tree/root/System/Library/PrivateFrameworks/Espresso.framework/default.metallib"
_TREE_DATA = "gpu/seed/test/crawl/tree/data/0.metallib"
_DEV_DATA = "gpu/seed/test/device/1.metallib"

_ALL_LIBS = [_QC, _RB, _ICON, _GESS, _MPS_ND, _ESPRESSO, _TREE_DATA, _DEV_DATA]

def _actions(env, mnemonic):
    return [a for a in analysistest.target_actions(env) if a.mnemonic == mnemonic]

def _names(action):
    return [f.short_path for f in action.inputs.to_list()]

def _ours(names):
    return [p for p in names if not p.startswith("../")]

def _libs(action):
    return sorted([p for p in _names(action) if p in _ALL_LIBS])

def _expected_domain_libs(domain):
    if domain in ("quartzcore", "quartzcore_hot", "quartzcore_manifest"):
        return sorted([_QC])
    if domain in ("renderbox", "renderbox_hot"):
        return sorted([_QC, _RB, _ICON])
    if domain == "gess_mlx":
        return sorted([_QC, _GESS])
    if domain == "mps_ndarray":
        return sorted([_QC, _MPS_ND])
    if domain == "espresso":
        return sorted([_QC, _ESPRESSO])
    if domain == "device_data":
        return sorted([_QC, _TREE_DATA, _DEV_DATA])
    if domain == "cross_lib":
        return sorted(_ALL_LIBS)
    return sorted([_QC])

def _crawl_impl(ctx):
    env = analysistest.begin(ctx)
    (names,) = _actions(env, "M2vLibraryNames")
    stray = [p for p in _ours(_names(names)) if "/crawl/tree/" not in p and not p.startswith("drivers/")]
    asserts.equals(env, [], stray, "the names' inputs beyond the tree and the tool")
    return analysistest.end(env)

_crawl_test = analysistest.make(_crawl_impl)

def _crawl_apps_impl(ctx):
    env = analysistest.begin(ctx)
    (extract,) = _actions(env, "ExtractAppMetallibs")
    asserts.true(env, any([p.endswith(".ipa") for p in _names(extract)]), "ExtractAppMetallibs reads the .ipa")
    (overlay,) = _actions(env, "MetalSeedInputs")
    asserts.equals(env, [], [p for p in _names(overlay) if p.endswith(".ipa")], "overlay reads extracted dir, not .ipa")
    asserts.equals(env, [], [p for p in _names(overlay) if "/crawl/tree/" in p], "overlay does not copy crawl_tree")
    (emb,) = _actions(env, "MetalSeedEmbedded")
    asserts.equals(env, [], [p for p in _names(emb) if "/crawl/tree/" in p], "embedded overlay does not copy crawl_tree")
    (names,) = _actions(env, "M2vLibraryNames")
    asserts.equals(env, [], [p for p in _names(names) if "_embedded_overlay" in p], "names ignores embedded overlay")
    return analysistest.end(env)

_crawl_apps_test = analysistest.make(_crawl_apps_impl)

def _seed_impl(ctx):
    env = analysistest.begin(ctx)
    (replies,) = _actions(env, "MetalSeedReplies")
    asserts.equals(env, [], [p for p in _names(replies) if "/base/" in p or "/tools/" in p], "the replies read no tools")
    (check,) = _actions(env, "MetalSeedCheck")
    asserts.true(env, [p for p in _names(check) if "/base/" in p] != [], "the bundle is checked")
    validation = analysistest.target_under_test(env)[OutputGroupInfo]._validation.to_list()
    (native_check,) = _actions(env, "MetalNativeCoverage")
    asserts.equals(
        env,
        check.outputs.to_list() + native_check.outputs.to_list(),
        validation,
        "compiler identity and native coverage are validation actions",
    )
    (plan_action,) = _actions(env, "MetalSeedPlan")
    asserts.true(env, "--domains" in plan_action.argv, "plan receives Starlark-generated domains.json")
    asserts.true(env, "--inventory" in plan_action.argv, "plan receives crawl inventory.json")

    expected_units = seed_units(has_apps = False, has_embedded = False)
    native_buckets = _actions(env, "MetalNativeBucket")
    asserts.equals(env, len(expected_units), len(native_buckets))
    by_name = {a.outputs.to_list()[0].basename: a for a in native_buckets}
    for u in expected_units:
        bucket = by_name[u.name]
        names = _names(bucket)
        asserts.equals(
            env,
            ["gpu/seed/test/tools/raw/libmock_iokit.dylib", "gpu/seed/test/tools/raw/native-seed"],
            sorted([p for p in names if "/tools/raw/" in p]),
            "native compilation reads native-seed and the mock of the raw tools",
        )
        asserts.equals(env, [], [p for p in names if p.endswith("MANIFEST.json")], "native compilation reads no stack key")
        asserts.equals(env, ["store-{}.json".format(u.domain)], [p.rpartition("/")[2] for p in names if "store-" in p], "minimal per-domain store")
        asserts.equals(env, [u.name + ".log"], [p.rpartition("/")[2] for p in names if p.endswith(".log")], "one unit log")
        asserts.equals(env, _expected_domain_libs(u.domain), _libs(bucket), "minimal domain libs for " + u.name)
    (native_stamp,) = _actions(env, "MetalNativeStamp")
    asserts.true(
        env,
        [p for p in _names(native_stamp) if p.endswith("MANIFEST.json")] != [],
        "native stamping reads the current runtime identity",
    )
    return analysistest.end(env)

_seed_test = analysistest.make(_seed_impl)

def _seed_apps_impl(ctx):
    env = analysistest.begin(ctx)
    expected_units = seed_units(has_apps = True, has_embedded = True)
    native_buckets = _actions(env, "MetalNativeBucket")
    asserts.equals(env, len(expected_units), len(native_buckets))
    by_name = {a.outputs.to_list()[0].basename: a for a in native_buckets}
    for u in expected_units:
        bucket = by_name[u.name]
        overlays = sorted([f.basename for f in bucket.inputs.to_list() if f.is_directory])
        if u.domain == "apps":
            asserts.equals(env, ["crawl_apps_apps_overlay"], overlays, "apps unit reads apps overlay")
            asserts.equals(env, [_QC], _libs(bucket), "apps unit stages only qc + apps overlay")
        elif u.domain == "embedded":
            asserts.equals(env, ["crawl_apps_embedded_overlay"], overlays, "embedded unit reads embedded overlay")
            asserts.equals(env, [_QC], _libs(bucket), "embedded unit stages only qc + embedded overlay")
        elif u.domain == "cross_lib":
            asserts.equals(env, ["crawl_apps_apps_overlay", "crawl_apps_embedded_overlay"], overlays, "cross_lib safety net")
        else:
            asserts.equals(env, [], overlays, "unit {} reads no app or embedded overlay".format(u.name))
            asserts.equals(env, _expected_domain_libs(u.domain), _libs(bucket), "minimal domain libs for " + u.name)
    return analysistest.end(env)

_seed_apps_test = analysistest.make(_seed_apps_impl)

def _seed_release_impl(ctx):
    env = analysistest.begin(ctx)
    (check,) = _actions(env, "MetalNativeCoverage")
    asserts.true(env, "--strict" in check.argv, "release requires complete observed native render coverage")
    return analysistest.end(env)

_seed_release_test = analysistest.make(_seed_release_impl, config_settings = {
    str(Label("//bazel:profile")): "release",
})

_PROBE_TOOLS = ["directpack", "libmock_iokit.dylib"]
_OWN_TOOLS = _PROBE_TOOLS + ["own.metallib", "context.log"]

def _probe_read(path, unit):
    tools = _OWN_TOOLS if unit.domain == "own" else _PROBE_TOOLS
    return (
        path.endswith("/split/{}.log".format(unit.name)) or
        path == "drivers/TegraGM20BMetal/pack/directbucket.py" or
        path in ["gpu/seed/test/tools/raw/" + t for t in tools] or
        path in _expected_domain_libs(unit.domain) or
        (path.startswith("tools/gpu/") and "probe" in path)
    )

def _pack_impl(ctx):
    env = analysistest.begin(ctx)
    expected_units = pack_units(has_embedded = False)
    probes = _actions(env, "MetalRawProbe")
    asserts.equals(env, len(expected_units), len(probes))
    by_name = {a.outputs.to_list()[0].basename: a for a in probes}
    for u in expected_units:
        probe = by_name[u.name]
        names = _ours(_names(probe))
        lines = [p for p in names if "/split/" in p]
        asserts.equals(env, [u.name + ".log"], [p.rpartition("/")[2] for p in lines], "one unit's states")
        asserts.equals(env, [], [p for p in names if not _probe_read(p, u)], "unit {} reads beyond its domain".format(u.name))
        asserts.equals(env, [], [p for p in names if p.endswith("MANIFEST.json")], "a probe reads no stack key")
        asserts.equals(env, _expected_domain_libs(u.domain), _libs(probe), "minimal domain libs for " + u.name)
        if u.domain == "own":
            asserts.true(env, "--own" in probe.argv, "own unit runs with --own")
        else:
            asserts.true(env, "--no-own" in probe.argv, "unit {} runs with --no-own".format(u.name))
        if u.domain in ("device_data", "cross_lib"):
            asserts.true(env, "--data" in probe.argv, u.name + " receives device libraries")
        else:
            asserts.false(env, "--data" in probe.argv, u.name + " does not receive device libraries")
    for mnemonic in ("MetalRawSplit", "MetalRawLink"):
        (action,) = _actions(env, mnemonic)
        asserts.equals(env, [], [p for p in _names(action) if p.endswith("MANIFEST.json")], mnemonic + " reads no key")
    (split_action,) = _actions(env, "MetalRawSplit")
    asserts.true(env, "--domains" in split_action.argv, "split receives Starlark-generated domains.json")
    (link,) = _actions(env, "MetalRawLink")
    asserts.true(env, any([p.startswith("tools/gpu/pack_link") for p in _names(link)]), "direct pack_link tool")
    asserts.equals(env, len(expected_units), len([f for f in link.inputs.to_list() if f.is_directory]), "every unit's probe runs")
    (stamp,) = _actions(env, "MetalRawStamp")
    asserts.true(env, [p for p in _names(stamp) if p.endswith("MANIFEST.json")] != [], "the stamp reads the key")
    asserts.true(env, [p for p in _names(stamp) if p.endswith("/pack.bin")] != [], "the stamp reads standalone pack.bin")
    asserts.equals(env, [], [f.short_path for f in stamp.inputs.to_list() if f.is_directory], "the stamp reads no linked directory")
    return analysistest.end(env)

_pack_test = analysistest.make(_pack_impl)

def _pack_link_runfiles_impl(ctx):
    env = analysistest.begin(ctx)
    files = [f.short_path for f in analysistest.target_under_test(env)[DefaultInfo].default_runfiles.files.to_list()]
    asserts.true(env, "drivers/TegraGM20BMetal/pack/splits.py" in files, "pack_link carries splits.py")
    asserts.false(env, "drivers/TegraGM20BMetal/pack/ca/context-24B119.json" in files, "pack_link excludes CA tables")
    return analysistest.end(env)

_pack_link_runfiles_test = analysistest.make(_pack_link_runfiles_impl)

def _pack_apps_impl(ctx):
    env = analysistest.begin(ctx)
    expected_units = pack_units(has_embedded = True)
    probes = _actions(env, "MetalRawProbe")
    asserts.equals(env, len(expected_units), len(probes))
    by_name = {a.outputs.to_list()[0].basename: a for a in probes}
    for u in expected_units:
        probe = by_name[u.name]
        overlays = sorted([f.basename for f in probe.inputs.to_list() if f.is_directory])
        if u.domain == "apps":
            asserts.equals(env, ["crawl_apps_apps_overlay"], overlays, "apps unit reads apps overlay")
            asserts.equals(env, [_QC], _libs(probe), "apps unit stages only qc + apps overlay")
        elif u.domain == "embedded":
            asserts.equals(env, ["crawl_apps_embedded_overlay"], overlays, "embedded unit reads embedded overlay")
            asserts.equals(env, [_QC], _libs(probe), "embedded unit stages only qc + embedded overlay")
        elif u.domain == "cross_lib":
            asserts.equals(env, ["crawl_apps_apps_overlay", "crawl_apps_embedded_overlay"], overlays, "cross_lib safety net")
        else:
            asserts.equals(env, [], overlays, "unit {} reads no app or embedded overlay".format(u.name))
            asserts.equals(env, _expected_domain_libs(u.domain), _libs(probe), "minimal domain libs for " + u.name)
    return analysistest.end(env)

_pack_apps_test = analysistest.make(_pack_apps_impl)

def seed_inputs_tests(name, crawl, crawl_apps, pack, pack_apps, seed, seed_apps):
    """Registers analysis tests for shader crawl, seed, and pack inputs."""
    _crawl_test(name = name + "_crawl", target_under_test = crawl)
    _crawl_apps_test(name = name + "_crawl_apps", target_under_test = crawl_apps)
    _seed_test(name = name + "_seed", target_under_test = seed)
    _seed_apps_test(name = name + "_seed_apps", target_under_test = seed_apps)
    _seed_release_test(name = name + "_release", target_under_test = seed)
    _pack_test(name = name + "_pack", target_under_test = pack)
    _pack_link_runfiles_test(name = name + "_pack_link_runfiles", target_under_test = "//tools/gpu:pack_link")
    _pack_apps_test(name = name + "_pack_apps", target_under_test = pack_apps)
    native.test_suite(
        name = name,
        tests = [
            name + "_crawl",
            name + "_crawl_apps",
            name + "_seed",
            name + "_seed_apps",
            name + "_pack",
            name + "_pack_link_runfiles",
            name + "_pack_apps",
            name + "_release",
        ],
    )
