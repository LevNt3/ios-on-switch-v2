"""iOS 27's translated parts as Bazel actions (tools/install/translate.py, translate/arm64e/pretranslate/stages.py).

Each role extracts its read-only volume once in a single unsandboxed `Pretranslate` action (`hdiutil` mount), then
fans out Mach-O translation, edited-binary overrides, dyld shared cache planning/applying and final reduction across
pure sandboxed actions. Rebuilding a cryptex or packing an install image attaches disk images, so `TranslatedCryptex`
and `ImagePack` stay unsandboxed (.bazelrc gives `Pretranslate`, `TranslatedCryptex` and `ImagePack` remote,local).
"""

load("//translate/arm64e/pretranslate:defs.bzl", "PretranslatedInfo")

# The IPSW's translated bytes are built and cached on the build hosts: their cache is the owner's own, private to him
# (his decision, 14 Nov 2026), so another output base or Mac takes them from there instead of translating again.
_REQUIREMENTS = {"requires-darwin": ""}

_MACHO_SHARDS = {
    "os": 16,
    "app_cryptex": 1,
    "system_cryptex": 1,
}
_MAIN_DSC_SHARDS = 16

DeltaInfo = provider(
    doc = "A role's translated shard directories and its individually declared metadata files.",
    fields = {
        "role": "os, app_cryptex or system_cryptex",
        "manifest": "File: <label.name>/<role>.manifest.json",
        "trustcache": "File: <label.name>/<role>.trustcache",
        "cdhash_pairs": "File: <label.name>/<role>.cdhash-pairs",
        "cache_list": "File or None: <label.name>/a64x-cache-pretranslated.bin (system_cryptex only)",
        "metadata": "list of File: the small metadata files without translated shard dirs",
        "file_dirs": "list of File (directory): translated shard directories under <label.name>/",
        "edited_dir": "File (directory) or None: <label.name>/edited when edits is set",
        "edited_manifest": "File or None: manifest for edited binaries when edits is set",
    },
)

TranslatedCryptexInfo = provider(
    doc = "A rebuilt translated cryptex image and its sha256 sidecar.",
    fields = {
        "image": "File: the rebuilt cryptex image",
        "sha256": "File: the image's sha256 sidecar",
    },
)

def _shard_name(prefix, idx):
    return prefix + ("0" + str(idx) if idx < 10 else str(idx))

def _extract_resources(_os, _inputs):
    return {"cpu": 4, "memory": 4096}

def _macho_resources(_os, _inputs):
    return {"cpu": 1, "memory": 1024}

def _dsc_plan_resources(_os, _inputs):
    return {"cpu": 2, "memory": 4096}

def _dsc_apply_resources(_os, _inputs):
    return {"cpu": 1, "memory": 2048}

def _extract_stage(ctx, info, work_prefix, macho_shard_names, dsc_shard_names):
    is_system = info.role == "system_cryptex"
    extract_macho_shards = [ctx.actions.declare_directory(work_prefix + "extract/" + n) for n in macho_shard_names]
    macho_index = ctx.actions.declare_file(work_prefix + "extract/macho_index.json")
    extract_dk_dir = ctx.actions.declare_directory(work_prefix + "extract/dk") if is_system else None
    extract_main_dsc_shards = [ctx.actions.declare_directory(work_prefix + "extract/" + n) for n in dsc_shard_names] if is_system else []
    main_dsc_index = ctx.actions.declare_file(work_prefix + "extract/main_dsc_index.json") if is_system else None

    args = ctx.actions.args()
    args.add("--role", info.role)
    args.add("--image", ctx.file.image)
    inputs = [ctx.file.image]
    if info.role == "os":
        if ctx.attr.volume_uuid:
            args.add("--volume-uuid", ctx.attr.volume_uuid)
        elif ctx.file.pins:
            args.add("--pins", ctx.file.pins)
            inputs.append(ctx.file.pins)
        else:
            fail("os pretranslated_delta requires volume_uuid or pins")
    for name, shard_dir in zip(macho_shard_names, extract_macho_shards):
        args.add("--macho-shard", name + "=" + shard_dir.path)
    args.add("--macho-index", macho_index)
    if is_system:
        args.add("--dk-out", extract_dk_dir.path)
        for name, shard_dir in zip(dsc_shard_names, extract_main_dsc_shards):
            args.add("--dsc-shard", name + "=" + shard_dir.path)
        args.add("--main-dsc-index", main_dsc_index)

    outputs = extract_macho_shards + [macho_index]
    if is_system:
        outputs = outputs + [extract_dk_dir, main_dsc_index] + extract_main_dsc_shards

    ctx.actions.run(
        executable = ctx.executable._extract,
        arguments = [args],
        inputs = inputs,
        outputs = outputs,
        mnemonic = "Pretranslate",
        progress_message = "Extracting %s's Mach-Os and dyld caches (%%{label})" % info.role,
        resource_set = _extract_resources,
        execution_requirements = _REQUIREMENTS,
    )
    return struct(
        macho_shards = extract_macho_shards,
        macho_index = macho_index,
        dk_dir = extract_dk_dir,
        main_dsc_shards = extract_main_dsc_shards,
        main_dsc_index = main_dsc_index,
    )

def _macho_shard_action(ctx, info, out_prefix, work_prefix, name, src_dir, edits = None):
    out_dir = ctx.actions.declare_directory(out_prefix + name)
    report = ctx.actions.declare_file(work_prefix + "reports/" + name + ".json")
    manifest = ctx.actions.declare_file(work_prefix + "reports/" + name + ".manifest.json") if edits else None
    args = ctx.actions.args()
    args.add("macho-shard")
    args.add("--role", info.role)
    args.add("--tool", info.macho_tool)
    args.add("--src-dir", src_dir.path)
    args.add("--out-dir", out_dir.path)
    args.add("--shard-name", name)
    args.add("--report", report)
    if not info.macho_opt:
        args.add("--no-opt")
    if edits:
        args.add("--edits", edits)
        args.add("--manifest-out", manifest)
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [args],
        inputs = [src_dir, edits] if edits else [src_dir],
        tools = [info.macho_tool_run],
        outputs = [out_dir, report, manifest] if edits else [out_dir, report],
        mnemonic = "PretranslateMachoEdit" if edits else "PretranslateMacho",
        progress_message = (
            "Applying edits and translating %s overrides (%%{label})" % info.role if edits else "Translating %s Mach-O shard %s (%%{label})" % (info.role, name)
        ),
        resource_set = _macho_resources,
        execution_requirements = _REQUIREMENTS,
    )
    return out_dir, report, manifest

def _edits_stage(ctx, info, out_prefix, work_prefix, macho_shard_names, extract_macho_shards, macho_index):
    edit_paths = ctx.actions.declare_file(work_prefix + "edits/edit_paths.json")
    keys_args = ctx.actions.args()
    keys_args.add("edit-keys")
    keys_args.add("--edits", info.edits)
    keys_args.add("--out", edit_paths)
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [keys_args],
        inputs = [info.edits],
        outputs = [edit_paths],
        mnemonic = "PretranslateEditKeys",
        progress_message = "Reading %s edit target paths (%%{label})" % info.role,
        execution_requirements = _REQUIREMENTS,
    )

    edited_src = ctx.actions.declare_directory(work_prefix + "edits/src")
    pick_args = ctx.actions.args()
    pick_args.add("pick-edits")
    pick_args.add("--role", info.role)
    pick_args.add("--edit-paths", edit_paths)
    pick_args.add("--macho-index", macho_index)
    for name, shard_dir in zip(macho_shard_names, extract_macho_shards):
        pick_args.add("--macho-shard", name + "=" + shard_dir.path)
    pick_args.add("--out-dir", edited_src.path)
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [pick_args],
        inputs = [edit_paths, macho_index] + extract_macho_shards,
        outputs = [edited_src],
        mnemonic = "PretranslatePickEdits",
        progress_message = "Picking stock %s binaries for edits (%%{label})" % info.role,
        execution_requirements = _REQUIREMENTS,
    )
    return _macho_shard_action(ctx, info, out_prefix, work_prefix, "edited", edited_src, edits = info.edits)

def _dsc_apply_action(ctx, info, out_prefix, work_prefix, name, src_dir, index_name, plan, all_pairs, progress):
    out_dir = ctx.actions.declare_directory(out_prefix + name)
    report = ctx.actions.declare_file(work_prefix + "reports/" + name + ".json")
    args = ctx.actions.args()
    args.add("dsc-apply")
    args.add("--tool", info.tool)
    args.add("--src-dir", src_dir.path)
    args.add("--index-name", index_name)
    args.add("--plan", plan)
    args.add("--pairs", all_pairs)
    args.add("--out-dir", out_dir.path)
    args.add("--shard-name", name)
    args.add("--report", report)
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [args],
        inputs = [src_dir, plan, all_pairs],
        tools = [info.tool_run],
        outputs = [out_dir, report],
        mnemonic = "PretranslateDscApply",
        progress_message = progress,
        resource_set = _dsc_apply_resources,
        execution_requirements = _REQUIREMENTS,
    )
    return out_dir, report

def _dsc_stage(ctx, info, out_prefix, work_prefix, dsc_shard_names, extract, macho_reports, pairs):
    all_pairs = ctx.actions.declare_file(work_prefix + "pairs/all_pairs.txt")
    pairs_args = ctx.actions.args()
    pairs_args.add("pairs")
    pairs_args.add_all(macho_reports, before_each = "--macho-report")
    pairs_args.add_all([pair.cdhash_pairs for pair in pairs], before_each = "--cdhash-pairs")
    pairs_args.add("--out", all_pairs)
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [pairs_args],
        inputs = macho_reports + [pair.cdhash_pairs for pair in pairs],
        outputs = [all_pairs],
        mnemonic = "PretranslatePairs",
        progress_message = "Combining cdhash pairs for %s dyld caches (%%{label})" % info.role,
        execution_requirements = _REQUIREMENTS,
    )

    dk_plan = ctx.actions.declare_file(work_prefix + "plans/" + info.role + ".driverkit.a64xplan")
    dk_plan_args = ctx.actions.args()
    dk_plan_args.add("dsc-plan")
    dk_plan_args.add("--tool", info.tool)
    dk_plan_args.add("--cache-dir", extract.dk_dir.path)
    dk_plan_args.add("--out", dk_plan)
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [dk_plan_args],
        inputs = [extract.dk_dir],
        tools = [info.tool_run],
        outputs = [dk_plan],
        mnemonic = "PretranslateDscPlan",
        progress_message = "Planning DriverKit dyld shared cache (%{label})",
        resource_set = _dsc_plan_resources,
        execution_requirements = _REQUIREMENTS,
    )
    out_dk_dir, dk_report = _dsc_apply_action(
        ctx,
        info,
        out_prefix,
        work_prefix,
        "dk",
        extract.dk_dir,
        "index.json",
        dk_plan,
        all_pairs,
        "Translating DriverKit dyld shared cache (%{label})",
    )

    main_plan = ctx.actions.declare_file(work_prefix + "plans/" + info.role + ".a64xplan")
    main_plan_args = ctx.actions.args()
    main_plan_args.add("dsc-plan")
    main_plan_args.add("--tool", info.tool)
    main_plan_args.add("--main-dsc-index", extract.main_dsc_index)
    for name, shard_dir in zip(dsc_shard_names, extract.main_dsc_shards):
        main_plan_args.add("--dsc-shard", name + "=" + shard_dir.path)
    if info.splices:
        main_plan_args.add("--splices", info.splices)
    if info.bolt_profile:
        main_plan_args.add("--bolt-profile", info.bolt_profile)
    if info.opt_kb:
        main_plan_args.add("--opt-kb", str(info.opt_kb))
    main_plan_args.add("--out", main_plan)
    plan_inputs = extract.main_dsc_shards + [extract.main_dsc_index] + [f for f in (info.splices, info.bolt_profile) if f]
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [main_plan_args],
        inputs = plan_inputs,
        tools = [info.tool_run],
        outputs = [main_plan],
        mnemonic = "PretranslateDscPlan",
        progress_message = "Planning main dyld shared cache (%{label})",
        resource_set = _dsc_plan_resources,
        execution_requirements = _REQUIREMENTS,
    )

    out_dsc_dirs, main_dsc_reports = [], []
    for name, src_dir in zip(dsc_shard_names, extract.main_dsc_shards):
        out_dir, report = _dsc_apply_action(
            ctx,
            info,
            out_prefix,
            work_prefix,
            name,
            src_dir,
            "shard_index.json",
            main_plan,
            all_pairs,
            "Translating main dyld cache shard %s (%%{label})" % name,
        )
        out_dsc_dirs.append(out_dir)
        main_dsc_reports.append(report)

    return out_dsc_dirs + [out_dk_dir], main_dsc_reports + [dk_report]

def _reduce_stage(ctx, info, out_prefix, macho_reports, edited_report, dsc_reports):
    manifest = ctx.actions.declare_file(out_prefix + info.role + ".manifest.json")
    trustcache = ctx.actions.declare_file(out_prefix + info.role + ".trustcache")
    cdhash_pairs = ctx.actions.declare_file(out_prefix + info.role + ".cdhash-pairs")
    cache_list = ctx.actions.declare_file(out_prefix + "a64x-cache-pretranslated.bin") if info.role == "system_cryptex" else None
    metadata = [f for f in (manifest, trustcache, cdhash_pairs, cache_list) if f]

    args = ctx.actions.args()
    args.add("reduce")
    args.add("--role", info.role)
    args.add_all(macho_reports, before_each = "--macho-report")
    if edited_report:
        args.add("--edited-report", edited_report)
    args.add_all(dsc_reports, before_each = "--dsc-report")
    args.add_all(info.apple_trustcaches, before_each = "--apple-trustcache")
    args.add("--manifest-out", manifest)
    args.add("--trustcache-out", trustcache)
    args.add("--cdhash-pairs-out", cdhash_pairs)
    if cache_list:
        args.add("--cache-list-out", cache_list)

    inputs = macho_reports + ([edited_report] if edited_report else []) + dsc_reports + info.apple_trustcaches
    ctx.actions.run(
        executable = info.driver_run,
        arguments = [args],
        inputs = inputs,
        outputs = metadata,
        mnemonic = "PretranslateReduce",
        progress_message = "Reducing %s pretranslate manifest and trustcache (%%{label})" % info.role,
        execution_requirements = _REQUIREMENTS,
    )
    return manifest, trustcache, cdhash_pairs, cache_list, metadata

def _pretranslated_delta_impl(ctx):
    info = ctx.attr.translator[PretranslatedInfo]
    is_system = info.role == "system_cryptex"
    pairs = [delta[DeltaInfo] for delta in ctx.attr.pairs]
    if pairs and not is_system:
        fail("pairs is only supported for system_cryptex")

    base = ctx.attr.out_name or ctx.label.name
    out_prefix = base + "/"
    work_prefix = base + "_work/"
    macho_shard_names = [_shard_name("m", i) for i in range(_MACHO_SHARDS[info.role])]
    dsc_shard_names = [_shard_name("dsc", i) for i in range(_MAIN_DSC_SHARDS)] if is_system else []

    extract = _extract_stage(ctx, info, work_prefix, macho_shard_names, dsc_shard_names)
    out_macho_dirs, macho_reports = [], []
    for name, src_dir in zip(macho_shard_names, extract.macho_shards):
        out_dir, report, _ = _macho_shard_action(ctx, info, out_prefix, work_prefix, name, src_dir)
        out_macho_dirs.append(out_dir)
        macho_reports.append(report)

    edited_dir, edited_report, edited_manifest = (
        _edits_stage(ctx, info, out_prefix, work_prefix, macho_shard_names, extract.macho_shards, extract.macho_index) if info.edits else (None, None, None)
    )
    out_dsc_dirs, dsc_reports = (
        _dsc_stage(ctx, info, out_prefix, work_prefix, dsc_shard_names, extract, macho_reports, pairs) if is_system else ([], [])
    )
    manifest, trustcache, cdhash_pairs, cache_list, metadata = _reduce_stage(
        ctx,
        info,
        out_prefix,
        macho_reports,
        edited_report,
        dsc_reports,
    )
    file_dirs = out_macho_dirs + ([edited_dir] if edited_dir else []) + out_dsc_dirs

    return [
        DefaultInfo(files = depset(metadata + file_dirs)),
        DeltaInfo(
            role = info.role,
            manifest = manifest,
            trustcache = trustcache,
            cdhash_pairs = cdhash_pairs,
            cache_list = cache_list,
            metadata = metadata,
            file_dirs = file_dirs,
            edited_dir = edited_dir,
            edited_manifest = edited_manifest,
        ),
        OutputGroupInfo(
            manifest = depset([manifest]),
            trustcache = depset([trustcache]),
            cdhash_pairs = depset([cdhash_pairs]),
            cache_list = depset([cache_list] if cache_list else []),
            metadata = depset(metadata),
        ),
    ]

pretranslated_delta = rule(
    implementation = _pretranslated_delta_impl,
    doc = "One role's delta: sharded translated files, manifest, trust module and cdhash pairs.",
    attrs = {
        "out_name": attr.string(),
        "image": attr.label(mandatory = True, allow_single_file = True, doc = "the decrypted member"),
        "volume_uuid": attr.string(doc = "System volume UUID (os role), avoiding dependency on full ipsw.json"),
        "pins": attr.label(allow_single_file = True, doc = "optional fallback IPSW pins JSON"),
        "translator": attr.label(mandatory = True, providers = [PretranslatedInfo]),
        "pairs": attr.label_list(providers = [DeltaInfo], doc = "the deltas whose cdhash pairs the dyld cache takes"),
        "_extract": attr.label(default = "//tools/install:translate_extract", executable = True, cfg = "exec"),
    },
)

def _pretranslated_updates_impl(ctx):
    out = ctx.actions.declare_directory(ctx.attr.out_name or ctx.label.name)
    delta = ctx.attr.delta[DeltaInfo]
    args = ctx.actions.args()
    if delta.edited_dir and delta.edited_manifest:
        args.add("--delta", delta.edited_dir.dirname)
        args.add("--manifest", delta.edited_manifest)
        inputs = [delta.edited_dir, delta.edited_manifest, ctx.file.pinned]
    else:
        args.add("--delta", delta.manifest.dirname)
        inputs = [delta.manifest, ctx.file.pinned] + delta.file_dirs
    args.add("--role", delta.role)
    args.add("--pinned", ctx.file.pinned)
    args.add("--out", out.path)
    ctx.actions.run(
        executable = ctx.executable._updates,
        arguments = [args],
        inputs = inputs,
        outputs = [out],
        mnemonic = "PretranslatedUpdates",
        progress_message = "Taking the boot package's translated updates from %{label}'s delta",
    )
    return [DefaultInfo(files = depset([out]))]

pretranslated_updates = rule(
    implementation = _pretranslated_updates_impl,
    doc = "The delta's translations of the files the pinned update list names, at their System paths, and the list: " +
          "what //deploy:sd and //install:sd place under Data's Switch/pretranslated-updates (pretranslate.py).",
    attrs = {
        "out_name": attr.string(),
        "delta": attr.label(mandatory = True, providers = [DeltaInfo]),
        "pinned": attr.label(mandatory = True, allow_single_file = True, doc = "ipsw/pretranslated/<kind>/os.updates.json"),
        "_updates": attr.label(default = "//tools/install:translate_updates", executable = True, cfg = "exec"),
    },
)

def _translated_cryptex_impl(ctx):
    base = ctx.attr.out_name or ctx.label.name
    image = ctx.actions.declare_file(base + "/" + ctx.file.image.basename)
    sha256 = ctx.actions.declare_file(base + "/" + ctx.file.image.basename + ".sha256")
    delta = ctx.attr.delta[DeltaInfo]
    args = ctx.actions.args()
    args.add("--image", ctx.file.image)
    args.add("--delta", delta.manifest.dirname)
    args.add("--role", ctx.attr.role)
    inputs = [ctx.file.image, delta.manifest] + delta.file_dirs
    if ctx.attr.volume_uuid:
        args.add("--volume-uuid", ctx.attr.volume_uuid)
    elif ctx.file.pins:
        args.add("--pins", ctx.file.pins)
        inputs.append(ctx.file.pins)
    else:
        fail("translated_cryptex requires volume_uuid or pins")
    args.add("--apfs-tool", ctx.file.apfs_tool)
    args.add("--out", image)
    args.add("--sha256", sha256)
    ctx.actions.run(
        executable = ctx.executable._cryptex,
        arguments = [args],
        inputs = inputs,
        tools = [ctx.file.apfs_tool],
        outputs = [image, sha256],
        mnemonic = "TranslatedCryptex",
        progress_message = "Rebuilding and sealing the translated %s (%%{label})" % ctx.attr.role,
        execution_requirements = _REQUIREMENTS,
    )
    return [
        DefaultInfo(files = depset([image])),
        TranslatedCryptexInfo(image = image, sha256 = sha256),
        OutputGroupInfo(sha256 = depset([sha256])),
    ]

translated_cryptex = rule(
    implementation = _translated_cryptex_impl,
    doc = "A cryptex with its delta in place, Apple's owners, sealed and fitted, under the member's own file name; " +
          "its sha256 in TranslatedCryptexInfo and OutputGroupInfo(sha256).",
    attrs = {
        "out_name": attr.string(),
        "image": attr.label(mandatory = True, allow_single_file = True, doc = "the decrypted member"),
        "delta": attr.label(mandatory = True, providers = [DeltaInfo], doc = "its pretranslated_delta"),
        "role": attr.string(mandatory = True, values = ["app_cryptex", "system_cryptex"]),
        "volume_uuid": attr.string(doc = "cryptex volume UUID, avoiding dependency on full ipsw.json"),
        "pins": attr.label(allow_single_file = True, doc = "optional fallback IPSW pins JSON"),
        "apfs_tool": attr.label(mandatory = True, cfg = "exec", allow_single_file = True),
        "_cryptex": attr.label(default = "//tools/install:translate_cryptex", executable = True, cfg = "exec"),
    },
)

def _translated_exec_proxy_impl(ctx):
    actual = ctx.attr.actual
    providers = [DefaultInfo(files = actual[DefaultInfo].files)]
    if DeltaInfo in actual:
        providers.append(actual[DeltaInfo])
    if TranslatedCryptexInfo in actual:
        providers.append(actual[TranslatedCryptexInfo])
    if OutputGroupInfo in actual:
        groups = {}
        for name in dir(actual[OutputGroupInfo]):
            if not name.startswith("_") and name not in ("to_json", "to_proto"):
                groups[name] = getattr(actual[OutputGroupInfo], name)
        if groups:
            providers.append(OutputGroupInfo(**groups))
    return providers

# Evaluates concrete per-kind pretranslate/cryptex targets in the canonical exec configuration so target-scoped
# flags (//bazel:*, //ipsw:kind) and --compilation_mode (debug vs release) share 100% of action keys.
translated_exec_proxy = rule(
    implementation = _translated_exec_proxy_impl,
    doc = "Forward a concrete per-kind pretranslate delta, updates, or translated cryptex from the canonical exec config.",
    attrs = {
        "actual": attr.label(cfg = "exec", mandatory = True),
    },
)

def _packed_image_impl(ctx):
    out = ctx.actions.declare_directory(ctx.label.name)
    args = ctx.actions.args()
    args.add("--out", out.path)
    args.add("--apfs-tool", ctx.file.apfs_tool.path)
    input_sets = []
    for name, target in sorted(ctx.attr.inputs.items()):
        if DeltaInfo in target:
            delta = target[DeltaInfo]
            args.add("--" + name.replace("_", "-"), delta.manifest.dirname)
            input_sets.append(depset(delta.metadata + delta.file_dirs if delta.role == "os" else delta.metadata))
            continue
        if TranslatedCryptexInfo in target:
            cryptex = target[TranslatedCryptexInfo]
            args.add("--" + name.replace("_", "-"), cryptex.image.path)
            input_sets.append(depset([cryptex.image, cryptex.sha256]))
            continue
        found = target[DefaultInfo].files.to_list()
        if len(found) > 1:
            fail("{} ({}) must be one file or directory, not {}".format(name, target.label, len(found)))
        if found:
            args.add("--" + name.replace("_", "-"), found[0].path)
            input_sets.append(target[DefaultInfo].files)
            input_sets.append(target[DefaultInfo].default_runfiles.files)
    for extra in ctx.attr.extra_inputs:
        input_sets.append(extra[DefaultInfo].files)
        input_sets.append(extra[DefaultInfo].default_runfiles.files)
    ctx.actions.run(
        executable = ctx.executable._pack,
        arguments = [args],
        inputs = depset(transitive = input_sets),
        tools = [ctx.file.apfs_tool],
        outputs = [out],
        mnemonic = "ImagePack",
        progress_message = "Composing, populating and packing the install image (%{label})",
        execution_requirements = _REQUIREMENTS,
    )
    return [DefaultInfo(files = depset([out]))]

packed_image = rule(
    implementation = _packed_image_impl,
    doc = "Compose, populate, prove fit and pack one iOS version's NAME.SII.* folder as a Bazel action.",
    attrs = {
        "inputs": attr.string_keyed_label_dict(allow_files = True),
        "extra_inputs": attr.label_list(allow_files = True),
        "apfs_tool": attr.label(mandatory = True, cfg = "exec", allow_single_file = True),
        "_pack": attr.label(default = "//tools/install:pack_action", executable = True, cfg = "exec"),
    },
)
