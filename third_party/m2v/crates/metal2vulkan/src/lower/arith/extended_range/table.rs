//! The module code that declares and searches the tables of the extended-range `_sRGB` formats
//! (`super`'s docs), Metal's own decode steps and encode thresholds, which are the format's data
//! (`metal::format::extended_srgb`), and those of the padded `_sRGB` formats
//! (`metal::format::padded_srgb`). A module of its own so that what reaches only the tables (the
//! runtime's mipmap filter, `bind::mipmap_filter`) reaches no more of the arithmetic.

use crate::metal::format::extended_srgb::{SRGB_DECODE_STEPS, SRGB_ENCODE_FIRST};
use crate::metal::format::padded_srgb::{
    R10X6_SRGB_DECODE_STEPS, R10X6_SRGB_ENCODE_FIRST, RG10X12_SRGB_WRITE_CODES,
};
use crate::metal::format::ExtendedRange;
use crate::spirv::builder::{FunctionBuilder, ModuleBuilder};
use crate::spirv::error::BResult;
use crate::spirv::ids::{GlobalId, Value};
use crate::spirv::ir::{BinOp, ConstBits, Constant, ConvOp, GlslOp, MemAccess, StorageClass, Type};

/// The table's length: the offsets, padded to the search's power of two with entries whose
/// first index no encode index reaches.
pub(crate) const TABLE_LEN: u32 = 1024;

/// Declare the module's table of the `_sRGB` formats: a `Private` `u32[1024]` holding each
/// offset's decode step in its low half and its first encode index in its high half, and
/// `0xFFFF` above both past offset 639.
pub fn declare(mb: &mut ModuleBuilder) -> BResult<GlobalId> {
    let words = (0..TABLE_LEN as usize).map(|n| {
        match (SRGB_DECODE_STEPS.get(n), SRGB_ENCODE_FIRST.get(n)) {
            (Some(step), Some(first)) => u64::from(*step) | (u64::from(*first) << 16),
            _ => 0xFFFF_0000,
        }
    });
    declare_words(mb, words)
}

/// Declare the module's table of the padded `_sRGB` form `form`, a `Private` `u32[1024]`
/// indexed by code (`metal::format::padded_srgb`): `R10Unorm_X6_sRGB`'s holds each code's
/// decode step in its low half and its first encode index in its high half, as [`declare`]'s
/// does an offset's, so [`search`] encodes through it; `RG10Unorm_X12_sRGB`'s holds the code a
/// write of each linear code stores. `None` for every other form, which has no such table.
pub fn declare_padded(mb: &mut ModuleBuilder, form: ExtendedRange) -> BResult<Option<GlobalId>> {
    let words: Vec<u64> = match form {
        ExtendedRange::R10X6Srgb => R10X6_SRGB_DECODE_STEPS
            .iter()
            .zip(&R10X6_SRGB_ENCODE_FIRST)
            .map(|(&step, &first)| u64::from(step) | (u64::from(first) << 16))
            .collect(),
        ExtendedRange::Rg10X12Srgb => RG10X12_SRGB_WRITE_CODES
            .iter()
            .map(|&c| u64::from(c))
            .collect(),
        _ => return Ok(None),
    };
    declare_words(mb, words).map(Some)
}

/// A `Private` `u32[TABLE_LEN]` initialized to `words`, in order.
fn declare_words(
    mb: &mut ModuleBuilder,
    words: impl IntoIterator<Item = u64>,
) -> BResult<GlobalId> {
    let u32_ = mb.ty(Type::Int {
        width: 32,
        signed: false,
    })?;
    let len = mb.constant(Constant::Scalar {
        ty: u32_,
        bits: ConstBits(u64::from(TABLE_LEN)),
    })?;
    let arr = mb.ty(Type::Array {
        elem: u32_,
        len,
        stride: None,
    })?;
    let mut parts = Vec::with_capacity(TABLE_LEN as usize);
    for word in words {
        parts.push(mb.constant(Constant::Scalar {
            ty: u32_,
            bits: ConstBits(word),
        })?);
    }
    let init = mb.constant(Constant::Composite {
        ty: arr,
        parts: parts.into(),
    })?;
    mb.plain_global(StorageClass::Private, arr, Some(init))
}

/// Word `i` (a `u32` scalar below [`TABLE_LEN`]) of `table`.
pub(crate) fn word(fb: &mut FunctionBuilder<'_>, table: GlobalId, i: Value) -> BResult<Value> {
    let base = fb.module().global_value(table)?;
    let p = fb.access_chain(base, &[i])?;
    fb.load(p, MemAccess::default())
}

struct TableEstimate {
    inv_scale: f32,
    knee: f32,
    slope: f32,
    intercept: f32,
    coeffs: [f32; 5],
    max_code: u32,
}

// Minimax quartics in t = sqrt(sqrt(i * inv_scale)) raised by 1 so floor(e) in [ans, ans + 1]
// with >0.27 margin across every encode index in f32 (with or without FMA).
const XR_ESTIMATE: TableEstimate = TableEstimate {
    inv_scale: 1.0 / 16384.0,
    knee: 26.0,
    slope: 0.7695672,
    intercept: 1.3804102,
    coeffs: [60.858612, -240.48195, 773.60376, 130.55292, -33.2568],
    max_code: 639,
};

const R10X6_ESTIMATE: TableEstimate = TableEstimate {
    inv_scale: 1.0 / 8192.0,
    knee: 28.0,
    slope: 1.6,
    intercept: 1.2,
    coeffs: [125.96814, -442.96555, 1229.0562, 174.59131, -62.338646],
    max_code: 1023,
};

fn search_estimated(
    fb: &mut FunctionBuilder<'_>,
    table: GlobalId,
    i: Value,
    est: &TableEstimate,
) -> BResult<Value> {
    let f32_ = fb.module().ty(Type::Float { width: 32 })?;
    let u32_ = fb.module().ty(Type::Int {
        width: 32,
        signed: false,
    })?;
    let fk = |fb: &mut FunctionBuilder<'_>, v: f32| -> BResult<Value> {
        let c = fb.module().constant(Constant::Scalar {
            ty: f32_,
            bits: ConstBits(u64::from(v.to_bits())),
        })?;
        fb.module().const_value(c)
    };
    let uk = |fb: &mut FunctionBuilder<'_>, v: u32| -> BResult<Value> {
        let c = fb.u32_const(v)?;
        fb.module().const_value(c)
    };

    let x = fb.convert(ConvOp::ConvertUToF, i, f32_)?;
    let inv_scale = fk(fb, est.inv_scale)?;
    let c = fb.binary(BinOp::FMul, x, inv_scale)?;
    let s = fb.glsl(GlslOp::Sqrt, &[c])?;
    let t = fb.glsl(GlslOp::Sqrt, &[s])?;
    let [lead, rest @ ..] = est.coeffs;
    let mut e = fk(fb, lead)?;
    for a in rest {
        let a = fk(fb, a)?;
        let m = fb.binary(BinOp::FMul, e, t)?;
        e = fb.binary(BinOp::FAdd, m, a)?;
    }
    let slope = fk(fb, est.slope)?;
    let intercept = fk(fb, est.intercept)?;
    let linear = fb.binary(BinOp::FMul, x, slope)?;
    let linear = fb.binary(BinOp::FAdd, linear, intercept)?;
    let knee = fk(fb, est.knee)?;
    let below_knee = fb.binary(BinOp::FOrdLessThan, x, knee)?;
    let e = fb.select(below_knee, linear, e)?;
    let b0 = fb.convert(ConvOp::ConvertFToU, e, u32_)?;
    let lo = uk(fb, 1)?;
    let hi = uk(fb, est.max_code)?;
    let b0 = fb.glsl(GlslOp::UClamp, &[b0, lo, hi])?;

    let w = word(fb, table, b0)?;
    let k16 = uk(fb, 16)?;
    let first = fb.binary(BinOp::ShiftRightLogical, w, k16)?;
    let below = fb.binary(BinOp::ULessThan, i, first)?;
    let prev = fb.binary(BinOp::ISub, b0, lo)?;
    fb.select(below, prev, b0)
}

/// The offset of encode index `i` (a `u32` scalar at most 16384): the largest offset whose first
/// index is at most `i`, in one read of the extended-range `_sRGB` table ([`declare`]).
pub fn search(fb: &mut FunctionBuilder<'_>, table: GlobalId, i: Value) -> BResult<Value> {
    search_estimated(fb, table, i, &XR_ESTIMATE)
}

/// The code of encode index `i` (a `u32` scalar at most 8192): the largest code whose first
/// encode index is at most `i`, in one read of `R10Unorm_X6_sRGB`'s table ([`declare_padded`]).
pub fn search_r10x6(fb: &mut FunctionBuilder<'_>, table: GlobalId, i: Value) -> BResult<Value> {
    search_estimated(fb, table, i, &R10X6_ESTIMATE)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::lower::arith::srgb::{
        ENCODE_ESTIMATE, ENCODE_LINEAR, SRGB_ENCODE_FIRST as SRGB8_ENCODE_FIRST,
    };

    fn eval_srgb8(i: u32, fma: bool) -> u32 {
        let x = i as f32;
        let e = if x < 13.0 {
            if fma {
                x.mul_add(ENCODE_LINEAR, 1.0)
            } else {
                x * ENCODE_LINEAR + 1.0
            }
        } else {
            let t = (x * (1.0f32 / 4095.0)).sqrt();
            let [lead, rest @ ..] = ENCODE_ESTIMATE;
            let mut acc = lead;
            for a in rest {
                acc = if fma { acc.mul_add(t, a) } else { acc * t + a };
            }
            acc
        };
        let b0 = (e as u32).clamp(1, 255);
        if i < u32::from(SRGB8_ENCODE_FIRST[b0 as usize]) {
            b0 - 1
        } else {
            b0
        }
    }

    fn eval_table(est: &TableEstimate, table: &[u16], i: u32, fma: bool) -> u32 {
        let x = i as f32;
        let e = if x < est.knee {
            if fma {
                x.mul_add(est.slope, est.intercept)
            } else {
                x * est.slope + est.intercept
            }
        } else {
            let t = (x * est.inv_scale).sqrt().sqrt();
            let [lead, rest @ ..] = est.coeffs;
            let mut acc = lead;
            for a in rest {
                acc = if fma { acc.mul_add(t, a) } else { acc * t + a };
            }
            acc
        };
        let b0 = (e as u32).clamp(1, est.max_code);
        if i < u32::from(table[b0 as usize]) {
            b0 - 1
        } else {
            b0
        }
    }

    fn exact_lookup(table: &[u16], i: u32) -> u32 {
        table
            .iter()
            .enumerate()
            .rfind(|(_, &first)| u32::from(first) <= i)
            .map_or(0, |(idx, _)| idx as u32)
    }

    #[test]
    fn one_load_estimates_match_every_srgb_xr_and_r10x6_index() {
        for fma in [false, true] {
            for i in 0..=4095u32 {
                assert_eq!(
                    eval_srgb8(i, fma),
                    exact_lookup(&SRGB8_ENCODE_FIRST, i),
                    "srgb8 i={i} fma={fma}"
                );
            }
            for i in 0..=16384u32 {
                assert_eq!(
                    eval_table(&XR_ESTIMATE, &SRGB_ENCODE_FIRST, i, fma),
                    exact_lookup(&SRGB_ENCODE_FIRST, i),
                    "xr i={i} fma={fma}"
                );
            }
            for i in 0..=8192u32 {
                assert_eq!(
                    eval_table(&R10X6_ESTIMATE, &R10X6_SRGB_ENCODE_FIRST, i, fma),
                    exact_lookup(&R10X6_SRGB_ENCODE_FIRST, i),
                    "r10x6 i={i} fma={fma}"
                );
            }
        }
    }
}
