"""Shared test macros and source groups for drivers/TegraGM20BMetal/test."""

load("@rules_cc//cc:objc_library.bzl", "objc_library")
load("@rules_python//python:py_test.bzl", "py_test")
load("//bazel/testing:defs.bzl", "WARNINGS", "host_library", "host_test")

GM20B_ABI_HEADERS = [
    "//drivers/TegraGM20B:TegraGM20BABI.h",
    "//drivers/TegraGM20B:TegraGM20BCdeABI.h",
    "//drivers/TegraGM20B:TegraGM20BClockABI.h",
    "//drivers/TegraGM20B:TegraGM20BCompilerABI.h",
    "//drivers/TegraGM20B:TegraGM20BFencePageABI.h",
    "//drivers/TegraGM20B:TegraGM20BGrPreemptABI.h",
    "//drivers/TegraGM20B:TegraGM20BHost.h",
    "//drivers/TegraGM20B:TegraGM20BJobABI.h",
    "//drivers/TegraGM20B:TegraGM20BLayout.h",
    "//drivers/TegraGM20B:TegraGM20BPathsABI.h",
    "//drivers/TegraGM20B:TegraGM20BSchedABI.h",
    "//drivers/TegraGM20B:TegraGM20BSchedPolicy.h",
    "//drivers/TegraGM20B:TegraGM20BVolatileABI.h",
    "//drivers/TegraGM20B:TegraGM20BZcullABI.h",
]

# The headers the runtime's units and the facade's Objective-C++ units include
METAL_HOST_HEADERS = [
    "//drivers/TegraGM20BMetal:plugin_headers",
] + GM20B_ABI_HEADERS + [
    "//drivers/TegraGM20BMetal:compiler_headers",
    "//drivers/TegraGM20BMetal:gm20b_runtime_headers",
    "//kits/SwitchGM20B:class_headers",
    "//kits/SwitchGM20BEmit:emit_headers",
    "//kits/SwitchDMA:SwitchDcache.h",
    "//kits/SwitchRefusal:SwitchRefusal.h",
    "//kits/SwitchRefusal:SwitchRefusalSite.h",
    "//kits/SwitchSeedPack:SwitchSeedPack.h",
    "//kits/SwitchSeedPack:SwitchSeedStore.h",
]

OBJC_COPTS = [
    "-x",
    "objective-c++",
    "-fobjc-arc",
]

IOKIT_LINKOPTS = [
    "-framework",
    "IOKit",
    "-framework",
    "CoreFoundation",
]

FOUNDATION_METAL_LINKOPTS = [
    "-framework",
    "Foundation",
    "-framework",
    "Metal",
]

METAL_HOST_COPTS = [
    "-Idrivers/TegraGM20BMetal/plugin",
    "-Idrivers/TegraGM20B",
    "-Idrivers/TegraGM20BMetal",
    "-Ikits/SwitchRefusal",
    "-Ikits/SwitchGM20BEmit/mesa",
    "-I$(GENDIR)/kits/SwitchGM20BEmit/gen",
    "-Ithird_party/mesa/src/nouveau/headers",
    "-I$(GENDIR)/kits/SwitchGM20B",
    "-Wno-deprecated-declarations",
    "-DSWITCH_METAL_DIAGNOSTICS=1",
    "-DSWITCH_STATS_GPU=1",
    "-DSWITCH_PROF_GPU=1",
]

METAL_HOST_DEPS = [
    "//drivers/TegraGM20BMetal/abi:metal_abi",
    "//kits/SwitchGM20B:caps",
    "//kits/SwitchGM20BEmit:macros_h",
    "//third_party/mesa/src/nouveau/switch_compile:host_cc",
]

# The harness marks make device_harness.h a friend of the device and change compute.h's layout: a test's own
# units and :device_runtime's take the same ones
METAL_DEVICE_COPTS = [
    "-Idrivers/TegraGM20B",
    "-DSWITCH_METAL_HARNESS_MARKS",
    "-DSWITCH_METAL_DIAGNOSTICS=1",
    "-DSWITCH_STATS_GPU=1",
    "-DSWITCH_PROF_GPU=1",
]

FACADE_LINKOPTS = FOUNDATION_METAL_LINKOPTS + [
    "-framework",
    "IOSurface",
] + IOKIT_LINKOPTS + [
    "-lobjc",
]

METAL_KERNEL_SRCS = [
    "//drivers/TegraGM20BMetal:kernel.cpp",
    "//drivers/TegraGM20BMetal:shared_events.cpp",
]

DEVICE_FORMS_SRCS = [
    "//drivers/TegraGM20BMetal:area_load.cpp",
    "//drivers/TegraGM20BMetal:reach.cpp",
    "//drivers/TegraGM20BMetal:stencil_bits.cpp",
    "//drivers/TegraGM20BMetal:turn_copy.cpp",
    "//drivers/TegraGM20BMetal:turned_pass.cpp",
    "//drivers/TegraGM20BMetal:zeta_colour.cpp",
]

SHADER_COMPILER_REQUEST_UNITS = [
    "//drivers/TegraGM20BMetal:gm20b_cache.cpp",
    "//drivers/TegraGM20BMetal:compile_request.cpp",
    "//drivers/TegraGM20BMetal:store_key.cpp",
    "//drivers/TegraGM20BMetal:kernel_cache.cpp",
    "//drivers/TegraGM20BMetal:metallib.cpp",
    "//drivers/TegraGM20BMetal:pack.cpp",
]

SHADER_COMPILER_REQUEST_HDRS = [
    "//drivers/TegraGM20BMetal:gm20b_runtime_headers",
    "//drivers/TegraGM20BMetal:plugin_headers",
    "//drivers/TegraGM20BMetal:compiler_headers",
    "//drivers/TegraGM20BMetal:pack/probe_record.h",
    "//kits/SwitchSeedPack:SwitchSeedPack.h",
    "//kits/SwitchSeedPack:SwitchSeedStore.h",
]

SHADER_COMPILER_REQUEST_SRCS = SHADER_COMPILER_REQUEST_UNITS + SHADER_COMPILER_REQUEST_HDRS

TSAN_ENV = {"TSAN_OPTIONS": "halt_on_error=1:report_signal_unsafe=0"}

FX_SRCS = [
    "//drivers/TegraGM20BMetal:fx/fx_image.cpp",
    "//drivers/TegraGM20BMetal:fx/fx_mip.cpp",
]

PACK_RECORD_SRCS = [
    "//drivers/TegraGM20BMetal:pack.cpp",
    "//drivers/TegraGM20BMetal:record_parts.cpp",
]

PACK_HEADER_DATA = [
    "//drivers/TegraGM20BMetal:chip_facts.h",
    "//drivers/TegraGM20BMetal:own_states.h",
    "//drivers/TegraGM20BMetal:owned.h",
]

FACADE_NULLABILITY_COPTS = [
    "-Wno-nullability-completeness",
    "-Wno-nullability-completeness-on-arrays",
]

FACADE_COMPILER_INPUTS = [
    "//drivers/TegraGM20BMetal:compiler_srcs",
    "//drivers/TegraGM20BMetal:facade_srcs",
]

FACADE_BLIT_SRCS = [
    "facade_blit_engines.h",
    "//drivers/TegraGM20B/test:gm20b_ce_model.h",
    "//drivers/TegraGM20B/test:gm20b_gpu_memory.h",
    "//drivers/TegraGM20BMetal:fx/test/twod_sim.cpp",
    "//drivers/TegraGM20BMetal:fx/test/twod_sim.h",
]

FACADE_COMPUTE_MODEL_SRCS = [
    "model_gpu.h",
    "predication_model.h",
    "facade_compute.h",
]

FACADE_COMPUTE_REFLECTION_SRCS = [
    "NativeMetalComputeArtifact.h",
    "facade_compute.h",
    "reflection_blob_writer.h",
]

DEVICE_CACHE_SRCS = [
    "//drivers/TegraGM20BMetal:gm20b_cache.cpp",
    "//drivers/TegraGM20BMetal:kernel_cache.cpp",
    "//kits/SwitchSeedPack:SwitchSeedPack.h",
    "//kits/SwitchSeedPack:SwitchSeedStore.h",
]

DEVICE_PRIVATE_COMP_SRCS = [
    "device_private_comp.h",
    "//drivers/TegraGM20BMetal:surface_image.cpp",
]

DEVICE_SHAPES_SRCS = [
    "//drivers/TegraGM20BMetal:mip_passes.cpp",
    "//drivers/TegraGM20BMetal:texture_shape.cpp",
    "//drivers/TegraGM20BMetal:xr_texture.cpp",
    "//drivers/TegraGM20BMetal:ycbcr.cpp",
]

COMMON_RUNTIME_UNIT_NAMES = [
    "alias",
    "amplification",
    "arena",
    "binds",
    "blit",
    "blit_convert",
    "blit_probe",
    "blit_texels",
    "command_buffer",
    "comp",
    "completed",
    "compute",
    "compute_indirect",
    "compute_loops",
    "device_channel",
    "device_stamps",
    "draw",
    "draw_bands",
    "draw_inputs",
    "draw_prepare",
    "draw_shader_tests",
    "draw_times",
    "encoder_state",
    "gpu",
    "icb_compute",
    "job_uses",
    "kernel",
    "kernel_job",
    "loop_copies",
    "memory",
    "multisample",
    "nvn_probes",
    "pack",
    "parked_arena",
    "parked_chunks",
    "pass_backings",
    "pass_begin",
    "pass_clears",
    "pass_end",
    "pipelines",
    "predicate_loops",
    "predication",
    "private_comp",
    "record_parts",
    "resource_set",
    "samplers",
    "scrubs",
    "shared_events",
    "sparse_window",
    "split",
    "state_segment",
    "surface_textures",
    "tessellation",
    "texel_rows",
    "texture_chains",
    "texture_headers",
    "texture_views",
    "textures",
    "transfer",
    "variants",
    "vertex_streams",
    "visibility",
    "visibility_pass",
    "ycbcr_textures",
    "zeta",
]

METAL_HOST_EXTRA_UNIT_NAMES = [
    "area_load",
    "compile_request",
    "compiler",
    "decode_pass",
    "direct",
    "direct_compute",
    "emit",
    "format_standin",
    "gm20b_cache",
    "kernel_cache",
    "metallib",
    "mip_passes",
    "object_pool",
    "reach",
    "remote",
    "resolve_twod",
    "semantic_plan",
    "semantic_resources",
    "semantic_setters",
    "stencil_bits",
    "store_key",
    "surface_image",
    "texture_shape",
    "turn_copy",
    "turned_pass",
    "xr_texture",
    "ycbcr",
    "zeta_colour",
]

DEVICE_RUNTIME_UNITS = FX_SRCS + [
    "//drivers/TegraGM20BMetal:%s.cpp" % f
    for f in COMMON_RUNTIME_UNIT_NAMES + [
        "backdrop_memo",
        "glass_scale",
    ]
]

METAL_HOST_UNITS = FX_SRCS + [
    "//drivers/TegraGM20BMetal:%s.cpp" % f
    for f in COMMON_RUNTIME_UNIT_NAMES + METAL_HOST_EXTRA_UNIT_NAMES
] + ["//drivers/TegraGM20BMetal:compiler_cc_srcs"]

def metal_srcs(names):
    return ["//drivers/TegraGM20BMetal:" + n for n in names]

def _dedup(items):
    seen = {}
    out = []
    for item in items:
        if item not in seen:
            seen[item] = True
            out.append(item)
    return out

def _tsan_name(name):
    if name.endswith("_test"):
        return name[:-5] + "_tsan_test"
    return name + "_tsan"

def _metal_test_one(
        name,
        srcs,
        extra_srcs,
        runtime_hdrs,
        plugin_hdrs,
        compiler_hdrs,
        abi_hdrs,
        kernel,
        objc,
        iokit,
        classes,
        emit,
        metal_abi,
        copts,
        linkopts,
        deps,
        cxx_std,
        **kwargs):
    all_srcs = list(srcs) if srcs != None else [name + ".cpp"]
    all_srcs += list(extra_srcs)
    all_copts = list(copts)
    all_linkopts = list(linkopts)
    all_deps = list(deps)

    if kernel:
        all_srcs += METAL_KERNEL_SRCS
        runtime_hdrs = True
        abi_hdrs = True
        iokit = True
    if runtime_hdrs:
        all_srcs.append("//drivers/TegraGM20BMetal:gm20b_runtime_headers")
    if plugin_hdrs:
        all_srcs.append("//drivers/TegraGM20BMetal:plugin_headers")
        if "-Idrivers/TegraGM20BMetal/plugin" not in all_copts:
            all_copts.append("-Idrivers/TegraGM20BMetal/plugin")
    if compiler_hdrs:
        all_srcs.append("//drivers/TegraGM20BMetal:compiler_headers")
    if abi_hdrs:
        all_srcs += GM20B_ABI_HEADERS
        if "-Idrivers/TegraGM20B" not in all_copts and "drivers/TegraGM20B" not in all_copts:
            all_copts.append("-Idrivers/TegraGM20B")
    if objc:
        all_copts = OBJC_COPTS + all_copts
        all_linkopts = FOUNDATION_METAL_LINKOPTS + all_linkopts
    if iokit:
        all_linkopts = all_linkopts + IOKIT_LINKOPTS
    if classes:
        all_deps.append("//kits/SwitchGM20B:classes")
    if emit:
        all_deps.append("//kits/SwitchGM20BEmit:" + emit)
    if metal_abi:
        all_deps.append("//drivers/TegraGM20BMetal/abi:metal_abi")

    host_test(
        name = name,
        srcs = _dedup(all_srcs),
        copts = all_copts,
        cxx_std = cxx_std,
        linkopts = all_linkopts,
        deps = _dedup(all_deps),
        **kwargs
    )

def metal_test(
        name,
        srcs = None,
        extra_srcs = [],
        runtime_hdrs = False,
        plugin_hdrs = False,
        compiler_hdrs = False,
        abi_hdrs = False,
        kernel = False,
        objc = False,
        iokit = False,
        classes = False,
        emit = None,
        metal_abi = False,
        copts = [],
        linkopts = [],
        deps = [],
        cxx_std = "c++17",
        tsan_pair = False,
        tsan_env = {"TSAN_OPTIONS": "halt_on_error=1"},
        **kwargs):
    """A host_test for TegraGM20BMetal units with declarative header/dep/flag bundles."""
    if tsan_pair:
        plain_san = kwargs.pop("sanitize", True)
        for tname, tflags, san in [
            (name, [], plain_san),
            (_tsan_name(name), ["-fsanitize=thread"], False),
        ]:
            env = dict(kwargs.get("env", {}))
            for k, v in tsan_env.items():
                env.setdefault(k, v)
            kw = dict(kwargs)
            kw["env"] = env
            kw["sanitize"] = san
            _metal_test_one(
                name = tname,
                srcs = [name + ".cpp"] if srcs == None else srcs,
                extra_srcs = extra_srcs,
                runtime_hdrs = runtime_hdrs,
                plugin_hdrs = plugin_hdrs,
                compiler_hdrs = compiler_hdrs,
                abi_hdrs = abi_hdrs,
                kernel = kernel,
                objc = objc,
                iokit = iokit,
                classes = classes,
                emit = emit,
                metal_abi = metal_abi,
                copts = list(copts) + tflags,
                linkopts = list(linkopts) + tflags,
                deps = deps,
                cxx_std = cxx_std,
                **kw
            )
        return

    _metal_test_one(
        name = name,
        srcs = srcs,
        extra_srcs = extra_srcs,
        runtime_hdrs = runtime_hdrs,
        plugin_hdrs = plugin_hdrs,
        compiler_hdrs = compiler_hdrs,
        abi_hdrs = abi_hdrs,
        kernel = kernel,
        objc = objc,
        iokit = iokit,
        classes = classes,
        emit = emit,
        metal_abi = metal_abi,
        copts = copts,
        linkopts = linkopts,
        deps = deps,
        cxx_std = cxx_std,
        **kwargs
    )

def device_test(name, srcs = None, extra_srcs = [], forms = False, copts = [], linkopts = [], deps = [], **kwargs):
    """A host_test of gm20b::Device over the kernel model (device_harness.h), linked with :device_runtime.

    A runtime unit the library leaves out goes in `srcs` or `extra_srcs`, where it builds with the same flags.
    """
    base_srcs = list(srcs) if srcs != None else [name + ".cpp"]
    base_srcs += list(extra_srcs)
    all_deps = [":device_runtime"] + ([":device_forms"] if forms else []) + list(deps)
    host_test(
        name = name,
        srcs = _dedup(base_srcs + [
            "device_harness.h",
            "job_methods.h",
            "kernel_model.h",
        ]),
        copts = METAL_DEVICE_COPTS + copts,
        cxx_std = "c++17",
        linkopts = linkopts + [
            "-framework",
            "IOKit",
            "-framework",
            "IOSurface",
            "-framework",
            "CoreFoundation",
        ],
        deps = _dedup(all_deps),
        **kwargs
    )

def facade_test(
        name,
        srcs = None,
        extra_srcs = [],
        plugin = "_host",
        copts = [],
        linkopts = [],
        data = [],
        env = {},
        deps = [],
        tsan = False,
        tsan_pair = False,
        sanitize = False,
        **kwargs):
    """A host_test of the facade over the kernel model (facade_harness.h).

    It links :facade_plugin<plugin> and :runtime_plugin<plugin>; the translation is translate_absent.cpp's.
    """
    base_srcs = list(srcs) if srcs != None else [name + ".cpp"]
    base_srcs += list(extra_srcs)
    variants = (
        [(name, plugin, [], True), (_tsan_name(name), "_tsan", ["-fsanitize=thread"], True)] if tsan_pair else [(name, "_tsan" if tsan else plugin, ["-fsanitize=thread"] if tsan else [], tsan)]
    )
    for tname, tplug, tflags, add_tsan_env in variants:
        all_copts = list(copts) + [f for f in tflags if f not in copts]
        all_linkopts = list(linkopts) + [f for f in tflags if f not in linkopts]
        merged_env = dict(TSAN_ENV) if add_tsan_env else {}
        merged_env.update(env)
        host_test(
            name = tname,
            srcs = _dedup(base_srcs + [
                "empty_pack.h",
                "made_metallib.h",
                "facade_harness.h",
                "job_methods.h",
                "request_store_key.h",
                "translate_absent.cpp",
                "kernel_model.h",
            ]),
            copts = OBJC_COPTS + METAL_HOST_COPTS + all_copts,
            cxx_std = "c++17",
            data = data,
            env = merged_env,
            linkopts = FACADE_LINKOPTS + all_linkopts,
            sanitize = sanitize,
            deps = _dedup([
                ":facade_plugin" + tplug,
                ":metal_host_headers",
                ":runtime_plugin" + tplug,
                "//kits/SwitchRefusal:switch_refusal",
                "//kits/SwitchGM20BEmit/test:method_checks",
            ] + METAL_HOST_DEPS + deps),
            **kwargs
        )

def facade_variant_test(name, extra_srcs = [], **kwargs):
    """A facade_test using facade_variant_compiler.h and :librecord_count.dylib."""
    facade_test(
        name = name,
        srcs = [
            name + ".cpp",
            "facade_variant_compiler.h",
            ":librecord_count.dylib",
        ] + extra_srcs,
        **kwargs
    )

def runtime_host_test(
        name,
        srcs = None,
        extra_srcs = [],
        runtime = ":runtime_plugin_host",
        marked = False,
        method_checks = False,
        tsan = False,
        tsan_pair = False,
        copts = [],
        linkopts = [],
        env = {},
        deps = [],
        **kwargs):
    """A host_test linked against :runtime_plugin_host (or :runtime_marked / :runtime_plugin_tsan)."""
    base_srcs = list(srcs) if srcs != None else [name + ".cpp"]
    all_srcs = base_srcs + list(extra_srcs) + [
        "translate_absent.cpp",
        "kernel_model.h",
    ]
    variants = (
        [(name, runtime, [], True), (_tsan_name(name), ":runtime_plugin_tsan", ["-fsanitize=thread"], True)] if tsan_pair else [(name, ":runtime_plugin_tsan" if tsan else runtime, ["-fsanitize=thread"] if tsan else [], tsan)]
    )
    for tname, trun, tflags, add_tsan_env in variants:
        all_copts = list(copts) + [f for f in tflags if f not in copts]
        all_linkopts = list(linkopts) + [f for f in tflags if f not in linkopts]
        merged_env = dict(TSAN_ENV) if add_tsan_env else {}
        merged_env.update(env)
        full_copts = OBJC_COPTS + METAL_HOST_COPTS + (["-DSWITCH_METAL_HARNESS_MARKS"] if marked else []) + all_copts
        all_deps = [
            ":metal_host_headers",
            ":runtime_marked" if marked else trun,
            "//kits/SwitchRefusal:switch_refusal",
        ] + (["//kits/SwitchGM20BEmit/test:method_checks"] if method_checks else []) + METAL_HOST_DEPS + list(deps)
        host_test(
            name = tname,
            srcs = _dedup(all_srcs),
            copts = full_copts,
            cxx_std = "c++17",
            env = merged_env,
            linkopts = FACADE_LINKOPTS + all_linkopts,
            sanitize = False,
            deps = _dedup(all_deps),
            **kwargs
        )

def shader_compiler_request_test(name, extra_srcs = [], objc = True, deps = [], **kwargs):
    """A host_test over the shader compiler request/store stack."""
    extra_kwargs = dict(kwargs)
    if objc and "additional_compiler_inputs" not in extra_kwargs:
        extra_kwargs["additional_compiler_inputs"] = [
            "//drivers/TegraGM20BMetal:compiler/compiler_request.mm",
            "//drivers/TegraGM20BMetal:TegraGM20BMetalCompileRequest.mm",
        ]
    metal_test(
        name = name,
        srcs = [name + ".cpp"] + list(extra_srcs),
        copts = ["-Idrivers/TegraGM20BMetal/plugin"],
        deps = [":shader_compiler_request_host"] + list(deps),
        metal_abi = True,
        objc = objc,
        **extra_kwargs
    )

def _merge_kwargs(defaults, overrides):
    merged = dict(defaults)
    for k, v in overrides.items():
        if k in ("extra_srcs", "deps", "copts", "linkopts", "data") and k in merged:
            merged[k] = list(merged[k]) + list(v)
        elif k == "env" and k in merged:
            env = dict(merged[k])
            env.update(v)
            merged[k] = env
        else:
            merged[k] = v
    return merged

def test_table(rule, specs, spec_key = "extra_srcs", **defaults):
    """Declare tests from a list of names or a {name: list_or_kwargs} dict."""
    if type(specs) == "list":
        for name in specs:
            rule(name = name, **defaults)
        return
    for name, spec in specs.items():
        if type(spec) == "list":
            kw = _merge_kwargs(defaults, {spec_key: spec})
        elif type(spec) == "dict":
            kw = _merge_kwargs(defaults, spec)
        else:
            fail("test_table spec for %s must be list or dict" % name)
        rule(name = name, **kw)

def facade_plugin_pair(suffix, extra_copts = [], facade_pre_copts = []):
    """Declare matched facade_plugin<suffix> and runtime_plugin<suffix> host libraries."""
    objc_library(
        name = "facade_plugin" + suffix,
        testonly = True,
        srcs = FACADE_COMPILER_INPUTS,
        copts = WARNINGS + [
            "-gline-tables-only",
        ] + facade_pre_copts + FACADE_NULLABILITY_COPTS + METAL_HOST_COPTS,
        # Placed in cxxopts so -O2 follows objc_library's fastbuild -O0 -DDEBUG=1 flags.
        cxxopts = ["-std=c++17"] + extra_copts,
        features = ["external_include_paths"],
        sdk_frameworks = [
            "CoreFoundation",
            "Foundation",
            "IOKit",
            "IOSurface",
            "Metal",
        ],
        deps = METAL_HOST_DEPS + [
            ":metal_host_headers",
            ":stack_key_zero",
        ],
        alwayslink = True,
    )
    host_library(
        name = "runtime_plugin" + suffix,
        srcs = METAL_HOST_UNITS,
        copts = METAL_HOST_COPTS + facade_pre_copts + extra_copts,
        cxx_std = "c++17",
        sanitize = False,
        deps = METAL_HOST_DEPS + [
            ":metal_host_headers",
            "//kits/SwitchGM20BEmit:emit_ndebug",
        ],
    )

def facade_budget_test(name, builds, extra_srcs = [], **kwargs):
    """Declare a facade_test across each (suffix, extra_copts) build variant."""
    for suffix, extra in builds:
        facade_test(
            name = name + suffix.replace("_o2", "") + "_test",
            srcs = [name + "_test.cpp"] + list(extra_srcs),
            copts = extra,
            plugin = "_host" + suffix,
            **kwargs
        )

def metal_host_test(
        name,
        srcs = None,
        extra_srcs = [],
        objc = False,
        objc_copts = [],
        copts = [],
        linkopts = [],
        deps = [],
        with_host_deps = True,
        **kwargs):
    """A host_test using :metal_host_headers, METAL_HOST_COPTS, and optionally METAL_HOST_DEPS."""
    base_srcs = list(srcs) if srcs != None else [name + ".cpp"]
    all_copts = (OBJC_COPTS + list(objc_copts) if objc else []) + METAL_HOST_COPTS + copts
    all_linkopts = (FOUNDATION_METAL_LINKOPTS if objc and not linkopts else []) + list(linkopts)
    all_deps = [":metal_host_headers"] + (METAL_HOST_DEPS if with_host_deps else []) + list(deps)
    host_test(
        name = name,
        srcs = _dedup(base_srcs + list(extra_srcs)),
        copts = all_copts,
        cxx_std = "c++17",
        linkopts = all_linkopts,
        deps = _dedup(all_deps),
        **kwargs
    )

def pack_py_test(name, extra_srcs = [], **kwargs):
    """A py_test against //drivers/TegraGM20BMetal:pack."""
    py_test(
        name = name,
        srcs = [name + ".py"] + list(extra_srcs),
        deps = ["//drivers/TegraGM20BMetal:pack"],
        **kwargs
    )
