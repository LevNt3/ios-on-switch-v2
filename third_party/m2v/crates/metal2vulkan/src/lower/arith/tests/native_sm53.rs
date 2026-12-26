use super::*;
use crate::device::requirements::{ApiVersion, VkFeature};
use crate::device::{Device, DeviceDescription, DevicePolicy, NativeShaderTarget};
use crate::spirv::verify::{self, VerifyError, Violation};

fn profile() -> DeviceProfile {
    use crate::device::profile::Limits;
    let mut desc = DeviceDescription::new(ApiVersion::V1_3);
    desc.limits = Limits {
        max_compute_work_group_size: [1024, 1024, 64],
        max_compute_work_group_count: [65535; 3],
        max_compute_work_group_invocations: 1024,
        max_push_constants_size: 128,
        max_bound_descriptor_sets: 4,
        max_per_stage_descriptor_storage_buffers: 32,
        max_per_stage_descriptor_uniform_buffers: 32,
        max_per_stage_resources: 64,
        max_descriptor_set_storage_buffers: 32,
        max_descriptor_set_uniform_buffers: 32,
        max_storage_buffer_range: 1 << 27,
        max_uniform_buffer_range: 65536,
        ..Limits::default()
    };
    Device::new(desc, DevicePolicy::default())
        .unwrap()
        .with_native_target(NativeShaderTarget::Sm53)
        .profile()
        .clone()
}

fn check(
    what: &str,
    ins: &[Form],
    out: Form,
    body: Body<'_>,
    cases: &[Case],
    reference: &dyn Fn(&Case) -> Option<Vec<u64>>,
    loose_zero: bool,
) {
    let m = kernel_with(ins, out, body, true, false).unwrap();
    verify_native(&m).unwrap();
    let got: Vec<_> = cases
        .chunks(CASES_PER_DISPATCH)
        .flat_map(|part| dispatch_module(what, &m, ins, out, part))
        .collect();
    for (case, got) in cases.iter().zip(got) {
        let want = reference(case).unwrap();
        assert!(
            got.iter().zip(&want).all(|(&g, &w)| g == w
                || (is_nan(out, g) && is_nan(out, w))
                || (loose_zero && is_zero(out, g) && is_zero(out, w))),
            "{what}: {case:x?}: {got:x?} != {want:x?}"
        );
    }
}

pub(super) fn verify_native(m: &TypedModule) -> Result<verify::VerifyReport, VerifyError> {
    let budget = crate::Budget::standard();
    verify::check(m, &profile(), &mut crate::budget::Meter::new(&budget))
}

fn cases(lanes: u8) -> Vec<Case> {
    let edge = [
        0, 0x8000, 1, 0x8001, 0x03ff, 0x83ff, 0x0400, 0x8400, 0x3555, 0xb555, 0x3bff, 0x3c00,
        0x3c01, 0xbc00, 0x7bff, 0xfbff, 0x7c00, 0xfc00, 0x7e00, 0xfe00, 0x7c01, 0xffff,
    ];
    let mut triples = Vec::new();
    for &x in &edge {
        for &y in &edge {
            for &z in &edge {
                triples.push([x, y, z]);
            }
        }
    }
    for x in (0..=u16::MAX).step_by(7) {
        triples.push([x, x.wrapping_mul(40503), x.wrapping_mul(7919)]);
    }
    triples
        .chunks(usize::from(lanes))
        .map(|chunk| {
            (0..3)
                .map(|operand| {
                    (0..usize::from(lanes))
                        .map(|lane| u64::from(chunk[lane % chunk.len()][operand]))
                        .collect()
                })
                .collect()
        })
        .collect()
}

#[test]
fn native_sm53_binary_operations_keep_rounding_and_signed_zero() {
    for lanes in [1, 2, 4] {
        let f = vec(float(16), lanes);
        let all = cases(lanes);
        let pair: Vec<Case> = all.into_iter().map(|c| c[..2].to_vec()).collect();
        for op in [AirBin::FAdd, AirBin::FSub, AirBin::FMul] {
            let body = |fb: &mut FunctionBuilder<'_>, xs: &[Value]| {
                ops::sm53_binary(fb, op, lanes, Contraction::Forbidden, xs[0], xs[1])
            };
            let m = kernel(&[f, f], f, &body).unwrap();
            verify_native(&m).unwrap();
            let native_ops: Vec<_> = m
                .blocks()
                .iter()
                .flat_map(|b| &b.insts)
                .filter(|i| {
                    matches!(
                        i.inst,
                        Inst::Binary {
                            op: BinOp::FAdd | BinOp::FSub | BinOp::FMul,
                            contract: Contraction::Forbidden,
                            ..
                        }
                    )
                })
                .collect();
            assert!(!native_ops.is_empty());
            check(
                "native SM53 binary",
                &[f, f],
                f,
                &body,
                &pair,
                &|c| {
                    Some(
                        c[0].iter()
                            .zip(&c[1])
                            .map(|(&x, &y)| {
                                let (x, y) = (f16_to_f64(x as u16), f16_to_f64(y as u16));
                                u64::from(f64_to_f16(match op {
                                    AirBin::FAdd => x + y,
                                    AirBin::FSub => x - y,
                                    _ => x * y,
                                }))
                            })
                            .collect(),
                    )
                },
                false,
            );
        }
    }
}

/// On the Sm53 target the exact product's rounding takes no integer multiply, and is still the
/// exact product's: at every `f32` the multiply rounds onto `k + 1/2` next to each midpoint (up
/// to 1.5 times the scale, as an extended-range write's magnitude), at the midpoints themselves,
/// and at ordinary values, for every scale a pack or an extended-range write takes.
#[test]
fn native_sm53_exact_products_round_by_their_residual() {
    let x = float(32);
    let word = int(32);
    for (m, snorm) in [
        (510u32, false),
        (255, false),
        (4095, false),
        (127, true),
        (65535, false),
        (32767, true),
        (1023, false),
        (3, false),
    ] {
        let top = if snorm { 1.0 } else { 1.5 };
        let mut vals: Vec<f32> = vec![0.0, -0.0, 1.0, 0.5, 1e-30, 1.0e-6, 0.999_999_9, top];
        let mut split = 0;
        let last = (f64::from(m) * f64::from(top)) as u32;
        for k in (0..last).step_by((last as usize / 4096).max(1)) {
            let x0 = (f64::from(k) + 0.5) / f64::from(m);
            let first = (x0 as f32).to_bits().saturating_sub(4);
            for b in first..first + 9 {
                let v = f32::from_bits(b);
                if f64::from(v) > f64::from(top) {
                    continue;
                }
                let p = v * m as f32;
                if p.fract() == 0.5 || f64::from(v) == x0 {
                    vals.push(v);
                    if snorm {
                        vals.push(-v);
                    }
                    split += usize::from(f64::from(p) != f64::from(v) * f64::from(m));
                }
            }
        }
        assert!(split > 0 || m < 8, "scale {m}: no split found");
        let body = |fb: &mut FunctionBuilder<'_>, v: &[Value]| {
            fb.module().set_native_half_conversions(true);
            math::round_exact_product(fb, x, v[0], m, snorm)
        };
        let module = kernel(&[x], word, &body).unwrap();
        assert!(
            !module.blocks().iter().flat_map(|b| &b.insts).any(|n| matches!(
                n.inst,
                Inst::Binary {
                    op: BinOp::UMulExtended,
                    ..
                }
            )),
            "scale {m}: an integer product"
        );
        let cases: Vec<Case> = vals
            .iter()
            .map(|v| vec![vec![u64::from(v.to_bits())]])
            .collect();
        check(
            &format!("native exact product x {m}"),
            &[x],
            word,
            &body,
            &cases,
            &|c| {
                let v = f64::from(f32::from_bits(c[0][0] as u32));
                let r = (v * f64::from(m)).round_ties_even() as i64;
                Some(vec![r as u64 & 0xFFFF_FFFF])
            },
            false,
        );
    }
}

/// The quotient mended by its residual is `k / d` correctly rounded at every `k` from 0 to `d`, for
/// each divisor it is used with.
#[test]
fn native_sm53_quotients_by_a_constant_round_correctly() {
    use super::super::residual_round::{ratio_to_f32, EXACT_DIVISORS};
    let word = int(32);
    for d in EXACT_DIVISORS {
        let cases: Vec<Case> = (0..=u64::from(d)).map(|k| vec![vec![k]]).collect();
        check(
            &format!("quotient by {d}"),
            &[word],
            float(32),
            &|fb, k| {
                fb.module().set_native_half_conversions(true);
                ratio_to_f32(fb, word, k[0], &[d])
            },
            &cases,
            &|c| Some(vec![u64::from((c[0][0] as f32 / d as f32).to_bits())]),
            false,
        );
    }
}

#[test]
fn native_sm53_fma_rounds_once_while_multiply_add_rounds_twice() {
    use crate::lower::arith::fma::{Fma, Route};
    for lanes in [1, 2, 4] {
        let f = vec(float(16), lanes);
        let all = cases(lanes);
        let fused = |fb: &mut FunctionBuilder<'_>, xs: &[Value]| {
            fb.module().set_native_half_conversions(true);
            crate::lower::arith::fma::emit(
                fb,
                Fma {
                    form: f,
                    route: Route::F16,
                },
                xs,
                None,
            )
        };
        let separate = |fb: &mut FunctionBuilder<'_>, xs: &[Value]| {
            let p = ops::sm53_binary(fb, AirBin::FMul, lanes, Contraction::Forbidden, xs[0], xs[1])?;
            ops::sm53_binary(fb, AirBin::FAdd, lanes, Contraction::Forbidden, p, xs[2])
        };
        let fused_module = kernel(&[f, f, f], f, &fused).unwrap();
        verify_native(&fused_module).unwrap();
        assert!(fused_module
            .blocks()
            .iter()
            .flat_map(|b| &b.insts)
            .any(|n| matches!(
                n.inst,
                Inst::Glsl {
                    op: GlslOp::Fma,
                    contract: Contraction::Forbidden,
                    ..
                }
            )));
        let separate_module = kernel(&[f, f, f], f, &separate).unwrap();
        verify_native(&separate_module).unwrap();
        assert!(!separate_module
            .blocks()
            .iter()
            .flat_map(|b| &b.insts)
            .any(|n| matches!(
                n.inst,
                Inst::Glsl {
                    op: GlslOp::Fma,
                    ..
                }
            )));
        let reference = |c: &Case, fused: bool| {
            Some(
                c[0].iter()
                    .zip(&c[1])
                    .zip(&c[2])
                    .map(|((&x, &y), &z)| {
                        let (x, y, z) = (
                            f16_to_f64(x as u16),
                            f16_to_f64(y as u16),
                            f16_to_f64(z as u16),
                        );
                        let answer = if fused {
                            x.mul_add(y, z)
                        } else {
                            f16_to_f64(f64_to_f16(x * y)) + z
                        };
                        u64::from(f64_to_f16(answer))
                    })
                    .collect(),
            )
        };
        assert!(all
            .iter()
            .any(|c| reference(c, true) != reference(c, false)));
        check(
            "native SM53 fma",
            &[f, f, f],
            f,
            &fused,
            &all,
            &|c| reference(c, true),
            false,
        );
        check(
            "native SM53 separate",
            &[f, f, f],
            f,
            &separate,
            &all,
            &|c| reference(c, false),
            false,
        );
    }
}

#[test]
fn native_sm53_rejects_half_division_and_weak_fma_while_allowing_contractible_arith() {
    let f = float(32);
    let div = kernel(&[f, f], f, &|fb, xs| {
        let half = fb.module().ty(Type::Float { width: 16 })?;
        let x = fb.convert(ConvOp::FConvert, xs[0], half)?;
        let y = fb.convert(ConvOp::FConvert, xs[1], half)?;
        let v = fb.binary(BinOp::FDiv, x, y)?;
        let wide = fb.module().ty(Type::Float { width: 32 })?;
        fb.convert(ConvOp::FConvert, v, wide)
    })
    .unwrap();
    assert!(matches!(
        verify_native(&div),
        Err(VerifyError::Rule(Violation::NativeHalfOperation(_)))
    ));
    assert!(!profile()
        .fields()
        .enabled
        .features
        .contains(&VkFeature::ShaderFloat16));
    let weak_fma = kernel(&[f, f, f], f, &|fb, xs| {
        let half = fb.module().ty(Type::Float { width: 16 })?;
        let values = xs
            .iter()
            .map(|&x| fb.convert(ConvOp::FConvert, x, half))
            .collect::<BResult<Vec<_>>>()?;
        let value = fb.glsl(GlslOp::Fma, &values)?;
        let wide = fb.module().ty(Type::Float { width: 32 })?;
        fb.convert(ConvOp::FConvert, value, wide)
    })
    .unwrap();
    assert!(matches!(
        verify_native(&weak_fma),
        Err(VerifyError::Rule(Violation::NativeHalfOperation(_)))
    ));

    // Contractible f16 FAdd/FSub/FMul pass native SM53 verification so NAK can fuse HFMA2.
    for op in [AirBin::FAdd, AirBin::FSub, AirBin::FMul] {
        let h = vec(float(16), 2);
        let m = kernel(&[h, h], h, &|fb, xs| {
            ops::sm53_binary(fb, op, 2, Contraction::Allowed, xs[0], xs[1])
        })
        .unwrap();
        verify_native(&m).unwrap();
        assert!(m.blocks().iter().flat_map(|b| &b.insts).any(|n| matches!(
            n.inst,
            Inst::Binary {
                op: BinOp::FAdd | BinOp::FSub | BinOp::FMul,
                contract: Contraction::Allowed,
                ..
            }
        )));
    }
}

#[test]
fn native_sm53_half_min_max_abs_saturate_and_compare_match_metal() {
    use crate::air::ir::FloatPredicate;
    use crate::lower::arith::math::FloatFn;

    let edge = [
        0u16, 0x8000, 1, 0x8001, 0x0400, 0x3800, 0x3c00, 0xbc00, 0x4000, 0x7bff, 0xfbff, 0x7c00,
        0xfc00, 0x7e00,
    ];
    let mut pair_cases = Vec::new();
    for &x in &edge {
        for &y in &edge {
            pair_cases.push(vec![vec![u64::from(x), u64::from(y)], vec![u64::from(y), u64::from(x)]]);
        }
    }
    let h2 = vec(float(16), 2);
    for op in [FloatFn::Min, FloatFn::Max] {
        let body = |fb: &mut FunctionBuilder<'_>, xs: &[Value]| {
            Ok(math::sm53_half_fn(fb, op, 2, xs)?.unwrap())
        };
        let m = kernel(&[h2, h2], h2, &body).unwrap();
        verify_native(&m).unwrap();
        check(
            "native SM53 half min/max",
            &[h2, h2],
            h2,
            &body,
            &pair_cases,
            &|c| {
                Some(
                    c[0].iter()
                        .zip(&c[1])
                        .map(|(&xb, &yb)| {
                            let (x, y) = (f16_to_f64(xb as u16), f16_to_f64(yb as u16));
                            if x.is_nan() {
                                yb
                            } else if y.is_nan() {
                                xb
                            } else {
                                let take_x = if op == FloatFn::Min { x < y } else { x > y };
                                if take_x {
                                    xb
                                } else {
                                    yb
                                }
                            }
                        })
                        .collect(),
                )
            },
            false,
        );
    }

    let sat_cases: Vec<Case> = edge
        .iter()
        .map(|&x| vec![vec![u64::from(x), u64::from(x ^ 0x8000)]])
        .collect();
    let sat_body = |fb: &mut FunctionBuilder<'_>, xs: &[Value]| {
        Ok(math::sm53_half_fn(fb, FloatFn::Saturate, 2, xs)?.unwrap())
    };
    let sat_m = kernel(&[h2], h2, &sat_body).unwrap();
    verify_native(&sat_m).unwrap();
    check(
        "native SM53 half saturate",
        &[h2],
        h2,
        &sat_body,
        &sat_cases,
        &|c| {
            Some(
                c[0].iter()
                    .map(|&xb| {
                        let x = f16_to_f64(xb as u16);
                        if x.is_nan() || x <= 0.0 {
                            0u64
                        } else if x >= 1.0 {
                            0x3c00
                        } else {
                            xb
                        }
                    })
                    .collect(),
            )
        },
        false,
    );

    let cmp_body = |fb: &mut FunctionBuilder<'_>, xs: &[Value]| {
        let b = ops::sm53_float_compare(fb, FloatPredicate::Olt, h2, xs[0], xs[1])?;
        let one = ops::splat(fb, vec(int(32), 2), 1)?;
        let zero = ops::splat(fb, vec(int(32), 2), 0)?;
        fb.select(b, one, zero)
    };
    let cmp_m = kernel(&[h2, h2], vec(int(32), 2), &cmp_body).unwrap();
    verify_native(&cmp_m).unwrap();
    check(
        "native SM53 half compare",
        &[h2, h2],
        vec(int(32), 2),
        &cmp_body,
        &pair_cases,
        &|c| {
            Some(
                c[0].iter()
                    .zip(&c[1])
                    .map(|(&xb, &yb)| {
                        u64::from(f16_to_f64(xb as u16) < f16_to_f64(yb as u16))
                    })
                    .collect(),
            )
        },
        false,
    );
}

#[test]
fn native_sm53_conversion_covers_ties_subnormals_overflow_and_nans() {
    use crate::spirv::builder::QuantizeForm;
    let mut bits = vec![
        0, 0x80000000, 1, 0x80000001, 0x7f800000, 0xff800000, 0x7f800001, 0x7fc12345, 0xffffffff,
        0x7f7fffff, 0xff7fffff,
    ];
    for h in (0u16..0x7c00).step_by(13) {
        let low = f16_to_f64(h) as f32;
        let high = f16_to_f64(h + 1) as f32;
        let mid = (low + high) * 0.5;
        for at in [low.to_bits(), mid.to_bits()] {
            for delta in [-1i64, 0, 1] {
                let value = (i64::from(at) + delta).max(0) as u32;
                bits.extend([value, value | 0x80000000]);
            }
        }
    }
    for at in [
        0x33000000u32,
        0x33800000,
        0x387fe000,
        0x38800000,
        0x477fe000,
        0x477ff000,
    ] {
        for delta in [-1i64, 0, 1] {
            let value = (i64::from(at) + delta) as u32;
            bits.extend([value, value | 0x80000000]);
        }
    }
    let cases: Vec<Case> = bits.into_iter().map(|b| vec![vec![u64::from(b)]]).collect();
    check(
        "native SM53 conversion",
        &[float(32)],
        float(16),
        &|fb, xs| {
            fb.module().set_native_half_conversions(true);
            fb.module().set_quantize_form(QuantizeForm::Converted);
            super::super::narrow::round(fb, float(16), xs[0])
        },
        &cases,
        &|c| {
            Some(vec![u64::from(f64_to_f16(f64::from(f32::from_bits(
                c[0][0] as u32,
            ))))])
        },
        false,
    );
}

#[test]
fn native_sm53_conversion_serializes_explicit_nearest_even() {
    use crate::spirv::builder::QuantizeForm;
    for native in [false, true] {
        let module = kernel(&[float(32)], float(32), &|fb, xs| {
            fb.module().set_native_half_conversions(native);
            fb.module().set_quantize_form(QuantizeForm::Converted);
            super::super::narrow::round(fb, float(16), xs[0])
        })
        .unwrap();
        let words = crate::spirv::serialize::serialize(module).unwrap().words;
        let mut at = 5;
        let mut rounding = 0;
        let mut fadd = 0;
        while at < words.len() {
            let count = (words[at] >> 16) as usize;
            let op = words[at] & 0xffff;
            if op == crate::spv::Op::Decorate as u32
                && words[at + 2] == crate::spv::Decoration::FPRoundingMode as u32
            {
                assert_eq!(words[at + 3], crate::spv::FPRoundingMode::RTE as u32);
                rounding += 1;
            }
            if op == crate::spv::Op::FAdd as u32 {
                fadd += 1;
            }
            at += count;
        }
        assert_eq!(rounding, usize::from(native));
        assert_eq!(fadd, usize::from(!native));
    }
}

#[test]
fn native_sm53_memory_conversions_preserve_every_half_bit_pattern() {
    use super::super::narrow;
    for lanes in [1, 2, 4] {
        let word = vec(int(32), lanes);
        let half = vec(float(16), lanes);
        let input: Vec<Case> = (0..=u16::MAX)
            .collect::<Vec<_>>()
            .chunks(usize::from(lanes))
            .map(|v| vec![v.iter().map(|&h| u64::from(h) | 0xa5530000).collect()])
            .collect();
        check(
            "native SM53 half memory bit preservation",
            &[word],
            word,
            &|fb, xs| {
                fb.module().set_native_half_conversions(true);
                let value = narrow::from_bits(fb, half, xs[0])?;
                narrow::to_bits(fb, half, value)
            },
            &input,
            &|c| Some(c[0].iter().map(|&h| h & 0xffff).collect()),
            false,
        );
        check(
            "native SM53 half decode",
            &[word],
            vec(float(32), lanes),
            &|fb, xs| {
                fb.module().set_native_half_conversions(true);
                narrow::from_bits(fb, half, xs[0])
            },
            &input,
            &|c| {
                Some(
                    c[0].iter()
                        .map(|&h| u64::from(narrow::f32_of_half_bits(h as u32)))
                        .collect(),
                )
            },
            false,
        );
        let mut values: Vec<u32> = (0..=u16::MAX)
            .map(|h| narrow::f32_of_half_bits(u32::from(h)))
            .collect();
        for payload in [1, 0x1fff, 0x2000, 0x3fff, 0x400000, 0x7fffff] {
            values.extend([0x7f800000 | payload, 0xff800000 | payload]);
        }
        let input: Vec<Case> = values
            .chunks(usize::from(lanes))
            .map(|v| {
                vec![(0..usize::from(lanes))
                    .map(|i| u64::from(v[i % v.len()]))
                    .collect()]
            })
            .collect();
        check(
            "native SM53 half encode",
            &[word],
            half,
            &|fb, xs| {
                fb.module().set_native_half_conversions(true);
                let wide = ops::ty(fb, vec(float(32), lanes))?;
                fb.convert(ConvOp::Bitcast, xs[0], wide)
            },
            &input,
            &|c| {
                Some(
                    c[0].iter()
                        .map(|&b| u64::from(narrow::half_bits_of_f32(b as u32)))
                        .collect(),
                )
            },
            false,
        );
    }
}

/// A `half` `fast::powr` on SM53 (`NativeShaderTarget::ieee_half_powr`) is the device's `Log2`, an
/// exact product and its `Exp2`, with no select around them and no other extended instruction.
#[test]
fn native_sm53_half_powr_is_the_bare_composition() {
    let h = float(16);
    // `None`: the kernel's loads and stores of both operands alone, which hold their own selects
    let words = |ieee: Option<bool>| {
        let routines = std::collections::BTreeMap::new();
        let m = kernel(&[h, h], h, &|fb, x| {
            let Some(ieee) = ieee else {
                return fb.binary_with(BinOp::FAdd, x[0], x[1], Contraction::Allowed);
            };
            fb.module().set_ieee_half_powr(ieee);
            fb.module()
                .set_quantize_form(crate::spirv::builder::QuantizeForm::Converted);
            math::float_fn(
                fb,
                FloatFn::FastPowr,
                h,
                Contraction::Allowed,
                NanTest::IsNan,
                x,
                &Lib::native(&routines),
            )
        })
        .expect("kernel");
        crate::spirv::serialize::serialize(m).expect("words").words
    };
    const OP_EXT_INST: u32 = 12;
    const OP_SELECT: u32 = 169;
    const OP_DECORATE: u32 = 71;
    const NO_CONTRACTION: u32 = 42;
    const GLSL_EXP2: u32 = 29;
    const GLSL_LOG2: u32 = 30;
    let census = |w: &[u32]| {
        let (mut selects, mut glsl, mut exact) = (0, Vec::new(), 0);
        let mut i = 5;
        while i < w.len() {
            let (n, op) = ((w[i] >> 16) as usize, w[i] & 0xFFFF);
            match op {
                OP_SELECT => selects += 1,
                OP_EXT_INST => glsl.push(w[i + 4]),
                OP_DECORATE if w[i + 2] == NO_CONTRACTION => exact += 1,
                _ => {}
            }
            i += n.max(1);
        }
        (selects, glsl, exact)
    };
    let (framed, _, _) = census(&words(None));
    let (selects, glsl, exact) = census(&words(Some(true)));
    assert_eq!(selects, framed);
    assert_eq!(glsl, [GLSL_LOG2, GLSL_EXP2]);
    assert!(exact >= 1);
    let (selects, _, _) = census(&words(Some(false)));
    assert!(
        selects >= framed + 3,
        "the selects the device fact removes: {selects} of {framed}"
    );
}

/// What `NativeShaderTarget::ieee_half_powr` rests on: IEEE `log2`, `exp2` and multiplication give
/// Metal's `fast::powr` of `half` operands (`math::fast_powr_special`'s rule, measured on the M3 and
/// the M4) at every special operand, and its value everywhere else. Each step here rounds to `f32`,
/// as the device's do, and the answer to `half`.
#[test]
fn ieee_composition_is_metals_half_powr_at_every_special_operand() {
    let metal = |x: f64, y: f64, y_negative: bool| -> Option<f64> {
        if x.is_nan() || y.is_nan() {
            return Some(f64::NAN);
        }
        if x < 0.0
            || (y == 0.0 && (x == 0.0 || x == f64::INFINITY))
            || (y.is_infinite() && x == 1.0)
        {
            return Some(f64::NAN);
        }
        let log_infinite = x == 0.0 || x.is_infinite();
        if (log_infinite && y != 0.0) || y.is_infinite() {
            let log_negative = x == 0.0 || (x.is_finite() && x < 1.0);
            return Some(if log_negative != y_negative {
                0.0
            } else {
                f64::INFINITY
            });
        }
        None
    };
    let composed = |x: f64, y: f64| -> f64 {
        let l = f64::from((x as f32).log2());
        let p = f64::from((y as f32) * (l as f32));
        f16_to_f64(f64_to_f16(f64::from((p as f32).exp2())))
    };
    let mut halves: Vec<u16> = vec![
        0, 0x8000, 0x0001, 0x8001, 0x03FF, 0x0400, 0x3BFF, 0x3C00, 0x3C01, 0xBC00, 0x4000, 0x3800,
        0x7BFF, 0xFBFF, 0x7C00, 0xFC00, 0x7E00, 0xFE00, 0x7C01,
    ];
    halves.extend((0..=u16::MAX).step_by(251).map(|h| h as u16));
    let mut checked = 0;
    for &xb in &halves {
        for &yb in &halves {
            let (x, y) = (f16_to_f64(xb), f16_to_f64(yb));
            let Some(want) = metal(x, y, yb & 0x8000 != 0) else {
                continue;
            };
            let got = composed(x, y);
            assert!(
                (got.is_nan() && want.is_nan())
                    || (got == want && got.is_sign_negative() == want.is_sign_negative()),
                "powr({xb:#06x}, {yb:#06x}): {got} != {want}"
            );
            checked += 1;
        }
    }
    assert!(checked > 1000);
}

/// A `half` division by native device maths is the device's quotient rounded to `half`, with no
/// scale: the `float` divisor bound `2^126` is `+inf` as a `half`, so its test was false on every
/// lane.
#[test]
fn native_half_division_takes_no_divisor_scale() {
    let h = float(16);
    let body = |fb: &mut FunctionBuilder<'_>, x: &[Value]| -> BResult<Value> {
        fb.module()
            .set_quantize_form(crate::spirv::builder::QuantizeForm::Converted);
        super::super::divide::native(fb, h, x[0], x[1])
    };
    let selects = |m: TypedModule| {
        let w = crate::spirv::serialize::serialize(m).expect("words").words;
        let (mut n, mut i) = (0, 5);
        while i < w.len() {
            n += usize::from(w[i] & 0xFFFF == 169);
            i += ((w[i] >> 16) as usize).max(1);
        }
        n
    };
    let framed = selects(
        kernel(&[h, h], h, &|fb, x| {
            fb.binary_with(BinOp::FAdd, x[0], x[1], Contraction::Allowed)
        })
        .expect("kernel"),
    );
    assert_eq!(selects(kernel(&[h, h], h, &body).expect("kernel")), framed);
    let halves: Vec<u64> = vec![
        0, 0x8000, 0x0001, 0x03FF, 0x0400, 0x3C00, 0xBC00, 0x3555, 0x7BFF, 0xFBFF, 0x7C00, 0xFC00,
        0x7E00,
    ];
    let cases = pairs(&halves, &halves);
    check(
        "native half division",
        &[h, h],
        h,
        &body,
        &cases,
        &|c| {
            let (x, y) = (f16_to_f64(arg(c, 0) as u16), f16_to_f64(arg(c, 1) as u16));
            Some(vec![u64::from(f64_to_f16(f64::from(x as f32 / y as f32)))])
        },
        false,
    );
}
