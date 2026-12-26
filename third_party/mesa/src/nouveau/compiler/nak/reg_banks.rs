// Copyright © 2026 Bruno St John
// SPDX-License-Identifier: MIT

//! Register banks for SM50 register allocation. On GM20B an instruction
//! reading two source registers of one bank (register % 4) issues a cycle
//! later for each extra read from that bank, so RA chooses the free register
//! with the lowest loop-weighted conflict cost across all co-read partners.

use crate::ir::*;

use rustc_hash::FxHashMap;

pub const NUM_BANKS: u32 = 4;

pub fn bank(reg: u32) -> u32 {
    reg % NUM_BANKS
}

pub fn loop_depth_weight(loop_depth: usize) -> u64 {
    1_u64 << loop_depth.min(8)
}

fn reads_register_banks(op: &Op, sm: u8) -> bool {
    !op.is_virtual() && (op.has_fixed_latency(sm) || matches!(op, Op::Xmad(_)))
}

struct BankUse {
    block: usize,
    ip: usize,
    weight: u64,
    partners: Vec<SSAValue>,
}

/// For each GPR SSA component of a function, every instruction across all
/// blocks that co-reads it beside other GPR SSA components, weighted by
/// `1 << use_block.loop_depth`.
pub struct BankPartners {
    uses: FxHashMap<SSAValue, Vec<BankUse>>,
}

impl BankPartners {
    pub fn for_function(f: &Function, sm: u8) -> Option<BankPartners> {
        if sm >= 70 {
            return None;
        }
        let mut uses: FxHashMap<SSAValue, Vec<BankUse>> = Default::default();
        for (b_idx, b) in f.blocks.iter().enumerate() {
            let weight = loop_depth_weight(f.blocks.loop_depth(b_idx));
            for (ip, instr) in b.instrs.iter().enumerate() {
                if !reads_register_banks(&instr.op, sm) {
                    continue;
                }
                let mut read: Vec<SSAValue> = Vec::new();
                for src in instr.srcs() {
                    if let SrcRef::SSA(ssa) = &src.src_ref {
                        for &comp in ssa.iter() {
                            if comp.file() == RegFile::GPR
                                && !read.contains(&comp)
                            {
                                read.push(comp);
                            }
                        }
                    }
                }
                if read.len() < 2 {
                    continue;
                }
                for &ssa in &read {
                    let partners =
                        read.iter().copied().filter(|&o| o != ssa).collect();
                    uses.entry(ssa).or_default().push(BankUse {
                        block: b_idx,
                        ip,
                        weight,
                        partners,
                    });
                }
            }
        }
        Some(BankPartners { uses })
    }

    fn accumulate_costs(
        &self,
        ssa: SSAValue,
        cur_block: usize,
        cur_ip: usize,
        reg_of: &impl Fn(SSAValue) -> Option<u32>,
        costs: &mut [u64; NUM_BANKS as usize],
    ) {
        let Some(uses) = self.uses.get(&ssa) else {
            return;
        };
        for u in uses {
            if u.block == cur_block && u.ip <= cur_ip {
                continue;
            }
            for &p in &u.partners {
                if let Some(reg) = reg_of(p) {
                    costs[bank(reg) as usize] =
                        costs[bank(reg) as usize].saturating_add(u.weight);
                }
            }
        }
    }

    /// Loop-weighted conflict cost per register bank for `ssa` across all of
    /// its uses in other blocks and after `cur_ip` in `cur_block`.
    pub fn bank_costs(
        &self,
        ssa: SSAValue,
        cur_block: usize,
        cur_ip: usize,
        reg_of: impl Fn(SSAValue) -> Option<u32>,
    ) -> [u64; NUM_BANKS as usize] {
        let mut costs = [0_u64; NUM_BANKS as usize];
        self.accumulate_costs(ssa, cur_block, cur_ip, &reg_of, &mut costs);
        costs
    }

    /// Loop-weighted conflict cost per register bank aggregated over every
    /// SSA member of a phi web (including `live_out` cross-block uses).
    pub fn web_bank_costs(
        &self,
        members: &[SSAValue],
        cur_block: usize,
        cur_ip: usize,
        reg_of: impl Fn(SSAValue) -> Option<u32>,
    ) -> [u64; NUM_BANKS as usize] {
        let mut costs = [0_u64; NUM_BANKS as usize];
        for &m in members {
            self.accumulate_costs(m, cur_block, cur_ip, &reg_of, &mut costs);
        }
        costs
    }
}

/// Loop-weighted count of parallel-copy register moves left by RA.
pub fn weighted_parcopy_moves(s: &Shader<'_>) -> u64 {
    let mut moves = 0_u64;
    for f in &s.functions {
        for (b_idx, b) in f.blocks.iter().enumerate() {
            let weight = loop_depth_weight(f.blocks.loop_depth(b_idx));
            for i in &b.instrs {
                if let Op::ParCopy(pc) = &i.op {
                    let count = pc
                        .dsts_srcs
                        .iter()
                        .filter(|(d, src)| d.as_reg() != src.src_ref.as_reg())
                        .count() as u64;
                    moves = moves.saturating_add(count.saturating_mul(weight));
                }
            }
        }
    }
    moves
}

/// Loop-weighted extra register-file reads a program's ALU instructions pay
/// for reading one bank multiple times.
pub fn weighted_extra_reads(s: &Shader<'_>) -> u64 {
    let mut extra = 0_u64;
    for f in &s.functions {
        for (b_idx, b) in f.blocks.iter().enumerate() {
            let weight = loop_depth_weight(f.blocks.loop_depth(b_idx));
            for i in &b.instrs {
                if !reads_register_banks(&i.op, s.sm.sm()) {
                    continue;
                }
                let mut regs: Vec<u32> = Vec::new();
                for src in i.srcs() {
                    if let SrcRef::Reg(r) = &src.src_ref {
                        if r.file() == RegFile::GPR {
                            for c in 0..u32::from(r.comps()) {
                                let idx = r.base_idx() + c;
                                if !regs.contains(&idx) {
                                    regs.push(idx);
                                }
                            }
                        }
                    }
                }
                let mut per_bank = [0_u64; NUM_BANKS as usize];
                for r in regs {
                    per_bank[bank(r) as usize] += 1;
                }
                let block_extra: u64 =
                    per_bank.iter().map(|n| n.saturating_sub(1)).sum();
                extra = extra.saturating_add(block_extra.saturating_mul(weight));
            }
        }
    }
    extra
}

/// Max resident warps per SM on GM20B for a given GPR count (8-GPR granule,
/// 16384 registers per scheduler, 4 schedulers per SM, max 64 warps/SM).
pub fn gm20b_occupancy_warps(num_gprs: u8) -> u32 {
    let granule = u32::from(num_gprs).max(8).next_multiple_of(8);
    (16384 / (granule * 32)).min(16) * 4
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BankAllocMetrics {
    pub conflicts: u64,
    pub moves: u64,
    pub num_gprs: u8,
    pub spills_to_mem: u32,
    pub slm_size: u32,
}

/// Decides whether bank-aware RA beats first-fit RA on SM50/SM53.
/// Never regresses spills, SLM usage, or GM20B warp occupancy; on equal
/// occupancy/spills uses the true SM53 1:1 cycle trade-off (1 stall cycle per
/// extra same-bank read vs 1 issue cycle per extra ParCopy move).
pub fn should_keep_bank_alloc(
    bank: BankAllocMetrics,
    first_fit: BankAllocMetrics,
) -> bool {
    let bank_occ = gm20b_occupancy_warps(bank.num_gprs);
    let ff_occ = gm20b_occupancy_warps(first_fit.num_gprs);
    if bank.spills_to_mem > first_fit.spills_to_mem
        || bank.slm_size > first_fit.slm_size
        || bank_occ < ff_occ
    {
        return false;
    }
    if bank.spills_to_mem < first_fit.spills_to_mem
        || bank.slm_size < first_fit.slm_size
        || bank_occ > ff_occ
    {
        return true;
    }
    let bank_cost = bank.conflicts.saturating_add(bank.moves);
    let ff_cost = first_fit.conflicts.saturating_add(first_fit.moves);
    if bank_cost != ff_cost {
        bank_cost < ff_cost
    } else if bank.moves != first_fit.moves {
        bank.moves < first_fit.moves
    } else {
        bank.num_gprs <= first_fit.num_gprs
    }
}

#[cfg(test)]
mod reg_bank_tests {
    use super::*;
    use crate::ssa_value::SSAValueAllocator;
    use rustc_hash::FxBuildHasher;

    fn ffma_instr(a: SSAValue, b: SSAValue, c: SSAValue, d: SSAValue) -> Instr {
        Instr::new(OpFFma {
            dst: d.into(),
            srcs: [a.into(), b.into(), c.into()],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
            dnz: false,
        })
    }

    #[test]
    fn bank_costs_count_all_uses_multi_component_and_loop_depth() {
        let mut alloc = SSAValueAllocator::new();
        let a = alloc.alloc(RegFile::GPR);
        let b = alloc.alloc(RegFile::GPR);
        let c = alloc.alloc(RegFile::GPR);
        let d = alloc.alloc(RegFile::GPR);
        let vec_src = alloc.alloc_vec(RegFile::GPR, 2);
        let mut labels = LabelAllocator::new();

        // Five uses of `a` with `b` (exceeds old USES_CONSIDERED=3 cap) plus a
        // multi-component operand co-read with `a`.
        let mut instrs = Vec::new();
        for _ in 0..5 {
            instrs.push(ffma_instr(a, b, c, d));
        }
        instrs.push(Instr::new(OpFAdd {
            dst: d.into(),
            srcs: [a.into(), vec_src.clone().into()],
            saturate: false,
            rnd_mode: FRndMode::NearestEven,
            ftz: false,
        }));

        let mut cfg = compiler::cfg::CFGBuilder::<_, BasicBlock, FxBuildHasher>::new();
        cfg.add_node(0, BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs: vec![],
        });
        cfg.add_node(1, BasicBlock {
            label: labels.alloc(),
            uniform: true,
            instrs,
        });
        cfg.add_edge(0, 1);
        cfg.add_edge(1, 1);
        let f = Function {
            ssa_alloc: alloc,
            phi_alloc: PhiAllocator::new(),
            blocks: cfg.as_cfg(true),
        };
        let partners = BankPartners::for_function(&f, 53).unwrap();
        let reg_of = |ssa| {
            if ssa == b {
                Some(4) // bank 0
            } else if ssa == c {
                Some(5) // bank 1
            } else if ssa == vec_src[0] {
                Some(6) // bank 2
            } else if ssa == vec_src[1] {
                Some(7) // bank 3
            } else {
                None
            }
        };
        // In block 1 (loop_depth = 1, weight = 2), ip = 0 excludes instr 0, so
        // 4 FFMA uses * 2 = 8 for b and c, and 1 vec use * 2 = 2 for vec_src.
        assert_eq!(partners.bank_costs(a, 1, 0, reg_of), [8, 8, 2, 2]);
        // Cross-block from preheader (block 0): includes ALL 5 FFMA uses in
        // loop body (block 1, weight = 2) + 1 vec use = [10, 10, 2, 2].
        assert_eq!(partners.bank_costs(a, 0, 0, reg_of), [10, 10, 2, 2]);
        // Phi-web aggregation across an outer def and inner phi member.
        let outer = f.blocks[0].label;
        let _ = outer;
        let phi_member = b;
        assert_eq!(
            partners.web_bank_costs(&[a, phi_member], 0, 0, |ssa| {
                if ssa == c {
                    Some(5) // bank 1
                } else {
                    None
                }
            }),
            [0, 20, 0, 0]
        );
    }

    #[test]
    fn heuristic_uses_1_to_1_cycle_tradeoff_and_guards_occupancy_and_spills() {
        let m = |conflicts, moves, num_gprs, spills_to_mem, slm_size| {
            BankAllocMetrics {
                conflicts,
                moves,
                num_gprs,
                spills_to_mem,
                slm_size,
            }
        };

        assert_eq!(gm20b_occupancy_warps(16), 64);
        assert_eq!(gm20b_occupancy_warps(32), 64);
        assert_eq!(gm20b_occupancy_warps(33), 48);
        assert_eq!(gm20b_occupancy_warps(40), 48);
        assert_eq!(gm20b_occupancy_warps(48), 40);
        assert_eq!(gm20b_occupancy_warps(56), 36);
        assert_eq!(gm20b_occupancy_warps(64), 32);

        // Saving 2 conflicts for 1 extra move is a net 1-cycle win on SM53.
        assert!(should_keep_bank_alloc(m(0, 1, 24, 0, 0), m(2, 0, 24, 0, 0)));
        // Saving 1 conflict for 1 extra move breaks even with extra code: reject.
        assert!(!should_keep_bank_alloc(m(0, 1, 24, 0, 0), m(1, 0, 24, 0, 0)));
        // Equal conflicts and moves with same or lower GPR count keeps bank alloc.
        assert!(should_keep_bank_alloc(m(2, 0, 24, 0, 0), m(2, 0, 24, 0, 0)));
        // Crossing GM20B's 32 -> 40 GPR occupancy cliff (64 -> 48 warps/SM) rejects.
        assert!(!should_keep_bank_alloc(m(0, 0, 36, 0, 0), m(16, 0, 32, 0, 0)));
        // Staying within the same 8-GPR occupancy bucket (24 -> 28, both 64 warps/SM) keeps.
        assert!(should_keep_bank_alloc(m(0, 0, 28, 0, 0), m(4, 0, 24, 0, 0)));
        // Increasing spills or SLM rejects regardless of conflict savings.
        assert!(!should_keep_bank_alloc(m(0, 0, 32, 1, 0), m(16, 0, 32, 0, 0)));
        assert!(!should_keep_bank_alloc(m(0, 0, 32, 0, 16), m(16, 0, 32, 0, 0)));
    }

    #[test]
    fn assign_regs_eliminates_cross_block_preheader_and_phi_bank_conflicts() {
        let sm = ShaderModelInfo::new(53, 64);
        let mut alloc = SSAValueAllocator::new();
        let mut phis = PhiAllocator::new();
        let mut labels = LabelAllocator::new();
        let b0_lbl = labels.alloc();
        let b1_lbl = labels.alloc();
        let b2_lbl = labels.alloc();

        // Preheader defines 3 loop-invariant values (a, b, c) that are co-read
        // inside a hot loop with a phi accumulator (acc). Cross-block weighted
        // scoring must place a, b, c and the phi web on distinct GPR banks.
        let a = alloc.alloc(RegFile::GPR);
        let b = alloc.alloc(RegFile::GPR);
        let c = alloc.alloc(RegFile::GPR);
        let acc_init = alloc.alloc(RegFile::GPR);
        let acc_phi = alloc.alloc(RegFile::GPR);
        let acc_mid = alloc.alloc(RegFile::GPR);
        let acc_next = alloc.alloc(RegFile::GPR);
        let cond = alloc.alloc(RegFile::Pred);
        let phi_id = phis.alloc();

        let mut phi_srcs_pre = OpPhiSrcs::new();
        phi_srcs_pre.srcs.push(phi_id, acc_init.into());
        let mut phi_dsts = OpPhiDsts::new();
        phi_dsts.dsts.push(phi_id, acc_phi.into());
        let mut phi_srcs_back = OpPhiSrcs::new();
        phi_srcs_back.srcs.push(phi_id, acc_next.into());

        let mut cfg = compiler::cfg::CFGBuilder::<_, BasicBlock, FxBuildHasher>::new();
        cfg.add_node(0, BasicBlock {
            label: b0_lbl,
            uniform: true,
            instrs: vec![
                Instr::new(OpMov {
                    dst: a.into(),
                    src: 0x3f800000_u32.into(),
                    quad_lanes: 0xf,
                }),
                Instr::new(OpMov {
                    dst: b.into(),
                    src: 0x40000000_u32.into(),
                    quad_lanes: 0xf,
                }),
                Instr::new(OpMov {
                    dst: c.into(),
                    src: 0x40400000_u32.into(),
                    quad_lanes: 0xf,
                }),
                Instr::new(OpMov {
                    dst: acc_init.into(),
                    src: 0_u32.into(),
                    quad_lanes: 0xf,
                }),
                Instr::new(phi_srcs_pre),
                Instr::new(OpBra {
                    target: b1_lbl,
                    cond: SrcRef::True.into(),
                }),
            ],
        });
        cfg.add_node(1, BasicBlock {
            label: b1_lbl,
            uniform: true,
            instrs: vec![
                Instr::new(phi_dsts),
                ffma_instr(a, b, acc_phi, acc_mid),
                ffma_instr(b, c, acc_mid, acc_next),
                Instr::new(OpISetP {
                    dst: cond.into(),
                    set_op: PredSetOp::And,
                    cmp_op: IntCmpOp::Ne,
                    cmp_type: IntCmpType::U32,
                    ex: false,
                    srcs: [acc_next.into(), 0_u32.into()],
                    accum: SrcRef::True.into(),
                    low_cmp: SrcRef::True.into(),
                }),
                Instr::new(phi_srcs_back),
                Instr::new(OpBra {
                    target: b1_lbl,
                    cond: cond.into(),
                }),
            ],
        });
        cfg.add_node(2, BasicBlock {
            label: b2_lbl,
            uniform: true,
            instrs: vec![
                Instr::new(OpRegOut {
                    srcs: vec![acc_next.into()],
                }),
                Instr::new(OpExit {}),
            ],
        });
        cfg.add_edge(0, 1);
        cfg.add_edge(1, 1);
        cfg.add_edge(1, 2);

        let mut shader = Shader {
            sm: &sm,
            info: ShaderInfo {
                max_warps_per_sm: 64,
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
                ssa_alloc: alloc,
                phi_alloc: phis,
                blocks: cfg.as_cfg(true),
            }],
        };

        shader.assign_regs();
        let loop_block = &shader.functions[0].blocks[1];
        let mut loop_conflicts = 0_u32;
        for instr in &loop_block.instrs {
            if !matches!(instr.op, Op::FFma(_)) {
                continue;
            }
            let mut seen = [0_u32; 4];
            let mut regs = Vec::new();
            for src in instr.srcs() {
                if let SrcRef::Reg(r) = src.src_ref {
                    if r.file() == RegFile::GPR && r.base_idx() < 255 {
                        let idx = r.base_idx();
                        if !regs.contains(&idx) {
                            regs.push(idx);
                            let b = bank(idx) as usize;
                            seen[b] += 1;
                            if seen[b] > 1 {
                                loop_conflicts += 1;
                            }
                        }
                    }
                }
            }
        }
        assert_eq!(loop_conflicts, 0, "expected 0 bank conflicts in inner loop");
    }
}
