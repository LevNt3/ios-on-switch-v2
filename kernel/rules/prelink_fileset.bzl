"""The kext prelink of a fileset kernelcache (iPadOS 26/27) into our kernel: //translate/arm64e:prelink, one action.

The kernelcache's kexts are arm64e and stripped. They are translated in kernel mode, every chained fixup is written as
a plain pointer, and each Apple kernel address they use is named from the kernelcache's vtables (PAC-checked), GOT
order (iOS 17's import names), its vnode operation vectors and ipsw's signatures, then pinned_names.py's hand pins.
The prelink refuses an import that nothing names unless shims.py answers it.

Which kexts it takes is base_roots and the drivers' prelink, prelink_cuts and prelink_deferred lists, as the iOS 17
prelink takes them; a kext only one kind's kernelcache ships is named in a select on that kind (//ipsw:<kind>).
The selected kind's declared sites (kits/SwitchABI/sites.py) are written into the translated code, each original word
checked first.
"""

load("@xcode//:defs.bzl", "DEVELOPER_DIR", "XCODE_TOOLCHAIN")
load("//ipsw:ipsw.bzl", "IpswInfo")
load(":common.bzl", "XCODE_EXECUTION")
load(":kernel.bzl", "KernelObjectsInfo")

_BASE_ENV = {
    "LC_ALL": "C",
    "PATH": "/usr/bin:/bin",
    "TZ": "UTC",
}

def _kernel_prelink_fileset_impl(ctx):
    stem = ctx.attr.out[:-len(".macho")]
    out = ctx.actions.declare_file(ctx.attr.out)
    report = ctx.actions.declare_file(stem + ".json")
    names = ctx.actions.declare_file(stem + ".names.json")
    lists = ctx.attr.kernel[KernelObjectsInfo]
    kernel = lists.objects[0]
    roots = {r: True for r in ctx.attr.base_roots + lists.prelink}.keys()
    kind = ctx.attr._ipsw_kind[IpswInfo].kind
    xnu_signatures = [f for f in ctx.files.signatures if f.basename == "xnu.json"]
    if len(xnu_signatures) != 1:
        fail("signatures must hold exactly one xnu.json")

    cpp26 = ctx.actions.declare_file(stem + ".index.cpp26.json")
    symbols = ctx.actions.declare_file(stem + ".index.symbols.json")
    kc17_index = ctx.actions.declare_file(stem + ".index.kc17.json")
    kc26_index = ctx.actions.declare_file(stem + ".index.kc26.json")
    index_args = ctx.actions.args()
    index_args.add("index")
    index_args.add("--kernelcache", ctx.file.kernelcache)
    index_args.add("--kernelcache-17", ctx.file.kernelcache_17)
    index_args.add("--ipsw", ctx.executable._ipsw)
    index_args.add("--signatures", xnu_signatures[0])
    index_args.add("--out-cpp", cpp26)
    index_args.add("--out-symbols", symbols)
    index_args.add("--out-kc17", kc17_index)
    index_args.add("--out-kc26", kc26_index)
    ctx.actions.run(
        executable = ctx.executable._prelink,
        arguments = [index_args],
        inputs = [ctx.file.kernelcache, ctx.file.kernelcache_17] + ctx.files._signature_tree,
        tools = [ctx.executable._ipsw],
        outputs = [cpp26, symbols, kc17_index, kc26_index],
        env = _BASE_ENV,
        mnemonic = "KernelPrelinkFilesetIndex",
        progress_message = "Indexing fileset kernelcache for %{label}",
        execution_requirements = {"requires-darwin": ""},
    )

    closure = ctx.actions.declare_file(stem + ".translate.closure.json")
    translated_text = ctx.actions.declare_file(stem + ".translate.text.bin")
    translated_stubs = ctx.actions.declare_file(stem + ".translate.stubs.bin")
    translate_meta = ctx.actions.declare_file(stem + ".translate.meta.json")
    translated_fixups = ctx.actions.declare_file(stem + ".translate.fixups.bin")
    translate_args = ctx.actions.args()
    translate_args.add("translate")
    translate_args.add("--kernelcache", ctx.file.kernelcache)
    translate_args.add("--arm64e", ctx.executable._arm64e)
    translate_args.add("--kind=" + kind)
    translate_args.add_all(ctx.files.sites, before_each = "--sites")
    translate_args.add_all(roots, before_each = "--root")
    translate_args.add_all(lists.cuts, before_each = "--cut")
    translate_args.add("--out-closure", closure)
    translate_args.add("--out-text", translated_text)
    translate_args.add("--out-stubs", translated_stubs)
    translate_args.add("--out-meta", translate_meta)
    translate_args.add("--out-fixups", translated_fixups)
    ctx.actions.run(
        executable = ctx.executable._prelink,
        arguments = [translate_args],
        inputs = [ctx.file.kernelcache] + ctx.files.sites,
        tools = [ctx.executable._arm64e],
        outputs = [closure, translated_text, translated_stubs, translate_meta, translated_fixups],
        env = _BASE_ENV,
        mnemonic = "KernelPrelinkFilesetTranslate",
        progress_message = "Translating fileset kernelcache kexts for %{label}",
    )

    apply_args = ctx.actions.args()
    apply_args.add("apply")
    apply_args.add("--kernel", kernel)
    apply_args.add("--kernelcache", ctx.file.kernelcache)
    apply_args.add("--arm64e", ctx.executable._arm64e)
    apply_args.add("--symbolsets", ctx.file.symbolsets)
    apply_args.add("--cpp", cpp26)
    apply_args.add("--symbols", symbols)
    apply_args.add("--kc17-index", kc17_index)
    apply_args.add("--kc26-index", kc26_index)
    apply_args.add("--closure", closure)
    apply_args.add("--translated-text", translated_text)
    apply_args.add("--translated-stubs", translated_stubs)
    apply_args.add("--translate-meta", translate_meta)
    apply_args.add("--translated-fixups", translated_fixups)
    apply_args.add("--slide=" + ctx.attr.slide)
    apply_args.add_all(roots, before_each = "--root")
    apply_args.add_all(lists.cuts, before_each = "--cut")
    apply_args.add_all(lists.deferred, before_each = "--defer")
    apply_args.add("--kind=" + kind)
    apply_args.add_all(ctx.files.sites, before_each = "--sites")
    apply_args.add("--nm=" + XCODE_TOOLCHAIN + "/nm")
    apply_args.add("--out", out)
    apply_args.add("--report", report)
    apply_args.add("--names", names)
    ctx.actions.run(
        executable = ctx.executable._prelink,
        arguments = [apply_args],
        inputs = [
            kernel,
            ctx.file.kernelcache,
            ctx.file.symbolsets,
            cpp26,
            symbols,
            kc17_index,
            kc26_index,
            closure,
            translated_text,
            translated_stubs,
            translate_meta,
            translated_fixups,
            ctx.file._xcode_identity,
        ] + ctx.files.sites,
        tools = [ctx.executable._arm64e],
        outputs = [out, report, names],
        env = dict(_BASE_ENV, DEVELOPER_DIR = DEVELOPER_DIR),
        mnemonic = "KernelPrelinkFilesetApply",
        progress_message = "Prelinking the fileset kernelcache's kexts into %{label}",
        execution_requirements = XCODE_EXECUTION,
    )
    return [DefaultInfo(files = depset([out])), OutputGroupInfo(report = depset([report, names]))]

kernel_prelink_fileset = rule(
    implementation = _kernel_prelink_fileset_impl,
    doc = "Our kernel with a fileset kernelcache's kexts prelinked (out); its report (.json) and kernel names (.names.json) in the report output group.",
    attrs = {
        "kernel": attr.label(mandatory = True, providers = [KernelObjectsInfo], doc = "the unprelinked kernel"),
        "base_roots": attr.string_list(mandatory = True, doc = "the kexts prelinked before any driver's list"),
        "kernelcache": attr.label(default = "//ipsw:kernelcache", allow_single_file = True),
        "kernelcache_17": attr.label(default = "//ipsw:kernelcache_21H461", allow_single_file = True),
        "symbolsets": attr.label(mandatory = True, allow_single_file = [".plist"], doc = "the kernel's symbolsets.plist"),
        "signatures": attr.label(mandatory = True, allow_files = True, doc = "ipsw's signatures of the kernelcache's Darwin version (<version>/xnu.json and kexts/)"),
        "out": attr.string(mandatory = True, doc = "the prelinked kernel's path in the package, ending in .macho"),
        "slide": attr.string(mandatory = True, doc = "the kexts' slide the bindings assume (kits/SwitchABI's tables)"),
        "sites": attr.label(default = "//kits/SwitchABI:sites", allow_files = [".json"], doc = "the selected kind's declared sites in Apple's kexts (kits/SwitchABI/sites.py)"),
        "_arm64e": attr.label(default = "//translate/arm64e", executable = True, cfg = "exec"),
        "_ipsw": attr.label(default = "@ipsw_cli//:ipsw", executable = True, allow_single_file = True, cfg = "exec"),
        "_ipsw_kind": attr.label(default = "//ipsw:current", providers = [IpswInfo]),
        "_prelink": attr.label(default = "//translate/arm64e:prelink", executable = True, cfg = "exec"),
        # ipsw reads every Darwin version's signatures below the directory that holds `signatures`. With 27.2's alone
        # it names half the functions and the prelink refuses its GOT bindings. Only a remote worker, whose inputs are
        # the declared files, showed it: in the sandbox, xnu.json's link led into the whole repository.
        "_signature_tree": attr.label(default = "@symbolicator//:kernel", allow_files = True),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)
