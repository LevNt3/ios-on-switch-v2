// Copyright © 2026 Bruno St John
// SPDX-License-Identifier: MIT

//! SM50 LDG's cache op (bits 46-47: 1 .CG, 3 .CV): an atomic load, the pixel
//! interlock's ticket wait (nak_nir.c), reads L2 alone; a coherent load keeps
//! .CV.

use super::*;

fn bits(w: u64, at: u32, n: u32) -> u64 {
    (w >> at) & ((1 << n) - 1)
}

fn ldg(order: MemOrder, eviction_priority: MemEvictionPriority) -> u64 {
    let sm = ShaderModel50::new(53);
    let labels = FxHashMap::default();
    let (mut ip, mut sched) = (0, [0_u32; 2]);
    let i = Instr::new(OpLd {
        dst: RegRef::new(RegFile::GPR, 2, 1).into(),
        addr: RegRef::new(RegFile::GPR, 4, 2).into(),
        uniform_addr: SrcRef::Zero.into(),
        pred: SrcRef::True.into(),
        offset: 0,
        stride: OffsetStride::X1,
        access: MemAccess {
            mem_type: MemType::B32,
            space: MemSpace::Global(MemAddrType::A64),
            order,
            eviction_priority,
        },
    });
    let w = encode_instr(0, Some(&i), &sm, &labels, &mut ip, &mut sched);
    u64::from(w[0]) | (u64::from(w[1]) << 32)
}

#[test]
fn an_atomic_load_reads_l2_alone() {
    let w = ldg(
        MemOrder::Strong(MemScope::System),
        MemEvictionPriority::NoAllocate,
    );
    assert_eq!(bits(w, 48, 16) & 0xfff8, 0xeed0);
    assert_eq!(bits(w, 46, 2), 1);
}

#[test]
fn a_coherent_load_stays_uncached() {
    let w = ldg(
        MemOrder::Strong(MemScope::System),
        MemEvictionPriority::Normal,
    );
    assert_eq!(bits(w, 46, 2), 3);
}

#[test]
fn sm53_load_cache_ops_use_cg_for_coherent_and_cv_only_for_volatile() {
    use crate::from_nir::{sm_load_eviction_priority, sm_load_mem_order};
    use compiler::bindings::*;

    let cache_bits = |access: gl_access_qualifier, interlocked: bool| {
        let order = sm_load_mem_order(access);
        let evict = sm_load_eviction_priority(53, access, interlocked);
        bits(ldg(order, evict), 46, 2)
    };

    assert_eq!(cache_bits(0, false), 0); // .CA
    assert_eq!(cache_bits(ACCESS_CAN_REORDER, false), 2); // .CI
    assert_eq!(cache_bits(ACCESS_CAN_REORDER, true), 2); // .CI
    assert_eq!(cache_bits(ACCESS_COHERENT, false), 1); // .CG
    assert_eq!(cache_bits(ACCESS_ATOMIC, false), 1); // .CG
    assert_eq!(cache_bits(0, true), 1); // .CG (interlocked mutable)
    assert_eq!(cache_bits(ACCESS_NON_WRITEABLE, true), 0); // .CA (interlocked read-only)
    assert_eq!(cache_bits(ACCESS_VOLATILE, false), 3); // .CV
    assert_eq!(cache_bits(ACCESS_VOLATILE | ACCESS_COHERENT, true), 3); // .CV
    assert_eq!(
        cache_bits(ACCESS_COHERENT | ACCESS_VOLATILE | ACCESS_ATOMIC, true),
        1
    ); // .CG (interlock ticket poll)
}

#[test]
fn workgroup_barrier_uses_membar_cta_without_ivall() {
    use crate::from_nir::{barrier_mem_scope, barrier_needs_global_ivall};
    use compiler::bindings::*;

    let sm = ShaderModel50::new(53);
    let labels = FxHashMap::default();
    let encode_bar = |scope: MemScope| {
        let (mut ip, mut sched) = (0, [0_u32; 2]);
        let i = Instr::new(OpMemBar { scope, vc: false });
        let w = encode_instr(0, Some(&i), &sm, &labels, &mut ip, &mut sched);
        u64::from(w[0]) | (u64::from(w[1]) << 32)
    };

    let wg_shared = barrier_mem_scope(SCOPE_WORKGROUP, nir_var_mem_shared).unwrap();
    assert!(matches!(wg_shared, MemScope::CTA));
    assert_eq!(bits(encode_bar(wg_shared), 8, 2), 0);
    assert!(!barrier_needs_global_ivall(
        SCOPE_WORKGROUP,
        nir_var_mem_shared,
        NIR_MEMORY_ACQUIRE | NIR_MEMORY_RELEASE,
    ));

    let wg_ssbo = barrier_mem_scope(SCOPE_WORKGROUP, nir_var_mem_ssbo | nir_var_mem_shared).unwrap();
    assert!(matches!(wg_ssbo, MemScope::GPU));
    assert_eq!(bits(encode_bar(wg_ssbo), 8, 2), 1);
    assert!(barrier_needs_global_ivall(
        SCOPE_WORKGROUP,
        nir_var_mem_ssbo | nir_var_mem_shared,
        NIR_MEMORY_ACQUIRE | NIR_MEMORY_RELEASE,
    ));

    let sg_ssbo = barrier_mem_scope(SCOPE_SUBGROUP, nir_var_mem_ssbo).unwrap();
    assert!(matches!(sg_ssbo, MemScope::GPU));
    assert!(barrier_needs_global_ivall(
        SCOPE_SUBGROUP,
        nir_var_mem_ssbo,
        NIR_MEMORY_ACQUIRE,
    ));

    let dev_scope = barrier_mem_scope(SCOPE_DEVICE, nir_var_image).unwrap();
    assert!(matches!(dev_scope, MemScope::GPU));
    assert_eq!(bits(encode_bar(dev_scope), 8, 2), 1);
    assert!(barrier_needs_global_ivall(
        SCOPE_DEVICE,
        nir_var_image,
        NIR_MEMORY_ACQUIRE,
    ));
    assert!(barrier_needs_global_ivall(
        SCOPE_DEVICE,
        nir_var_mem_global,
        NIR_MEMORY_ACQUIRE,
    ));
    assert!(barrier_needs_global_ivall(
        SCOPE_QUEUE_FAMILY,
        nir_var_mem_global,
        NIR_MEMORY_ACQUIRE,
    ));
    assert!(!barrier_needs_global_ivall(
        SCOPE_DEVICE,
        nir_var_image,
        NIR_MEMORY_RELEASE,
    ));
}
