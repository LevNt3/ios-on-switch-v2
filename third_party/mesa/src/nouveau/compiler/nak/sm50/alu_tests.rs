// Copyright © 2026 Bruno St John
// SPDX-License-Identifier: MIT

//! SM50 immediates: what legalize leaves for the encoder and the fields the
//! encoder writes (maxwell.inc: FADD32I has no .SAT; F2F's imm20 is a float's
//! top bits, as nv50_ir's emitF2F writes it), and the register copies of
//! 32-bit immediates legalize shares within a block.

use super::*;
use crate::const_tracker::ConstTracker;
use crate::legalize::HeldImms;
use crate::ssa_value::SSAValueAllocator;

fn bits(w: u64, at: u32, n: u32) -> u64 {
    (w >> at) & ((1 << n) - 1)
}

fn encode(op: impl Into<Op>) -> u64 {
    let sm = ShaderModel50::new(53);
    let labels = FxHashMap::default();
    let (mut ip, mut sched) = (0, [0_u32; 2]);
    let i = Instr::new(op);
    let w = encode_instr(0, Some(&i), &sm, &labels, &mut ip, &mut sched);
    u64::from(w[0]) | (u64::from(w[1]) << 32)
}

fn legalized_fadd(saturate: bool) -> OpFAdd {
    let sm = ShaderModelInfo::new(53, 64);
    let mut alloc = SSAValueAllocator::new();
    let mut consts = ConstTracker::new();
    let x = alloc.alloc(RegFile::GPR);
    let d = alloc.alloc(RegFile::GPR);
    let mut op = OpFAdd {
        dst: d.into(),
        srcs: [x.into(), 0x3f80_0001_u32.into()],
        saturate,
        rnd_mode: FRndMode::NearestEven,
        ftz: false,
    };
    let mut b = LegalizeBuilder::new(&sm, &mut alloc, &mut consts);
    op.legalize(&mut b);
    op
}

fn legalized<T: SM50Op>(mut op: T, alloc: &mut SSAValueAllocator) -> T {
    let sm = ShaderModelInfo::new(53, 64);
    let mut consts = ConstTracker::new();
    let mut b = LegalizeBuilder::new(&sm, alloc, &mut consts);
    op.legalize(&mut b);
    op
}

/// IADD's immediate forms have no negation bit for the immediate, so none is
/// left negated for the encoder, with a carry out or without
#[test]
fn iadd_keeps_no_negated_immediate() {
    for value in [5_u32, 0x1234_5678] {
        for carry in [false, true] {
            let mut alloc = SSAValueAllocator::new();
            let x = alloc.alloc(RegFile::GPR);
            let d = alloc.alloc(RegFile::GPR);
            let op = legalized(
                OpIAdd2 {
                    dst: d.into(),
                    carry_out: if carry {
                        RegRef::new(RegFile::Carry, 0, 1).into()
                    } else {
                        Dst::None
                    },
                    srcs: [x.into(), Src::from(value).ineg()],
                },
                &mut alloc,
            );
            let src1 = &op.srcs[1];
            assert!(
                !(matches!(src1.src_ref, SrcRef::Imm32(_))
                    && src1.src_mod.is_ineg()),
                "a negated immediate {value:#x} left for IADD (carry {carry})"
            );
            if !carry {
                assert!(
                    src1.src_ref == SrcRef::Imm32(value.wrapping_neg())
                        && src1.src_mod.is_none()
                );
            }
        }
    }
}

/// LOP encodes only an inversion of a source: an integer or float negation or
/// an absolute value on one goes before the encoder sees it
#[test]
fn lop_keeps_no_arithmetic_modifier() {
    for modify in [Src::ineg, Src::fneg, Src::fabs] {
        let mut alloc = SSAValueAllocator::new();
        let [x, y, d] = std::array::from_fn(|_| alloc.alloc(RegFile::GPR));
        let op = legalized(
            OpLop2 {
                dst: d.into(),
                srcs: [x.into(), modify(Src::from(y))],
                op: LogicOp2::And,
            },
            &mut alloc,
        );
        for src in &op.srcs {
            assert!(src.src_mod.is_none() || src.src_mod.is_bnot(), "{src}");
        }
    }
}

#[test]
fn saturated_fadd_takes_no_long_immediate() {
    assert!(legalized_fadd(true).srcs[1].as_ssa().is_some());
    assert!(legalized_fadd(false).srcs[1].as_imm_not_f20().is_some());
}

#[test]
fn f2f_immediates_are_float_bits() {
    for (imm, field, sign) in
        [(0x3f80_0000_u32, 0x3f800, 0), (0xc000_0000, 0x40000, 1)]
    {
        let w = encode(OpF2F {
            dst: RegRef::new(RegFile::GPR, 2, 1).into(),
            src: imm.into(),
            src_type: FloatType::F32,
            dst_type: FloatType::F16,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            integer_rnd: false,
        });
        assert_eq!(bits(w, 48, 16) & 0xfef8, 0x38a8);
        assert_eq!((bits(w, 20, 19), bits(w, 56, 1)), (field, sign));
    }
}

/// Two SELs of 32-bit immediates in one block, the second `gap` instructions
/// after the first: the copies legalize put before them and their sources
/// RRO needs no scoreboard; the MUFU it feeds still does
#[test]
fn rro_is_fixed_latency() {
    let dst: Dst = RegRef::new(RegFile::GPR, 1, 1).into();
    let rro = Op::Rro(Box::new(OpRro {
        dst: dst.clone(),
        op: RroOp::Exp2,
        src: Src::ZERO,
    }));
    let mufu = Op::MuFu(Box::new(OpMuFu {
        dst,
        op: MuFuOp::Exp2,
        src: Src::ZERO,
        op_type: FloatType::F32,
    }));
    assert!(rro.has_fixed_latency(53) && !mufu.has_fixed_latency(53));
}

fn sels_of(imms: [u32; 2], gap: usize) -> (usize, [Src; 2]) {
    let sm = ShaderModelInfo::new(53, 64);
    let mut alloc = SSAValueAllocator::new();
    let mut consts = ConstTracker::new();
    let mut held = HeldImms::new();
    held.start_block();
    let mut copies = 0;
    let mut read = Vec::new();
    for (imm, ip) in imms.into_iter().zip([0, gap]) {
        held.set_ip(ip);
        let x = alloc.alloc(RegFile::GPR);
        let mut op = OpSel {
            dst: alloc.alloc(RegFile::GPR).into(),
            cond: alloc.alloc(RegFile::Pred).into(),
            srcs: [x.into(), imm.into()],
        };
        let mut b = LegalizeBuilder::sharing_imms(
            &sm,
            &mut alloc,
            &mut consts,
            &mut held,
        );
        op.legalize(&mut b);
        copies += b.into_vec().len();
        read.push(op.srcs[1].clone());
    }
    let second = read.pop().unwrap();
    (copies, [read.pop().unwrap(), second])
}

#[test]
fn a_nearby_immediate_reads_the_earlier_copy() {
    let (copies, [first, second]) =
        sels_of([0x3f80_0000; 2], HeldImms::REACH);
    assert_eq!(copies, 1);
    assert!(first.as_ssa().is_some() && first.src_ref == second.src_ref);
}

#[test]
fn a_far_or_different_immediate_gets_its_own_copy() {
    for (imms, gap) in [
        ([0x3f80_0000; 2], HeldImms::REACH + 1),
        ([0x3f80_0000, 0x7f80_0000], 1),
    ] {
        let (copies, [first, second]) = sels_of(imms, gap);
        assert_eq!(copies, 2);
        assert!(first.src_ref != second.src_ref);
    }
}

fn gpr(i: u32) -> Dst {
    RegRef::new(RegFile::GPR, i, 1).into()
}

fn ffma(dst: u32) -> Op {
    Op::FFma(Box::new(OpFFma {
        dst: gpr(dst),
        srcs: [Src::ZERO, Src::ZERO, Src::ZERO],
        saturate: false,
        rnd_mode: FRndMode::NearestEven,
        ftz: false,
        dnz: false,
    }))
}

fn mufu(op: MuFuOp) -> Op {
    Op::MuFu(Box::new(OpMuFu {
        dst: gpr(2),
        op,
        src: Src::ZERO,
        op_type: FloatType::F32,
    }))
}

fn ldc() -> Op {
    Op::Ldc(Box::new(OpLdc {
        dst: gpr(2),
        cb: SrcRef::CBuf(CBufRef {
            buf: CBuf::Binding(1),
            offset: 0,
        })
        .into(),
        offset: Src::ZERO,
        mode: LdcMode::Indexed,
        mem_type: MemType::B32,
    }))
}

/// A fixed-latency GPR write read by MUFU issues 2 cycles before the read,
/// by LDC 4 and by FFMA 6; an XMAD write keeps 6 for every reader, and MUFU's
/// own result its estimate
#[test]
fn a_variable_latency_reader_collects_its_operand_after_issue() {
    let sm = ShaderModel50::new(53);
    let w = ffma(1);
    assert_eq!(sm.raw_latency(&w, 0, &mufu(MuFuOp::Rcp), 0), 2);
    assert_eq!(sm.raw_latency(&w, 0, &ldc(), 0), 4);
    assert_eq!(sm.raw_latency(&w, 0, &ffma(3), 0), 6);
    let xmad = Op::Xmad(Box::new(OpXmad {
        dst: gpr(1),
        srcs: [Src::ZERO, Src::ZERO, Src::ZERO],
        hi: [false; 2],
        psl: false,
        mrg: false,
        cbcc: false,
    }));
    assert_eq!(sm.raw_latency(&xmad, 0, &mufu(MuFuOp::Rcp), 0), 6);
    assert_eq!(sm.raw_latency(&xmad, 0, &ldc(), 0), 6);
    let m = mufu(MuFuOp::Rcp);
    assert_eq!(
        sm.raw_latency(&m, 0, &mufu(MuFuOp::Rsq), 0),
        instr_latency(53, &m, 0)
    );
}

#[test]
fn ffma32i_encodes_tied_dst_and_full_imm32() {
    let imm = 0x3f80_0001_u32;
    let w = encode(OpFFma {
        dst: gpr(5),
        srcs: [
            Src::from(RegRef::new(RegFile::GPR, 2, 1)).fneg(),
            Src::from(imm),
            Src::from(RegRef::new(RegFile::GPR, 5, 1)).fneg(),
        ],
        saturate: true,
        rnd_mode: FRndMode::NearestEven,
        ftz: true,
        dnz: false,
    });
    assert_eq!(bits(w, 58, 6), 0b000011); // 0x0c00
    assert_eq!(bits(w, 0, 8), 5);
    assert_eq!(bits(w, 8, 8), 2);
    assert_eq!(bits(w, 20, 32), u64::from(imm));
    assert_eq!(bits(w, 52, 1), 0); // cc
    assert_eq!(bits(w, 53, 2), 1); // ftz
    assert_eq!(bits(w, 55, 1), 1); // sat
    assert_eq!(bits(w, 56, 1), 1); // neg_a
    assert_eq!(bits(w, 57, 1), 1); // neg_c
}

#[test]
fn opt_sm50_ffma32i_folds_dead_mov32i_and_keeps_live_mov32i() {
    use compiler::cfg::CFGBuilder;
    use rustc_hash::FxBuildHasher;

    let sm = ShaderModelInfo::new(53, 64);
    let r = |idx| RegRef::new(RegFile::GPR, idx, 1);
    let imm = 0x3f80_0001_u32;

    let mut cfg = CFGBuilder::<_, _, FxBuildHasher>::new();
    let mut labels = LabelAllocator::new();
    let b1_lbl = labels.alloc();
    cfg.add_node(
        0,
        BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                // Dead r10 after FFMA -> folds into FFMA32I and removes MOV32I
                Instr::new(OpMov {
                    dst: Dst::Reg(r(10)),
                    src: imm.into(),
                    quad_lanes: 0xf,
                }),
                Instr::new(OpFFma {
                    dst: Dst::Reg(r(4)),
                    srcs: [r(2).into(), r(10).into(), r(4).into()],
                    saturate: false,
                    rnd_mode: FRndMode::NearestEven,
                    ftz: false,
                    dnz: false,
                }),
                // r11 is read in successor block -> must NOT delete MOV32I
                Instr::new(OpMov {
                    dst: Dst::Reg(r(11)),
                    src: imm.into(),
                    quad_lanes: 0xf,
                }),
                Instr::new(OpFFma {
                    dst: Dst::Reg(r(5)),
                    srcs: [r(11).into(), r(3).into(), r(5).into()],
                    saturate: false,
                    rnd_mode: FRndMode::NearestEven,
                    ftz: false,
                    dnz: false,
                }),
                Instr::new(OpBra {
                    target: b1_lbl,
                    cond: SrcRef::True.into(),
                }),
            ],
        },
    );
    cfg.add_node(
        1,
        BasicBlock {
            label: b1_lbl,
            uniform: true,
            instrs: vec![
                Instr::new(OpFAdd {
                    dst: Dst::Reg(r(0)),
                    srcs: [r(11).into(), r(4).into()],
                    saturate: false,
                    rnd_mode: FRndMode::NearestEven,
                    ftz: false,
                }),
                Instr::new(OpExit {}),
            ],
        },
    );
    cfg.add_edge(0, 1);

    let mut shader = Shader {
        sm: &sm,
        info: ShaderInfo {
            max_warps_per_sm: 64,
            num_gprs: 16,
            num_control_barriers: 0,
            num_instrs: 0,
            num_static_cycles: 0,
            num_spills_to_mem: 0,
            num_fills_from_mem: 0,
            num_spills_to_reg: 0,
            num_fills_from_reg: 0,
            slm_size: 0,
            max_crs_depth: 0,
            uses_global_mem: false,
            writes_global_mem: false,
            uses_fp64: false,
            stage: ShaderStageInfo::Compute(ComputeShaderInfo {
                local_size: [32, 1, 1],
                smem_size: 0,
            }),
            io: ShaderIoInfo::None,
        },
        functions: vec![Function {
            ssa_alloc: SSAValueAllocator::new(),
            phi_alloc: PhiAllocator::new(),
            blocks: cfg.as_cfg(true),
        }],
    };

    assert_eq!(shader.opt_sm50_ffma32i(), 1);
    let b0 = &shader.functions[0].blocks[0].instrs;
    assert_eq!(b0.len(), 4);
    assert!(matches!(
        &b0[0].op,
        Op::FFma(f) if f.srcs[1].src_ref == SrcRef::Imm32(imm)
    ));
    assert!(matches!(
        &b0[1].op,
        Op::Mov(m) if matches!(m.dst, Dst::Reg(reg) if reg == r(11))
    ));
}

#[test]
fn sm53_half_imm10_legalize_and_encode() {
    let mut alloc = SSAValueAllocator::new();
    let x = alloc.alloc(RegFile::GPR);
    let c = alloc.alloc(RegFile::GPR);
    let d = alloc.alloc(RegFile::GPR);
    // 1.0h = 0x3c00, -0.5h = 0xb800 (both have low 6 bits zero -> imm10)
    let imm10_val: u32 = 0xb800_3c00;
    // 0x3c01 has bit 0 set -> not imm10, must be copied to GPR
    let non_imm10_val: u32 = 0x3c00_3c01;

    let add_imm = legalized(
        OpHAdd2 {
            dst: d.into(),
            srcs: [imm10_val.into(), x.into()],
            saturate: true,
            ftz: false,
            f32: false,
            a_f32: false,
        },
        &mut alloc,
    );
    assert!(matches!(
        add_imm.srcs[1].src_ref,
        SrcRef::Imm32(v) if v == imm10_val
    ));

    let add_non_imm = legalized(
        OpHAdd2 {
            dst: d.into(),
            srcs: [x.into(), non_imm10_val.into()],
            saturate: false,
            ftz: false,
            f32: false,
            a_f32: false,
        },
        &mut alloc,
    );
    assert!(add_non_imm.srcs[1].as_ssa().is_some());

    let r = |idx| RegRef::new(RegFile::GPR, idx, 1);
    let w_add = encode(OpHAdd2 {
        dst: gpr(3),
        srcs: [r(1).into(), imm10_val.into()],
        saturate: true,
        ftz: true,
        f32: false,
        a_f32: false,
    });
    assert_eq!(bits(w_add, 48, 16) & 0xfe80, 0x7a00);
    assert_eq!(bits(w_add, 20, 9), 0x3c00 >> 6);
    assert_eq!(bits(w_add, 29, 1), 0);
    assert_eq!(bits(w_add, 30, 9), (0xb800 >> 6) & 0x1ff);
    assert_eq!(bits(w_add, 56, 1), 1);
    assert_eq!(bits(w_add, 39, 1), 1); // ftz
    assert_eq!(bits(w_add, 52, 1), 1); // sat

    let w_mul = encode(OpHMul2 {
        dst: gpr(3),
        srcs: [r(1).into(), imm10_val.into()],
        saturate: false,
        ftz: true,
        dnz: false,
    });
    assert_eq!(bits(w_mul, 48, 16) & 0xfe80, 0x7800);
    assert_eq!(bits(w_mul, 39, 2), 1); // ftz

    let w_mul_neg = encode(OpHMul2 {
        dst: gpr(3),
        srcs: [Src::from(r(1)).fabs().fneg(), imm10_val.into()],
        saturate: false,
        ftz: false,
        dnz: false,
    });
    assert_eq!(bits(w_mul_neg, 48, 16) & 0xfe80, 0x7800);
    assert_eq!(bits(w_mul_neg, 43, 1), 0); // fneg folded into immediate signs
    assert_eq!(bits(w_mul_neg, 44, 1), 1); // fabs
    assert_eq!(bits(w_mul_neg, 29, 1), 1); // lo sign flipped (0 -> 1)
    assert_eq!(bits(w_mul_neg, 56, 1), 0); // hi sign flipped (1 -> 0)

    let fma_imm = legalized(
        OpHFma2 {
            dst: d.into(),
            srcs: [imm10_val.into(), x.into(), c.into()],
            saturate: false,
            ftz: false,
            dnz: false,
            f32: false,
        },
        &mut alloc,
    );
    assert!(matches!(
        fma_imm.srcs[1].src_ref,
        SrcRef::Imm32(v) if v == imm10_val
    ));

    let w_fma = encode(OpHFma2 {
        dst: gpr(3),
        srcs: [r(1).into(), imm10_val.into(), Src::from(r(2)).fneg()],
        saturate: true,
        ftz: false,
        dnz: true,
        f32: false,
    });
    assert_eq!(bits(w_fma, 48, 16) & 0xf880, 0x7000);
    assert_eq!(bits(w_fma, 39, 8), 2); // c
    assert_eq!(bits(w_fma, 51, 1), 1); // neg_c
    assert_eq!(bits(w_fma, 52, 1), 1); // sat
    assert_eq!(bits(w_fma, 57, 2), 2); // dnz/fmz
}
