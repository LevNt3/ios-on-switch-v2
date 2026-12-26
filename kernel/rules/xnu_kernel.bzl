"""The kernel Mach-O from XNU's native objects (xnu_objects.bzl), as XNU's config/ and makedefs/MakeInc.kernel make it:
version.c (newvers.pl), the KPI export lists and symbol sets, and the link (make's ld invocation, recipes_<config>.bzl
<CONFIG>_LINK, with the driver archives in LD_KERNEL_ARCHIVES' place).

The link names every object by the path make's link used (the debug map, N_OSO, is part of the kernel's bytes): the
objects are linked from a tree of links laid out as make's object root was, with -oso_prefix at its root.
"""

load("@xcode//:defs.bzl", "DEVELOPER_DIR", "IPHONEOS_SDK", "XCODE_TOOLCHAIN")
load("//kernel/rules:common.bzl", "XCODE_EXECUTION", "setting")
load("//kernel/rules:kernel.bzl", "KernelObjectsInfo")
load("//kernel/rules:layout.bzl", "old_output_spelling")
load("//kernel/rules:xnu_objects.bzl", "XnuObjectsInfo", "by_profile", "xnu_selected_only")
load("//kernel/xnu-10063.141.1/config:recipes_development.bzl", _DEV_LINK_10063 = "DEVELOPMENT_LINK")
load("//kernel/xnu-10063.141.1/config:recipes_release.bzl", _REL_LINK_10063 = "RELEASE_LINK", _REL_LTO_10063 = "RELEASE_LINK_LTO")
load("//kernel/xnu-12377.121.6/config:recipes_development.bzl", _DEV_LINK_12377 = "DEVELOPMENT_LINK")
load("//kernel/xnu-12377.121.6/config:recipes_release.bzl", _REL_LINK_12377 = "RELEASE_LINK", _REL_LTO_12377 = "RELEASE_LINK_LTO")

_XNU_LINKS = {
    "10063.141.1": {
        "DEVELOPMENT": (None, _DEV_LINK_10063),
        "RELEASE": (_REL_LTO_10063, _REL_LINK_10063),
    },
    "12377.121.6": {
        "DEVELOPMENT": (None, _DEV_LINK_12377),
        "RELEASE": (_REL_LTO_12377, _REL_LINK_12377),
    },
}

_MAKE_TREE = "out/native-a57/root-v1/tree"
_MAKE_OBJROOT = _MAKE_TREE + "/build/xnu/ios-obj"
_MAKE_SDKROOT = _MAKE_TREE + "/.cache/fakeroot"

# A clean environment for XNU's tools: XNU's make sorted with the hardware-tested kernels' collation (en_IE.UTF-8).
def _env(locale = "C"):
    return {
        "DEVELOPER_DIR": DEVELOPER_DIR,
        "LANG": locale,
        "LC_ALL": locale,
        "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
        "TZ": "UTC",
        "ZERO_AR_DATE": "1",
    }

def _xnu_version_c_impl(ctx):
    out = ctx.actions.declare_file("obj/{}_ARM64_BCM2837/version.c".format(ctx.attr.config))
    build_date = ctx.attr.build_date or setting(ctx, "_build_date")
    builder = ctx.attr.builder or setting(ctx, "_builder")
    ctx.actions.run_shell(
        inputs = [ctx.file.template, ctx.file.newvers],
        outputs = [out],
        arguments = [
            ctx.file.template.path,
            ctx.file.newvers.path,
            out.path,
            ctx.attr.darwin_version,
            builder,
            build_date,
            ctx.attr.objroot_name + "/{}_ARM64_BCM2837".format(ctx.attr.config),
            ctx.attr.config.lower(),
        ],
        command = """set -e
work="$PWD/$3.work"
mkdir -p "$work/bin" "$work/obj"
printf '#!/bin/sh\\necho %s\\n' "$5" > "$work/bin/whoami"
chmod +x "$work/bin/whoami"
printf '%s\\n' "$4" > "$work/obj/xnuVersion"
cp "$1" "$3"
chmod u+w "$3"
PATH="$work/bin:$PATH" SRCROOT=/xnu OBJROOT="$work/obj" KERNEL_BUILD_DATE="$6" KERNEL_BUILD_OBJROOT="$7" \\
    CURRENT_KERNEL_CONFIG_LC="$8" /usr/bin/perl "$2" "$3" > /dev/null
""",
        env = _env(),
        mnemonic = "XnuVersion",
        progress_message = "Stamping XNU's version.c",
        execution_requirements = XCODE_EXECUTION,
    )
    return [DefaultInfo(files = depset([out]))]

xnu_version_c_rule = rule(
    implementation = _xnu_version_c_impl,
    doc = "version.c (config/version.c.template stamped by config/newvers.pl), at make's path below obj/.",
    attrs = {
        "build_date": attr.string(default = "", doc = "overrides //kernel/rules:build_date when non-empty"),
        "builder": attr.string(default = "", doc = "overrides //kernel/rules:builder when non-empty"),
        "config": attr.string(default = "DEVELOPMENT"),
        "darwin_version": attr.string(mandatory = True, doc = "RC_DARWIN_KERNEL_VERSION"),
        "newvers": attr.label(mandatory = True, allow_single_file = True),
        "objroot_name": attr.string(default = "ios-obj", doc = "the object root's name in the version string"),
        "template": attr.label(mandatory = True, allow_single_file = True),
        "_build_date": attr.label(default = "//kernel/rules:build_date"),
        "_builder": attr.label(default = "//kernel/rules:builder"),
    },
)

_SYMBOL_SETS = ["BSDKernel", "IOKit", "Libkern", "Mach", "MACFramework", "Unsupported", "Private"]

def _xnu_exports_impl(ctx):
    kpi = ctx.actions.declare_file(ctx.attr.name + "/all-kpi.exp")
    alias = ctx.actions.declare_file(ctx.attr.name + "/all-alias.exp")
    plist = ctx.actions.declare_file(ctx.attr.name + "/symbolsets.plist")
    files = {f.basename: f for f in ctx.files.srcs}
    arch = "arm64"

    def exports(symbolset):
        return [files[n] for n in [symbolset + ".exports", "{}.{}.exports".format(symbolset, arch)] if n in files]

    all_exports = [f for s in _SYMBOL_SETS for f in exports(s)] + [files["Unused.exports"]]
    kasan = [files["Kasan_disabled.exports"]]
    kcov = [files["Kcov_disabled.exports"]]
    plists = {f.path.split("/PlugIns/")[-1].split(".kext/")[0]: f for f in ctx.files.plists}
    sets = [(s, plists[s], exports(s)) for s in _SYMBOL_SETS] + [("Kasan", plists["Kasan"], kasan), ("Kcov", plists["Kcov"], kcov)]
    script = ["set -e", 'work="$PWD/{}.work"'.format(plist.path), 'mkdir -p "$work"']
    script.append("sh {} {} {}".format(files["generate_linker_exports.sh"].path, kpi.path, " ".join([f.path for f in all_exports + kasan + kcov])))
    script.append("sh {} {} {}".format(files["generate_linker_aliases.sh"].path, alias.path, " ".join([f.path for f in all_exports + kasan + kcov])))
    parts = []
    for name, info, inputs in sets:
        stamped = '"$work/{}.Info.plist"'.format(name)
        part = '"$work/{}.symbolset.plist"'.format(name)
        script += [
            "cp {} {}".format(info.path, stamped),
            "chmod u+w " + stamped,
            'printf "%s\\n" "{}" > "$work/xnuVersion"'.format(ctx.attr.darwin_version),
            'SRCROOT=/xnu OBJROOT="$work" /usr/bin/perl {} {} > /dev/null'.format(files["newvers.pl"].path, stamped),
            "sh {} {} {} {}".format(files["generate_symbolset_plist.sh"].path, part, stamped, " ".join([f.path for f in inputs])),
            "/usr/bin/plutil -lint -s " + part,
        ]
        parts.append(part)
    script += [
        "sh {} {} {}".format(files["generate_combined_symbolsets_plist.sh"].path, plist.path, " ".join(parts)),
        "/usr/bin/plutil -convert binary1 -s " + plist.path,
    ]
    ctx.actions.run_shell(
        inputs = ctx.files.srcs + ctx.files.plists,
        outputs = [kpi, alias, plist],
        command = "\n".join(script),
        env = _env("en_IE.UTF-8"),
        mnemonic = "XnuSymbolSets",
        progress_message = "Making XNU's export lists and symbol sets",
        execution_requirements = XCODE_EXECUTION,
    )
    return [
        DefaultInfo(files = depset([kpi, alias, plist])),
        OutputGroupInfo(kpi = depset([kpi]), alias = depset([alias]), symbolsets = depset([plist])),
    ]

xnu_exports_rule = rule(
    implementation = _xnu_exports_impl,
    doc = "all-kpi.exp, all-alias.exp (the link's alias list) and symbolsets.plist (__LINKINFO,__symbolsets).",
    attrs = {
        "darwin_version": attr.string(mandatory = True),
        "plists": attr.label_list(allow_files = [".plist"], doc = "System.kext/PlugIns/<set>.kext/Info.plist"),
        "srcs": attr.label_list(allow_files = True, doc = "config/'s .exports and generate_*.sh, newvers.pl"),
    },
)

def _xnu_kernel_impl(ctx):
    config = ctx.attr.config
    out = ctx.actions.declare_file(ctx.attr.out or "build/xnu/mach.{}.bcm2837.unstripped.noctf".format(config.lower()))
    objdir = "{}/{}_ARM64_BCM2837".format(_MAKE_OBJROOT, config)
    xnu_farm = []
    xnu_entries = []
    filelist = []
    for target in ctx.attr.components:
        info = target[XnuObjectsInfo]
        for f, name in zip(info.objects, info.names):
            path = "{}/{}/{}/{}".format(objdir, info.component, config, name)
            xnu_farm.append((f, path))
            xnu_entries.append((f, path, "{root}/" + path))
            filelist.append(path)
    kernel = ctx.attr.kernel_objects[XnuObjectsInfo]
    for f, name in zip(kernel.objects, kernel.names):
        path = objdir + "/" + name
        xnu_farm.append((f, path))
        xnu_entries.append((f, path, name))

    extra_farm = [
        (ctx.file.alias_list, objdir + "/all-alias.exp"),
        (ctx.file.kpi_list, objdir + "/all-kpi.exp"),
        (ctx.file.symbolsets, objdir + "/symbolsets.plist"),
    ]
    firehose = [f for f in ctx.files.sdkroot if f.basename == "libfirehose_kernel.a"]
    if len(firehose) != 1:
        fail("{}: no libfirehose_kernel.a in sdkroot".format(ctx.label))
    extra_farm.append((firehose[0], _MAKE_SDKROOT + "/usr/local/lib/kernel/libfirehose_kernel.a"))

    archives = ["-L{root}/" + _MAKE_SDKROOT + "/usr/local/lib/kernel", "-lfirehose_kernel"]
    archive_paths = ["{root}/" + _MAKE_SDKROOT + "/usr/local/lib/kernel/libfirehose_kernel.a"]
    if len(ctx.attr.inputs) != len(ctx.attr.modes):
        fail("inputs and modes must pair up")
    for target, mode in zip(ctx.attr.inputs, ctx.attr.modes):
        if KernelObjectsInfo in target:
            items = target[KernelObjectsInfo].objects
        else:
            items = target.files.to_list()
            only = [f for f in items if f.extension == "a"]
            if len(items) > 1 and len(only) == 1:
                items = only
        if len(items) != 1:
            fail("{}: link input {} must be one file (or have one .a)".format(ctx.label, target.label))
        at = old_output_spelling(items[0].short_path)
        extra_farm.append((items[0], at))
        archive_paths.append("{root}/" + at)
        if mode == "force_load":
            archives.append("-Wl,-force_load,{root}/" + at)
        elif mode == "plain":
            archives.append("{root}/" + at)
        else:
            fail("{}: mode {} (force_load or plain)".format(ctx.label, mode))

    def expand(values):
        expanded = []
        for value in values:
            if value == "@KERNEL_ARCHIVES@":
                expanded += archives
                continue
            if value.startswith("{objdir}//mach."):
                value = "{out}"
            expanded.append(value.replace("{sdkroot}", "{root}/" + _MAKE_SDKROOT).replace("{objdir}", "{root}/" + objdir))
        return expanded

    lto, link = _XNU_LINKS[ctx.attr.xnu_version][config]
    link_argv = expand(link) + ["-Wl,-oso_prefix,{root}/"]
    if config == "RELEASE":
        # make's STRIP_FLAGS_RELEASE (-S -x) at the link: Xcode's strip refuses the linked layout ("string table not at
        # the end of the file"). The prelinker binds the kexts to global symbols only, which -x keeps.
        link_argv += ["-Wl,-S", "-Wl,-x"]
    has_kpi = bool([a for a in link if a.startswith("-Wl,-exported_symbols_list,")])
    kpi = "{root}/" + objdir + "/all-kpi.exp" if has_kpi else ""

    if lto:
        # Run XNU's fat LTO step as a standalone action depending only on XNU's own objects so driver edits hit cache.
        lto_listing = ctx.actions.declare_file(ctx.attr.name + ".lto.filelist")
        ctx.actions.write(
            lto_listing,
            "".join(["{}\t{}\t{}\n".format(f.path, dst, entry) for f, dst, entry in xnu_entries]),
        )
        justlto = ctx.actions.declare_file(ctx.attr.name + ".justlto.o")
        nonlto_manifest = ctx.actions.declare_file(ctx.attr.name + ".nonlto.links")
        xnu_defined = ctx.actions.declare_file(ctx.attr.name + ".xnu.defined")
        lto_args = ctx.actions.args()
        lto_args.add_all([lto_listing, justlto, nonlto_manifest, xnu_defined, objdir])
        lto_args.add_all(expand(lto))
        ctx.actions.run_shell(
            inputs = depset([lto_listing, ctx.file._xcode_identity] + [f for f, _ in xnu_farm]),
            outputs = [justlto, nonlto_manifest, xnu_defined],
            arguments = [lto_args],
            command = """set -e
here="$PWD"
listing="$1"; out_lto="$here/$2"; out_nonlto="$here/$3"; out_defined="$here/$4"; objdir="$5"; shift 5
root="$here/$2.tree"
rm -rf "$root"
trap 'cd "$here" && rm -rf "$root"' EXIT
cwd="$root/$objdir"
mkdir -p "$cwd"
/usr/bin/perl -e '
    use File::Path qw(make_path);
    my ($root, $here, $listing, $lto_out, $nonlto_out, $nonlto_manifest) = @ARGV;
    open(my $in, "<", $listing) or die "$listing: $!";
    open(my $flto, ">", $lto_out) or die "$lto_out: $!";
    open(my $fnon, ">", $nonlto_out) or die "$nonlto_out: $!";
    open(my $fman, ">", $nonlto_manifest) or die "$nonlto_manifest: $!";
    while (<$in>) {{
        chomp;
        my ($src, $dst, $entry) = split /\\t/;
        my $to = "$root/$dst";
        (my $dir = $to) =~ s,/[^/]*$,,;
        make_path($dir);
        symlink("$here/$src", $to) or die "$to: $!";
        open(my $fh, "<:raw", "$here/$src") or die "$src: $!";
        my $buf = "";
        read($fh, $buf, 4);
        close($fh);
        my $actual = $entry;
        $actual =~ s/\\{{root\\}}/$root/g;
        if (length($buf) == 4 && unpack("V", $buf) == 0x0b17c0de) {{
            print $flto "$actual\\n";
        }} else {{
            print $fnon "$actual\\n";
            print $fman "$src\\t$dst\\t$entry\\n";
        }}
    }}
' "$root" "$here" "$listing" "$cwd/ltolink.filelist" "$cwd/nonltolink.filelist" "$out_nonlto"
lto=()
for a in "$@"; do
    lto+=("${{a//\\{{root\\}}/$root}}")
done
cd "$cwd"
SDKROOT={iphoneos_sdk} {clangxx} "${{lto[@]}}"
mv "$cwd/justlto.o" "$out_lto"
{{ echo "$out_lto"; cat nonltolink.filelist; }} > xnu.inputs
/usr/bin/xargs {nm} -g -U -j < xnu.inputs | /usr/bin/grep '^_' | /usr/bin/sort -u > "$out_defined"
""".format(clangxx = XCODE_TOOLCHAIN + "/clang++", iphoneos_sdk = IPHONEOS_SDK, nm = XCODE_TOOLCHAIN + "/nm"),
            env = _env(),
            mnemonic = "XnuKernelLto",
            progress_message = "Running XNU LTO ({} objects)".format(len(filelist)),
            execution_requirements = XCODE_EXECUTION,
        )

        link_manifest = ctx.actions.declare_file(ctx.attr.name + ".links")
        link_farm = extra_farm + [(justlto, objdir + "/justlto.o")]
        ctx.actions.write(link_manifest, "".join(["{}\t{}\n".format(f.path, p) for f, p in link_farm]))
        arguments = ctx.actions.args()
        extras = " ".join([f.path for f in ctx.files.extra_exports])
        arguments.add_all([link_manifest, nonlto_manifest, xnu_defined, out, objdir, kpi, " ".join(archive_paths), extras])
        arguments.add_all(link_argv)
        ctx.actions.run_shell(
            inputs = depset(
                [link_manifest, justlto, nonlto_manifest, xnu_defined, ctx.file._xcode_identity] +
                [f for f, _ in xnu_farm] +
                [f for f, _ in extra_farm] +
                ctx.files.extra_exports,
            ),
            outputs = [out],
            arguments = [arguments],
            command = """set -e
here="$PWD"
manifest="$1"; nonlto_manifest="$2"; xnu_defined="$here/$3"; out="$here/$4"; objdir="$5"
root="$here/$4.tree"
rm -rf "$root"
trap 'cd "$here" && rm -rf "$root"' EXIT
cwd="$root/$objdir"
kpi="${{6//\\{{root\\}}/$root}}"
archives="${{7//\\{{root\\}}/$root}}"
extras=""; for e in $8; do extras="$extras $here/$e"; done
shift 8
mkdir -p "$cwd" "$root/{sdk}/usr/local/lib/kernel/platform"
/usr/bin/perl -e '
    use File::Path qw(make_path);
    my ($root, $here, $manifest, $nonlto_in, $nonlto_out) = @ARGV;
    sub link_one {{
        my ($src, $dst) = @_;
        my $to = "$root/$dst";
        (my $dir = $to) =~ s,/[^/]*$,,;
        make_path($dir);
        symlink("$here/$src", $to) or die "$to: $!";
    }}
    open(my $m, "<", $manifest) or die "$manifest: $!";
    while (<$m>) {{ chomp; link_one(split /\\t/); }}
    close($m);
    open(my $in, "<", $nonlto_in) or die "$nonlto_in: $!";
    open(my $out, ">", $nonlto_out) or die "$nonlto_out: $!";
    while (<$in>) {{
        chomp;
        my ($src, $dst, $entry) = split /\\t/;
        link_one($src, $dst);
        $entry =~ s/\\{{root\\}}/$root/g;
        print $out "$entry\\n";
    }}
' "$root" "$here" "$manifest" "$nonlto_manifest" "$cwd/nonltolink.filelist"
args=()
for a in "$@"; do
    a="${{a//\\{{root\\}}/$root}}"; a="${{a//\\{{out\\}}/$out}}"
    args+=("$a")
done
cd "$cwd"
if [ -n "$kpi" ]; then
    {{
        cat "$xnu_defined"
        printf '%s\\n' $archives | /usr/bin/xargs {nm} -g -U -j | /usr/bin/grep '^_' || true
    }} | /usr/bin/sort -u > kpi.defined
    /usr/bin/awk -v dropped=kpi.dropped 'FILENAME == ARGV[1] {{ d[$1] = 1; next }}
        FILENAME == ARGV[2] {{ if ($1 in d) d[$2] = 1; next }}
        /^[[:space:]]*#/ || /[*?[]/ || ($1 in d) {{ print; next }}
        NF {{ print $1 > dropped }}' kpi.defined "$cwd/all-alias.exp" "$kpi" > kpi.exp
    for e in $extras; do /usr/bin/grep -v '^#' "$e" >> kpi.exp; done
    rm "$kpi"; mv kpi.exp "$kpi"
fi
{clangxx} "${{args[@]}}"
if LC_ALL=C grep -qF "$here" "$out"; then echo "the kernel names the execution root $here" >&2; exit 1; fi
""".format(sdk = _MAKE_SDKROOT, clangxx = XCODE_TOOLCHAIN + "/clang++", nm = XCODE_TOOLCHAIN + "/nm"),
            env = _env(),
            mnemonic = "XnuKernelLink",
            progress_message = "Linking XNU's kernel (LTO object and the ios-on-switch-lmao archives)",
            execution_requirements = XCODE_EXECUTION,
        )
    else:
        farm = xnu_farm + extra_farm
        manifest = ctx.actions.declare_file(ctx.attr.name + ".links")
        ctx.actions.write(manifest, "".join(["{}\t{}\n".format(f.path, p) for f, p in farm]))
        listing = ctx.actions.declare_file(ctx.attr.name + ".filelist")
        ctx.actions.write(listing, "".join(["{root}/" + p + "\n" for p in filelist]))
        sym_files = [f for t in ctx.attr.components for f in t[XnuObjectsInfo].symbols] if has_kpi else []
        sym_list_file = None
        sym_list_arg = ""
        if has_kpi:
            sym_list_file = ctx.actions.declare_file(ctx.attr.name + ".symbols.list")
            ctx.actions.write(sym_list_file, "".join([f.path + "\n" for f in sym_files]))
            sym_list_arg = sym_list_file.path
        arguments = ctx.actions.args()
        extras = " ".join([f.path for f in ctx.files.extra_exports])
        arguments.add_all([manifest, listing, out, objdir, " ".join(kernel.names), kpi, " ".join(archive_paths), extras, sym_list_arg])
        arguments.add_all(link_argv)
        link_inputs = [manifest, listing, ctx.file._xcode_identity] + [f for f, _ in farm] + ctx.files.extra_exports + sym_files
        if sym_list_file != None:
            link_inputs.append(sym_list_file)
        ctx.actions.run_shell(
            inputs = depset(link_inputs),
            outputs = [out],
            arguments = [arguments],
            command = """set -e
here="$PWD"
manifest="$1"; listing="$2"; out="$here/$3"; objdir="$4"; own="$5"
root="$here/$3.tree"
rm -rf "$root"
trap 'cd "$here" && rm -rf "$root"' EXIT
cwd="$root/$objdir"
kpi="${{6//\\{{root\\}}/$root}}"
archives="${{7//\\{{root\\}}/$root}}"
extras=""; for e in $8; do extras="$extras $here/$e"; done
syms_list="$9"
shift 9
/usr/bin/perl -e 'use File::Path qw(make_path); my ($root, $here) = @ARGV[0, 1]; open(M, "<", $ARGV[2]) or die;
    while (<M>) {{ chomp; my ($src, $dst) = split /\\t/; my $to = "$root/$dst"; (my $dir = $to) =~ s,/[^/]*$,,;
    make_path($dir); symlink("$here/$src", $to) or die "$to: $!"; }}' "$root" "$here" "$manifest"
mkdir -p "$root/{sdk}/usr/local/lib/kernel/platform"
sed "s#{{root}}#$root#" "$listing" > "$cwd/link.filelist"
args=()
for a in "$@"; do
    a="${{a//\\{{root\\}}/$root}}"; a="${{a//\\{{out\\}}/$out}}"
    args+=("$a")
done
cd "$cwd"
if [ -n "$kpi" ]; then
    {{
        if [ -n "$syms_list" ] && [ -s "$here/$syms_list" ]; then
            sed "s#^#$here/#" "$here/$syms_list" | /usr/bin/xargs /usr/bin/awk '$1 == "g" && $2 ~ /^_/ {{ print $2 }}'
        else
            cat link.filelist | /usr/bin/xargs {nm} -g -U -j | /usr/bin/grep '^_' || true
        fi
        printf '%s\\n' $own $archives | /usr/bin/xargs {nm} -g -U -j | /usr/bin/grep '^_' || true
    }} | /usr/bin/sort -u > kpi.defined
    /usr/bin/awk -v dropped=kpi.dropped 'FILENAME == ARGV[1] {{ d[$1] = 1; next }}
        FILENAME == ARGV[2] {{ if ($1 in d) d[$2] = 1; next }}
        /^[[:space:]]*#/ || /[*?[]/ || ($1 in d) {{ print; next }}
        NF {{ print $1 > dropped }}' kpi.defined "$cwd/all-alias.exp" "$kpi" > kpi.exp
    for e in $extras; do /usr/bin/grep -v '^#' "$e" >> kpi.exp; done
    rm "$kpi"; mv kpi.exp "$kpi"
fi
{clangxx} "${{args[@]}}"
if LC_ALL=C grep -qF "$here" "$out"; then echo "the kernel names the execution root $here" >&2; exit 1; fi
""".format(sdk = _MAKE_SDKROOT, clangxx = XCODE_TOOLCHAIN + "/clang++", nm = XCODE_TOOLCHAIN + "/nm"),
            env = _env(),
            mnemonic = "XnuKernelLink",
            progress_message = "Linking XNU's kernel ({} objects and the ios-on-switch-lmao archives)".format(len(filelist)),
            execution_requirements = XCODE_EXECUTION,
        )
    prelink, cuts, deferred = [], [], []
    for target in ctx.attr.inputs:
        if KernelObjectsInfo in target:
            prelink += target[KernelObjectsInfo].prelink
            cuts += target[KernelObjectsInfo].cuts
            deferred += target[KernelObjectsInfo].deferred
    return [
        DefaultInfo(files = depset([out])),
        KernelObjectsInfo(objects = [out], prelink = prelink, cuts = cuts, deferred = deferred),
    ]

def _xnu_link_objects_impl(ctx):
    infos = [t[XnuObjectsInfo] for t in ctx.attr.components]
    symbols = [f for info in infos for f in info.symbols]
    listing = ctx.actions.declare_file(ctx.label.name + ".symbols")
    ctx.actions.write(listing, "".join([f.path + "\n" for f in symbols]))
    return [
        DefaultInfo(files = depset([f for info in infos for f in info.objects])),
        OutputGroupInfo(symbols = depset(symbols), symbols_list = depset([listing])),
    ]

def _xnu_object_names_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name + ".txt")
    lines = []
    for target in ctx.attr.components:
        info = target[XnuObjectsInfo]
        lines += ["{} {}\n".format(info.component, name) for name in info.names if not name.startswith("switch/")]
    ctx.actions.write(out, "".join(lines))
    return [DefaultInfo(files = depset([out]))]

xnu_object_names_rule = rule(
    implementation = _xnu_object_names_impl,
    doc = "\"<component> <object>\" per line, every component's objects in link order.",
    attrs = {"components": attr.label_list(mandatory = True, providers = [XnuObjectsInfo])},
)

xnu_link_objects_rule = rule(
    implementation = _xnu_link_objects_impl,
    doc = "The components' objects the kernel links, in link order, and each object's defined names.",
    attrs = {"components": attr.label_list(mandatory = True, providers = [XnuObjectsInfo])},
)

xnu_kernel_rule = rule(
    implementation = _xnu_kernel_impl,
    doc = "XNU's kernel from its native objects and the ios-on-switch-lmao archives.",
    attrs = {
        "alias_list": attr.label(mandatory = True, allow_single_file = True),
        "components": attr.label_list(mandatory = True, providers = [XnuObjectsInfo]),
        "config": attr.string(default = "DEVELOPMENT"),
        "extra_exports": attr.label_list(allow_files = [".exports"]),
        "inputs": attr.label_list(allow_files = True),
        "kernel_objects": attr.label(mandatory = True, providers = [XnuObjectsInfo]),
        "kpi_list": attr.label(mandatory = True, allow_single_file = True),
        "modes": attr.string_list(),
        "out": attr.string(),
        "sdkroot": attr.label(mandatory = True, allow_files = True),
        "symbolsets": attr.label(mandatory = True, allow_single_file = True),
        "xnu_version": attr.string(mandatory = True, values = _XNU_LINKS.keys()),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

# XNU MakeInc.kernel link order: libkern's static constructors (OSData::gMetaClass et al.)
# must precede iokit's (__mod_init_func runs in link order).
_LINK_COMPONENTS = ["osfmk", "bsd", "libkern", "iokit", "pexpert", "libsa", "security", "san"]

def xnu_components(version):
    return ["//kernel/xnu-{}/{}:objects".format(version, c) for c in _LINK_COMPONENTS]

def xnu_version_c_for(version, darwin_version, name, **kwargs):
    pkg = "//kernel/xnu-{}/config:".format(version)
    kwargs.setdefault("darwin_version", darwin_version)
    kwargs.setdefault("newvers", pkg + "newvers.pl")
    kwargs.setdefault("template", pkg + "version.c.template")
    xnu_version_c_rule(name = name, **kwargs)

def xnu_exports_for(darwin_version, name, **kwargs):
    kwargs.setdefault("darwin_version", darwin_version)
    xnu_exports_rule(name = name, **kwargs)

def xnu_object_names_for(version, name, **kwargs):
    kwargs.setdefault("components", xnu_components(version))
    xnu_object_names_rule(name = name, **kwargs)

def xnu_link_objects_for(version, name, **kwargs):
    kwargs.setdefault("components", xnu_components(version))
    xnu_link_objects_rule(name = name, **kwargs)

def xnu_kernel_for(version, name, **kwargs):
    pkg = "//kernel/xnu-" + version
    cfg = pkg + "/config:"
    kwargs.setdefault("alias_list", cfg + "all_alias_exp")
    kwargs.setdefault("components", xnu_components(version))
    kwargs.setdefault("kernel_objects", cfg + "objects")
    kwargs.setdefault("kpi_list", cfg + "all_kpi_exp")
    kwargs.setdefault("sdkroot", pkg + ":firehose_lib")
    kwargs.setdefault("symbolsets", cfg + "symbolsets_plist")
    xnu_kernel_rule(
        name = name,
        xnu_version = version,
        config = by_profile("DEVELOPMENT", "RELEASE"),
        target_compatible_with = xnu_selected_only(version),
        **kwargs
    )
