// Copyright © 2026 Bruno St John
// SPDX-License-Identifier: MIT

//! SM50 code layout: a block runs on into the scheduling group its
//! predecessor ends in, and a branch-class instruction stalls in place of a
//! NOP behind it.

use super::*;
use compiler::cfg::CFGBuilder;
use rustc_hash::FxBuildHasher;

fn shader(sm: &ShaderModelInfo, blocks: Vec<BasicBlock>) -> Shader<'_> {
    let mut cfg = CFGBuilder::<_, _, FxBuildHasher>::new();
    let n = blocks.len();
    for (i, b) in blocks.into_iter().enumerate() {
        cfg.add_node(i, b);
    }
    for i in 1..n {
        cfg.add_edge(i - 1, i);
    }
    Shader {
        sm,
        info: ShaderInfo {
            max_warps_per_sm: 0,
            num_gprs: 0,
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
            blocks: cfg.as_cfg(false),
        }],
    }
}

fn word(code: &[u32], byte: usize) -> u64 {
    u64::from(code[byte / 4]) | (u64::from(code[byte / 4 + 1]) << 32)
}

fn stall(code: &[u32], byte: usize) -> u64 {
    let slot = (byte % 32) / 8 - 1;
    (word(code, byte / 32 * 32) >> (21 * slot)) & 0xf
}

/// A BRA ending one block and the EXIT that is the next block: one group,
/// the EXIT its second instruction and the BRA's target
#[test]
fn a_block_starts_in_the_group_its_predecessor_ends_in() {
    let sm_info = ShaderModelInfo::new(53, 64);
    let mut labels = LabelAllocator::new();
    let (first, second) = (labels.alloc(), labels.alloc());
    let bra = Instr::new(OpBra {
        target: second,
        cond: SrcRef::True.into(),
    });
    let mut s = shader(
        &sm_info,
        vec![
            BasicBlock {
                label: first,
                uniform: true,
                instrs: vec![bra],
            },
            BasicBlock {
                label: second,
                uniform: true,
                instrs: vec![Instr::new(OpExit {})],
            },
        ],
    );
    s.calc_instr_deps();
    let code = encode_sm50_shader(&ShaderModel50::new(53), &s);

    assert_eq!(code.len(), 8);
    let (bra, exit) = (word(&code, 0x08), word(&code, 0x10));
    assert_eq!(bra >> 48, 0xe240);
    assert_eq!((bra >> 20) & 0xff_ffff, 0, "the branch lands on 0x10");
    assert_eq!(exit >> 48, 0xe300);
    assert_eq!((stall(&code, 0x08), stall(&code, 0x10)), (5, 15));
}

#[test]
fn no_instruction_address_is_a_scheduling_word() {
    for n in 0..96 {
        let step = if n % 3 == 2 { 16 } else { 8 };
        assert_ne!(instr_address(n) % 32, 0);
        assert_eq!(instr_address(n + 1) - instr_address(n), step);
    }
}

fn reg(i: u32, comps: u8) -> RegRef {
    RegRef::new(RegFile::GPR, i, comps)
}

fn fadd(dst: u32, a: u32, b: u32) -> Instr {
    Instr::new(OpFAdd {
        dst: reg(dst, 1).into(),
        srcs: [reg(a, 1).into(), reg(b, 1).into()],
        saturate: false,
        rnd_mode: FRndMode::NearestEven,
        ftz: false,
    })
}

fn ldg_instr(dst: u32, addr: u32) -> Instr {
    Instr::new(OpLd {
        dst: reg(dst, 1).into(),
        addr: reg(addr, 2).into(),
        uniform_addr: SrcRef::Zero.into(),
        pred: SrcRef::True.into(),
        offset: 0,
        stride: OffsetStride::X1,
        access: MemAccess {
            mem_type: MemType::B32,
            space: MemSpace::Global(MemAddrType::A64),
            order: MemOrder::Strong(MemScope::GPU),
            eviction_priority: MemEvictionPriority::Normal,
        },
    })
}

#[test]
fn sm53_dual_issue_pairs_independent_pipes_and_respects_hazards_and_boundaries() {
    let sm_info = ShaderModelInfo::new(53, 64);
    let mut labels = LabelAllocator::new();

    // Valid pair at slot 0: FADD (r10=bank2, r11=bank3) + LDG (r12..13=bank0..1).
    let mut s = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![fadd(0, 10, 11), ldg_instr(1, 12), Instr::new(OpExit {})],
        }],
    );
    s.calc_instr_deps();
    let instrs = &s.functions[0].blocks[0].instrs;
    assert_eq!(instrs[0].deps.delay, 0);
    assert!(instrs[0].deps.yld);
    assert!(instrs[1].deps.delay >= 1);
    let code = encode_sm50_shader(&ShaderModel50::new(53), &s);
    assert_eq!(word(&code, 0) & 0x1f, 0x10);

    // RAW dependency must NOT dual-issue: FADD writes r12, LDG reads r12..13.
    let mut s_raw = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![fadd(12, 10, 11), ldg_instr(1, 12), Instr::new(OpExit {})],
        }],
    );
    s_raw.calc_instr_deps();
    assert!(s_raw.functions[0].blocks[0].instrs[0].deps.delay >= 1);

    // Register bank conflict must NOT dual-issue: FADD reads r8 (bank0), LDG reads r12 (bank0).
    let mut s_bank = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![fadd(0, 8, 11), ldg_instr(1, 12), Instr::new(OpExit {})],
        }],
    );
    s_bank.calc_instr_deps();
    assert!(s_bank.functions[0].blocks[0].instrs[0].deps.delay >= 1);

    // Slot 2 boundary must NOT dual-issue across scheduling word: pad slots 0 and 1 with
    // same-pipe FADDs so FADD at slot 2 cannot pair with LDG at slot 3 (next bundle slot 0).
    let mut s_slot2 = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                fadd(2, 14, 15),
                fadd(3, 14, 15),
                fadd(0, 10, 11),
                ldg_instr(1, 12),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s_slot2.calc_instr_deps();
    assert!(
        s_slot2.functions[0].blocks[0].instrs[2].deps.delay >= 1,
        "slot 2 must never dual-issue across control-word boundary"
    );
}

#[test]
fn sm53_dual_issue_rejects_rro_and_variable_latency_int_ops() {
    let sm_info = ShaderModelInfo::new(53, 64);
    let mut labels = LabelAllocator::new();

    let hsetp2 = || {
        Instr::new(OpHSetP2 {
            dsts: [RegRef::new(RegFile::Pred, 1, 1).into(), Dst::None],
            set_op: PredSetOp::And,
            cmp_op: FloatCmpOp::OrdLt,
            srcs: [Src::ZERO, reg(3, 1).into()],
            accum: SrcRef::True.into(),
            ftz: false,
            horizontal: false,
        })
    };
    let rro = |dst, src| {
        Instr::new(OpRro {
            dst: reg(dst, 1).into(),
            op: RroOp::Exp2,
            src: reg(src, 1).into(),
        })
    };
    let mov32i = |dst| {
        Instr::new(OpMov {
            dst: reg(dst, 1).into(),
            src: Src::from(0x3f80_0000_u32),
            quad_lanes: 0xf,
        })
    };
    let mufu = |dst, src| {
        Instr::new(OpMuFu {
            dst: reg(dst, 1).into(),
            op: MuFuOp::Exp2,
            src: reg(src, 1).into(),
            op_type: FloatType::F32,
        })
    };
    let f2f = |dst, src| {
        Instr::new(OpF2F {
            dst: reg(dst, 1).into(),
            src: reg(src, 1).into(),
            src_type: FloatType::F16,
            dst_type: FloatType::F32,
            rnd_mode: FRndMode::NearestEven,
            integer_rnd: false,
            ftz: false,
        })
    };
    let popc = |dst, src| {
        Instr::new(OpPopC {
            dst: reg(dst, 1).into(),
            src: reg(src, 1).into(),
        })
    };
    let flo = |dst, src| {
        Instr::new(OpFlo {
            dst: reg(dst, 1).into(),
            src: reg(src, 1).into(),
            signed: false,
            return_shift_amount: false,
        })
    };
    let imul = |dst, a, b| {
        Instr::new(OpIMul {
            dst: reg(dst, 1).into(),
            srcs: [reg(a, 1).into(), reg(b, 1).into()],
            signed: [false, false],
            high: false,
        })
    };

    let forbidden = [
        ("HSETP2+RRO", vec![hsetp2(), rro(2, 10)]),
        ("RRO+MOV32I", vec![rro(2, 10), mov32i(4)]),
        ("RRO+FADD", vec![rro(2, 10), fadd(4, 11, 12)]),
        ("RRO+MUFU", vec![rro(2, 10), mufu(4, 11)]),
        ("POPC+F2F", vec![popc(2, 10), f2f(4, 11)]),
        ("FLO+F2F", vec![flo(2, 10), f2f(4, 11)]),
        ("IMUL+F2F", vec![imul(2, 10, 11), f2f(4, 12)]),
    ];
    for (name, mut pair) in forbidden {
        pair.push(Instr::new(OpExit {}));
        let mut s = shader(
            &sm_info,
            vec![BasicBlock {
                label: labels.alloc(),
                uniform: true,
                instrs: pair,
            }],
        );
        s.calc_instr_deps();
        assert!(
            s.functions[0].blocks[0].instrs[0].deps.delay >= 1,
            "{name} must not dual-issue on SM53"
        );
    }
}

#[test]
fn sm53_dual_issue_rejects_cbuf_alu_with_bound_texture() {
    let sm_info = ShaderModelInfo::new(53, 64);
    let mut labels = LabelAllocator::new();

    let fadd_cbuf = |dst, a| {
        Instr::new(OpFAdd {
            dst: reg(dst, 1).into(),
            srcs: [
                reg(a, 1).into(),
                SrcRef::CBuf(CBufRef {
                    buf: CBuf::Binding(2),
                    offset: 8,
                })
                .into(),
            ],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
        })
    };
    let texs_bound = || {
        Instr::new(OpTex {
            dsts: [reg(4, 1).into(), reg(5, 1).into()],
            fault: Dst::None,
            tex: TexRef::CBuf(TexCBufRef { idx: 1, offset: 48 }),
            srcs: [reg(2, 1).into(), reg(3, 1).into()],
            dim: TexDim::_2D,
            lod_mode: TexLodMode::Zero,
            deriv_mode: TexDerivMode::Auto,
            z_cmpr: false,
            offset_mode: TexOffsetMode::None,
            mem_eviction_priority: MemEvictionPriority::Normal,
            nodep: true,
            channel_mask: ChannelMask::new(0xf),
            scalar: true,
            f16: true,
        })
    };

    for (name, mut pair) in [
        ("FADD_cbuf+TEXS", vec![fadd_cbuf(6, 1), texs_bound()]),
        ("TEXS+FADD_cbuf", vec![texs_bound(), fadd_cbuf(6, 1)]),
    ] {
        pair.push(Instr::new(OpExit {}));
        let mut s = shader(
            &sm_info,
            vec![BasicBlock {
                label: labels.alloc(),
                uniform: true,
                instrs: pair,
            }],
        );
        s.calc_instr_deps();
        assert!(
            s.functions[0].blocks[0].instrs[0].deps.delay >= 1,
            "{name} must not dual-issue on SM53"
        );
    }

    let mut allowed = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![fadd(6, 8, 9), texs_bound(), Instr::new(OpExit {})],
        }],
    );
    allowed.calc_instr_deps();
    assert_eq!(
        allowed.functions[0].blocks[0].instrs[0].deps.delay, 0,
        "register-only FADD + bound TEXS with disjoint banks should still dual-issue"
    );
}

#[test]
fn sm53_operand_reuse_marks_matching_slots_and_respects_writes_and_stalls() {
    let sm_info = ShaderModelInfo::new(53, 64);
    let mut labels = LabelAllocator::new();
    let ffma = |dst, a, b, c| {
        Instr::new(OpFFma {
            dst: reg(dst, 1).into(),
            srcs: [reg(a, 1).into(), reg(b, 1).into(), reg(c, 1).into()],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            dnz: false,
        })
    };
    let ffma_cr = |dst, a, b_in_c| {
        Instr::new(OpFFma {
            dst: reg(dst, 1).into(),
            srcs: [
                reg(a, 1).into(),
                reg(b_in_c, 1).into(),
                SrcRef::CBuf(CBufRef {
                    buf: CBuf::Binding(2),
                    offset: 0,
                })
                .into(),
            ],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            dnz: false,
        })
    };

    // Back-to-back FFMAs reuse slot C (r11) and slot B (r10); a WAR/RAW stall
    // (> 2 cycles) on r11 invalidates reuse and avoids suppressing yield.
    let mut s = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                ffma(0, 4, 10, 11),
                ffma(1, 5, 10, 11),
                ffma(2, 6, 10, 11),
                ffma(11, 7, 10, 11),
                ffma(3, 8, 10, 11),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s.calc_instr_deps();
    let instrs = &s.functions[0].blocks[0].instrs;
    assert_eq!(instrs[0].deps.reuse_mask, 0b110);
    assert!(instrs[0].deps.yld);
    assert_eq!(instrs[1].deps.reuse_mask, 0b110);
    assert!(instrs[1].deps.yld);
    // instrs[2] -> instrs[3] has a 4-cycle WAR stall on r11; instrs[3] writes
    // r11 and stalls 6 cycles before instrs[4] -> neither marks reuse/no-yield.
    assert_eq!(instrs[2].deps.reuse_mask, 0);
    assert!(!instrs[2].deps.yld);
    assert_eq!(instrs[3].deps.reuse_mask, 0);
    assert!(!instrs[3].deps.yld);

    let code = encode_sm50_shader(&ShaderModel50::new(53), &s);
    assert_eq!((word(&code, 0) >> 17) & 0xf, 0b110);
    assert_eq!((word(&code, 0) >> 4) & 1, 1);

    // FFMA_cr encodes srcs[1] in hardware slot C (bits 39..47), so consecutive
    // FFMA_cr sharing srcs[1] = r9 must set bit 2 (0b100), not bit 1 (0b010).
    let mut s_cr = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                ffma_cr(0, 4, 9),
                ffma_cr(1, 5, 9),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s_cr.calc_instr_deps();
    assert_eq!(s_cr.functions[0].blocks[0].instrs[0].deps.reuse_mask, 0b100);
}

#[test]
fn sm53_operand_reuse_invalidates_non_gpr_slots_dual_issue_and_predicated_ops() {
    let sm_info = ShaderModelInfo::new(53, 64);
    let mut labels = LabelAllocator::new();

    let ffma = |dst, a, b, c| {
        Instr::new(OpFFma {
            dst: reg(dst, 1).into(),
            srcs: [reg(a, 1).into(), reg(b, 1).into(), reg(c, 1).into()],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            dnz: false,
        })
    };
    let ffma_imm20 = |dst, a, c| {
        Instr::new(OpFFma {
            dst: reg(dst, 1).into(),
            srcs: [reg(a, 1).into(), Src::from(0x4000_0000_u32), reg(c, 1).into()],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            dnz: false,
        })
    };
    let mufu = |dst, src| {
        Instr::new(OpMuFu {
            dst: reg(dst, 1).into(),
            op: MuFuOp::Rcp,
            src: reg(src, 1).into(),
            op_type: FloatType::F32,
        })
    };
    let mov_gpr = |dst, src| {
        Instr::new(OpMov {
            dst: reg(dst, 1).into(),
            src: reg(src, 1).into(),
            quad_lanes: 0xf,
        })
    };
    let iadd2_imm = |dst, a, imm: u32| {
        Instr::new(OpIAdd2 {
            dst: reg(dst, 1).into(),
            carry_out: Dst::None,
            srcs: [reg(a, 1).into(), Src::from(imm)],
        })
    };
    let mov32i = |dst, imm: u32| {
        Instr::new(OpMov {
            dst: reg(dst, 1).into(),
            src: Src::from(imm),
            quad_lanes: 0xf,
        })
    };

    // Dual-issue pair (FFMA + MUFU) must never set reuse on the dual-issued
    // FFMA or leak no-yield onto the scoreboarded MUFU.
    let mut s_dual = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                ffma_imm20(12, 8, 14),
                mufu(7, 8),
                ffma_imm20(11, 9, 14),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s_dual.calc_instr_deps();
    let di = &s_dual.functions[0].blocks[0].instrs;
    assert_eq!(di[0].deps.delay, 0);
    assert_eq!(di[0].deps.reuse_mask, 0);
    assert!(!di[1].deps.yld);

    // Intervening imm20 in slot B clobbers slot B reuse across MOVs.
    let mut s_imm = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                mov_gpr(7, 6),
                iadd2_imm(0, 19, 1),
                mov_gpr(31, 6),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s_imm.calc_instr_deps();
    let si = &s_imm.functions[0].blocks[0].instrs;
    assert_eq!(si[0].deps.reuse_mask, 0);
    assert!(!si[0].deps.yld);
    assert!(!si[1].deps.yld);

    // Intervening MOV32I occupies slots B and C and must invalidate both.
    let mut s_32i = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                ffma(0, 4, 10, 11),
                mov32i(2, 0x3f80_0000),
                ffma(1, 5, 10, 11),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s_32i.calc_instr_deps();
    let s32 = &s_32i.functions[0].blocks[0].instrs;
    assert_eq!(s32[0].deps.reuse_mask, 0);
    assert!(!s32[1].deps.yld);

    // Predicated instruction clears reuse spans.
    let mut pred_op = fadd(2, 12, 13);
    pred_op.pred = Pred {
        pred_ref: PredRef::Reg(RegRef::new(RegFile::Pred, 0, 1)),
        pred_inv: false,
    };
    let mut s_pred = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                ffma(0, 4, 10, 11),
                pred_op,
                ffma(1, 5, 10, 11),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s_pred.calc_instr_deps();
    let sp = &s_pred.functions[0].blocks[0].instrs;
    assert_eq!(sp[0].deps.reuse_mask, 0);
    assert!(!sp[1].deps.yld);
}

#[test]
fn sm53_dual_issue_rejects_barrier_wait_predicated_32i_and_unverified_mio_ops() {
    let sm_info = ShaderModelInfo::new(53, 64);
    let mut labels = LabelAllocator::new();

    let mufu = |dst, src| {
        Instr::new(OpMuFu {
            dst: reg(dst, 1).into(),
            op: MuFuOp::Rcp,
            src: reg(src, 1).into(),
            op_type: FloatType::F32,
        })
    };
    let f2f = |dst, src| {
        Instr::new(OpF2F {
            dst: reg(dst, 1).into(),
            src: reg(src, 1).into(),
            src_type: FloatType::F16,
            dst_type: FloatType::F32,
            rnd_mode: FRndMode::NearestEven,
            integer_rnd: false,
            ftz: false,
        })
    };
    let fmul32i = |dst, a| {
        Instr::new(OpFMul {
            dst: reg(dst, 1).into(),
            srcs: [reg(a, 1).into(), Src::from(0x3f80_0001_u32)],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            dnz: false,
        })
    };
    let ffma32i = |dst, a| {
        Instr::new(OpFFma {
            dst: reg(dst, 1).into(),
            srcs: [
                reg(a, 1).into(),
                Src::from(0x3f80_0001_u32),
                reg(dst, 1).into(),
            ],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            dnz: false,
        })
    };
    let ipa = |dst| {
        Instr::new(OpIpa {
            dst: reg(dst, 1).into(),
            addr: 0x80,
            freq: InterpFreq::Pass,
            loc: InterpLoc::Default,
            inv_w: Src::ZERO,
            offset: Src::ZERO,
        })
    };
    let txq_b = || {
        Instr::new(OpTxq {
            dsts: [reg(4, 1).into(), Dst::None],
            tex: TexRef::Bindless,
            src: reg(2, 1).into(),
            query: TexQuery::Dimension,
            nodep: true,
            channel_mask: ChannelMask::new(0x1),
        })
    };
    let tld_s = || {
        Instr::new(OpTld {
            dsts: [reg(4, 1).into(), reg(5, 1).into()],
            fault: Dst::None,
            tex: TexRef::Bindless,
            srcs: [reg(2, 1).into(), reg(3, 1).into()],
            dim: TexDim::_2D,
            is_ms: false,
            lod_mode: TexLodMode::Zero,
            offset_mode: TexOffsetMode::None,
            mem_eviction_priority: MemEvictionPriority::Normal,
            nodep: true,
            channel_mask: ChannelMask::new(0xf),
            scalar: true,
            f16: true,
        })
    };
    let shfl = |dst, src| {
        Instr::new(OpShfl {
            dst: reg(dst, 1).into(),
            in_bounds: Dst::None,
            src: reg(src, 1).into(),
            lane: Src::from(1_u32),
            c: Src::from(0x1f_u32),
            op: ShflOp::Bfly,
        })
    };
    let mut pred_fadd = fadd(6, 8, 9);
    pred_fadd.pred = Pred {
        pred_ref: PredRef::Reg(RegRef::new(RegFile::Pred, 0, 1)),
        pred_inv: false,
    };
    let mut pred_mufu = mufu(7, 10);
    pred_mufu.pred = Pred {
        pred_ref: PredRef::Reg(RegRef::new(RegFile::Pred, 0, 1)),
        pred_inv: false,
    };

    let forbidden = [
        ("IPA+FADD", vec![ipa(4), fadd(6, 8, 9)]),
        ("TXQ_b+FADD", vec![txq_b(), fadd(6, 8, 9)]),
        ("TLD+FADD", vec![tld_s(), fadd(6, 8, 9)]),
        ("SHFL+FADD", vec![shfl(4, 1), fadd(6, 8, 9)]),
        ("FMUL32I+F2F", vec![fmul32i(6, 8), f2f(7, 9)]),
        ("FFMA32I+F2F", vec![ffma32i(6, 8), f2f(7, 9)]),
        ("pred_FADD+MUFU", vec![pred_fadd, mufu(7, 10)]),
        ("FADD+pred_MUFU", vec![fadd(6, 8, 9), pred_mufu]),
    ];
    for (name, mut pair) in forbidden {
        pair.push(Instr::new(OpExit {}));
        let mut s = shader(
            &sm_info,
            vec![BasicBlock {
                label: labels.alloc(),
                uniform: true,
                instrs: pair,
            }],
        );
        s.calc_instr_deps();
        assert!(
            s.functions[0].blocks[0].instrs[0].deps.delay >= 1,
            "{name} must not dual-issue on SM53"
        );
    }

    // First instruction waiting on a scoreboard barrier must not dual-issue
    // with a following MIO op that can reuse the same barrier or piggyback on
    // the waited register.
    let mut s_wait = shader(
        &sm_info,
        vec![BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![
                f2f(10, 1),
                fadd(6, 10, 11),
                mufu(7, 12),
                Instr::new(OpExit {}),
            ],
        }],
    );
    s_wait.calc_instr_deps();
    let wi = &s_wait.functions[0].blocks[0].instrs;
    assert_ne!(wi[1].deps.wt_bar_mask, 0);
    assert!(
        wi[1].deps.delay >= 1,
        "barrier-waiting first op must not dual-issue with following MIO op"
    );
}
