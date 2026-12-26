"""The shader cache seed: what the host tools (tools.bzl) make from the IPSW's Metal libraries on the Mac that composes
the image.

  shader_crawl   the IPSW kind's crawled libraries (crawl.bzl crawls them once, in a repository) and their names
  metal_seed     resolve the corpus, plan the buckets, the native records of each (native.bzl), and the Metal compiler's
                 replies the device kept
  seed_pipeline_pack  the driver's pipeline pack, from Core Animation's corpus lines
  sample_pipeline_pack  a raw pack of some of seed_pipeline_pack's states, made as it makes them (the record goldens' test)
  seed_tree      the replies, the native records and the pack laid out as the Data volume holds them (the image
                 builder's)

Every output is named below the IPSW kind (21H461/, 24B119/): a build of the other kind writes its own files, so
switching --config=ios27 on and off reuses both instead of overwriting one with the other.
"""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("//ipsw:ipsw.bzl", "IpswInfo")
load(":crawl.bzl", "QUARTZCORE")
load(":native.bzl", "DARWIN", "named", "native_pack", "native_records")
load(":tools.bzl", "raw_tool_files", "seed_tool_files")
load(":units.bzl", "pack_units", "pack_view", "partition_crawl_files", "seed_units", "seed_view", "write_domains_spec")

_IPSW = {"ipsw": attr.label(default = "//ipsw:current", providers = [IpswInfo])}

def _repo_root(files):
    return files[0].owner.workspace_root

CrawlInfo = provider(
    doc = "An immutable IPSW crawl tree (base_root), per-domain crawled Files, inventory, and optional app/embedded overlays.",
    fields = {
        "files": "depset: base_files + app_files + embedded_files",
        "root": "the immutable crawled tree directory, holding root/ and data/",
        "qc": "QuartzCore's default.metallib",
        "inventory": "the crawl's inventory.json",
        "base_files": "depset: immutable @ipsw//:crawl_tree files (no apps, no embedded)",
        "base_root": "the immutable crawled tree directory, holding root/ and data/",
        "domain_files": "dict[str, depset]: base_files partitioned by semantic library domain",
        "app_files": "depset: tiny app-only overlay directory (empty if no applications)",
        "app_roots": "list of app overlay directories holding root/Applications/...",
        "embedded_files": "depset: tiny embedded-only overlay directory (empty if no embedded)",
        "embedded_roots": "list of embedded overlay directories holding data/<sha256>.metallib",
    },
)

SeedInfo = provider(
    doc = "The seed: the Metal compiler's replies and the native records, each as the device reads them.",
    fields = {
        "replies": "msl/ (the replies) and MANIFEST.json (their inventory and the IPSW build)",
        "native": "the native records as the device reads them, packed (native.bzl)",
    },
)

def _shader_crawl_impl(ctx):
    qc = ctx.file.qc
    if not qc.path.endswith("/" + QUARTZCORE):
        fail("qc must be the tree's " + QUARTZCORE)
    base_root = qc.path.removesuffix("/" + QUARTZCORE)
    base_files = depset(ctx.files.tree)
    domain_files = partition_crawl_files(ctx.files.tree, base_root)
    major = ctx.attr.ipsw[IpswInfo].version.split(".")[0]
    ipsw_build = ctx.attr.ipsw[IpswInfo].build

    sources = []
    app_files = depset()
    app_roots = []
    if ctx.files.applications:
        extracted_dirs = []
        for idx, ipa in enumerate(ctx.files.applications):
            # Extract only .metallib files + minimal bundle metadata so Swift/UI edits hit cache before overlays.
            extracted = ctx.actions.declare_directory(named(ctx, "_app_extract_{}".format(idx)))
            args = ctx.actions.args()
            args.add("extract-app")
            args.add("--ipa", ipa)
            args.add("--ios-major", major)
            args.add("--out", extracted.path)
            ctx.actions.run(
                executable = ctx.executable._inputs,
                arguments = [args],
                inputs = [ipa],
                outputs = [extracted],
                mnemonic = "ExtractAppMetallibs",
                progress_message = "Extracting Metal libraries from " + ipa.basename,
            )
            extracted_dirs.append(extracted)
        apps_overlay = ctx.actions.declare_directory(named(ctx, "_apps_overlay"))
        apps_report = ctx.actions.declare_file(named(ctx, "_apps_inputs.json"))
        args = ctx.actions.args()
        args.add("apps-overlay")
        args.add_all(extracted_dirs, before_each = "--extracted", expand_directories = False)
        args.add("--inventory", ctx.file.inventory)
        args.add("--ipsw", ipsw_build)
        args.add("--out", apps_overlay.path)
        args.add("--report", apps_report)
        ctx.actions.run(
            executable = ctx.executable._inputs,
            arguments = [args],
            inputs = extracted_dirs + [ctx.file.inventory],
            outputs = [apps_overlay, apps_report],
            mnemonic = "MetalSeedInputs",
            progress_message = "Staging application Metal libraries overlay",
        )
        app_files = depset([apps_overlay])
        app_roots = [apps_overlay.path]
        sources.append(apps_report)

    embedded_files = depset()
    embedded_roots = []
    if ctx.files.embedded:
        emb_overlay = ctx.actions.declare_directory(named(ctx, "_embedded_overlay"))
        emb_report = ctx.actions.declare_file(named(ctx, "_embedded_inputs.json"))
        args = ctx.actions.args()
        args.add("embedded-overlay")
        args.add_all(ctx.files.embedded, before_each = "--embedded")
        args.add("--ipsw", ipsw_build)
        args.add("--out", emb_overlay.path)
        args.add("--report", emb_report)
        ctx.actions.run(
            executable = ctx.executable._inputs,
            arguments = [args],
            inputs = ctx.files.embedded,
            outputs = [emb_overlay, emb_report],
            mnemonic = "MetalSeedEmbedded",
            progress_message = "Staging embedded Metal libraries overlay",
        )
        embedded_files = depset([emb_overlay])
        embedded_roots = [emb_overlay.path]
        sources.append(emb_report)

    all_files = depset(transitive = [base_files, app_files, embedded_files])
    names = ctx.actions.declare_file(named(ctx, ".names.json"))
    names_args = ctx.actions.args()
    names_args.add("names")
    names_args.add("--build", ipsw_build)
    for app_root in app_roots:
        names_args.add("--overlay-root", app_root + "/root")
    names_args.add(base_root + "/root")
    names_args.add(names)
    ctx.actions.run(
        executable = ctx.executable._libraries,
        arguments = [names_args],
        inputs = depset(transitive = [base_files, app_files]),
        outputs = [names],
        mnemonic = "M2vLibraryNames",
        progress_message = "Indexing the crawled libraries' function names",
    )
    return [
        DefaultInfo(files = depset([ctx.file.inventory] + sources, transitive = [all_files])),
        CrawlInfo(
            files = all_files,
            root = base_root,
            qc = qc,
            inventory = ctx.file.inventory,
            base_files = base_files,
            base_root = base_root,
            domain_files = domain_files,
            app_files = app_files,
            app_roots = app_roots,
            embedded_files = embedded_files,
            embedded_roots = embedded_roots,
        ),
        OutputGroupInfo(names = depset([names]), inventory = depset([ctx.file.inventory]), sources = depset(sources)),
    ]

shader_crawl = rule(
    implementation = _shader_crawl_impl,
    doc = "The IPSW kind's crawled Metal libraries (@ipsw//:crawl_*, crawl.bzl), overlays, and function names.",
    attrs = _IPSW | {
        "tree": attr.label(mandatory = True, allow_files = True, doc = "every file below the tree (root/, data/)"),
        "qc": attr.label(mandatory = True, allow_single_file = True, doc = "the tree's QuartzCore default.metallib"),
        "inventory": attr.label(mandatory = True, allow_single_file = [".json"], doc = "the crawl's inventory.json"),
        "applications": attr.label_list(allow_files = [".ipa"]),
        "embedded": attr.label_list(allow_files = [".h", ".metallib"]),
        "_inputs": attr.label(default = "//tools/gpu/shaders:inputs", executable = True, cfg = "exec"),
        "_libraries": attr.label(default = "//drivers/TegraGM20BMetal:libraries", executable = True, cfg = "exec"),
    },
)

def _plan(ctx, crawl, corpus):
    """The semantic units' lines and minimal per-domain library views."""
    has_apps = bool(crawl.app_roots)
    has_embedded = bool(crawl.embedded_roots) or bool(ctx.files.embedded)
    units = seed_units(has_apps = has_apps, has_embedded = has_embedded)
    domains_json = write_domains_spec(
        ctx,
        ctx.actions.declare_file(named(ctx, "_plan/domains.json")),
        "seed",
        has_apps = has_apps,
        has_embedded = has_embedded,
    )
    input_reports = ctx.attr.crawl[OutputGroupInfo].sources.to_list()
    unit_logs = [
        ctx.actions.declare_file(named(ctx, "_plan/{}.log".format(u.name)))
        for u in units
    ]
    store_by_domain = {}
    for u in units:
        if u.domain not in store_by_domain:
            store_by_domain[u.domain] = ctx.actions.declare_file(named(ctx, "_plan/store-{}.json".format(u.domain)))
    report = ctx.actions.declare_file(named(ctx, "_plan/plan.json"))
    args = ctx.actions.args()
    args.add("--corpus", corpus)
    args.add("--root", crawl.base_root + "/root")
    for app_root in crawl.app_roots:
        args.add("--overlay-root", app_root + "/root")
    args.add("--data-dir", crawl.base_root + "/data")
    for emb_root in crawl.embedded_roots:
        args.add("--embedded-data-dir", emb_root + "/data")
    args.add_all(ctx.files.device_libraries, before_each = "--data")
    args.add("--inventory", crawl.inventory)
    args.add("--qc", crawl.qc)
    args.add("--qc-sha256", ctx.attr.ipsw[IpswInfo].derived["quartzcore_metallib_sha256"])
    args.add("--build", ctx.attr.ipsw[IpswInfo].build)
    args.add("--depth", ctx.attr.depth[BuildSettingInfo].value)
    args.add("--domains", domains_json)
    args.add("--buckets", unit_logs[0].dirname)
    args.add("--store-dir", store_by_domain["quartzcore"].dirname)
    args.add("--report", report)
    args.add_all(input_reports, before_each = "--input-report")
    outputs = unit_logs + store_by_domain.values() + [report]
    ctx.actions.run(
        executable = ctx.executable._plan,
        arguments = [args],
        inputs = depset(
            [corpus, domains_json, crawl.inventory] + ctx.files.device_libraries + input_reports,
            transitive = [crawl.files],
        ),
        outputs = outputs,
        mnemonic = "MetalSeedPlan",
        progress_message = "Planning the shader seed's semantic units",
    )
    views = [seed_view(ctx, crawl, u, store_by_domain) for u in units]
    return unit_logs, views, report, domains_json, store_by_domain.values()

def _metal_seed_impl(ctx):
    crawl = ctx.attr.crawl[CrawlInfo]
    names = ctx.attr.crawl[OutputGroupInfo].names.to_list()[0]
    tools = seed_tool_files(ctx.attr.tools)
    corpus = ctx.actions.declare_file(named(ctx, "_plan/corpus.log"))
    ctx.actions.run(
        executable = ctx.executable._libraries,
        arguments = ["resolve", names.path, ctx.file.corpus.path, corpus.path],
        inputs = [names, ctx.file.corpus],
        outputs = [corpus],
        mnemonic = "MetalSeedCorpus",
        progress_message = "Resolving the shader corpus's libraries",
    )
    lines, views, report, domains_json, stores = _plan(ctx, crawl, corpus)
    native_stamped, native_checked = native_records(ctx, tools, crawl, views, lines)

    replies = ctx.actions.declare_directory(named(ctx, "_replies"))
    args = ctx.actions.args()
    args.add("replies")
    if ctx.files.replies:
        args.add("--replies", _repo_root(ctx.files.replies) + "/msl")
        args.add_all(ctx.files.replies, before_each = "--reply-input")
    if ctx.attr._profile[BuildSettingInfo].value == "release":
        args.add("--strict-replies")
    args.add("--ipsw", ctx.attr.ipsw[IpswInfo].build)
    args.add("--out", replies.path)
    ctx.actions.run(
        executable = ctx.executable._merge,
        arguments = [args],
        inputs = ctx.files.replies,
        outputs = [replies],
        mnemonic = "MetalSeedReplies",
        progress_message = "Laying out the Metal compiler's replies",
    )
    native_packed = native_pack(ctx, native_stamped)

    checked = ctx.actions.declare_file(named(ctx, ".tools-match"))
    args = ctx.actions.args()
    args.add("check")
    args.add("--tools-manifest", tools.manifest)
    args.add_all(ctx.files.base, before_each = "--base", expand_directories = False)
    args.add("--out", checked)
    ctx.actions.run(
        executable = ctx.executable._merge,
        arguments = [args],
        inputs = [tools.manifest] + ctx.files.base,
        outputs = [checked],
        mnemonic = "MetalSeedCheck",
        progress_message = "Checking the shader tools are the GPU bundle's",
    )
    return [
        DefaultInfo(files = depset([replies, native_packed])),
        SeedInfo(replies = replies, native = native_packed),
        OutputGroupInfo(
            plan = depset([corpus, report, domains_json] + lines + stores),
            native = depset([native_stamped, native_checked]),
            _validation = depset([checked, native_checked]),
        ),
    ]

metal_seed = rule(
    implementation = _metal_seed_impl,
    doc = """The seed the device reads beside the plugin: the driver's native records of the corpus's states, and the
    Metal compiler's replies the device kept.""",
    attrs = _IPSW | {
        "corpus": attr.label(mandatory = True, allow_single_file = True),
        "crawl": attr.label(mandatory = True, providers = [CrawlInfo], doc = "the IPSW's libraries (shader_crawl)"),
        "device_libraries": attr.label(allow_files = True, doc = "libraries only the device made (@gpu_device_data)"),
        "replies": attr.label(allow_files = True, doc = "the device's Metal compiler replies (@gpu_device_data)"),
        "embedded": attr.label_list(allow_files = [".h", ".metallib"], doc = "embedded metallibs for native buckets"),
        "tools": attr.label(mandatory = True, doc = "the host tools (seed_tools, or files with MANIFEST.json)"),
        "base": attr.label(mandatory = True, doc = "the GPU bundle the seed is for (//gpu:base or the release's)"),
        "depth": attr.label(mandatory = True, providers = [BuildSettingInfo]),
        "_libraries": attr.label(default = "//drivers/TegraGM20BMetal:libraries", executable = True, cfg = "exec"),
        "_plan": attr.label(default = "//tools/gpu/shaders:plan", executable = True, cfg = "exec"),
        "_native_seed": attr.label(default = "//tools/gpu/shaders:native_seed", executable = True, cfg = "exec"),
        "seedpack": attr.label(executable = True, cfg = "exec", doc = "native seed packer binary; omit to use the built-in Python packer"),
        "_profile": attr.label(default = "//bazel:profile", providers = [BuildSettingInfo]),
        "_merge": attr.label(default = "//tools/gpu/shaders:merge", executable = True, cfg = "exec"),
    },
)

_PROBE_TOOLS = ["directpack", "libmock_iokit.dylib"]
_OWN_TOOLS = _PROBE_TOOLS + ["own.metallib", "context.log"]

def _pack_buckets(ctx, tools, corpora, views):
    """Probe each corpus over its minimal library view."""
    buckets = []
    for i, bucket_corpus in enumerate(corpora):
        view = views[i]
        bucket = ctx.actions.declare_directory(named(ctx, "_work/{}".format(view.name)))
        probe_tools = raw_tool_files(tools, _OWN_TOOLS if view.is_own else _PROBE_TOOLS)
        args = ctx.actions.args()
        args.add("--raw", tools.raw_dir)
        args.add("--qc", view.qc)
        if view.root:
            args.add("--root", view.root + "/root")
        for overlay_root in view.overlay_roots:
            args.add("--overlay-root", overlay_root + "/root")
        if view.tree_data_root:
            args.add("--data-dir", view.tree_data_root)
        for emb_root in view.embedded_roots:
            args.add("--data-dir", emb_root + "/data")
        if view.use_device_libraries:
            args.add_all(ctx.files.device_libraries, before_each = "--data")
        args.add("--lines", bucket_corpus)
        args.add("--out", bucket.path)
        args.add("--own" if view.is_own else "--no-own")
        extra_inputs = [bucket_corpus, view.qc] + probe_tools + (ctx.files.device_libraries if view.use_device_libraries else [])
        ctx.actions.run(
            executable = ctx.executable._probe,
            arguments = [args],
            inputs = depset(extra_inputs, transitive = [view.files]),
            outputs = [bucket],
            mnemonic = "MetalRawProbe",
            progress_message = "Making the pack's {} unit ({}/{}) directly".format(view.name, i + 1, len(corpora)),
            execution_requirements = DARWIN,
        )
        buckets.append(bucket)
    return buckets

def _pack_link(ctx, buckets, corpus_report, archives, standalone_pack = False):
    linked = ctx.actions.declare_directory(named(ctx, "_work/linked"))
    pack_bin = ctx.actions.declare_file(named(ctx, "_work/pack.bin")) if standalone_pack else None
    args = ctx.actions.args()
    args.add("--out", linked.path)
    if pack_bin:
        args.add("--pack-out", pack_bin)
    if corpus_report:
        args.add("--corpus-report", corpus_report)
    args.add_all(archives, before_each = "--archives")
    args.add_all(buckets, expand_directories = False)
    ctx.actions.run(
        executable = ctx.executable._link,
        arguments = [args],
        inputs = depset(([corpus_report] if corpus_report else []) + archives + buckets),
        outputs = [linked, pack_bin] if pack_bin else [linked],
        mnemonic = "MetalRawLink",
        progress_message = "Linking the driver's pipeline pack",
    )
    return (linked, pack_bin) if standalone_pack else linked

def _seed_pipeline_pack_impl(ctx):
    tools = seed_tool_files(ctx.attr.tools)
    crawl = ctx.attr.crawl[CrawlInfo]
    lines = ctx.actions.declare_file(named(ctx, "_work/corpus.log"))
    corpus_report = ctx.actions.declare_file(named(ctx, "_work/corpus-report.txt"))
    kind = ctx.attr.ipsw[IpswInfo].kind
    archives = [f for f in ctx.files.archives if f.basename == kind + ".tsv"]
    app_states = [f for f in ctx.files.app_states if f.basename == kind + ".log"]
    corpus_args = ctx.actions.args()
    corpus_args.add("corpus")
    corpus_args.add("--corpus", ctx.file.corpus)
    corpus_args.add("--out", lines)
    corpus_args.add("--report", corpus_report)
    corpus_args.add("--build", ctx.attr.ipsw[IpswInfo].build)
    corpus_args.add("--root", crawl.base_root + "/root")
    corpus_args.add("--data-dir", crawl.base_root + "/data")
    for emb_root in crawl.embedded_roots:
        corpus_args.add("--embedded-data-dir", emb_root + "/data")
    corpus_args.add_all(ctx.files.device_libraries, before_each = "--data")
    corpus_args.add_all(archives, before_each = "--archives")
    corpus_args.add_all(app_states, before_each = "--app-states")
    ctx.actions.run(
        executable = ctx.executable._corpus,
        arguments = [corpus_args],
        inputs = depset(
            [ctx.file.corpus] + archives + app_states + ctx.files.device_libraries,
            transitive = [crawl.base_files, crawl.embedded_files],
        ),
        outputs = [lines, corpus_report],
        mnemonic = "MetalRawCorpus",
        progress_message = "Picking the pack's corpus lines",
    )

    has_embedded = bool(crawl.embedded_roots)
    units = pack_units(has_embedded = has_embedded)
    domains_json = write_domains_spec(
        ctx,
        ctx.actions.declare_file(named(ctx, "_work/split/domains.json")),
        "pack",
        has_apps = True,
        has_embedded = has_embedded,
    )
    corpora = [ctx.actions.declare_file(named(ctx, "_work/split/{}.log".format(u.name))) for u in units]
    names = [f for f in ctx.files.ca_names if f.basename == kind + ".txt"]
    split_tool = ctx.executable._split_24B119 if kind == "24B119" else ctx.executable._split_21H461
    args = ctx.actions.args()
    args.add("--qc", crawl.qc)
    args.add("--corpus", lines)
    args.add("--domains", domains_json)
    args.add_all(names, before_each = "--ca-names")
    args.add("--ca-preferences", ctx.file._ca_preferences)
    if has_embedded:
        for emb_root in crawl.embedded_roots:
            args.add("--embedded-data-dir", emb_root + "/data")
    args.add_all("--out", corpora)
    ctx.actions.run(
        executable = split_tool,
        arguments = [args],
        inputs = depset(
            [lines, domains_json, crawl.qc, ctx.file._ca_preferences] + names,
            transitive = [crawl.embedded_files],
        ),
        outputs = corpora,
        mnemonic = "MetalRawSplit",
        progress_message = "Splitting the pack's states into semantic units",
    )

    views = [pack_view(crawl, u) for u in units]
    buckets = _pack_buckets(ctx, tools, corpora, views)
    linked, pack_bin = _pack_link(ctx, buckets, corpus_report, archives, standalone_pack = True)

    out = ctx.actions.declare_directory(named(ctx, ""))
    args = ctx.actions.args()
    args.add("--pack", pack_bin)
    args.add("--manifest", tools.manifest)
    args.add("--out", out.path)
    ctx.actions.run(
        executable = ctx.executable._stamp,
        arguments = [args],
        inputs = [pack_bin, tools.manifest],
        outputs = [out],
        mnemonic = "MetalRawStamp",
        progress_message = "Stamping the pack with the tools' stack key",
    )
    return [
        DefaultInfo(files = depset([out])),
        # report: the link's pack and report, and each unit's states (test/directcheck makes the pack's records from them)
        OutputGroupInfo(report = depset([linked] + corpora), buckets = depset(buckets)),
    ]

seed_pipeline_pack = rule(
    implementation = _seed_pipeline_pack_impl,
    doc = "The driver's pipeline pack: Core Animation's and frameworks' corpus states made per semantic unit, linked, stamped.",
    attrs = _IPSW | {
        "tools": attr.label(mandatory = True),
        "crawl": attr.label(mandatory = True, providers = [CrawlInfo]),
        "device_libraries": attr.label(allow_files = True, doc = "device-compiled libraries used by native corpus states"),
        "corpus": attr.label(mandatory = True, allow_single_file = True),
        "archives": attr.label_list(
            allow_files = [".tsv"],
            doc = "the archive inventories (precompile/archives/<build>.tsv): the IPSW kind's, where there is one",
        ),
        "ca_names": attr.label_list(
            allow_files = [".txt"],
            doc = "Core Animation states devices named missing (precompile/ca-names/<build>.txt): the IPSW kind's",
        ),
        "app_states": attr.label_list(
            allow_files = [".log"],
            doc = "our own apps' states the pack holds (precompile/app-states/<build>.log): the IPSW kind's",
        ),
        "_ca_preferences": attr.label(
            default = "//gpu:ca_prefs.json",
            allow_single_file = True,
        ),
        "_corpus": attr.label(default = "//tools/gpu:make_pack", executable = True, cfg = "exec"),
        "_split_21H461": attr.label(default = "//tools/gpu:pack_split_21H461", executable = True, cfg = "exec"),
        "_split_24B119": attr.label(default = "//tools/gpu:pack_split_24B119", executable = True, cfg = "exec"),
        "_probe": attr.label(default = "//tools/gpu:probe", executable = True, cfg = "exec"),
        "_link": attr.label(default = "//tools/gpu:pack_link", executable = True, cfg = "exec"),
        "_stamp": attr.label(default = "//tools/gpu:pack_stamp", executable = True, cfg = "exec"),
    },
)

def _sample_pipeline_pack_impl(ctx):
    tools = seed_tool_files(ctx.attr.tools)
    crawl = ctx.attr.crawl[CrawlInfo]
    view = struct(
        name = "bucket0",
        domain = "sample",
        root = crawl.base_root,
        overlay_roots = crawl.app_roots,
        embedded_roots = crawl.embedded_roots,
        tree_data_root = crawl.base_root + "/data",
        files = crawl.files,
        qc = crawl.qc,
        is_own = True,
        use_device_libraries = True,
    )
    buckets = _pack_buckets(ctx, tools, [ctx.file.corpus], [view])
    return [DefaultInfo(files = depset([_pack_link(ctx, buckets, None, [])]))]

sample_pipeline_pack = rule(
    implementation = _sample_pipeline_pack_impl,
    doc = """A raw pack of a sample of seed_pipeline_pack's states: one bucket of corpus lines as seed_pipeline_pack's split wrote them
    (the first bucket's warm-up line first), probed and linked as seed_pipeline_pack probes and links its buckets, with no
    archive inventory and no stamp. Its records are the full pack's records of those states.""",
    attrs = _IPSW | {
        "tools": attr.label(mandatory = True),
        "crawl": attr.label(mandatory = True, providers = [CrawlInfo]),
        "device_libraries": attr.label(allow_files = True, doc = "device-compiled libraries used by native corpus states"),
        "corpus": attr.label(mandatory = True, allow_single_file = True, doc = "split corpus lines, bucket0's"),
        "_probe": attr.label(default = "//tools/gpu:probe", executable = True, cfg = "exec"),
        "_link": attr.label(default = "//tools/gpu:pack_link", executable = True, cfg = "exec"),
    },
)

def _seed_tree_impl(ctx):
    seed = ctx.attr.seed[SeedInfo]
    out = ctx.actions.declare_directory(named(ctx, ""))
    size = ctx.actions.declare_file(named(ctx, ".size.json"))
    args = ctx.actions.args()
    args.add("tree")
    args.add("--seed", seed.replies.path)
    args.add("--native", seed.native.path)
    if ctx.file.raw:
        args.add("--raw", ctx.file.raw.path)
    args.add("--out", out.path)
    args.add("--size", size)
    ctx.actions.run(
        executable = ctx.executable._merge,
        arguments = [args],
        inputs = [seed.replies, seed.native] + ctx.files.raw,
        outputs = [out, size],
        mnemonic = "MetalSeedTree",
        progress_message = "Laying out the shader seed for the Data volume",
    )
    return [DefaultInfo(files = depset([out])), OutputGroupInfo(size = depset([size]))]

seed_tree = rule(
    implementation = _seed_tree_impl,
    doc = "ngpu/addons/TegraGM20BMetal.seed/shared (the replies) and TegraGM20BMetal.pack, for the Data volume's root.",
    attrs = _IPSW | {
        "seed": attr.label(mandatory = True, providers = [SeedInfo]),
        "raw": attr.label(allow_single_file = True),
        "_merge": attr.label(default = "//tools/gpu/shaders:merge", executable = True, cfg = "exec"),
    },
)
