// Copyright © 2026 Bruno St John
// SPDX-License-Identifier: MIT

//! SM53's HSETP2: two half compares into two predicates. Field layout from
//! Ryujinx's InstDecoders.cs (InstHsetp2R; MIT): the second destination
//! predicate 0..3, the first 3..6, ftz 6, A 8..16, B 20..28, B's swizzle
//! 28..30, |B| 30, -B 31, the comparison 35..39 (FSETP's codes), the
//! accumulator 39..42 and its inversion 42, -A 43, |A| 44, the combining
//! operation 45..47, A's swizzle 47..49, .H_AND 49.

use super::*;

impl SM50Op for OpHSet2 {
    fn legalize(&mut self, b: &mut LegalizeBuilder) {
        use RegFile::GPR;
        let [src0, src1] = &mut self.srcs;
        if swap_srcs_if_not_reg(src0, src1, GPR)
            || (sm53_half_imm10(src0).is_some()
                && sm53_half_imm10(src1).is_none())
        {
            if sm53_half_imm10(src0).is_some()
                && sm53_half_imm10(src1).is_none()
            {
                std::mem::swap(src0, src1);
            }
            self.cmp_op = self.cmp_op.flip();
        }
        b.copy_alu_src_if_not_reg(src0, GPR, SrcType::F16v2);
        if sm53_half_imm10(src1).is_none() {
            b.copy_alu_src_if_not_reg(src1, GPR, SrcType::F16v2);
        }
    }

    fn encode(&self, e: &mut SM50Encoder<'_>) {
        assert!(e.sm.sm() >= 53);
        let [a, b] = &self.srcs;
        if let Some((lo, hi)) = sm53_half_imm10(b) {
            e.set_opcode(0x7c00);
            e.set_dst(&self.dst);
            e.set_reg_src_ref(8..16, &a.src_ref);
            e.set_sm53_half_imm10(lo, hi);
            e.set_pred_src(39..42, 42, &self.accum);
            e.set_bit(43, a.src_mod.has_fneg());
            e.set_bit(44, a.src_mod.has_fabs());
            e.set_pred_set_op(45..47, self.set_op);
            e.set_field(47..49, sm53_half_swizzle(a));
            e.set_float_cmp_op(49..53, self.cmp_op);
            e.set_bit(53, false); // bf=0: 0xffff/0x0000 mask per half lane
            e.set_bit(54, self.ftz);
            return;
        }
        e.set_opcode(0x5d18);
        e.set_dst(&self.dst);
        e.set_reg_src_ref(8..16, &a.src_ref);
        e.set_reg_src_ref(20..28, &b.src_ref);
        e.set_field(28..30, sm53_half_swizzle(b));
        e.set_bit(30, b.src_mod.has_fabs());
        e.set_bit(31, b.src_mod.has_fneg());
        e.set_float_cmp_op(35..39, self.cmp_op);
        e.set_pred_src(39..42, 42, &self.accum);
        e.set_bit(43, a.src_mod.has_fneg());
        e.set_bit(44, a.src_mod.has_fabs());
        e.set_pred_set_op(45..47, self.set_op);
        e.set_field(47..49, sm53_half_swizzle(a));
        e.set_bit(49, false); // bf=0: 0xffff/0x0000 mask per half lane
        e.set_bit(50, self.ftz);
    }
}

impl SM50Op for OpHSetP2 {
    fn legalize(&mut self, b: &mut LegalizeBuilder) {
        use RegFile::GPR;
        let [src0, src1] = &mut self.srcs;
        if swap_srcs_if_not_reg(src0, src1, GPR) {
            self.cmp_op = self.cmp_op.flip();
        }
        b.copy_alu_src_if_not_reg(src0, GPR, SrcType::F16v2);
        b.copy_alu_src_if_not_reg(src1, GPR, SrcType::F16v2);
    }

    fn encode(&self, e: &mut SM50Encoder<'_>) {
        assert!(e.sm.sm() >= 53);
        let [a, b] = &self.srcs;
        e.set_opcode(0x5d20);
        e.set_pred_dst(3..6, &self.dsts[0]);
        e.set_pred_dst(0..3, &self.dsts[1]);
        e.set_bit(6, self.ftz);
        e.set_reg_src_ref(8..16, &a.src_ref);
        e.set_reg_src_ref(20..28, &b.src_ref);
        e.set_field(28..30, sm53_half_swizzle(b));
        e.set_bit(30, b.src_mod.has_fabs());
        e.set_bit(31, b.src_mod.has_fneg());
        e.set_float_cmp_op(35..39, self.cmp_op);
        e.set_pred_src(39..42, 42, &self.accum);
        e.set_bit(43, a.src_mod.has_fneg());
        e.set_bit(44, a.src_mod.has_fabs());
        e.set_pred_set_op(45..47, self.set_op);
        e.set_field(47..49, sm53_half_swizzle(a));
        e.set_bit(49, self.horizontal);
    }
}

#[cfg(test)]
mod sm53_hsetp2_tests {
    use super::*;

    fn bits(w: u64, at: u32, n: u32) -> u64 {
        (w >> at) & ((1 << n) - 1)
    }

    #[test]
    fn fields() {
        let reg = |i| RegRef::new(RegFile::GPR, i, 1);
        let src = |i, m, s| Src {
            src_ref: SrcRef::Reg(reg(i)),
            src_mod: m,
            src_swizzle: s,
        };
        let op = OpHSetP2 {
            dsts: [RegRef::new(RegFile::Pred, 2, 1).into(), Dst::None],
            set_op: PredSetOp::And,
            cmp_op: FloatCmpOp::OrdLt,
            srcs: [
                src(1, SrcMod::FNeg, SrcSwizzle::Yy),
                src(4, SrcMod::FAbs, SrcSwizzle::Xx),
            ],
            accum: SrcRef::True.into(),
            ftz: false,
            horizontal: false,
        };
        let sm = ShaderModel50::new(53);
        let labels = FxHashMap::default();
        let (mut ip, mut sched) = (0, [0_u32; 2]);
        let w = encode_instr(
            0,
            Some(&Instr::new(op)),
            &sm,
            &labels,
            &mut ip,
            &mut sched,
        );
        let w = u64::from(w[0]) | (u64::from(w[1]) << 32);
        // maxwell.inc: HSETP2 (reg) "0101 1101 0010 0---"
        assert_eq!(bits(w, 51, 13), 0b0101_1101_0010_0);
        assert_eq!((bits(w, 3, 3), bits(w, 0, 3)), (2, 7));
        assert_eq!((bits(w, 8, 8), bits(w, 20, 8)), (1, 4));
        assert_eq!((bits(w, 47, 2), bits(w, 28, 2)), (3, 2)); // H1H1, H0H0
        assert_eq!((bits(w, 43, 1), bits(w, 44, 1)), (1, 0));
        assert_eq!((bits(w, 30, 1), bits(w, 31, 1)), (1, 0));
        assert_eq!((bits(w, 35, 4), bits(w, 39, 3), bits(w, 45, 2)), (1, 7, 0));
    }
    /// HSETP2's predicate is read 13 cycles after it, as FSETP's
    #[test]
    fn hsetp2_s_predicate_takes_every_compare_s_latency() {
        let hsetp2 = Op::HSetP2(Box::new(OpHSetP2 {
            dsts: [RegRef::new(RegFile::Pred, 1, 1).into(), Dst::None],
            set_op: PredSetOp::And,
            cmp_op: FloatCmpOp::OrdLt,
            srcs: [Src::ZERO, Src::ZERO],
            accum: SrcRef::True.into(),
            ftz: false,
            horizontal: false,
        }));
        assert_eq!(instr_latency(53, &hsetp2, 0), 13);
    }

    #[test]
    fn hset2_reg_and_imm10_fields() {
        let reg = |i| RegRef::new(RegFile::GPR, i, 1);
        let src = |i, m, s| Src {
            src_ref: SrcRef::Reg(reg(i)),
            src_mod: m,
            src_swizzle: s,
        };
        let sm = ShaderModel50::new(53);
        let labels = FxHashMap::default();
        let (mut ip, mut sched) = (0, [0_u32; 2]);

        let op_reg = OpHSet2 {
            dst: reg(3).into(),
            set_op: PredSetOp::And,
            cmp_op: FloatCmpOp::OrdGt,
            srcs: [
                src(1, SrcMod::FNeg, SrcSwizzle::Yy),
                src(4, SrcMod::FAbs, SrcSwizzle::Xx),
            ],
            accum: SrcRef::True.into(),
            ftz: true,
        };
        let w = encode_instr(
            0,
            Some(&Instr::new(op_reg)),
            &sm,
            &labels,
            &mut ip,
            &mut sched,
        );
        let w = u64::from(w[0]) | (u64::from(w[1]) << 32);
        assert_eq!(bits(w, 51, 13), 0b0101_1101_0001_1); // HSET2_reg 0x5d18
        assert_eq!((bits(w, 0, 8), bits(w, 8, 8), bits(w, 20, 8)), (3, 1, 4));
        assert_eq!((bits(w, 47, 2), bits(w, 28, 2)), (3, 2));
        assert_eq!((bits(w, 43, 1), bits(w, 44, 1)), (1, 0));
        assert_eq!((bits(w, 30, 1), bits(w, 31, 1)), (1, 0));
        assert_eq!((bits(w, 35, 4), bits(w, 49, 1), bits(w, 50, 1)), (4, 0, 1));

        // HSET2_imm: comparing against {1.0h, -0.5h} = 0xb800_3c00
        let op_imm = OpHSet2 {
            dst: reg(6).into(),
            set_op: PredSetOp::And,
            cmp_op: FloatCmpOp::OrdLt,
            srcs: [reg(2).into(), 0xb800_3c00_u32.into()],
            accum: SrcRef::True.into(),
            ftz: false,
        };
        let wi = encode_instr(
            0,
            Some(&Instr::new(op_imm)),
            &sm,
            &labels,
            &mut ip,
            &mut sched,
        );
        let wi = u64::from(wi[0]) | (u64::from(wi[1]) << 32);
        assert_eq!(bits(wi, 48, 16) & 0xfe80, 0x7c00);
        assert_eq!((bits(wi, 0, 8), bits(wi, 8, 8)), (6, 2));
        assert_eq!(bits(wi, 20, 9), 0x3c00 >> 6);
        assert_eq!(bits(wi, 29, 1), 0);
        assert_eq!(bits(wi, 30, 9), (0xb800 >> 6) & 0x1ff);
        assert_eq!(bits(wi, 56, 1), 1);
        assert_eq!((bits(wi, 49, 4), bits(wi, 53, 1), bits(wi, 54, 1)), (1, 0, 0));
    }
}
