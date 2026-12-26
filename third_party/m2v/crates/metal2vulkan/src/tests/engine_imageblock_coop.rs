//! Cooperative lifting of `if (tid == 0)` imageblock slice writes, verified end-to-end with
//! `spirv-val` and the multi-threaded CPU SPIR-V interpreter in both scheduling orders.

use std::collections::BTreeMap;

use crate::device::DevicePolicy;
use crate::lower::dispatch::region_bytes;
use crate::lower::select::Plan;
use crate::lower::strategy::Strategy;
use crate::lower::texture::{CoopSlice, TextureStrategy};
use crate::metal::format::storage_image_choice;
use crate::metal::PixelFormat;
use crate::pipeline::interface::PushLoc;
use crate::pipeline::sym::{
    Axis, PushField, ResourceKind, ResourceSlot, SlotClass, SlotRef, SpecKey, Stage,
};
use crate::pipeline::testing::{llvm_assemble, profile, typed_module_with, AssembleError};
use crate::pipeline::LoweringInputs;
use crate::spirv::interp::{run_with_images, Buffer, Config, Image, Order, Resources, SubgroupSize};
use crate::spirv::ir::TypedModule;
use crate::spirv::testing::{assert_valid, committed_profiles};

const POISON: [u32; 4] = [0xDEAD_0001, 0xDEAD_0002, 0xDEAD_0003, 0xDEAD_0004];

/// Wrap a synthetic imageblock kernel (`%block`, `%tex`, plus `extra_params`) with standard AIR
/// declarations and metadata.
fn air_kernel(extra_params: &str, body: &str, extra_decls: &str, extra_meta: &[&str]) -> String {
    let mut arg_refs = vec!["!3".to_string(), "!5".to_string()];
    let mut meta_defs = String::new();
    for (i, md) in extra_meta.iter().enumerate() {
        let id = 6 + i;
        arg_refs.push(format!("!{id}"));
        meta_defs.push_str(&format!("!{id} = !{{{md}}}\n"));
    }
    let params = if extra_params.is_empty() {
        String::new()
    } else {
        format!(", {extra_params}")
    };
    let arg_list = arg_refs.join(", ");
    format!(
        r#"target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

%"struct.metal::_imageblock_base" = type {{ ptr addrspace(4) }}

define void @k(%"struct.metal::_imageblock_base" %block, ptr addrspace(1) %tex{params}) {{
{body}
}}

declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16)
declare void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(4), i1, <2 x i16>, <2 x i16>, <2 x i32>, i32, i1, i32)
{extra_decls}

!air.kernel = !{{!0}}
!air.version = !{{!20}}
!air.language_version = !{{!21}}
!0 = !{{ptr @k, !1, !2}}
!1 = !{{}}
!2 = !{{{arg_list}}}
!3 = !{{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 16, !"air.struct_type_info", !4, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"imageblock<Pixel, layout_explicit>", !"air.arg_name", !"block"}}
!4 = !{{i32 0, i32 16, i32 0, !"float4", !"color"}}
!5 = !{{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"tex"}}
{meta_defs}!20 = !{{i32 2, i32 8, i32 0}}
!21 = !{{!"Metal", i32 4, i32 0, i32 0}}
"#
    )
}

const WG_BARRIER_DECL: &str = "declare void @air.wg.barrier(i32, i32)";
const SG_BARRIER_DECL: &str = "declare void @air.simdgroup.barrier(i32, i32)";

const MD_TID_2: &str = r#"i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid""#;
const MD_TID_3: &str = r#"i32 3, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid""#;
const MD_GID_3: &str = r#"i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid""#;
const MD_CONST_U32_2: &str = r#"i32 2, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"buf""#;
const MD_CONST_U32X2_2: &str = r#"i32 2, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"uint2", !"air.arg_name", !"buf""#;
const MD_DEV_RW_U32_2: &str = r#"i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"buf""#;
const MD_DEV_RO_U32_2: &str = r#"i32 2, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"buf""#;

fn assemble(name: &str, text: &str) -> Option<Vec<u8>> {
    let dir = std::env::temp_dir().join(format!(
        "m2v-coop-slice-{}-{name}-{:?}",
        std::process::id(),
        std::thread::current().id()
    ));
    std::fs::create_dir_all(&dir).expect("scratch dir");
    let path = dir.join(format!("{name}.ll"));
    std::fs::write(&path, text).expect("write scratch .ll");
    let res = llvm_assemble(&path);
    let _ = std::fs::remove_dir_all(&dir);
    match res {
        Ok(b) => Some(b),
        Err(AssembleError::Missing(why)) => {
            eprintln!("SKIPPED: {why}");
            None
        }
        Err(AssembleError::Rejected(why)) => panic!("llvm-as rejected {name}: {why}\n{text}"),
    }
}

fn tex_slot(index: u32) -> ResourceSlot {
    ResourceSlot {
        stage: Stage::Kernel,
        kind: ResourceKind::Texture,
        index,
    }
}

fn poisoned(slot: u32, extent: [u32; 2]) -> Image {
    let mut img = Image::new(tex_slot(slot), [extent[0], extent[1], 1], 1, 1, 1);
    img.texels.fill(POISON);
    img
}

fn texel(img: &Image, x: u32, y: u32) -> [u32; 4] {
    img.texels[img.index(0, 0, 0, [x, y, 0]).expect("texel")]
}

fn fl(x: f32) -> u32 {
    x.to_bits()
}

fn coop_slices(plan: &Plan) -> Vec<CoopSlice> {
    plan.strategy
        .iter()
        .filter_map(|s| match s {
            Some(Strategy::Texture(TextureStrategy::ImageblockSlice(sl))) => sl.cooperative,
            _ => None,
        })
        .collect()
}

struct RunOpts<'a> {
    local: [u32; 2],
    block: [u32; 2],
    grid: Option<[u32; 2]>,
    buffers: &'a [(u32, Vec<u8>)],
}

fn run_both_orders(
    plan: &Plan,
    m: &TypedModule,
    opts: &RunOpts<'_>,
    images: &[Image],
) -> (Vec<Vec<u8>>, Vec<Image>) {
    let mut spec = BTreeMap::new();
    spec.insert(SpecKey::LocalSize(Axis::X), u64::from(opts.local[0]));
    spec.insert(SpecKey::LocalSize(Axis::Y), u64::from(opts.local[1]));
    spec.insert(SpecKey::LocalSize(Axis::Z), 1);
    spec.insert(
        SpecKey::FlatLocalSize,
        u64::from(opts.local[0] * opts.local[1]),
    );
    spec.insert(SpecKey::ImageblockWidth, u64::from(opts.block[0]));
    spec.insert(SpecKey::ImageblockHeight, u64::from(opts.block[1]));
    if opts.grid.is_some() {
        spec.insert(SpecKey::MultiRegion, 1);
    }
    let mut push = vec![0u8; plan.push.push_range.map_or(0, |(_, end)| end as usize)];
    for f in &plan.push.fields {
        let PushLoc::Push { offset } = f.loc else {
            panic!("unexpected push loc {:?}", f.loc);
        };
        let o = offset as usize;
        match f.field {
            PushField::DispatchRegion => {
                let grid = opts.grid.unwrap_or(opts.local);
                let b = region_bytes(
                    [0, 0, 0],
                    [grid[0], grid[1], 1],
                    [opts.local[0], opts.local[1], 1],
                )
                .expect("pack region");
                push[o..o + 32].copy_from_slice(&b);
            }
            PushField::SlotBindOffset(_)
            | PushField::TextureHalfChannels(_)
            | PushField::Specialized(_) => {}
            other => panic!("unexpected push field {other:?}"),
        }
    }
    let buffers = opts
        .buffers
        .iter()
        .map(|(index, bytes)| Buffer {
            slot: Some(ResourceSlot {
                stage: Stage::Kernel,
                kind: ResourceKind::Buffer,
                index: *index,
            }),
            address: None,
            bytes: bytes.clone(),
        })
        .collect();
    let res = Resources {
        buffers,
        push,
        spec,
    };
    let mut outs = Vec::new();
    for order in [Order::Forward, Order::Reverse] {
        let cfg = Config {
            order,
            subgroup: SubgroupSize::W32,
            ..Config::default()
        };
        let (out, imgs) = run_with_images(m, &cfg, res.clone(), images.to_vec()).expect("run");
        outs.push((out.buffers, imgs));
    }
    assert_eq!(outs[0], outs[1], "Forward and Reverse orders disagreed");
    outs.swap_remove(0)
}

fn fill_cell_ir(c2: &str, c3: &str) -> String {
    format!(
        r#"  %cell = call ptr addrspace(4) @air.imageblock_data(<2 x i16> %tid, i32 0, i16 0)
  %tx = extractelement <2 x i16> %tid, i64 0
  %ty = extractelement <2 x i16> %tid, i64 1
  %fx = uitofp i16 %tx to float
  %fy = uitofp i16 %ty to float
  %v0 = insertelement <4 x float> undef, float %fx, i64 0
  %v1 = insertelement <4 x float> %v0, float %fy, i64 1
  %v2 = insertelement <4 x float> %v1, float {c2}, i64 2
  %v3 = insertelement <4 x float> %v2, float {c3}, i64 3
  store <4 x float> %v3, ptr addrspace(4) %cell, align 16"#
    )
}

/// Non-divisor workgroup (`5x3 = 15` threads) writing an `8x6 = 48` cell imageblock via
/// `(tid.y * 5 + tid.x) == 0`, verified across both guarded (`vk12-floor`, strict trapping) and
/// robust profiles for full, partially clipped, and completely out-of-bounds destinations.
#[test]
fn cooperative_slice_non_divisor_workgroup_and_edge_clipping() {
    let ll = air_kernel(
        "ptr addrspace(2) %origin_buf, <2 x i16> %tid",
        r#"entry:
  %tx = extractelement <2 x i16> %tid, i64 0
  %ty = extractelement <2 x i16> %tid, i64 1
  %tx32 = zext i16 %tx to i32
  %ty32 = zext i16 %ty to i32
  %row = mul i32 %ty32, 5
  %lane = add i32 %row, %tx32
  br label %fill

fill:
  %k = phi i32 [ %lane, %entry ], [ %k_next, %fill_body ]
  %more = icmp ult i32 %k, 48
  br i1 %more, label %fill_body, label %after_fill

fill_body:
  %cx = urem i32 %k, 8
  %cy = udiv i32 %k, 8
  %cx16 = trunc i32 %cx to i16
  %cy16 = trunc i32 %cy to i16
  %p0 = insertelement <2 x i16> undef, i16 %cx16, i64 0
  %pos = insertelement <2 x i16> %p0, i16 %cy16, i64 1
  %cell = call ptr addrspace(4) @air.imageblock_data(<2 x i16> %pos, i32 0, i16 0)
  %fx = uitofp i32 %cx to float
  %fy = uitofp i32 %cy to float
  %v0 = insertelement <4 x float> undef, float %fx, i64 0
  %v1 = insertelement <4 x float> %v0, float %fy, i64 1
  %v2 = insertelement <4 x float> %v1, float 1.5, i64 2
  %v3 = insertelement <4 x float> %v2, float 2.5, i64 3
  store <4 x float> %v3, ptr addrspace(4) %cell, align 16
  %k_next = add i32 %k, 15
  br label %fill

after_fill:
  call void @air.wg.barrier(i32 8, i32 1)
  %is0 = icmp eq i32 %lane, 0
  br i1 %is0, label %slice_arm, label %done

slice_arm:
  %base = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  %orig = load <2 x i32>, ptr addrspace(2) %origin_buf, align 8
  call void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(4) %base, i1 true, <2 x i16> zeroinitializer, <2 x i16> <i16 8, i16 6>, <2 x i32> %orig, i32 0, i1 false, i32 2)
  br label %done

done:
  ret void"#,
        WG_BARRIER_DECL,
        &[MD_CONST_U32X2_2, MD_TID_3],
    );
    let Some(bc) = assemble("non-divisor", &ll) else {
        return;
    };
    let (mut ran_guarded, mut ran_robust) = (0, 0);
    for (stem, p) in committed_profiles().expect("profiles") {
        let mut inputs = LoweringInputs::new();
        if let Ok(choice) = storage_image_choice(PixelFormat::RGBA32Float, &p) {
            inputs.storage_images.insert(
                SlotRef {
                    stage: Stage::Kernel,
                    class: SlotClass::Texture,
                    index: 0,
                },
                choice,
            );
        }
        let Ok((plan, m)) = typed_module_with(&bc, "k", &p, &inputs) else {
            continue;
        };
        assert_valid(m.clone(), &p);
        assert_eq!(plan.families.texture.lifted_slices.len(), 1, "{stem}");
        assert!(plan.dispatch.as_ref().expect("dispatch").cooperative_slice);
        let slice_guard = plan
            .strategy
            .iter()
            .find_map(|s| match s {
                Some(Strategy::Texture(TextureStrategy::ImageblockSlice(sl))) => Some(sl.guard),
                _ => None,
            })
            .expect("slice strategy");
        assert_eq!(
            coop_slices(&plan),
            vec![CoopSlice {
                barrier_before: false,
                barrier_after: false,
                barrier_texture: false,
            }],
            "{stem}"
        );

        for (tex_extent, origin) in [([10u32, 8], [1u32, 1]), ([7, 5], [1, 1]), ([5, 5], [6, 1])] {
            let mut obuf = Vec::with_capacity(8);
            obuf.extend_from_slice(&origin[0].to_le_bytes());
            obuf.extend_from_slice(&origin[1].to_le_bytes());
            let opts = RunOpts {
                local: [5, 3],
                block: [8, 6],
                grid: None,
                buffers: &[(0, obuf)],
            };
            let mut img = poisoned(0, tex_extent);
            if !slice_guard {
                img.robust = Some([0, 0, 0, 0]);
            }
            let (_, imgs) = run_both_orders(&plan, &m, &opts, &[img]);
            for y in 0..tex_extent[1] {
                for x in 0..tex_extent[0] {
                    let want = if x >= origin[0]
                        && x < origin[0] + 8
                        && y >= origin[1]
                        && y < origin[1] + 6
                    {
                        let (cx, cy) = (x - origin[0], y - origin[1]);
                        [fl(cx as f32), fl(cy as f32), fl(1.5), fl(2.5)]
                    } else {
                        POISON
                    };
                    assert_eq!(
                        texel(&imgs[0], x, y),
                        want,
                        "{stem} extent={tex_extent:?} origin={origin:?} ({x},{y})"
                    );
                }
            }
        }
        if slice_guard {
            ran_guarded += 1;
        } else {
            ran_robust += 1;
        }
    }
    assert!(
        ran_guarded > 0 && ran_robust > 0,
        "guarded={ran_guarded} robust={ran_robust}"
    );
}

/// Uniform condition combined with `(tid.x | tid.y) == 0`, in both direct (`flag && tid == 0`)
/// and inverted (`!flag || tid != 0`) forms, with `flag` defined in a predecessor block.
#[test]
fn cooperative_slice_uniform_guard_both_branches() {
    let p = profile("lavapipe", DevicePolicy::default()).expect("profile");
    let fill = fill_cell_ir("7.0", "9.0");
    for inverted in [false, true] {
        let guard_ir = if inverted {
            "  %tid_nz = icmp ne i16 %or, 0\n  %not_flag = xor i1 %flag, true\n  %skip = or i1 %not_flag, %tid_nz\n  br i1 %skip, label %done, label %slice_arm"
        } else {
            "  %tid_z = icmp eq i16 %or, 0\n  %cond = and i1 %flag, %tid_z\n  br i1 %cond, label %slice_arm, label %done"
        };
        let body = format!(
            r#"entry:
  %f32 = load i32, ptr addrspace(2) %flag_buf, align 4
  %flag = icmp ne i32 %f32, 0
  br label %body

body:
{fill}
  call void @air.wg.barrier(i32 8, i32 1)
  %or = or i16 %tx, %ty
{guard_ir}

slice_arm:
  %base = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  call void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(4) %base, i1 false, <2 x i16> zeroinitializer, <2 x i16> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i1 false, i32 2)
  br label %done

done:
  ret void"#
        );
        let ll = air_kernel(
            "ptr addrspace(2) %flag_buf, <2 x i16> %tid",
            &body,
            WG_BARRIER_DECL,
            &[MD_CONST_U32_2, MD_TID_3],
        );
        let Some(bc) = assemble(if inverted { "inv-guard" } else { "dir-guard" }, &ll) else {
            return;
        };
        let (plan, m) = typed_module_with(&bc, "k", &p, &LoweringInputs::new()).expect("compile");
        assert_valid(m.clone(), &p);
        assert_eq!(plan.families.texture.lifted_slices.len(), 1);
        assert!(plan
            .families
            .texture
            .lifted_slices
            .values()
            .next()
            .unwrap()
            .uniform_cond
            .is_some());

        for flag in [0u32, 1u32] {
            let opts = RunOpts {
                local: [4, 4],
                block: [4, 4],
                grid: None,
                buffers: &[(0, flag.to_le_bytes().to_vec())],
            };
            let (_, imgs) = run_both_orders(&plan, &m, &opts, &[poisoned(0, [4, 4])]);
            for y in 0..4 {
                for x in 0..4 {
                    let want = if flag != 0 {
                        [fl(x as f32), fl(y as f32), fl(7.0), fl(9.0)]
                    } else {
                        POISON
                    };
                    assert_eq!(
                        texel(&imgs[0], x, y),
                        want,
                        "inverted={inverted} flag={flag} ({x},{y})"
                    );
                }
            }
        }
    }
}

/// Simdgroup-only barriers before and after `if (tid == 0) slice` do not synchronize across a
/// two-simdgroup workgroup (`8x8 = 64` threads): cooperative lifting synthesizes both workgroup
/// barriers, preventing cross-simdgroup races in both scheduling orders.
#[test]
fn cooperative_slice_synthesizes_missing_barriers() {
    let fill = fill_cell_ir("3.0", "4.0");
    let body = format!(
        r#"entry:
{fill}
  call void @air.simdgroup.barrier(i32 8, i32 4)
  %bits = bitcast <2 x i16> %tid to i32
  %is0 = icmp eq i32 %bits, 0
  br i1 %is0, label %slice_arm, label %after

slice_arm:
  %base = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  call void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(4) %base, i1 false, <2 x i16> zeroinitializer, <2 x i16> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i1 false, i32 2)
  br label %after

after:
  call void @air.simdgroup.barrier(i32 8, i32 4)
  store <4 x float> <float 99.0, float 99.0, float 99.0, float 99.0>, ptr addrspace(4) %cell, align 16
  ret void"#
    );
    let ll = air_kernel("<2 x i16> %tid", &body, SG_BARRIER_DECL, &[MD_TID_2]);
    let Some(bc) = assemble("synth-barriers", &ll) else {
        return;
    };
    let p = profile("lavapipe", DevicePolicy::default()).expect("profile");
    let (plan, m) = typed_module_with(&bc, "k", &p, &LoweringInputs::new()).expect("compile");
    assert_valid(m.clone(), &p);
    assert_eq!(plan.families.texture.lifted_slices.len(), 1);
    assert_eq!(
        coop_slices(&plan),
        vec![CoopSlice {
            barrier_before: true,
            barrier_after: true,
            barrier_texture: false,
        }]
    );
    let opts = RunOpts {
        local: [8, 8],
        block: [8, 8],
        grid: None,
        buffers: &[],
    };
    let (_, imgs) = run_both_orders(&plan, &m, &opts, &[poisoned(0, [8, 8])]);
    for y in 0..8 {
        for x in 0..8 {
            assert_eq!(
                texel(&imgs[0], x, y),
                [fl(x as f32), fl(y as f32), fl(3.0), fl(4.0)],
                "({x},{y})"
            );
        }
    }
}

/// Refusal guards: non-tid0 predicate, divergent slice coordinate, and extra side effect in the
/// arm all refuse cooperative lifting while keeping valid SPIR-V.
#[test]
fn cooperative_slice_refuses_non_tid0_divergent_coord_and_side_effects() {
    let p = profile("lavapipe", DevicePolicy::default()).expect("profile");
    let cases = [
        (
            "refuse-non-tid0",
            "<2 x i16> %tid",
            vec![MD_TID_2],
            "  %bits = bitcast <2 x i16> %tid to i32\n  %cond = icmp eq i32 %bits, 2",
            "",
            "zeroinitializer",
        ),
        (
            "refuse-div-coord",
            "<2 x i16> %tid, <2 x i32> %gid",
            vec![MD_TID_2, MD_GID_3],
            "  %bits = bitcast <2 x i16> %tid to i32\n  %cond = icmp eq i32 %bits, 0",
            "",
            "%gid",
        ),
        (
            "refuse-side-effect",
            "ptr addrspace(1) %out, <2 x i16> %tid",
            vec![MD_DEV_RW_U32_2, MD_TID_3],
            "  %bits = bitcast <2 x i16> %tid to i32\n  %cond = icmp eq i32 %bits, 0",
            "  store i32 77, ptr addrspace(1) %out, align 4\n",
            "zeroinitializer",
        ),
    ];
    for (name, params, meta, guard, extra_arm, coord) in cases {
        let body = format!(
            r#"entry:
  %cell = call ptr addrspace(4) @air.imageblock_data(<2 x i16> %tid, i32 0, i16 0)
  store <4 x float> <float 1.0, float 2.0, float 3.0, float 4.0>, ptr addrspace(4) %cell, align 16
  call void @air.wg.barrier(i32 8, i32 1)
{guard}
  br i1 %cond, label %slice_arm, label %done

slice_arm:
{extra_arm}  %base = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  call void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(4) %base, i1 false, <2 x i16> zeroinitializer, <2 x i16> zeroinitializer, <2 x i32> {coord}, i32 0, i1 false, i32 2)
  br label %done

done:
  ret void"#
        );
        let ll = air_kernel(params, &body, WG_BARRIER_DECL, &meta);
        let Some(bc) = assemble(name, &ll) else {
            return;
        };
        let (plan, m) = typed_module_with(&bc, "k", &p, &LoweringInputs::new()).expect("compile");
        assert_valid(m.clone(), &p);
        assert!(plan.families.texture.lifted_slices.is_empty(), "{name}");
    }
}

/// Predicated kernels (triggered by a statically non-uniform barrier) and `mask_grid` kernels on
/// partial edge workgroups both lift cooperative slices and produce exact output.
#[test]
fn cooperative_slice_under_predication_and_mask_grid() {
    let p = profile("lavapipe", DevicePolicy::default()).expect("profile");

    let fill_pred = fill_cell_ir("5.0", "6.0");
    let body_pred = format!(
        r#"entry:
{fill_pred}
  %d = load i32, ptr addrspace(1) %dev_flag, align 4
  %do_bar = icmp ne i32 %d, 0
  br i1 %do_bar, label %div_bar, label %hdr

div_bar:
  call void @air.wg.barrier(i32 8, i32 1)
  br label %hdr

hdr:
  call void @air.wg.barrier(i32 8, i32 1)
  %bits = bitcast <2 x i16> %tid to i32
  %is0 = icmp eq i32 %bits, 0
  br i1 %is0, label %slice_arm, label %done

slice_arm:
  %base = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  call void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(4) %base, i1 false, <2 x i16> zeroinitializer, <2 x i16> zeroinitializer, <2 x i32> zeroinitializer, i32 0, i1 false, i32 2)
  br label %done

done:
  ret void"#
    );
    let ll_pred = air_kernel(
        "ptr addrspace(1) %dev_flag, <2 x i16> %tid",
        &body_pred,
        WG_BARRIER_DECL,
        &[MD_DEV_RO_U32_2, MD_TID_3],
    );
    let Some(bc) = assemble("predicated", &ll_pred) else {
        return;
    };
    let (plan, m) = typed_module_with(&bc, "k", &p, &LoweringInputs::new()).expect("compile");
    assert_valid(m.clone(), &p);
    assert!(plan.families.simd.predication.is_some());
    assert_eq!(plan.families.texture.lifted_slices.len(), 1);
    let opts = RunOpts {
        local: [4, 4],
        block: [4, 4],
        grid: None,
        buffers: &[(0, 1u32.to_le_bytes().to_vec())],
    };
    let (_, imgs) = run_both_orders(&plan, &m, &opts, &[poisoned(0, [4, 4])]);
    for y in 0..4 {
        for x in 0..4 {
            assert_eq!(
                texel(&imgs[0], x, y),
                [fl(x as f32), fl(y as f32), fl(5.0), fl(6.0)],
                "predicated ({x},{y})"
            );
        }
    }

    // Partial edge workgroup (`grid = [3, 2]`, `local = [4, 4]`): out-of-grid lane 3 `(3, 0)`
    // must still write cell `k = 3` `(0, 1)` of the 3x2 slice cooperatively on behalf of lane 0.
    let fill_masked = fill_cell_ir("11.0", "12.0");
    let body_masked = format!(
        r#"entry:
{fill_masked}
  call void @air.wg.barrier(i32 8, i32 1)
  %bits = bitcast <2 x i16> %tid to i32
  %is0 = icmp eq i32 %bits, 0
  br i1 %is0, label %slice_arm, label %done

slice_arm:
  %base = call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  call void @air.write_imageblock_slice_to_texture_2d.v4f32(ptr addrspace(1) %tex, ptr addrspace(4) %base, i1 true, <2 x i16> zeroinitializer, <2 x i16> <i16 3, i16 2>, <2 x i32> zeroinitializer, i32 0, i1 false, i32 2)
  br label %done

done:
  ret void"#
    );
    let ll_masked = air_kernel("<2 x i16> %tid", &body_masked, WG_BARRIER_DECL, &[MD_TID_2]);
    let Some(bc) = assemble("mask-grid", &ll_masked) else {
        return;
    };
    let mut inputs = LoweringInputs::new();
    inputs.mask_grid = true;
    let (plan, m) = typed_module_with(&bc, "k", &p, &inputs).expect("compile");
    assert_valid(m.clone(), &p);
    let dp = plan.dispatch.as_ref().expect("dispatch");
    assert!(dp.mask_grid && !dp.mask_early_return && dp.cooperative_slice);
    assert_eq!(plan.families.texture.lifted_slices.len(), 1);
    let opts = RunOpts {
        local: [4, 4],
        block: [4, 4],
        grid: Some([3, 2]),
        buffers: &[],
    };
    let (_, imgs) = run_both_orders(&plan, &m, &opts, &[poisoned(0, [4, 4])]);
    for y in 0..4 {
        for x in 0..4 {
            let want = if x < 3 && y < 2 {
                [fl(x as f32), fl(y as f32), fl(11.0), fl(12.0)]
            } else {
                POISON
            };
            assert_eq!(texel(&imgs[0], x, y), want, "mask_grid ({x},{y})");
        }
    }
}
