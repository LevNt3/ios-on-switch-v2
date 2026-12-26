//! GM20B (`NativeShaderTarget::Sm53`) hardware ROP 8-bit UNORM fixed-point blend:
//! sources, second source and blend color quantize via GM20B's unorm8 store rule
//! (`floor(clamp(v, 0, 1) * 4096)` then `(u * 255 + 2047) >> 12`), factors are integer
//! codes in `0..=255`, and `Add`/`Subtract` divide the unrounded sum by 255 with ties up
//! (`(sum + 127) / 255`), matching `X1Reference.store` and `X1Reference.chipBlend`.

use super::{exact_quotient, factors, floats, opaque_factor, splat_lane, unit, RopBlend};
use crate::lower::arith::legal::{Form, Held};
use crate::lower::arith::ops::{fsplat, splat, ty};
use crate::metal::{BlendFactor, BlendOperation};
use crate::spirv::builder::FunctionBuilder;
use crate::spirv::error::BResult;
use crate::spirv::ids::Value;
use crate::spirv::ir::{BinOp, ConvOp, GlslOp};

fn u32s() -> Form {
    Form {
        held: Held::Int {
            bits: 32,
            container: 32,
        },
        lanes: 4,
    }
}

fn uconst(fb: &mut FunctionBuilder<'_>, v: u32) -> BResult<Value> {
    splat(fb, u32s(), u64::from(v))
}

fn store8(fb: &mut FunctionBuilder<'_>, x: Value) -> BResult<Value> {
    let clamped = unit(fb, x)?;
    let scale = fsplat(fb, floats(), 4096.0)?;
    let scaled = fb.binary_no_contraction(BinOp::FMul, clamped, scale)?;
    let ut = ty(fb, u32s())?;
    let u = fb.convert(ConvOp::ConvertFToU, scaled, ut)?;
    let c255 = uconst(fb, 255)?;
    let c2047 = uconst(fb, 2047)?;
    let c12 = uconst(fb, 12)?;
    let prod = fb.binary(BinOp::IMul, u, c255)?;
    let biased = fb.binary(BinOp::IAdd, prod, c2047)?;
    fb.binary(BinOp::ShiftRightLogical, biased, c12)
}

fn decode8(fb: &mut FunctionBuilder<'_>, d: Value, alpha: bool) -> BResult<Value> {
    let f255 = fsplat(fb, floats(), 255.0)?;
    let scaled = fb.binary_no_contraction(BinOp::FMul, d, f255)?;
    let rounded = fb.glsl(GlslOp::RoundEven, &[scaled])?;
    let ut = ty(fb, u32s())?;
    let d8 = fb.convert(ConvOp::ConvertFToU, rounded, ut)?;
    if alpha {
        Ok(d8)
    } else {
        let max = uconst(fb, 255)?;
        fb.vector_shuffle(d8, max, &[0, 1, 2, 7])
    }
}

fn one_minus_u8(fb: &mut FunctionBuilder<'_>, x: Value) -> BResult<Value> {
    let max = uconst(fb, 255)?;
    fb.binary(BinOp::ISub, max, x)
}

struct IntOperands {
    s: Value,
    s1: Option<Value>,
    d: Value,
    c: Option<Value>,
    opaque_source: bool,
}

fn int_factor(
    fb: &mut FunctionBuilder<'_>,
    o: &IntOperands,
    f: BlendFactor,
    alpha: bool,
) -> BResult<Option<Value>> {
    use BlendFactor as F;
    let second = |fb: &mut FunctionBuilder<'_>| match o.s1 {
        Some(v) => Ok(v),
        None => uconst(fb, 0),
    };
    let constant = |fb: &mut FunctionBuilder<'_>| match o.c {
        Some(v) => Ok(v),
        None => uconst(fb, 0),
    };
    Ok(Some(match f {
        F::Zero | F::One | F::Unspecialized => return Ok(None),
        F::SourceAlphaSaturated if alpha => return Ok(None),
        F::SourceColor => o.s,
        F::OneMinusSourceColor => one_minus_u8(fb, o.s)?,
        F::SourceAlpha => splat_lane(fb, o.s, 3)?,
        F::OneMinusSourceAlpha => {
            let a = splat_lane(fb, o.s, 3)?;
            one_minus_u8(fb, a)?
        }
        F::DestinationColor => o.d,
        F::OneMinusDestinationColor => one_minus_u8(fb, o.d)?,
        F::DestinationAlpha => splat_lane(fb, o.d, 3)?,
        F::OneMinusDestinationAlpha => {
            let a = splat_lane(fb, o.d, 3)?;
            one_minus_u8(fb, a)?
        }
        F::SourceAlphaSaturated => {
            let sa = splat_lane(fb, o.s, 3)?;
            let da = splat_lane(fb, o.d, 3)?;
            let m = one_minus_u8(fb, da)?;
            fb.glsl(GlslOp::UMin, &[sa, m])?
        }
        F::BlendColor => constant(fb)?,
        F::OneMinusBlendColor => {
            let c = constant(fb)?;
            one_minus_u8(fb, c)?
        }
        F::BlendAlpha => {
            let c = constant(fb)?;
            splat_lane(fb, c, 3)?
        }
        F::OneMinusBlendAlpha => {
            let c = constant(fb)?;
            let a = splat_lane(fb, c, 3)?;
            one_minus_u8(fb, a)?
        }
        F::Source1Color => second(fb)?,
        F::OneMinusSource1Color => {
            let s1 = second(fb)?;
            one_minus_u8(fb, s1)?
        }
        F::Source1Alpha => {
            let s1 = second(fb)?;
            splat_lane(fb, s1, 3)?
        }
        F::OneMinusSource1Alpha => {
            let s1 = second(fb)?;
            let a = splat_lane(fb, s1, 3)?;
            one_minus_u8(fb, a)?
        }
    }))
}

fn int_term(
    fb: &mut FunctionBuilder<'_>,
    o: &IntOperands,
    x: Value,
    f: BlendFactor,
    alpha: bool,
) -> BResult<Option<Value>> {
    let one = f == BlendFactor::One || (alpha && f == BlendFactor::SourceAlphaSaturated);
    match int_factor(fb, o, f, alpha)? {
        Some(k) => fb.binary(BinOp::IMul, x, k).map(Some),
        None if one => {
            let c255 = uconst(fb, 255)?;
            fb.binary(BinOp::IMul, x, c255).map(Some)
        }
        None => Ok(None),
    }
}

fn div255_rounded_clamped(fb: &mut FunctionBuilder<'_>, sum: Value) -> BResult<Value> {
    let c127 = uconst(fb, 127)?;
    let c255 = uconst(fb, 255)?;
    let biased = fb.binary(BinOp::IAdd, sum, c127)?;
    let quot = fb.binary(BinOp::UDiv, biased, c255)?;
    fb.glsl(GlslOp::UMin, &[quot, c255])
}

fn int_class(
    fb: &mut FunctionBuilder<'_>,
    o: &IntOperands,
    (fs, fd, op): (BlendFactor, BlendFactor, BlendOperation),
    alpha: bool,
) -> BResult<Value> {
    match op {
        BlendOperation::Min => return fb.glsl(GlslOp::UMin, &[o.s, o.d]),
        BlendOperation::Max => return fb.glsl(GlslOp::UMax, &[o.s, o.d]),
        _ => {}
    }
    let (fs, fd) = match o.opaque_source {
        true => (opaque_factor(fs), opaque_factor(fd)),
        false => (fs, fd),
    };
    let ts = int_term(fb, o, o.s, fs, alpha)?;
    let td = int_term(fb, o, o.d, fd, alpha)?;
    let (first, second) = match op {
        BlendOperation::ReverseSubtract => (td, ts),
        _ => (ts, td),
    };
    let add = op == BlendOperation::Add;
    let total = match (first, second) {
        (Some(a), Some(b)) if add => fb.binary(BinOp::IAdd, a, b)?,
        (Some(a), Some(b)) => {
            let zero = uconst(fb, 0)?;
            let keep = fb.binary(BinOp::UGreaterThan, a, b)?;
            let diff = fb.binary(BinOp::ISub, a, b)?;
            fb.select(keep, diff, zero)?
        }
        (Some(a), None) => a,
        (None, Some(b)) if add => b,
        (None, Some(_)) | (None, None) => return uconst(fb, 0),
    };
    div255_rounded_clamped(fb, total)
}

pub(super) fn blend_gm20b_unorm8(
    fb: &mut FunctionBuilder<'_>,
    b: &RopBlend,
    (s, s1, d): (Value, Option<Value>, Value),
    c: Option<Value>,
) -> BResult<Value> {
    let o = IntOperands {
        s: store8(fb, s)?,
        s1: s1.map(|v| store8(fb, v)).transpose()?,
        d: decode8(fb, d, b.alpha)?,
        c: c.map(|v| store8(fb, v)).transpose()?,
        opaque_source: b.opaque_source,
    };
    let eq = b.eq;
    let rgb = (eq.source_rgb, eq.destination_rgb, eq.rgb_operation);
    let a = (eq.source_alpha, eq.destination_alpha, eq.alpha_operation);
    let color_lanes = int_class(fb, &o, rgb, false)?;
    let codes = if rgb == a && !factors(&eq).contains(&BlendFactor::SourceAlphaSaturated) {
        color_lanes
    } else {
        let alpha_lanes = int_class(fb, &o, a, true)?;
        fb.vector_shuffle(color_lanes, alpha_lanes, &[0, 1, 2, 7])?
    };
    let ft = ty(fb, floats())?;
    let as_float = fb.convert(ConvOp::ConvertUToF, codes, ft)?;
    exact_quotient(fb, as_float, [255; 4])
}
