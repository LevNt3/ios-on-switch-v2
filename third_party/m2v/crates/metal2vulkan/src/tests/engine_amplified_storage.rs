//! Vertex amplification beside the layered storage form, on [`engine_layered_storage_link`]'s
//! module and device of the raw GM20B path's shape: an amplified draw drawn one amplification at a
//! time takes the storage form, as a fetching function and as a color its pass keeps out of its
//! subpass; drawn as multiview views it is refused.
//!
//! `llvm-as` assembles the module; without it the tests skip visibly.

use super::engine_layered_storage_link::{device, function, module, stand_ins, R32F};
use crate::bind::{BindState, DrawCall, FragmentTests, PushConstantWrite, VertexAmplification, ViewMapping};
use crate::device::requirements::{ApiVersion, VkFeature};
use crate::device::{Device, DeviceDescription, DevicePolicy};
use crate::error::{BindError, Feature, Needs};
use crate::library::Library;
use crate::metal::PixelFormat;
use crate::pipeline::descriptor::ColorAttachmentDescriptor;
use crate::pipeline::facts::RuntimeFact;
use crate::pipeline::interface::PushLoc;
use crate::pipeline::lower_inputs::{AmplificationDraws, LoweringInputs};
use crate::pipeline::sym::{PushField, ResourceKind, ResourceSlot, Stage};
use crate::pipeline::testing::{llvm_assemble, typed_module_with, AssembleError};
use crate::pipeline::{FunctionDescriptor, RenderPipelineDescriptor, StageSource};
use crate::spirv::interp::{run, Buffer, Config, Order, Resources, SubgroupSize};
use crate::Budget;
use std::collections::BTreeMap;
use std::sync::atomic::{AtomicUsize, Ordering};

/// A fetching state of vertex amplification (`maxVertexAmplificationCount` 2) whose fragment
/// function discards, beside a `Depth32Float` attachment, as Weather's VFX particles are: drawn one
/// amplification at a time into a pass of two layers, a draw whose depth test writes runs the
/// layered in-shader depth test variant, each amplification's fragments at its own layer, as the
/// raw path draws every amplified state. Drawn as multiview views it is refused: one image of the
/// pass's layers addressed at `Layer` does not model what each view reads and writes.
#[test]
fn an_amplified_fetching_state_takes_the_storage_form_drawn_one_amplification_at_a_time() {
    let Some(bc) = module() else {
        return;
    };
    let lib = Library::from_air(&bc).expect("library");
    let dev = device();
    let budget = Budget::standard();
    let vertex = FunctionDescriptor::new(lib.function("plain_vertex").expect("plain_vertex"));
    let mut d = RenderPipelineDescriptor::new(StageSource::Function(vertex));
    d.fragment = Some(function(&lib, "layered_fetch_discard"));
    d.color_attachments[0] = Some(ColorAttachmentDescriptor::new(PixelFormat::RGBA8Unorm));
    d.depth_format = Some(PixelFormat::Depth32Float);
    d.max_vertex_amplification_count = 2;
    let p = dev.compile_render_pipeline(&d, &budget).expect("pipeline");
    let shape = |one_at_a_time: bool| {
        let mut amplification =
            VertexAmplification::new(2, vec![ViewMapping::new(0, 0), ViewMapping::new(0, 1)]);
        amplification.one_at_a_time = one_at_a_time;
        BindState {
            fragment_tests: FragmentTests::Depth { writes: true },
            render_target_array_length: 2,
            vertex_amplification: amplification,
            ..Default::default()
        }
        .shape()
    };
    let drawn = p.plan(&dev, &shape(true)).expect("one amplification at a time");
    assert!(
        drawn.variant.shader_tests
            && drawn.variant.layered_storage
            && drawn.variant.amplification_draws.is_some(),
        "{:?}",
        drawn.variant
    );
    let variant = dev
        .compile_render_variant(&d, &drawn.variant, &budget)
        .expect("the amplified in-shader depth test");
    let facts: Vec<RuntimeFact> = variant.dependencies.iter().map(|d| d.fact).collect();
    assert!(facts.contains(&RuntimeFact::LayeredStorage), "{facts:?}");
    assert_eq!(stand_ins(&variant.stages, R32F), vec![true], "one 2D-array stand-in");
    let again = variant.plan(&dev, &shape(true)).expect("the variant's plan");
    assert_eq!(again.variant, drawn.variant, "a fixed point");
    match p.plan(&dev, &shape(false)) {
        Err(BindError::Unsupported(u)) => assert_eq!(
            (u.feature, u.needs),
            (Feature::FramebufferFetch, Needs::NotImplemented)
        ),
        other => panic!("as views: {:?}", other.map(|_| ())),
    }
}

/// A color a draw's pass keeps out of its subpass for other draws' storage form, which the
/// fragment function writes but does not read (`BindState::interlocked_colors`), under vertex
/// amplification: drawn one amplification at a time into a pass of two layers, the variant writes
/// it through the layered storage form; drawn as multiview views it is refused.
#[test]
fn an_amplified_draw_writes_an_interlocked_color_one_amplification_at_a_time() {
    let Some(bc) = module() else {
        return;
    };
    let lib = Library::from_air(&bc).expect("library");
    let dev = device();
    let budget = Budget::standard();
    let vertex = FunctionDescriptor::new(lib.function("plain_vertex").expect("plain_vertex"));
    let mut d = RenderPipelineDescriptor::new(StageSource::Function(vertex));
    d.fragment = Some(function(&lib, "plain_color"));
    d.color_attachments[0] = Some(ColorAttachmentDescriptor::new(PixelFormat::RGBA8Unorm));
    d.max_vertex_amplification_count = 2;
    let p = dev.compile_render_pipeline(&d, &budget).expect("pipeline");
    assert!(p.graphics.storage_attachments.is_empty());
    let shape = |one_at_a_time: bool| {
        let mut amplification =
            VertexAmplification::new(2, vec![ViewMapping::new(0, 0), ViewMapping::new(0, 1)]);
        amplification.one_at_a_time = one_at_a_time;
        BindState {
            interlocked_colors: [0].into(),
            render_target_array_length: 2,
            vertex_amplification: amplification,
            ..Default::default()
        }
        .shape()
    };
    let drawn = p.plan(&dev, &shape(true)).expect("one amplification at a time");
    assert_eq!(drawn.variant.interlocked_colors, [0].into());
    assert!(
        drawn.variant.layered_storage && drawn.variant.amplification_draws.is_some(),
        "{:?}",
        drawn.variant
    );
    let variant = dev
        .compile_render_variant(&d, &drawn.variant, &budget)
        .expect("the amplified interlocked color's variant");
    let stored: Vec<(u32, bool)> = variant
        .graphics
        .storage_attachments
        .iter()
        .map(|a| (a.color_index, a.writes))
        .collect();
    assert_eq!(stored, [(0, true)]);
    let facts: Vec<RuntimeFact> = variant.dependencies.iter().map(|d| d.fact).collect();
    assert!(facts.contains(&RuntimeFact::LayeredStorage), "{facts:?}");
    let again = variant.plan(&dev, &shape(true)).expect("the variant's plan");
    assert_eq!(again.variant, drawn.variant, "a fixed point");
    match p.plan(&dev, &shape(false)) {
        Err(BindError::Unsupported(u)) => assert_eq!(
            (u.feature, u.needs),
            (Feature::FramebufferFetch, Needs::NotImplemented)
        ),
        other => panic!("as views: {:?}", other.map(|_| ())),
    }
}

const INSTANCED_AMP_MODULE: &str = r#"target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

define <4 x float> @amp_vertex(i32 noundef %vid, i32 noundef %iid, i32 noundef %amp, i32 noundef %cnt) {
entry:
  %a = uitofp i32 %amp to float
  %b = uitofp i32 %iid to float
  %c = uitofp i32 %cnt to float
  %p0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %a, i32 0
  %p1 = insertelement <4 x float> %p0, float %b, i32 1
  %p2 = insertelement <4 x float> %p1, float %c, i32 2
  ret <4 x float> %p2
}

define <4 x float> @amp_vertex_store(i32 noundef %vid, i32 noundef %iid, i32 noundef %amp, i32 noundef %cnt, ptr addrspace(1) %out) {
entry:
  %v8 = mul i32 %vid, 8
  %ir = sub i32 %iid, 4
  %i2 = mul i32 %ir, 2
  %t0 = add i32 %v8, %i2
  %idx = add i32 %t0, %amp
  %c24 = shl i32 %cnt, 24
  %i8 = shl i32 %iid, 8
  %a1 = add i32 %amp, 1
  %m0 = or i32 %c24, %i8
  %val = or i32 %m0, %a1
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %idx
  store i32 %val, ptr addrspace(1) %p, align 4
  ret <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>
}

define <4 x float> @amp_fragment(<4 x float> %pos, i32 noundef %amp) {
entry:
  %f = uitofp i32 %amp to float
  %v = insertelement <4 x float> %pos, float %f, i32 0
  ret <4 x float> %v
}

!air.vertex = !{!0, !20}
!air.fragment = !{!10}
!0 = !{ptr @amp_vertex, !1, !3}
!20 = !{ptr @amp_vertex_store, !1, !21}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!3 = !{!4, !5, !6, !7}
!21 = !{!4, !5, !6, !7, !22}
!4 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!5 = !{i32 1, !"air.instance_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"iid"}
!6 = !{i32 2, !"air.amplification_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"amp"}
!7 = !{i32 3, !"air.amplification_count", !"air.arg_type_name", !"uint", !"air.arg_name", !"cnt"}
!22 = !{i32 4, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!10 = !{ptr @amp_fragment, !11, !13}
!11 = !{!12}
!12 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!13 = !{!14, !15}
!14 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!15 = !{i32 1, !"air.amplification_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"amp"}
!air.version = !{!31}
!air.language_version = !{!32}
!31 = !{i32 2, i32 8, i32 0}
!32 = !{!"Metal", i32 4, i32 0, i32 0}
"#;

fn instanced_amp_module() -> Option<Vec<u8>> {
    static NEXT: AtomicUsize = AtomicUsize::new(0);
    let path = std::env::temp_dir().join(format!(
        "m2v-instanced-amp-{}-{}.ll",
        std::process::id(),
        NEXT.fetch_add(1, Ordering::Relaxed)
    ));
    std::fs::write(&path, INSTANCED_AMP_MODULE).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    let assembled = llvm_assemble(&path);
    std::fs::remove_file(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()));
    match assembled {
        Ok(bitcode) => Some(bitcode),
        Err(AssembleError::Missing(why)) => {
            eprintln!("SKIPPED: {why}");
            None
        }
        Err(AssembleError::Rejected(why)) => panic!("llvm-as rejects module: {why}"),
    }
}

fn pushed_word<'a>(
    writes: impl IntoIterator<Item = &'a PushConstantWrite>,
    offset: u32,
) -> Option<u32> {
    let mut word = None;
    for w in writes {
        let end = w.offset as usize + w.bytes.len();
        if w.offset <= offset && offset as usize + 4 <= end {
            let at = (offset - w.offset) as usize;
            word = Some(u32::from_le_bytes(
                w.bytes[at..at + 4].try_into().expect("4 bytes"),
            ));
        }
    }
    word
}

#[test]
fn instanced_amplification_draws_once_and_derives_ids() {
    let Some(bc) = instanced_amp_module() else {
        return;
    };
    let lib = Library::from_air(&bc).expect("library");
    let dev = device();
    let budget = Budget::standard();
    let mut d = RenderPipelineDescriptor::new(function(&lib, "amp_vertex"));
    d.fragment = Some(function(&lib, "amp_fragment"));
    d.color_attachments[0] = Some(ColorAttachmentDescriptor::new(PixelFormat::RGBA8Unorm));
    d.max_vertex_amplification_count = 3;
    let base = dev.compile_render_pipeline(&d, &budget).expect("pipeline");

    // 2 amplifications with `instanced: true` folds into a single instanced draw.
    let mut amp2 =
        VertexAmplification::new(2, vec![ViewMapping::new(0, 2), ViewMapping::new(0, 5)]);
    amp2.one_at_a_time = true;
    amp2.instanced = true;
    let state = BindState {
        render_target_array_length: 8,
        vertex_amplification: amp2,
        ..Default::default()
    };
    let plan0 = base.plan(&dev, &state.shape()).expect("plan");
    assert_eq!(
        plan0.variant.amplification_draws,
        Some(AmplificationDraws::instanced(true, false))
    );
    let variant = dev
        .compile_render_variant(&d, &plan0.variant, &budget)
        .expect("instanced variant");
    let plan = variant.plan(&dev, &state.shape()).expect("variant plan");
    assert_eq!(plan.variant, plan0.variant, "fixed point");

    let draw = DrawCall::Primitives {
        vertex_start: 0,
        vertex_count: 3,
        instance_count: 3,
        base_instance: 4,
    };
    let cmds = plan.instantiate_draw(&state, &draw).expect("instantiate");
    assert!(cmds.amplifications.is_empty());
    assert_eq!(
        cmds.draw,
        crate::vk::DrawCommand::Draw {
            vertex_count: 3,
            instance_count: 6,
            first_vertex: 0,
            first_instance: 4,
        }
    );
    let mut saw_layers = false;
    let mut saw_count = false;
    for pl in &variant.interface.push {
        if pl.stage != Stage::Vertex {
            continue;
        }
        for f in &pl.fields {
            let PushLoc::Push { offset } = f.loc else {
                continue;
            };
            match f.field {
                PushField::AmplificationLayerOffsets => {
                    saw_layers = true;
                    assert_eq!(pushed_word(&cmds.push_constants, offset), Some(2));
                    assert_eq!(pushed_word(&cmds.push_constants, offset + 4), Some(5));
                }
                PushField::AmplificationCount => {
                    saw_count = true;
                    assert_eq!(pushed_word(&cmds.push_constants, offset), Some(2));
                }
                _ => {}
            }
        }
    }
    assert!(saw_layers && saw_count);

    // Count > 2 falls back to per-amplification draws (`instanced: false`).
    let mut amp3 = VertexAmplification::new(
        3,
        vec![
            ViewMapping::new(0, 0),
            ViewMapping::new(0, 2),
            ViewMapping::new(0, 4),
        ],
    );
    amp3.one_at_a_time = true;
    amp3.instanced = true;
    let state3 = BindState {
        render_target_array_length: 8,
        vertex_amplification: amp3,
        ..Default::default()
    };
    let plan3 = base.plan(&dev, &state3.shape()).expect("plan3");
    assert_eq!(
        plan3.variant.amplification_draws,
        Some(AmplificationDraws::new(true, false))
    );

    // Execute the instanced vertex shader on the CPU interpreter with base_instance = 4,
    // 3 logical instances x 2 amplifications = 6 hardware instances.
    let mut desc = DeviceDescription::new(ApiVersion::V1_3);
    desc.limits.max_push_constants_size = 128;
    desc.limits.max_bound_descriptor_sets = 4;
    desc.limits.max_per_stage_descriptor_storage_buffers = 16;
    desc.limits.max_per_stage_resources = 64;
    desc.limits.max_descriptor_set_storage_buffers = 64;
    desc.limits.max_storage_buffer_range = 1 << 27;
    desc.limits.min_storage_buffer_offset_alignment = 16;
    desc.limits.max_image_array_layers = 2048;
    desc.limits.max_vertex_output_components = 128;
    desc.limits.max_multiview_view_count = 32;
    desc.features.extend([
        VkFeature::ShaderOutputLayer,
        VkFeature::ShaderDrawParameters,
        VkFeature::VertexPipelineStoresAndAtomics,
        VkFeature::Multiview,
    ]);
    let interp_dev = Device::new(desc, DevicePolicy::default()).expect("interp device");
    let mut inputs = LoweringInputs::new();
    inputs.amplification_draws = Some(AmplificationDraws::instanced(true, false));
    let (vplan, m) =
        typed_module_with(&bc, "amp_vertex_store", interp_dev.profile(), &inputs).expect("module");
    let mut push = vec![0u8; vplan.push.push_range.map_or(0, |(_, end)| end as usize)];
    for f in &vplan.push.fields {
        let PushLoc::Push { offset } = f.loc else {
            panic!("unexpected push field {:?} at {:?}", f.field, f.loc);
        };
        let off = offset as usize;
        match f.field {
            PushField::AmplificationCount => push[off..off + 4].copy_from_slice(&2u32.to_le_bytes()),
            PushField::AmplificationLayerOffsets => {
                push[off..off + 4].copy_from_slice(&2u32.to_le_bytes());
                push[off + 4..off + 8].copy_from_slice(&5u32.to_le_bytes());
            }
            PushField::RenderTargetArrayLength => {
                push[off..off + 4].copy_from_slice(&8u32.to_le_bytes())
            }
            _ => {}
        }
    }
    let res = Resources {
        buffers: vec![Buffer {
            slot: Some(ResourceSlot {
                stage: Stage::Vertex,
                kind: ResourceKind::Buffer,
                index: 0,
            }),
            address: None,
            bytes: vec![0u8; 32 * 4],
        }],
        push,
        spec: BTreeMap::new(),
    };
    let cfg = Config {
        workgroups: [2, 6, 1],
        first: [0, 4],
        subgroup: SubgroupSize::W32,
        order: Order::Forward,
        ..Config::default()
    };
    let out = run(&m, &cfg, res).expect("run").buffers[0].clone();
    let got: Vec<u32> = out
        .chunks_exact(4)
        .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]]))
        .collect();
    let mut want = vec![0u32; 32];
    for vid in 0..2u32 {
        for iid in 4..7u32 {
            for amp in 0..2u32 {
                let idx = (vid * 8 + (iid - 4) * 2 + amp) as usize;
                want[idx] = (2u32 << 24) | (iid << 8) | (amp + 1);
            }
        }
    }
    assert_eq!(got, want);
}
