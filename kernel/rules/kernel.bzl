"""Code linked into the kernel: drivers (cc_library targets on the kernel toolchain), archives, the link, the prelink.

Adding a driver is one call in its package's BUILD.bazel (drivers/SwitchFoo/BUILD.bazel):

    kernel_driver(name = "SwitchFoo")                     # drivers/SwitchFoo/*.cpp, IOKit C++ recipe, our warnings

plus its label in the member list of the archive it rides in, in kernel/BUILD.bazel (archive member order is link
order: -force_load).
Knobs: srcs (ordered; .cpp/.c/.S, defaults to the directory's .cpp files), late (static initializer run by the board
code after the original family loads), abi_checks (SwitchUSB-style checks against the original kernelcache),
firmware (a firmware.S that .incbins the directory's firmware/), copts / c_copts / asm_copts, recipe / c_recipe /
c_command (the compile recipe: a feature of the kernel toolchain, bazel/toolchains/kernel), hdrs, hdr_deps (the header
directories the driver includes besides its own), prelink (original kexts this driver needs prelinked: they join the
prelink roots), abi (original classes from kits/SwitchABI whose Original<Class>.h the driver includes).

A driver is cc_library targets for the kernel platform (compiled with the kernel toolchain; .d files prune the headers
each object really includes) plus <name>, the driver's objects in link order under the names the archives always had:
  <name>_cc            its own C/C++ sources (clang-tidy's)
  <name>_foreign_cc    vendored sources (linux/, nouveau/, XNU's), tagged no-lint
  <name>_<stem>_cc     a source with its own flags (src_copts)
  <name>_asm_cc        assembly (bindings, firmware .incbin)
"""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc/common:cc_info.bzl", "CcInfo")
load("@xcode//:defs.bzl", "IPHONEOS_SDK", "XCODE_TOOLCHAIN")
load("//bazel/platforms:transitions.bzl", "kernel_transition")
load("//ipsw:ipsw.bzl", "IpswInfo")
load("//kits/SwitchABI:defs.bzl", "ABI_INCLUDE", "ABI_PACKAGE")
load(":common.bzl", "XCODE_EXECUTION", "run_tool")
load(":layout.bzl", "KERNEL_PACKAGE", "TREE_ROOT")

KernelObjectsInfo = provider(
    doc = "Objects in link order, and the original kexts they need prelinked.",
    fields = ["objects", "prelink", "cuts", "deferred"],
)

# Compile recipes (the old recipe/c_recipe labels' names) -> the kernel toolchain's features.
_CXX_RECIPES = ["iokit_cxx", "iokit_cxx_generic"]
_C_RECIPES = ["osfmk_c", "bsd_c", "mockfs_c", "freestanding_c"]

# Vendored code below a driver's directory: its own cc_library, which clang-tidy skips.
FOREIGN_DIRS = ["linux/", "nouveau/"]

# Libraries whose .o files are parsed as Mach-O by switch_abi_bindings (must stay non-LTO).
_ABI_BINDINGS_LIBS = {
    "NativeAES_cc": True,
    "NativeLegacyDisplay_cc": True,
    "NativeSwitchBlock_cc": True,
    "NativeSwitchWatchdog_cc": True,
    "ShengPlatformPower_cc": True,
    "SwitchAccelStub_cc": True,
    "SwitchBrightness_cc": True,
    "SwitchDisplayPort_cc": True,
    "SwitchJoyCon_cc": True,
    "SwitchTouch_cc": True,
    "SwitchUSB_cc": True,
    "SwitchWLAN_cc": True,
    "TegraGM20B_cc": True,
    "TegraVIC_cc": True,
}

# Generated headers a driver's flags name ({build}/<dir>) -> the target in the tree package that brings them.
GENERATED_HEADERS = {
    "storage-abi": "//{}:gen_storage_abi".format(KERNEL_PACKAGE),
    "ipsw-volumes": "//{}:gen_ipsw_volumes".format(KERNEL_PACKAGE),
}

# The kernel SDK every kernel cc target compiles against (and whose make variables their flags use).
KERNEL_SDK = "//kernel:sdk"

# Headers every driver may include besides its own (the GPU package's OriginalAcceleratorABI.h).
EXTRA_HEADERS = "//{}:hdrs_extra".format(KERNEL_PACKAGE)

def _headers_label(directory):
    """The header library of a directory below the kernel tree (drivers/X, kits/X, diagnostics/switch)."""
    return "//{}:hdrs".format(directory)

_HEADER_GLOBS = ["**/*.h", "**/*.hpp", "**/*.inc"]
_KERNEL_ONLY = ["//bazel/platforms:kernel"]

# After XNU's recipe in the command line, so a driver's DEVELOPMENT || DEBUG code compiles out against the DEVELOPMENT
# SDK. XNU's headers then see DEVELOPMENT undefined too, and kernel-private structures (struct task, struct thread)
# lose their DEVELOPMENT members: kernel_archive refuses these objects.
_DIAGNOSTICS_OFF_FLAGS = {
    "//bazel:diagnostics_off": ["-UDEVELOPMENT"],
    "//conditions:default": [],
}

_TELEMETRY_FLAGS = {
    "recorder": ("//kernel:recorder_debug", "-DSWITCH_RECORDER=1"),
    "sched": ("//bazel:stats_sched_on", "-DSWITCH_STATS_SCHED=1"),
    "power": ("//bazel:stats_power_on", "-DSWITCH_STATS_POWER=1"),
    "frame": ("//bazel:stats_frame_on", "-DSWITCH_STATS_FRAME=1"),
    "gpu": ("//bazel:stats_gpu_on", "-DSWITCH_STATS_GPU=1"),
    "io": ("//bazel:stats_io_on", "-DSWITCH_STATS_IO=1"),
}

_TELEMETRY_ORDER = ("recorder", "sched", "power", "frame", "gpu", "io")

# Packages whose own sources or headers test SWITCH_STATS_* / SWITCH_RECORDER (drivers not naming a category keep
# their compile cache across --config=measure and --//kernel:recorder).
_PACKAGE_TELEMETRY = {
    "drivers/NativeMobileDisplay": ("frame", "recorder"),
    "drivers/NativeSwitchBlock": ("io", "sched", "recorder"),
    "drivers/SwitchAudio": ("io",),
    "drivers/SwitchBattery": ("power",),
    "drivers/SwitchBluetooth": ("io",),
    "drivers/SwitchBrightness": ("power",),
    "drivers/SwitchButtons": ("recorder",),
    "drivers/SwitchJoyCon": ("io", "recorder"),
    "drivers/SwitchMotion": ("io",),
    "drivers/SwitchPower": ("power", "recorder"),
    "drivers/SwitchTouch": ("frame", "io", "recorder"),
    "drivers/SwitchUSB": ("io",),
    "drivers/SwitchWLAN": ("io",),
    "drivers/TegraDisplayFlip": ("frame", "recorder"),
    "drivers/TegraGM20B": ("gpu", "sched", "frame", "recorder"),
    "drivers/TegraHost1x": ("io",),
    "drivers/TegraNVDEC": ("io",),
    "drivers/TegraNVJPG": ("io",),
    "drivers/TegraSE": ("io",),
    "drivers/TegraSPI": ("io",),
    "drivers/TegraVIC": ("io",),
    "kits/SwitchEngineGate": ("io",),
}

# Packages whose public headers test SWITCH_STATS_* / SWITCH_RECORDER (propagated to drivers via hdr_deps).
_HEADER_TELEMETRY = {
    "drivers/NativeMobileDisplay": ("frame",),
    "drivers/NativeSwitchBlock": ("io",),
    "drivers/SwitchAudio": ("io",),
    "drivers/SwitchBluetooth": ("io",),
    "drivers/SwitchPower": ("power",),
    "drivers/SwitchUSB": ("io",),
    "drivers/SwitchWLAN": ("io",),
    "drivers/TegraDisplayFlip": ("frame", "recorder"),
    "drivers/TegraGM20B": ("gpu", "recorder"),
    "drivers/TegraNVJPG": ("io",),
    "drivers/TegraVIC": ("io",),
    "kits/SwitchEngineGate": ("io",),
}

def _telemetry_selects(own, hdr_deps):
    cats = {}
    for cat in _PACKAGE_TELEMETRY.get(own, ()):
        cats[cat] = True
    for dep in hdr_deps or []:
        for cat in _HEADER_TELEMETRY.get(dep, ()):
            cats[cat] = True
    out = []
    for cat in _TELEMETRY_ORDER:
        if cat in cats:
            setting, flag = _TELEMETRY_FLAGS[cat]
            out = out + select({setting: [flag], "//conditions:default": []})
    return out

def _recipe_name(label, valid):
    name = label.rpartition(":")[2]
    if name not in valid:
        fail("unknown compile recipe {} (one of {})".format(label, valid))
    return name

def _expand(flags):
    """{tree}, {build}, {xnu}, {sdk} in a driver's flags: make variables of the kernel SDK (//...:kernel_sdk) or paths."""
    return [
        f.replace("{tree}/", TREE_ROOT + "/" if TREE_ROOT else "")
            .replace("{tree}", TREE_ROOT or ".")
            .replace("{build}", "$(KERNEL_BUILD)")
            .replace("{xnu}", "$(KERNEL_XNU)")
            .replace("{sdk}", IPHONEOS_SDK)
        for f in flags
    ]

def _generated(flags):
    deps = []
    for f in flags:
        if "{build}/" in f:
            directory = f.partition("{build}/")[2].partition("/")[0]
            dep = GENERATED_HEADERS.get(directory)
            if dep and dep not in deps:
                deps.append(dep)
    return deps

def _src_path(src):
    """The package-relative path (or label) of a source, and its basename."""
    path = src[1:] if src.startswith(":") else src
    return path, path.rpartition("/")[2].rpartition(":")[2]

def kernel_headers(name = "hdrs", extra = []):
    """A package's headers (any depth, as hdr_deps name them) as a kernel cc_library, and :headers, the same files."""
    native.filegroup(
        name = "headers",
        srcs = native.glob(_HEADER_GLOBS, allow_empty = True) + extra,
    )
    cc_library(
        name = name,
        hdrs = [":headers"],
        target_compatible_with = _KERNEL_ONLY,
        tags = ["kernel"],
    )

def kernel_driver(
        name,
        srcs = None,
        dir = None,
        stems = {},
        object_names = "stem",
        object_prefix = "",
        src_copts = {},
        include_osfmk = True,
        hdrs = [],
        hdr_deps = None,
        out_dir = None,
        recipe = None,
        c_recipe = None,
        c_command = None,
        warnings = True,
        copts = [],
        c_copts = [],
        asm_copts = [],
        late = [],
        abi_checks = {},
        abi_check = None,
        abi = [],
        prelink = [],
        prelink_cuts = [],
        prelink_deferred = [],
        release_lto = None,
        xnu = None,  # @unused: the kernel SDK replaced the XNU build as a compile input
        visibility = None,
        tags = []):
    """A kernel driver: cc_library targets for the kernel platform, and <name>, its objects in link order.

    dir defaults to ""; srcs to its .cpp files (sorted) followed by its firmware.S, if it has one. Names in
    srcs are relative to dir; anything else is a label ("//bazel/pinned:...", "//kernel/xnu-10063.141.1:..."). hdr_deps: header
    directories (e.g. "drivers/ArmGIC") the driver includes besides its own. The compile sandbox holds only those:
    "fatal error: '../X/Y.h' file not found" means drivers/X belongs in hdr_deps."""
    package = native.package_name()
    if dir == None:
        dir = ""
    if not native.existing_rule("hdrs"):
        kernel_headers()
    prefix = (dir + "/") if dir else ""
    if srcs == None:
        srcs = sorted(native.glob([prefix + "*.cpp"])) + native.glob([prefix + "firmware.S"], allow_empty = True)
    else:
        srcs = [s if (s.startswith(":") or s.startswith("/") or s.startswith("@")) else prefix + s for s in srcs]

    features = []
    if recipe:
        features += ["-kernel_iokit_cxx", "kernel_" + _recipe_name(recipe, _CXX_RECIPES)]
    if c_command:
        features += ["-kernel_osfmk_c", "kernel_plain_c"]
    elif c_recipe:
        features += ["-kernel_osfmk_c", "kernel_" + _recipe_name(c_recipe, _C_RECIPES)]
    if not warnings:
        features.append("-kernel_warnings")

    cxx_flags = (["-I", "{xnu}/osfmk"] if include_osfmk else []) + (["-I", ABI_INCLUDE] if abi else []) + copts
    own = package[len(TREE_ROOT) + 1:] if TREE_ROOT else package
    non_sdk_header_deps = [_headers_label(own)]
    for d in hdr_deps or []:
        if d != own:
            non_sdk_header_deps.append(_headers_label(d))
    non_sdk_header_deps.append(EXTRA_HEADERS)
    non_sdk_header_deps = non_sdk_header_deps + ["{}:{}".format(ABI_PACKAGE, cls) for cls in abi]
    header_deps = [KERNEL_SDK] + non_sdk_header_deps

    # Sources by the cc_library that compiles them; parts[i] is the index of source i's library.
    groups, order, parts = {}, [], []
    for src in srcs:
        path, base = _src_path(src)
        ext = base.rpartition(".")[2]
        if ext in ("S", "s"):
            key = "asm"
        elif base in src_copts:
            key = base
        elif src.startswith("@") or any([path.startswith(prefix + f) for f in FOREIGN_DIRS]):
            key = "foreign"
        elif ext in ("cpp", "cc", "mm", "c"):
            key = "own"
        else:
            fail("{}: unsupported source {}".format(name, src))
        if key not in groups:
            groups[key] = []
            order.append(key)
        groups[key].append(src)
        parts.append(order.index(key))

    late_basenames = {b: True for b in late}
    check_basenames = {spec.split(" ")[1]: True for spec in abi_checks.values()}
    telemetry_opts = _telemetry_selects(own, hdr_deps)
    cc_deps = []
    for key in order:
        group = groups[key]
        extra = src_copts.get(key, [])
        if key == "asm":
            lib = name + "_asm_cc"
            firmware = [s for s in group if _src_path(s)[1] == "firmware.S"]
            asm_flags = list(asm_copts)
            additional = []
            if firmware:
                fw_dir = (_src_path(firmware[0])[0].rpartition("/")[0] + "/firmware").lstrip("/")
                asm_flags += ["-I", (package + "/" + fw_dir) if package else fw_dir]
                additional = native.glob([fw_dir + "/**"], allow_empty = True)
            asm_kwargs = {"toolchains": [KERNEL_SDK]} if asm_copts else {}
            cc_library(
                name = lib,
                srcs = group,
                copts = _expand(asm_flags),
                additional_compiler_inputs = additional,
                deps = header_deps if asm_copts else non_sdk_header_deps,
                target_compatible_with = _KERNEL_ONLY,
                tags = ["kernel", "no-lint"] + tags,
                **asm_kwargs
            )
        else:
            lib = name + ("_foreign_cc" if key == "foreign" else ("_cc" if key == "own" else "_" + key.rpartition(".")[0] + "_cc"))
            flags = cxx_flags + c_copts + extra
            group_telemetry = [] if key == "foreign" else telemetry_opts
            group_basenames = [_src_path(s)[1] for s in group]
            needs_macho = (
                lib in _ABI_BINDINGS_LIBS or
                any([b in late_basenames for b in group_basenames]) or
                any([b in check_basenames for b in group_basenames])
            )
            use_lto = (not needs_macho and (key == "foreign" or not abi)) if release_lto == None else bool(release_lto)
            lib_features = features + (["-kernel_nolto"] if use_lto else [])
            cc_library(
                name = lib,
                srcs = group,
                hdrs = hdrs,
                cxxopts = _expand(cxx_flags + extra) + select(_DIAGNOSTICS_OFF_FLAGS) + group_telemetry,
                conlyopts = _expand(c_copts + extra) + select(_DIAGNOSTICS_OFF_FLAGS) + group_telemetry,
                features = lib_features,
                deps = header_deps + _generated(flags),
                toolchains = [KERNEL_SDK],
                target_compatible_with = _KERNEL_ONLY,
                tags = ["kernel"] + (["no-lint"] if key == "foreign" else []) + tags,
            )
        cc_deps.append(":" + lib)

    _kernel_driver_objects(
        name = name,
        srcs = srcs,
        parts = parts,
        cc_deps = cc_deps,
        dir = package + "/" + dir if dir else package,
        stems = stems,
        object_names = object_names,
        object_prefix = object_prefix,
        out_dir = out_dir or "",
        late = late,
        abi_checks = abi_checks,
        abi_check = abi_check,
        prelink = prelink,
        prelink_cuts = prelink_cuts,
        prelink_deferred = prelink_deferred,
        objcopy = "@llvm//:bin/llvm-objcopy" if late else None,
        subclass = (ABI_PACKAGE + ":subclass") if late else None,
        kernelcache = "//ipsw:kernelcache" if abi_checks else None,
        visibility = visibility,
        tags = tags,
    )

def _stem(f):
    return f.basename[:f.basename.rfind(".")]

def _library_objects(target):
    """A cc_library's objects, in its srcs order."""
    objects = []
    for linker_input in target[CcInfo].linking_context.linker_inputs.to_list():
        if linker_input.owner == target.label:
            for library in linker_input.libraries:
                objects += library.objects
    return objects

def _kernel_driver_objects_impl(ctx):
    out_dir = ctx.attr.out_dir or ("build/" + ctx.label.name)
    late = {name: True for name in ctx.attr.late}
    checks = {}
    for bindings, spec in ctx.attr.abi_checks.items():
        cls, source = spec.split(" ")
        checks[source] = struct(cls = cls, bindings = bindings.files.to_list()[0])
    compiled = [_library_objects(dep) for dep in ctx.attr.cc_deps]
    taken = [0 for _ in compiled]
    if len(ctx.files.srcs) != len(ctx.attr.parts):
        fail("{}: srcs and parts differ".format(ctx.label))

    # rules_cc names a library's objects _objs/<library>/<stem>.o, or _objs/<library>/<n>/<stem>.o for the n-th of
    # several sources with one stem (case-insensitive, in srcs order): what each source's object must be.
    totals = [{} for _ in compiled]
    for src, part in zip(ctx.files.srcs, ctx.attr.parts):
        totals[part][_stem(src).lower()] = totals[part].get(_stem(src).lower(), 0) + 1
    seen = [{} for _ in compiled]
    objects = []
    validations = []
    for src, part in zip(ctx.files.srcs, ctx.attr.parts):
        if taken[part] >= len(compiled[part]):
            fail("{}: {} has no object in {}".format(ctx.label, src.short_path, ctx.attr.cc_deps[part].label))
        compiled_obj = compiled[part][taken[part]]
        taken[part] += 1
        key = _stem(src).lower()
        expected = "_objs/{}/".format(ctx.attr.cc_deps[part].label.name)
        if totals[part][key] > 1:
            expected += "{}/".format(seen[part].get(key, 0))
            seen[part][key] = seen[part].get(key, 0) + 1
        expected += _stem(src) + ".o"
        if not compiled_obj.path.endswith("/" + expected):
            fail("{}: object {} does not belong to {} (expected .../{})".format(
                ctx.label,
                compiled_obj.path,
                src.short_path,
                expected,
            ))
        ext = src.extension
        stem = _stem(src)
        if ext == "c" and ctx.attr.object_names == "path":
            # cmake/Drivers.cmake names vendored C objects by their path below the driver (nouveau has many base.c).
            stem = ctx.attr.object_prefix + src.short_path[len(ctx.attr.dir) + 1:].replace("/", "_")
        stem = ctx.attr.stems.get(src.basename, stem)
        if not stem:
            fail("empty stem for {} (dir {}, short_path {})".format(src, ctx.attr.dir, src.short_path))

        # The object under the name and path the archives and the link always used.
        obj = ctx.actions.declare_file(out_dir + "/" + stem + ".o")
        ctx.actions.symlink(output = obj, target_file = compiled_obj)
        final = obj
        if src.basename in late:
            # cmake/XnuRecipes.cmake switch_late_object.
            late_obj = ctx.actions.declare_file(out_dir + "/" + stem + ".late.o")
            ctx.actions.run(
                executable = ctx.executable.objcopy,
                arguments = [
                    "--remove-section=__DATA,__mod_init_func",
                    "--globalize-symbol=__GLOBAL__sub_I_" + src.basename,
                    obj.path,
                    late_obj.path,
                ],
                inputs = [obj],
                outputs = [late_obj],
                mnemonic = "KernelLateObject",
                progress_message = "Staging the static initializer of " + src.basename,
            )
            final = late_obj
            late_ok = ctx.actions.declare_file(out_dir + "/" + stem + ".late-ok")
            ctx.actions.run(
                executable = ctx.executable.subclass,
                arguments = ["late", "--object", obj.path, "--late", late_obj.path, "--out", late_ok.path],
                inputs = [obj, late_obj],
                outputs = [late_ok],
                mnemonic = "KernelLateObjectCheck",
                progress_message = "Checking the staged static initializer of " + src.basename,
            )
            validations.append(late_ok)
        if src.basename in checks:
            check = checks.pop(src.basename)
            checked = ctx.actions.declare_file(out_dir + "/" + stem + ".abi-ok")
            run_tool(
                ctx,
                ctx.attr.abi_check,
                [
                    "--class",
                    check.cls,
                    "--kernelcache",
                    ctx.file.kernelcache.path,
                    "--object",
                    obj.path,
                    "--late",
                    final.path,
                    "--bindings",
                    check.bindings.path,
                    "--output",
                    checked.path,
                ],
                depset([obj, final, check.bindings, ctx.file.kernelcache]),
                [checked],
                "KernelAbiCheck",
                "Checking {} against the original kernelcache ({})".format(src.basename, check.cls),
                xcode = False,
            )
            validations.append(checked)
        objects.append(final)
    for part, objs in enumerate(compiled):
        if taken[part] != len(objs):
            fail("{}: {} has objects no source claims".format(ctx.label, ctx.attr.cc_deps[part].label))
    if checks:
        fail("{}: abi_checks for sources not in srcs: {}".format(ctx.label, checks.keys()))

    # The checks are validations: the kernel links the objects as compiled, so no byte of it comes from the IPSW.
    return [
        DefaultInfo(files = depset(objects)),
        KernelObjectsInfo(
            objects = objects,
            prelink = ctx.attr.prelink,
            cuts = ctx.attr.prelink_cuts,
            deferred = ctx.attr.prelink_deferred,
        ),
        OutputGroupInfo(_validation = depset(validations)),
    ]

_kernel_driver_objects = rule(
    implementation = _kernel_driver_objects_impl,
    doc = "A driver's objects (from its kernel cc_library targets) in source order, named as the archives expect; " +
          "late objects and ABI checks.",
    attrs = {
        "srcs": attr.label_list(allow_files = [".cpp", ".cc", ".mm", ".c", ".S", ".s"], mandatory = True),
        "parts": attr.int_list(mandatory = True, doc = "for each source, the index of the cc_deps entry compiling it"),
        "cc_deps": attr.label_list(providers = [CcInfo], cfg = kernel_transition, mandatory = True),
        "dir": attr.string(mandatory = True),
        "stems": attr.string_dict(doc = "Object names for sources whose stem would collide (basename -> stem)."),
        "object_names": attr.string(default = "stem", values = ["stem", "path"]),
        "object_prefix": attr.string(),
        "out_dir": attr.string(),
        "late": attr.string_list(),
        "abi_checks": attr.label_keyed_string_dict(allow_files = True),
        "abi_check": attr.label(executable = True, cfg = "exec", doc = "the ABI checker (a py_binary)"),
        "prelink": attr.string_list(),
        "prelink_cuts": attr.string_list(),
        "prelink_deferred": attr.string_list(),
        "objcopy": attr.label(executable = True, allow_single_file = True, cfg = "exec"),
        "subclass": attr.label(executable = True, cfg = "exec"),
        "kernelcache": attr.label(allow_single_file = True),
        "_allowlist_function_transition": attr.label(default = "@bazel_tools//tools/allowlists/function_transition_allowlist"),
    },
)

def _kernel_archive_impl(ctx):
    if not ctx.attr._diagnostics[BuildSettingInfo].value:
        fail("{}: --//bazel:diagnostics=false objects are for a compile check, not a kernel".format(ctx.label))
    out = ctx.actions.declare_file(ctx.attr.out)
    members = []
    for m in ctx.attr.members:
        if KernelObjectsInfo in m:
            members += m[KernelObjectsInfo].objects
        else:
            members += m.files.to_list()
    args = ctx.actions.args()
    args.add("rcs")
    args.add(out)
    args.add_all(members)

    # Xcode's ar (cmake/XnuRecipes.cmake switch_archive: `xcrun ar rcs`); ZERO_AR_DATE=1 zeroes the member dates.
    ctx.actions.run(
        executable = XCODE_TOOLCHAIN + "/ar",
        arguments = [args],
        inputs = depset(members + [ctx.file._xcode_identity]),
        outputs = [out],
        env = {
            "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
            "DEVELOPER_DIR": XCODE_TOOLCHAIN.rpartition("/Toolchains/")[0],
            "LC_ALL": "C",
            "LANG": "C",
            "TZ": "UTC",
            "ZERO_AR_DATE": "1",
        },
        mnemonic = "KernelArchive",
        progress_message = "Archiving " + ctx.attr.out,
        execution_requirements = XCODE_EXECUTION,
    )
    prelink, cuts, deferred = [], [], []
    for m in ctx.attr.members:
        if KernelObjectsInfo in m:
            prelink += m[KernelObjectsInfo].prelink
            cuts += m[KernelObjectsInfo].cuts
            deferred += m[KernelObjectsInfo].deferred
    return [
        DefaultInfo(files = depset([out])),
        KernelObjectsInfo(objects = [out], prelink = prelink, cuts = cuts, deferred = deferred),
    ]

kernel_archive = rule(
    implementation = _kernel_archive_impl,
    doc = "A static archive of drivers' objects, members in the given order (with -force_load, the link order).",
    attrs = {
        "out": attr.string(mandatory = True),
        "members": attr.label_list(allow_files = [".o"]),
        "_diagnostics": attr.label(default = "//bazel:diagnostics"),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

def _kernel_prelink_impl(ctx):
    out = ctx.actions.declare_file(ctx.attr.out)
    stem = ctx.attr.out[:-len(".macho")]
    plan = ctx.actions.declare_file(stem + ".prelink-plan")
    report = ctx.actions.declare_file(stem + ".json")
    kernel = ctx.attr.kernel[KernelObjectsInfo]
    new_roots = sorted({r: True for r in kernel.prelink}.keys())

    # What the prelink reads of the original kernelcache: the drivers' prelink lists are strings, the native kernel
    # is not among the plan's inputs, so a driver edit leaves the plan as it was.
    original = [
        "--prelinked",
        ctx.file.kernelcache.path,
        "--inherit-original-report",
        ctx.file.inherit_report.path,
        "--previous",
        ctx.file.previous.path,
        "--slide=" + ctx.attr.slide,
        "--kind=" + ctx.attr._ipsw_kind[IpswInfo].kind,
    ]
    for table in ctx.files.sites:
        original += ["--sites", table.path]
    for root in ctx.attr.base_roots + new_roots:
        original += ["--root", root]
    for root in new_roots:
        original += ["--new-root", root]
    for cut in kernel.cuts:
        original += ["--cut", cut]
    for defer in kernel.deferred:
        original += ["--defer", defer]
    for init in ctx.attr.early_security_init:
        original += ["--early-security-init", init]
    original_inputs = [ctx.file.kernelcache, ctx.file.inherit_report, ctx.file.previous] + ctx.files.sites
    run_tool(
        ctx,
        ctx.attr._emit_prelink,
        ["plan"] + original + ["--plan-output", plan.path],
        depset(original_inputs),
        [plan],
        "KernelPrelinkPlan",
        "Planning the prelink of the original kexts",
        xcode = False,
    )
    run_tool(
        ctx,
        ctx.attr._emit_prelink,
        ["apply", "--plan", plan.path, "--kernel", kernel.objects[0].path, "--output", out.path],
        depset([plan, kernel.objects[0]]),
        [out],
        "KernelPrelink",
        "Prelinking the original kexts into " + ctx.attr.out,
        xcode = False,
    )

    # The report (--output_groups=report) prelinks again in one process and refuses unless it makes the same bytes.
    run_tool(
        ctx,
        ctx.attr._emit_prelink,
        ["report"] + original + ["--kernel", kernel.objects[0].path, "--expect", out.path, "--report-output", report.path],
        depset(original_inputs + [kernel.objects[0], out]),
        [report],
        "KernelPrelinkReport",
        "Reporting the prelink of " + ctx.attr.out,
        xcode = False,
    )
    return [DefaultInfo(files = depset([out])), OutputGroupInfo(report = depset([report]))]

kernel_prelink = rule(
    implementation = _kernel_prelink_impl,
    doc = "tools/prelink/emit_prelink.py: Apple's original kexts (the V20 roots plus every driver's prelink list) " +
          "prelinked into the linked kernel: a plan from the original kernelcache alone (rerun only when it or the " +
          "lists change), applied to the native kernel; the report in the report output group. The selected kind's " +
          "declared sites (kits/SwitchABI/sites.py) are the one change to Apple's code, each original word checked first.",
    attrs = {
        "out": attr.string(default = "kernel.macho"),
        "kernel": attr.label(mandatory = True, providers = [KernelObjectsInfo]),
        "kernelcache": attr.label(default = "//ipsw:kernelcache", allow_single_file = True),
        "inherit_report": attr.label(mandatory = True, allow_single_file = True),
        "previous": attr.label(mandatory = True, allow_single_file = True),
        "base_roots": attr.string_list(mandatory = True),
        "slide": attr.string(mandatory = True),
        "early_security_init": attr.string_list(),
        "sites": attr.label(default = "//kits/SwitchABI:sites", allow_files = [".json"], doc = "the selected kind's declared sites in Apple's kexts (kits/SwitchABI/sites.py)"),
        "_emit_prelink": attr.label(default = "//tools/prelink:emit_prelink", executable = True, cfg = "exec"),
        "_ipsw_kind": attr.label(default = "//ipsw:current", providers = [IpswInfo]),
    },
)
