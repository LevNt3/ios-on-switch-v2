//! Cooperative lifting of single-thread imageblock slice writes (`if (tid == 0) slice`).
//!
//! Metal kernels commonly gate `texture.write(img.slice(...), coord)` behind `if (tid == 0)`
//! because the intrinsic copies the entire imageblock per calling thread. Lowering that
//! branch literally leaves every other thread idle while lane 0 serializes all cells.
//!
//! When the branch sits in workgroup-uniform control flow, its arm contains only uniform,
//! side-effect-free setup plus slice writes whose image, coordinate, level, and size are
//! workgroup-uniform, and the guard evaluates to true at thread `(0, 0, 0)` (optionally
//! conjoined with a workgroup-uniform condition), we rewrite the CFG view so every thread in
//! the workgroup enters the arm together and strides cooperatively across the slice cells.

use std::collections::{BTreeMap, BTreeSet};

use crate::air::intrinsics::{AirIntrinsic, LlvmIntrinsic, MemoryOrder, Sync, ThreadScope};
use crate::air::ir::{
    AddrSpace, BinOp, BlockId, Body, Callee, Inst, InstId, InstKind, Type, Value, ValueId,
};
use crate::budget::Meter;
use crate::error::Error;
use crate::lower::access::{self, imageblock::ImageblockStrategy, AccessStrategy};
use crate::lower::select::SelectCx;
use crate::lower::simd::uniform::Uniformity;
use crate::lower::strategy::Strategy;
use crate::pipeline::sym::Stage;
use crate::spirv::ids::{DemoteTy, ScalarTy};

use super::slice::{CoopSlice, Slice};
use super::slice_coop_eval::split_condition;
use super::{ImageRef, TextureStrategy};

/// A lifted `if (tid == 0)` slice branch at `b_hdr`, consumed by `lower::view` and `lower::emit`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct LiftedSliceBranch {
    pub arm: BlockId,
    pub merge: BlockId,
    /// `Some((cond, arm_on_true))` branches to `arm` when `cond == arm_on_true`, else `merge`.
    /// `None` branches unconditionally to `arm`.
    pub uniform_cond: Option<(ValueId, bool)>,
}

/// Identify single-thread imageblock slice diamonds and promote them to workgroup-cooperative
/// execution.
pub fn plan_cooperative(
    cx: &mut SelectCx<'_>,
    strategy: &mut [Option<Strategy>],
    cross: &mut Vec<(ValueId, DemoteTy)>,
    uniformity: Option<&Uniformity>,
    m: &mut Meter,
) -> Result<(), Error> {
    if cx.stage != Stage::Kernel || cx.inputs.flat_grid || access::tile::is_tile(cx) {
        return Ok(());
    }
    if cx.inputs.mask_grid && !crate::lower::dispatch::has_barrier_or_deriv(cx) {
        return Ok(());
    }
    if !strategy
        .iter()
        .any(|s| matches!(s, Some(Strategy::Texture(TextureStrategy::ImageblockSlice(_)))))
    {
        return Ok(());
    }

    let owned = match uniformity {
        Some(_) => None,
        None => Some(Uniformity::of(cx.entry, cx.body, m)?),
    };
    let res = plan_with_uniformity(cx, strategy, cross, uniformity.or(owned.as_ref()));
    if let Some(u) = owned {
        m.release(u.ledger_bytes());
    }
    res
}

fn plan_with_uniformity(
    cx: &mut SelectCx<'_>,
    strategy: &mut [Option<Strategy>],
    cross: &mut Vec<(ValueId, DemoteTy)>,
    u: Option<&Uniformity>,
) -> Result<(), Error> {
    let Some(u) = u else {
        return Ok(());
    };
    let body = cx.body;
    let block_count = body.blocks.len();
    let inst_count = body.insts.len();

    let mut pred_count = vec![0u32; block_count];
    let mut def_block = vec![BlockId::new(u32::MAX); inst_count];
    for (b, block) in body.blocks.iter() {
        for id in block.inst_ids() {
            if let Some(slot) = def_block.get_mut(id.raw() as usize) {
                *slot = b;
            }
        }
        for succ in body.successors(b) {
            if let Some(c) = pred_count.get_mut(succ.raw() as usize) {
                *c = c.saturating_add(1);
            }
        }
    }

    let mut has_live_out = vec![false; block_count];
    for (b, block) in body.blocks.iter() {
        for id in block.inst_ids() {
            let Some(inst) = body.insts.get(id) else {
                continue;
            };
            inst.kind.for_each_value(|v| {
                let Value::Inst(d) = v else { return };
                if let Some(&home) = def_block.get(d.raw() as usize) {
                    if home != b {
                        if let Some(flag) = has_live_out.get_mut(home.raw() as usize) {
                            *flag = true;
                        }
                    }
                }
            });
        }
    }

    let slot_accesses = count_slot_accesses(strategy);

    let mut candidates = Vec::new();
    for (b_hdr, _) in body.blocks.iter() {
        if !u.is_uniform(b_hdr) {
            continue;
        }
        let Some(term) = body.terminator(b_hdr) else {
            continue;
        };
        let InstKind::CondBr { c, t, f, .. } = term.kind else {
            continue;
        };
        for (arm, merge, arm_on_true) in [(t, f, true), (f, t, false)] {
            if arm == b_hdr || arm == merge {
                continue;
            }
            if pred_count.get(arm.raw() as usize).copied() != Some(1) {
                continue;
            }
            if has_live_out.get(arm.raw() as usize).copied().unwrap_or(true) {
                continue;
            }
            if !matches!(
                body.terminator(arm).map(|inst| &inst.kind),
                Some(InstKind::Br { dest, .. }) if *dest == merge
            ) {
                continue;
            }
            if merge_has_phi_from(body, merge, b_hdr, arm) {
                continue;
            }
            let Some(slice_vids) = validate_arm(cx, strategy, u, arm) else {
                continue;
            };
            let Some(uniform_cond) = split_condition(cx.entry, body, u, c, arm_on_true) else {
                continue;
            };
            let uniform_vid = match uniform_cond {
                Some((v, on_true)) => match cx.values.id(v) {
                    Some(id) => Some((id, v, on_true)),
                    None => continue,
                },
                None => None,
            };
            candidates.push((b_hdr, arm, merge, uniform_vid, slice_vids));
            break;
        }
    }

    let predicated = cx.families.simd.predication.is_some();
    for (b_hdr, arm, merge, uniform_vid, slice_vids) in candidates {
        let need_texture = slice_vids.iter().any(|vid| {
            let Some(Some(Strategy::Texture(TextureStrategy::ImageblockSlice(s)))) =
                strategy.get(vid.index())
            else {
                return true;
            };
            match s.image {
                ImageRef::Slot(idx) => slot_accesses.get(&idx).copied().unwrap_or(2) > 1,
                ImageRef::Heap { .. } => true,
            }
        });
        let barrier_before = !block_ends_with_barrier(cx, b_hdr, need_texture);
        let barrier_after = !block_starts_with_barrier_or_ret(cx, merge, need_texture);

        let last = slice_vids.len().saturating_sub(1);
        for (i, vid) in slice_vids.iter().enumerate() {
            if let Some(Some(Strategy::Texture(TextureStrategy::ImageblockSlice(s)))) =
                strategy.get_mut(vid.index())
            {
                s.cooperative = Some(CoopSlice {
                    barrier_before: i == 0 && barrier_before,
                    barrier_after: i == last && barrier_after,
                    barrier_texture: need_texture,
                });
            }
        }

        if let Some((uid, Value::Inst(d), _)) = uniform_vid {
            if (predicated || def_block.get(d.raw() as usize).copied() != Some(b_hdr))
                && !cross.iter().any(|(v, _)| *v == uid)
            {
                cross.push((uid, DemoteTy::Scalar(ScalarTy::Bool)));
            }
        }

        if let Some(p) = cx.families.simd.predication.as_mut() {
            if let Some(flag) = p.uniform.get_mut(arm.raw() as usize) {
                *flag = true;
            }
            if let Some((uid, _, _)) = uniform_vid {
                p.uniform_conds.push(uid);
            }
        }

        cx.families.texture.lifted_slices.insert(
            b_hdr,
            LiftedSliceBranch {
                arm,
                merge,
                uniform_cond: uniform_vid.map(|(uid, _, on_true)| (uid, on_true)),
            },
        );
        cx.families.texture.lifted_slice_arms.insert(arm);
    }

    if let Some(p) = cx.families.simd.predication.as_mut() {
        p.uniform_conds.sort_unstable();
        p.uniform_conds.dedup();
    }

    Ok(())
}

fn count_slot_accesses(strategy: &[Option<Strategy>]) -> BTreeMap<u32, u32> {
    fn visit_tex(t: &TextureStrategy, counts: &mut BTreeMap<u32, u32>) {
        let mut bump = |img: ImageRef| {
            if let ImageRef::Slot(i) = img {
                *counts.entry(i).or_default() += 1;
            }
        };
        match t {
            TextureStrategy::Read(r) => bump(r.image),
            TextureStrategy::Write(w) => bump(w.image),
            TextureStrategy::Atomic(a) => bump(a.image),
            TextureStrategy::Query(q) => bump(q.image),
            TextureStrategy::ImageblockSlice(s) => bump(s.image),
            TextureStrategy::Sampling(s) => {
                if let crate::lower::sampler::Source::Combined(k) = s.source {
                    *counts.entry(k.texture).or_default() += 1;
                }
            }
            TextureStrategy::ExtendedSample(e) => {
                *counts.entry(e.texture).or_default() += 1;
            }
            TextureStrategy::Switch(sw) => {
                for (_, arm) in &sw.arms {
                    visit_tex(arm, counts);
                }
            }
            TextureStrategy::Fence
            | TextureStrategy::IsNull { .. }
            | TextureStrategy::HeapIsNull { .. }
            | TextureStrategy::NullHandle
            | TextureStrategy::AbsentArgument(_) => {}
        }
    }
    let mut counts = BTreeMap::new();
    for s in strategy.iter().flatten() {
        if let Strategy::Texture(t) = s {
            visit_tex(t, &mut counts);
        }
    }
    counts
}

fn merge_has_phi_from(body: &Body, merge: BlockId, b_hdr: BlockId, arm: BlockId) -> bool {
    for (_, inst) in body.block_insts(merge) {
        if let InstKind::Phi { incoming, .. } = &inst.kind {
            if incoming
                .iter()
                .any(|(_, from)| *from == b_hdr || *from == arm)
            {
                return true;
            }
        }
    }
    false
}

fn validate_arm(
    cx: &SelectCx<'_>,
    strategy: &[Option<Strategy>],
    u: &Uniformity,
    arm: BlockId,
) -> Option<Vec<ValueId>> {
    let mut slice_vids = Vec::new();
    let mut slice_slots = BTreeSet::new();
    let mut has_heap_slice = false;

    for (id, inst) in cx.body.block_insts(arm) {
        if inst.kind.is_terminator() {
            continue;
        }
        if matches!(inst.kind, InstKind::Phi { .. }) {
            return None;
        }
        let vid = cx.values.inst(id)?;
        if cx.tangled.contains(&vid) {
            return None;
        }
        let strat = strategy.get(vid.index()).and_then(Option::as_ref);
        if let Some(Strategy::Texture(TextureStrategy::ImageblockSlice(s))) = strat {
            if !slice_operands_uniform(cx, u, s) {
                return None;
            }
            match s.image {
                ImageRef::Slot(idx) => {
                    if !slice_slots.insert(idx) {
                        return None;
                    }
                }
                ImageRef::Heap { .. } => has_heap_slice = true,
            }
            slice_vids.push(vid);
            continue;
        }
        if matches!(
            strat,
            Some(Strategy::Access(AccessStrategy::Imageblock(
                ImageblockStrategy::Cell { .. } | ImageblockStrategy::Extent { .. }
            )))
        ) {
            continue;
        }
        if !is_safe_arm_inst(cx, u, id, inst) {
            return None;
        }
    }

    if slice_vids.is_empty() || (has_heap_slice && slice_vids.len() > 1) {
        return None;
    }
    Some(slice_vids)
}

fn slice_operands_uniform(cx: &SelectCx<'_>, u: &Uniformity, s: &Slice) -> bool {
    let ok = |vid: ValueId| {
        cx.values
            .value(vid)
            .is_some_and(|v| u.is_uniform_value(cx.entry, v))
    };
    if let ImageRef::Heap { handle, .. } = s.image {
        if !ok(handle) {
            return false;
        }
    }
    if !ok(s.at.plane) {
        return false;
    }
    if s.at.layer.is_some_and(|v| !ok(v)) || s.at.face.is_some_and(|v| !ok(v)) {
        return false;
    }
    if s.level.is_some_and(|v| !ok(v)) || s.size.is_some_and(|v| !ok(v)) {
        return false;
    }
    true
}

fn is_safe_arm_inst(cx: &SelectCx<'_>, u: &Uniformity, id: InstId, inst: &Inst) -> bool {
    match &inst.kind {
        InstKind::BinOp { op, .. } => {
            !matches!(op, BinOp::UDiv | BinOp::SDiv | BinOp::URem | BinOp::SRem)
                || u.is_uniform_value(cx.entry, Value::Inst(id))
        }
        InstKind::FNeg { .. }
        | InstKind::Cast { .. }
        | InstKind::ICmp { .. }
        | InstKind::FCmp { .. }
        | InstKind::Select { .. }
        | InstKind::Freeze(_)
        | InstKind::ExtractElement { .. }
        | InstKind::InsertElement { .. }
        | InstKind::ShuffleVector { .. }
        | InstKind::ExtractValue { .. }
        | InstKind::InsertValue { .. }
        | InstKind::Gep { .. } => true,
        InstKind::Load {
            ptr,
            volatile: false,
            atomic: None,
            ..
        } => is_constant_ptr(cx, *ptr) && u.is_uniform_value(cx.entry, *ptr),
        InstKind::Call(c) => is_pure_arith_call(&c.callee),
        _ => false,
    }
}

fn is_constant_ptr(cx: &SelectCx<'_>, v: Value) -> bool {
    matches!(
        cx.value_ty(v).and_then(|t| cx.entry.module.types().get(t)),
        Some(Type::Ptr {
            space: AddrSpace::Constant
        })
    )
}

fn is_pure_arith_call(callee: &Callee) -> bool {
    match callee {
        Callee::Air { op, .. } => matches!(
            op,
            AirIntrinsic::Math(_)
                | AirIntrinsic::Convert(_)
                | AirIntrinsic::Pack(_)
                | AirIntrinsic::BoolReduce(_)
                | AirIntrinsic::SimdgroupSize(_)
        ),
        Callee::Llvm { op, .. } => matches!(
            op,
            LlvmIntrinsic::Float { .. }
                | LlvmIntrinsic::Int { .. }
                | LlvmIntrinsic::Abs { .. }
                | LlvmIntrinsic::Cttz { .. }
                | LlvmIntrinsic::Ctlz { .. }
        ),
        _ => false,
    }
}

fn is_syncing_wg_barrier(inst: &Inst, need_texture: bool) -> bool {
    let InstKind::Call(c) = &inst.kind else {
        return false;
    };
    let Callee::Air {
        op:
            AirIntrinsic::Sync(
                s @ Sync::Barrier {
                    flags,
                    scope: ThreadScope::Threadgroup,
                    memory,
                    ..
                },
            ),
        ..
    } = &c.callee
    else {
        return false;
    };
    let order_ok = matches!(
        s.barrier_order(),
        Some(MemoryOrder::AcqRel | MemoryOrder::SeqCst)
    );
    let mem_ok = matches!(
        memory,
        ThreadScope::Threadgroup | ThreadScope::Device | ThreadScope::AllDevices
    );
    let flags_ok = (flags.threadgroup || flags.threadgroup_imageblock)
        && (!need_texture || flags.texture);
    order_ok && mem_ok && flags_ok
}

fn is_pure_for_barrier_scan(cx: &SelectCx<'_>, inst: &Inst) -> bool {
    match &inst.kind {
        InstKind::BinOp { .. }
        | InstKind::FNeg { .. }
        | InstKind::Cast { .. }
        | InstKind::ICmp { .. }
        | InstKind::FCmp { .. }
        | InstKind::Select { .. }
        | InstKind::Freeze(_)
        | InstKind::ExtractElement { .. }
        | InstKind::InsertElement { .. }
        | InstKind::ShuffleVector { .. }
        | InstKind::ExtractValue { .. }
        | InstKind::InsertValue { .. }
        | InstKind::Gep { .. }
        | InstKind::Phi { .. } => true,
        InstKind::Load {
            ptr,
            volatile: false,
            atomic: None,
            ..
        } => is_constant_ptr(cx, *ptr),
        InstKind::Call(c) => {
            is_pure_arith_call(&c.callee)
                || matches!(
                    &c.callee,
                    Callee::Air {
                        op: AirIntrinsic::Imageblock(
                            crate::air::intrinsics::Imageblock::Data
                                | crate::air::intrinsics::Imageblock::Width
                                | crate::air::intrinsics::Imageblock::Height
                        ),
                        ..
                    }
                )
        }
        _ => false,
    }
}

fn block_ends_with_barrier(cx: &SelectCx<'_>, b: BlockId, need_texture: bool) -> bool {
    let mut seen_barrier = false;
    for (_, inst) in cx.body.block_insts(b) {
        if inst.kind.is_terminator() {
            continue;
        }
        if is_syncing_wg_barrier(inst, need_texture) {
            seen_barrier = true;
        } else if !is_pure_for_barrier_scan(cx, inst) {
            seen_barrier = false;
        }
    }
    seen_barrier
}

fn block_starts_with_barrier_or_ret(cx: &SelectCx<'_>, b: BlockId, need_texture: bool) -> bool {
    for (_, inst) in cx.body.block_insts(b) {
        if matches!(inst.kind, InstKind::Ret(_)) {
            return true;
        }
        if is_syncing_wg_barrier(inst, need_texture) {
            return true;
        }
        if !is_pure_for_barrier_scan(cx, inst) {
            return false;
        }
    }
    false
}
