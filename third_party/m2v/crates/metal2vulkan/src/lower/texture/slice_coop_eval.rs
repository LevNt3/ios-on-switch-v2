//! Guard predicate evaluator at thread `(0, 0, 0)` for cooperative imageblock slice lifting.

use crate::air::abi::{Builtin, ParamRole};
use crate::air::intrinsics::{AirIntrinsic, BoolReduce};
use crate::air::ir::{
    BinOp, Body, Callee, CastOp, Const, InstKind, IntPredicate, Type, TypeId, Value,
};
use crate::air::Entry;
use crate::lower::simd::uniform::Uniformity;

pub(super) const MAX_EVAL_DEPTH: u8 = 32;

/// Split branch condition `cond` (taken when `cond == want_true`) into an optional workgroup-uniform
/// guard plus a predicate that evaluates to `want_true` at thread `(0, 0, 0)`.
///
/// Returns `Some(None)` for unconditional lifting, `Some(Some((u_val, arm_on_true)))` to keep
/// a workgroup-uniform branch on `u_val`, or `None` if the condition is not provably true at
/// thread `(0, 0, 0)`.
pub(super) fn split_condition(
    entry: &Entry,
    body: &Body,
    u: &Uniformity,
    cond: Value,
    want_true: bool,
) -> Option<Option<(Value, bool)>> {
    split_condition_inner(entry, body, u, cond, want_true, 0)
}

fn split_condition_inner(
    entry: &Entry,
    body: &Body,
    u: &Uniformity,
    cond: Value,
    want_true: bool,
    depth: u8,
) -> Option<Option<(Value, bool)>> {
    if depth >= MAX_EVAL_DEPTH {
        return None;
    }
    if eval_at_tid0(entry, body, cond, 0) == Some(u64::from(want_true)) {
        return Some(None);
    }
    let Value::Inst(id) = cond else {
        return None;
    };
    let inst = body.insts.get(id)?;
    match &inst.kind {
        InstKind::Freeze(v) => split_condition_inner(entry, body, u, *v, want_true, depth + 1),
        InstKind::BinOp {
            op: BinOp::Xor,
            a,
            b,
            ..
        } => {
            if const_bool(entry, *b) == Some(true) {
                return split_condition_inner(entry, body, u, *a, !want_true, depth + 1);
            }
            if const_bool(entry, *a) == Some(true) {
                return split_condition_inner(entry, body, u, *b, !want_true, depth + 1);
            }
            None
        }
        InstKind::BinOp {
            op: BinOp::And,
            a,
            b,
            ..
        } if want_true => {
            if u.is_uniform_value(entry, *a) && eval_at_tid0(entry, body, *b, 0) == Some(1) {
                return Some(Some((*a, true)));
            }
            if u.is_uniform_value(entry, *b) && eval_at_tid0(entry, body, *a, 0) == Some(1) {
                return Some(Some((*b, true)));
            }
            None
        }
        InstKind::BinOp {
            op: BinOp::Or,
            a,
            b,
            ..
        } if !want_true => {
            if u.is_uniform_value(entry, *a) && eval_at_tid0(entry, body, *b, 0) == Some(0) {
                return Some(Some((*a, false)));
            }
            if u.is_uniform_value(entry, *b) && eval_at_tid0(entry, body, *a, 0) == Some(0) {
                return Some(Some((*b, false)));
            }
            None
        }
        InstKind::Select { c, t, f, .. } => {
            if !u.is_uniform_value(entry, *c) {
                return None;
            }
            if want_true {
                if const_bool(entry, *f) == Some(false)
                    && eval_at_tid0(entry, body, *t, 0) == Some(1)
                {
                    return Some(Some((*c, true)));
                }
                if const_bool(entry, *t) == Some(false)
                    && eval_at_tid0(entry, body, *f, 0) == Some(1)
                {
                    return Some(Some((*c, false)));
                }
            } else {
                if const_bool(entry, *t) == Some(true)
                    && eval_at_tid0(entry, body, *f, 0) == Some(0)
                {
                    return Some(Some((*c, false)));
                }
                if const_bool(entry, *f) == Some(true)
                    && eval_at_tid0(entry, body, *t, 0) == Some(0)
                {
                    return Some(Some((*c, true)));
                }
            }
            None
        }
        _ => None,
    }
}

fn const_bool(entry: &Entry, v: Value) -> Option<bool> {
    let Value::Const(c) = v else {
        return None;
    };
    let k = entry.module.consts().get(c)?;
    if !matches!(entry.module.types().get(k.ty), Some(Type::Int(1))) {
        return None;
    }
    match k.value {
        Const::Int(b) => Some(b & 1 != 0),
        Const::Null => Some(false),
        _ => None,
    }
}

fn int_width(entry: &Entry, ty: TypeId) -> Option<u32> {
    match entry.module.types().get(ty) {
        Some(Type::Int(w)) if (1..=64).contains(w) => Some(u32::from(*w)),
        _ => None,
    }
}

fn width_mask(w: u32) -> u64 {
    if w >= 64 {
        u64::MAX
    } else {
        (1u64 << w) - 1
    }
}

fn sext(v: u64, w: u32) -> i64 {
    let shift = 64u32.saturating_sub(w);
    ((v << shift) as i64) >> shift
}

fn is_zero_builtin(entry: &Entry, v: Value) -> bool {
    let Value::Arg(a) = v else {
        return false;
    };
    entry
        .ep
        .params
        .iter()
        .find(|p| p.param == a.raw())
        .is_some_and(|p| {
            matches!(
                p.role,
                ParamRole::Builtin(
                    Builtin::ThreadIndexInThreadgroup
                        | Builtin::ThreadPositionInThreadgroup
                        | Builtin::ThreadIndexInSimdgroup
                        | Builtin::SimdgroupIndexInThreadgroup
                        | Builtin::ThreadIndexInQuadgroup
                        | Builtin::QuadgroupIndexInThreadgroup
                )
            )
        })
}

fn is_zero_vec_at_tid0(entry: &Entry, body: &Body, v: Value, depth: u8) -> bool {
    if depth >= MAX_EVAL_DEPTH {
        return false;
    }
    match v {
        Value::Arg(_) => is_zero_builtin(entry, v),
        Value::Const(c) => match entry.module.consts().get(c).map(|k| &k.value) {
            Some(Const::Null) => true,
            Some(Const::Aggregate(elems)) => elems.iter().all(|&e| {
                matches!(
                    entry.module.consts().get(e).map(|k| &k.value),
                    Some(Const::Int(0) | Const::Null)
                )
            }),
            _ => false,
        },
        Value::Inst(id) => {
            let Some(inst) = body.insts.get(id) else {
                return false;
            };
            match &inst.kind {
                InstKind::Freeze(x) => is_zero_vec_at_tid0(entry, body, *x, depth + 1),
                InstKind::Cast {
                    op: CastOp::Trunc | CastOp::ZExt | CastOp::SExt | CastOp::Bitcast,
                    v,
                } => is_zero_vec_at_tid0(entry, body, *v, depth + 1),
                InstKind::ShuffleVector { a, b, mask } => {
                    let Some(Type::Vector { len, .. }) = entry
                        .module
                        .value_ty(entry.func, *a)
                        .and_then(|t| entry.module.types().get(t))
                    else {
                        return false;
                    };
                    let a_len = u32::from(*len);
                    let mut uses_a = false;
                    let mut uses_b = false;
                    for m in mask.iter() {
                        match m {
                            None => return false,
                            Some(idx) if *idx < a_len => uses_a = true,
                            Some(_) => uses_b = true,
                        }
                    }
                    (!uses_a || is_zero_vec_at_tid0(entry, body, *a, depth + 1))
                        && (!uses_b || is_zero_vec_at_tid0(entry, body, *b, depth + 1))
                }
                _ => false,
            }
        }
    }
}

fn eval_icmp(pred: IntPredicate, a: u64, b: u64, w: u32) -> bool {
    let m = width_mask(w);
    let (ua, ub) = (a & m, b & m);
    match pred {
        IntPredicate::Eq => ua == ub,
        IntPredicate::Ne => ua != ub,
        IntPredicate::Ugt => ua > ub,
        IntPredicate::Uge => ua >= ub,
        IntPredicate::Ult => ua < ub,
        IntPredicate::Ule => ua <= ub,
        IntPredicate::Sgt => sext(ua, w) > sext(ub, w),
        IntPredicate::Sge => sext(ua, w) >= sext(ub, w),
        IntPredicate::Slt => sext(ua, w) < sext(ub, w),
        IntPredicate::Sle => sext(ua, w) <= sext(ub, w),
    }
}

fn eval_at_tid0(entry: &Entry, body: &Body, v: Value, depth: u8) -> Option<u64> {
    if depth >= MAX_EVAL_DEPTH {
        return None;
    }
    match v {
        Value::Arg(_) => is_zero_builtin(entry, v).then_some(0),
        Value::Const(c) => {
            let k = entry.module.consts().get(c)?;
            let w = int_width(entry, k.ty)?;
            match k.value {
                Const::Int(n) => Some(n & width_mask(w)),
                Const::Null => Some(0),
                _ => None,
            }
        }
        Value::Inst(id) => {
            let inst = body.insts.get(id)?;
            let w = int_width(entry, inst.ty)?;
            let m = width_mask(w);
            match &inst.kind {
                InstKind::Freeze(x) => eval_at_tid0(entry, body, *x, depth + 1),
                InstKind::ExtractElement { vec, .. } => {
                    is_zero_vec_at_tid0(entry, body, *vec, depth + 1).then_some(0)
                }
                InstKind::Cast { op, v } => match op {
                    CastOp::Trunc | CastOp::ZExt => {
                        eval_at_tid0(entry, body, *v, depth + 1).map(|x| x & m)
                    }
                    CastOp::SExt => {
                        let sw = int_width(entry, entry.module.value_ty(entry.func, *v)?)?;
                        eval_at_tid0(entry, body, *v, depth + 1)
                            .map(|x| (sext(x, sw) as u64) & m)
                    }
                    CastOp::Bitcast => {
                        if is_zero_vec_at_tid0(entry, body, *v, depth + 1) {
                            Some(0)
                        } else {
                            eval_at_tid0(entry, body, *v, depth + 1).map(|x| x & m)
                        }
                    }
                    _ => None,
                },
                InstKind::BinOp { op, a, b, .. } => {
                    let ea = eval_at_tid0(entry, body, *a, depth + 1);
                    let eb = eval_at_tid0(entry, body, *b, depth + 1);
                    match op {
                        BinOp::Mul => {
                            if ea == Some(0) || eb == Some(0) {
                                Some(0)
                            } else {
                                Some(ea?.wrapping_mul(eb?) & m)
                            }
                        }
                        BinOp::And => {
                            if ea == Some(0) || eb == Some(0) {
                                Some(0)
                            } else {
                                Some((ea? & eb?) & m)
                            }
                        }
                        BinOp::Or => {
                            if ea == Some(m) || eb == Some(m) {
                                Some(m)
                            } else {
                                Some((ea? | eb?) & m)
                            }
                        }
                        BinOp::Add => Some(ea?.wrapping_add(eb?) & m),
                        BinOp::Sub => Some(ea?.wrapping_sub(eb?) & m),
                        BinOp::Xor => Some((ea? ^ eb?) & m),
                        BinOp::Shl => {
                            let n = ea?;
                            let shift = u32::try_from(eb?).ok()?;
                            (shift < w).then(|| (n.wrapping_shl(shift)) & m)
                        }
                        BinOp::LShr => {
                            let n = ea?;
                            let shift = u32::try_from(eb?).ok()?;
                            (shift < w).then(|| (n & m) >> shift)
                        }
                        BinOp::AShr => {
                            let n = ea?;
                            let shift = u32::try_from(eb?).ok()?;
                            (shift < w).then(|| ((sext(n, w) >> shift) as u64) & m)
                        }
                        BinOp::UDiv => {
                            let n = ea?;
                            let d = eb? & m;
                            (d != 0).then(|| (n & m) / d)
                        }
                        BinOp::URem => {
                            let n = ea?;
                            let d = eb? & m;
                            (d != 0).then(|| (n & m) % d)
                        }
                        BinOp::SDiv => {
                            let d = sext(eb?, w);
                            let n = sext(ea?, w);
                            (d != 0 && !(n == i64::MIN && d == -1))
                                .then(|| (n.wrapping_div(d) as u64) & m)
                        }
                        BinOp::SRem => {
                            let d = sext(eb?, w);
                            let n = sext(ea?, w);
                            (d != 0 && !(n == i64::MIN && d == -1))
                                .then(|| (n.wrapping_rem(d) as u64) & m)
                        }
                        _ => None,
                    }
                }
                InstKind::ICmp { pred, a, b } => {
                    let op_w = int_width(entry, entry.module.value_ty(entry.func, *a)?)?;
                    let ea = eval_at_tid0(entry, body, *a, depth + 1)?;
                    let eb = eval_at_tid0(entry, body, *b, depth + 1)?;
                    Some(u64::from(eval_icmp(*pred, ea, eb, op_w)))
                }
                InstKind::Select { c, t, f, .. } => match eval_at_tid0(entry, body, *c, depth + 1)? {
                    1 => eval_at_tid0(entry, body, *t, depth + 1),
                    0 => eval_at_tid0(entry, body, *f, depth + 1),
                    _ => None,
                },
                InstKind::Call(c) => match &c.callee {
                    Callee::Air {
                        op: AirIntrinsic::BoolReduce(BoolReduce { .. }),
                        ..
                    } => {
                        let [arg] = c.args.as_ref() else {
                            return None;
                        };
                        let Value::Inst(cmp_id) = *arg else {
                            return None;
                        };
                        let InstKind::ICmp { pred, a, b } = &body.insts.get(cmp_id)?.kind else {
                            return None;
                        };
                        if is_zero_vec_at_tid0(entry, body, *a, depth + 1)
                            && is_zero_vec_at_tid0(entry, body, *b, depth + 1)
                        {
                            let lane_res = eval_icmp(*pred, 0, 0, 32);
                            // Every lane evaluates identically (`0 pred 0`), so `all` and `any` agree.
                            Some(u64::from(lane_res))
                        } else {
                            None
                        }
                    }
                    _ => None,
                },
                _ => None,
            }
        }
    }
}
