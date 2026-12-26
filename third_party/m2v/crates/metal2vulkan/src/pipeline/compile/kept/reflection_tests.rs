use super::tests::fresh;
use super::*;
use crate::budget::{Budget, Meter};
use crate::error::Limit;
use crate::library::{FunctionConstantValue, FunctionConstantValues, HeldBytes, Library};
use crate::metal::{BlendFactor, BlendOperation, DataType, PixelFormat};
use crate::pipeline::compile::{stage_reflection, REFLECTION_MAKES};
use crate::pipeline::testing::{llvm_assemble, AssembleError};
use crate::pipeline::{
    ColorAttachmentDescriptor, FunctionDescriptor, RenderPipelineDescriptor, StageSource,
};
use metal2vulkan_devtools::metallib::{metallib, MtlbFunction};
use std::sync::atomic::AtomicU64;

const AIR_HEADER: &str = "target datalayout = \"e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32\"\ntarget triple = \"air64_v28-apple-macosx26.0.0\"\n\n";

const VERTEX_IR: &str = r#"
define <4 x float> @v_main(ptr addrspace(2) %ub, i32 %vid) {
entry:
  %val = load <4 x float>, ptr addrspace(2) %ub, align 16
  ret <4 x float> %val
}

!air.vertex = !{!0}
!air.version = !{!5}
!air.language_version = !{!6}

!0 = !{ptr @v_main, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4"}
!3 = !{!4, !7}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"uniforms"}
!5 = !{i32 2, i32 8, i32 0}
!6 = !{!"Metal", i32 4, i32 0, i32 0}
!7 = !{i32 1, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
"#;

const FRAGMENT_A_IR: &str = r#"
@flag.MTL_FC_INIT_0_b = linkonce_odr hidden addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1

define <4 x float> @f_main(ptr addrspace(2) %a, ptr addrspace(2) %b) {
entry:
  %c = load i8, ptr addrspace(2) @flag.MTL_FC_INIT_0_b, align 1
  %cond = trunc i8 %c to i1
  br i1 %cond, label %use_a, label %use_b
use_a:
  %va = load <4 x float>, ptr addrspace(2) %a, align 16
  ret <4 x float> %va
use_b:
  %vb = load <4 x float>, ptr addrspace(2) %b, align 16
  ret <4 x float> %vb
}

!air.fragment = !{!0}
!air.function_constants = !{!8}
!air.version = !{!5}
!air.language_version = !{!6}

!0 = !{ptr @f_main, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4, !7}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"buf_a"}
!5 = !{i32 2, i32 8, i32 0}
!6 = !{!"Metal", i32 4, i32 0, i32 0}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"buf_b"}
!8 = !{ptr addrspace(2) @flag.MTL_FC_INIT_0_b, !"bool", !"flag", i32 0}
"#;

const FRAGMENT_B_IR: &str = r#"
define <4 x float> @f_alt(ptr addrspace(2) %c) {
entry:
  %vc = load <4 x float>, ptr addrspace(2) %c, align 16
  ret <4 x float> %vc
}

!air.fragment = !{!0}
!air.version = !{!5}
!air.language_version = !{!6}

!0 = !{ptr @f_alt, !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{i32 0, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"buf_c"}
!5 = !{i32 2, i32 8, i32 0}
!6 = !{!"Metal", i32 4, i32 0, i32 0}
"#;

#[derive(Debug)]
struct Held(Vec<u8>);

impl HeldBytes for Held {
    fn bytes(&self) -> &[u8] {
        &self.0
    }
}

fn assemble(name: &str, body: &str) -> Option<Vec<u8>> {
    static NEXT: AtomicU64 = AtomicU64::new(0);
    let dir = std::env::temp_dir().join(format!(
        "m2v-kept-refl-{}-{}-{name}",
        std::process::id(),
        NEXT.fetch_add(1, Ordering::Relaxed),
    ));
    std::fs::create_dir_all(&dir).expect("scratch");
    let ll = dir.join(format!("{name}.ll"));
    std::fs::write(&ll, format!("{AIR_HEADER}{body}")).expect("write");
    let r = llvm_assemble(&ll);
    let _ = std::fs::remove_dir_all(&dir);
    match r {
        Ok(bc) => Some(bc),
        Err(AssembleError::Missing(why)) => {
            eprintln!("SKIPPED: {why}");
            None
        }
        Err(AssembleError::Rejected(why)) => panic!("{name}: {why}"),
    }
}

fn sample_metallib() -> Option<Vec<u8>> {
    let v_bc = assemble("v", VERTEX_IR)?;
    let fa_bc = assemble("fa", FRAGMENT_A_IR)?;
    let fb_bc = assemble("fb", FRAGMENT_B_IR)?;
    Some(metallib(&[
        MtlbFunction {
            name: "v_main",
            type_code: 0,
            bitcode: v_bc,
            constants: vec![],
            public: vec![],
            tags: vec![],
        },
        MtlbFunction {
            name: "f_main",
            type_code: 1,
            bitcode: fa_bc,
            constants: vec![("flag", DataType::Bool.as_raw() as u8, 0)],
            public: vec![],
            tags: vec![],
        },
        MtlbFunction {
            name: "f_alt",
            type_code: 1,
            bitcode: fb_bc,
            constants: vec![],
            public: vec![],
            tags: vec![],
        },
    ]))
}

fn render_desc(
    v: FunctionDescriptor,
    f: FunctionDescriptor,
    format: PixelFormat,
    blend: bool,
) -> RenderPipelineDescriptor {
    let mut d = RenderPipelineDescriptor::new(StageSource::Function(v));
    d.fragment = Some(StageSource::Function(f));
    let mut att = ColorAttachmentDescriptor::new(format);
    att.blending_enabled = blend;
    if blend {
        att.source_rgb_blend_factor = BlendFactor::SourceAlpha;
        att.destination_rgb_blend_factor = BlendFactor::OneMinusSourceAlpha;
        att.rgb_blend_operation = BlendOperation::Add;
    }
    d.color_attachments[0] = Some(att);
    d
}

fn flag_consts(value: bool) -> FunctionConstantValues {
    FunctionConstantValues::defaults().with_index(
        0,
        FunctionConstantValue::new(DataType::Bool, [u8::from(value)]),
    )
}

fn with_flag(f: crate::library::Function, value: bool) -> FunctionDescriptor {
    let mut fd = FunctionDescriptor::new(f);
    fd.constants = flag_consts(value);
    fd
}

#[test]
fn stage_reflections_are_reused_across_render_pipeline_states_and_shared_stages() {
    let Some(bytes) = sample_metallib() else {
        return;
    };
    let _guard = fresh(1 << 20);
    let lib = Library::from_held_metallib(Arc::new(Held(bytes)), true).expect("sealed");
    let v = FunctionDescriptor::new(lib.function("v_main").expect("v"));
    let fa_true = with_flag(lib.function("f_main").expect("fa"), true);
    let fa_false = with_flag(lib.function("f_main").expect("fa"), false);
    let fb = FunctionDescriptor::new(lib.function("f_alt").expect("fb"));

    let before = REFLECTION_MAKES.load(Ordering::Relaxed);
    let budget = Budget::standard();

    let d1 = render_desc(v.clone(), fa_true.clone(), PixelFormat::RGBA8Unorm, false);
    let r1 = d1.reflection(&budget).expect("r1");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 2);
    assert_eq!(kept_compiled_stages().entries, 2);
    assert!(kept_compiled_stages().bytes > 0);
    assert!(r1.fragment_bindings()[0].is_used());
    assert!(!r1.fragment_bindings()[1].is_used());

    // Different pixel format and blend mode: both vertex and fragment hit.
    let d2 = render_desc(v.clone(), fa_true.clone(), PixelFormat::BGRA8Unorm, true);
    let r2 = d2.reflection(&budget).expect("r2");
    assert_eq!(r2, r1);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 2);
    assert_eq!(kept_compiled_stages().entries, 2);

    // Same vertex with a different fragment: vertex hits, fragment misses once.
    let d3 = render_desc(v.clone(), fb.clone(), PixelFormat::RGBA16Float, false);
    let r3 = d3.reflection(&budget).expect("r3");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 3);
    assert_eq!(kept_compiled_stages().entries, 3);
    assert_eq!(r3.vertex_bindings(), r1.vertex_bindings());
    assert_eq!(r3.fragment_bindings()[0].name(), "buf_c");

    // Same fragment with different function constants: distinct key and result.
    let d4 = render_desc(v.clone(), fa_false, PixelFormat::RGBA8Unorm, false);
    let r4 = d4.reflection(&budget).expect("r4");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 4);
    assert_eq!(kept_compiled_stages().entries, 4);
    assert!(!r4.fragment_bindings()[0].is_used());
    assert!(r4.fragment_bindings()[1].is_used());

    // Call stack depth 0 and 1 share an entry; depth 2 misses and caches separately.
    let mut d5 = render_desc(v.clone(), fb.clone(), PixelFormat::RGBA8Unorm, false);
    d5.max_vertex_call_stack_depth = 0;
    d5.max_fragment_call_stack_depth = 1;
    let _ = d5.reflection(&budget).expect("d5");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 4);

    let mut d6 = render_desc(v, fb, PixelFormat::RGBA8Unorm, false);
    d6.max_vertex_call_stack_depth = 2;
    let _ = d6.reflection(&budget).expect("d6");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 5);
    let _ = d6.reflection(&budget).expect("d6 again");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 5);
}

#[test]
fn stage_reflections_isolate_scopes_and_share_within_one_scope() {
    let Some(bytes) = sample_metallib() else {
        return;
    };
    let _guard = fresh(1 << 20);
    let budget = Budget::standard();
    let sealed_a = Library::from_held_metallib(Arc::new(Held(bytes.clone())), true).expect("sa");
    let sealed_b = Library::from_held_metallib(Arc::new(Held(bytes.clone())), true).expect("sb");
    let app_a = Library::from_metallib(&bytes).expect("app_a");
    let app_b = Library::from_metallib(&bytes).expect("app_b");
    let shared_scope = Library::new_scope();
    let scoped_a =
        Library::from_held_metallib_in(Arc::new(Held(bytes.clone())), shared_scope).expect("sc_a");
    let scoped_b = Library::from_held_metallib_in(Arc::new(Held(bytes)), shared_scope).expect("sc_b");

    let reflect = |lib: &Library| {
        let d = render_desc(
            FunctionDescriptor::new(lib.function("v_main").expect("v")),
            FunctionDescriptor::new(lib.function("f_alt").expect("f")),
            PixelFormat::BGRA8Unorm,
            false,
        );
        d.reflection(&budget).expect("reflection")
    };

    let before = REFLECTION_MAKES.load(Ordering::Relaxed);
    let r_sealed_a = reflect(&sealed_a);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 2);

    // Two sealed libraries share scope 0.
    assert_eq!(reflect(&sealed_b), r_sealed_a);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 2);

    // Each unsealed library gets its own scope and does not hit sealed or another unsealed library.
    assert_eq!(reflect(&app_a), r_sealed_a);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 4);
    assert_eq!(reflect(&app_b), r_sealed_a);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 6);

    // Re-reads of one app scope share with each other.
    assert_eq!(reflect(&scoped_a), r_sealed_a);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 8);
    assert_eq!(reflect(&scoped_b), r_sealed_a);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 8);
}

#[test]
fn cached_stage_reflection_matches_cold_meter_charges_and_budget_refusals() {
    let Some(bytes) = sample_metallib() else {
        return;
    };
    let _guard = fresh(0);
    let lib = Library::from_held_metallib(Arc::new(Held(bytes)), true).expect("sealed");
    let fd = with_flag(lib.function("f_main").expect("fa"), true);

    let mut cold = Meter::new(&Budget::standard());
    let expected = stage_reflection(&fd, 1, &mut cold).expect("cold");
    assert!(cold.work() > 0 && cold.ledger_peak() > 0);

    keep_compiled_stages(1 << 20);
    let before = REFLECTION_MAKES.load(Ordering::Relaxed);
    let mut fill = Meter::new(&Budget::standard());
    assert_eq!(stage_reflection(&fd, 1, &mut fill).expect("fill"), expected);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 1);

    let mut warm = Meter::new(&Budget::standard());
    assert_eq!(stage_reflection(&fd, 1, &mut warm).expect("warm"), expected);
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 1);
    assert_eq!(
        (warm.work(), warm.ledger(), warm.ledger_peak()),
        (cold.work(), cold.ledger(), cold.ledger_peak())
    );

    let mut tight_work = Meter::with_caps(&Budget::standard(), cold.work() - 1, u64::MAX);
    assert_eq!(
        stage_reflection(&fd, 1, &mut tight_work),
        Err(Error::LimitExceeded(Limit::WorkUnits))
    );
    let mut tight_ledger = Meter::with_caps(&Budget::standard(), u64::MAX, cold.ledger_peak() - 1);
    assert_eq!(
        stage_reflection(&fd, 1, &mut tight_ledger),
        Err(Error::LimitExceeded(Limit::LedgerBytes))
    );
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 1);
}

#[test]
fn keep_compiled_stages_zero_disables_and_clears_reflection_cache() {
    let Some(bytes) = sample_metallib() else {
        return;
    };
    let _guard = fresh(1 << 20);
    let lib = Library::from_held_metallib(Arc::new(Held(bytes)), true).expect("sealed");
    let d = render_desc(
        FunctionDescriptor::new(lib.function("v_main").expect("v")),
        FunctionDescriptor::new(lib.function("f_alt").expect("f")),
        PixelFormat::RGBA8Unorm,
        false,
    );
    let budget = Budget::standard();
    let before = REFLECTION_MAKES.load(Ordering::Relaxed);

    let _ = d.reflection(&budget).expect("first");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 2);
    assert_eq!(kept_compiled_stages().entries, 2);

    keep_compiled_stages(0);
    assert_eq!(kept_compiled_stages(), KeptStages::default());

    let _ = d.reflection(&budget).expect("uncached 1");
    let _ = d.reflection(&budget).expect("uncached 2");
    assert_eq!(REFLECTION_MAKES.load(Ordering::Relaxed) - before, 6);
    assert_eq!(kept_compiled_stages(), KeptStages::default());
}

#[test]
fn given_stage_cache_hit_skips_key_one() {
    use crate::device::DevicePolicy;
    use crate::lower::select::LowerInputs;
    use crate::pipeline::compile::{InputsFrom, KEY_ONE_CALLS, compile_native_stage, compile_stage};
    use crate::pipeline::testing::profile;

    let Some(bytes) = sample_metallib() else {
        return;
    };
    let _guard = fresh(16 << 20);
    let lib = Library::from_held_metallib(Arc::new(Held(bytes)), true).expect("sealed");
    let f = lib.function("v_main").expect("v_main");
    let fd = FunctionDescriptor::new(f.clone());
    let profile = profile("lavapipe", DevicePolicy::default()).expect("profile");
    let inputs = LowerInputs::new();

    let before = KEY_ONE_CALLS.load(Ordering::Relaxed);
    let mut cold = Meter::new(&Budget::standard());
    let a1 = compile_stage(
        &f,
        &fd.constants,
        (&fd.linked, &fd.libraries),
        &profile,
        InputsFrom::Given(&inputs),
        &mut cold,
    )
    .expect("cold stage");
    assert_eq!(KEY_ONE_CALLS.load(Ordering::Relaxed) - before, 1);

    let mut warm = Meter::new(&Budget::standard());
    let a2 = compile_stage(
        &f,
        &fd.constants,
        (&fd.linked, &fd.libraries),
        &profile,
        InputsFrom::Given(&inputs),
        &mut warm,
    )
    .expect("warm stage");
    assert_eq!(KEY_ONE_CALLS.load(Ordering::Relaxed) - before, 1);
    assert_eq!(a1.key(), a2.key());
    assert_eq!(
        (warm.work(), warm.ledger(), warm.ledger_peak()),
        (cold.work(), cold.ledger(), cold.ledger_peak())
    );

    let before_native = KEY_ONE_CALLS.load(Ordering::Relaxed);
    let mut cold_n = Meter::new(&Budget::standard());
    let _ = compile_native_stage(&fd, &profile, InputsFrom::Given(&inputs), &mut cold_n)
        .expect("cold native");
    assert_eq!(KEY_ONE_CALLS.load(Ordering::Relaxed) - before_native, 1);
    let mut warm_n = Meter::new(&Budget::standard());
    let _ = compile_native_stage(&fd, &profile, InputsFrom::Given(&inputs), &mut warm_n)
        .expect("warm native");
    assert_eq!(KEY_ONE_CALLS.load(Ordering::Relaxed) - before_native, 1);
    assert_eq!(
        (warm_n.work(), warm_n.ledger(), warm_n.ledger_peak()),
        (cold_n.work(), cold_n.ledger(), cold_n.ledger_peak())
    );
}
