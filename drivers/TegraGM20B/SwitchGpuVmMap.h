// SPDX-License-Identifier: MIT
#pragma once

/* A volatile map keeps none of its lines in the GPU's L2, and a compressible kind compresses through the L2
 * (TegraGM20BABI.h "Compression"): any uncompressed kind, pitch or block-linear, maps volatile. */
int switch_gpu_vm_volatile_kind_ok(u8 kind, int vol)
{
	return !vol || tgm_gpu.mmu.kind[kind] == kind;
}

uint64_t switch_gpu_vm_mapped_range(const struct tgm_mem *mem, uint64_t va, uint64_t offset,
				    uint64_t range, uint8_t kind)
{
	if (!mem || !range || ((va | range | offset) & (PAGE_SIZE - 1)) || va < TGM_USER_VA_START ||
	    range > TGM_KERNEL_VA || va > TGM_KERNEL_VA - range || offset > mem->bytes ||
	    range > mem->bytes - offset || !nvif_mmu_kind_valid(&tgm_gpu.mmu, kind))
		return 0;
	if (tgm_gpu.mmu.kind[kind] == kind)
		return range;
	if (tgm_comp_bind_ok(va, offset, range, mem->page))
		return range;
	/* Tail-padded SMMU compressible memory rounds a whole-tail bind up to its 64 KiB granule so
	 * the final compressed big PTE covers the shared SMMU sink pages past mem->bytes. */
	if (mem->smmu_iova && mem->page >= TGM_COMP_SHIFT && mem->smmu_npages > mem->npages &&
	    !((va | offset) & (TGM_COMP_BYTES - 1)) && range == mem->bytes - offset) {
		const u64 padded_bytes = (u64)mem->smmu_npages << PAGE_SHIFT;
		const u64 map_range = padded_bytes - offset;
		if (tgm_comp_bind_ok(va, offset, map_range, mem->page) &&
		    map_range <= TGM_KERNEL_VA && va <= TGM_KERNEL_VA - map_range)
			return map_range;
	}
	return 0;
}

/* Sysmem is mapped volatile (GPU L2 does not keep its lines): CONTRACT.md §3(b) option one; cacheable with
 * l2_on(). A compressible kind maps with 64 KiB pages and the memory's comptags (TegraGM20BComp.h) or is refused: a map
 * demoted to its uncompressed kind, as nvgpu demotes one, would look compressed to its caller, who would go on clearing
 * and resolving it as compressed. */
int tgm_vm_map_raw(struct tgm_vm *vm, uint64_t va, uint64_t range, struct tgm_mem *mem,
		   uint64_t offset, uint8_t kind, int read_only, int vol, int gpu_ordered,
		   uint8_t *page_shift)
{
	struct gf100_vmm_map_v0 args = {
		.version = 0, .vol = !!vol, .ro = !!read_only, .priv = 0, .kind = kind};
	u8 shift = PAGE_SHIFT;
	int ret = 0;
	int got = 0;
	u32 ordered_scope = 0;
	if (va < TGM_USER_VA_START || range > TGM_KERNEL_VA || va > TGM_KERNEL_VA - range ||
	    offset > mem->bytes || range > mem->bytes - offset ||
	    !nvif_mmu_kind_valid(&tgm_gpu.mmu, kind) || !switch_gpu_vm_volatile_kind_ok(kind, vol))
		return -EINVAL;
	if (tgm_gpu.mmu.kind[kind] != kind) {
		if (!tgm_comp_bind_ok(va, offset, range, mem->page))
			return -EINVAL;
		shift = TGM_COMP_SHIFT;
	}
	tgm_gate_enter();
	mutex_lock(&vm->map_lock);
	if (gpu_ordered)
		ordered_scope = nvxnu_gpu_ordered_begin();
	ret = nvif_vmm_raw_get(&vm->vmm, va, range, shift);
	got = !ret;
	if (got) {
		ret = nvif_vmm_raw_map(&vm->vmm, va, range, shift, &args, sizeof(args), &mem->mem,
				       offset);
	}
	if (ret && got)
		nvif_vmm_raw_put(&vm->vmm, va, range, shift);
	if (gpu_ordered)
		nvxnu_gpu_ordered_end(ordered_scope);
	if (!ret && !read_only && !vol && l2_on())
		vm->raw_l2_writable++;
	if (gpu_ordered) {
		if (!ret)
			tgm_tlb_mapped(&vm->tlb);
		else
			tgm_tlb_unmapped(&vm->tlb);
	}
	mutex_unlock(&vm->map_lock);
	gate_leave();
	if (!ret && page_shift)
		*page_shift = shift;
	if (!ret && stats_on())
		tgm_stats_map(shift == PAGE_SHIFT ? range : 0, shift == PAGE_SHIFT ? 0 : range,
			      shift == PAGE_SHIFT
				      ? switch_gpu_mapping_big_bytes(mem->pages, mem->npages, va,
								     offset, range)
				      : 0);
	return ret;
}

int tgm_vm_map(struct tgm_vm *vm, uint64_t va, uint64_t range, struct tgm_mem *mem, uint64_t offset,
	       uint8_t kind, int read_only)
{
	return tgm_vm_map_raw(vm, va, range, mem, offset, kind, read_only, !l2_on(), 0, NULL);
}

int tgm_vm_map_ordered(struct tgm_vm *vm, uint64_t va, uint64_t range, struct tgm_mem *mem,
		       uint64_t offset, uint8_t kind, int read_only, uint8_t *page_shift)
{
	if (!vm->owner)
		return -EINVAL;
	return tgm_vm_map_raw(vm, va, range, mem, offset, kind, read_only, !l2_on(), 1, page_shift);
}

static int vm_unmap_raw(struct tgm_vm *vm, uint64_t va, uint64_t range, uint8_t page_shift,
			bool flush_l2)
{
	u32 ordered_scope = 0;
	int ret = 0;
	if (va < TGM_USER_VA_START || range > TGM_KERNEL_VA || va > TGM_KERNEL_VA - range)
		return -EINVAL;
	tgm_gate_enter();
	mutex_lock(&vm->map_lock);
	if (flush_l2 && l2_on() && vm->raw_l2_writable)
		nvkm_ltc_flush(tgm_gpu.device->ltc);
	if (vm->owner)
		ordered_scope = nvxnu_gpu_ordered_begin();
	ret = nvif_vmm_raw_unmap(&vm->vmm, va, range, page_shift, false);
	nvif_vmm_raw_put(&vm->vmm, va, range, page_shift);
	if (vm->owner) {
		nvxnu_gpu_ordered_end(ordered_scope);
		tgm_tlb_unmapped(&vm->tlb);
	}
	mutex_unlock(&vm->map_lock);
	gate_leave();
	return ret;
}

int tgm_vm_unmap_pages(struct tgm_vm *vm, uint64_t va, uint64_t range, uint8_t page_shift)
{
	return vm_unmap_raw(vm, va, range, page_shift, true);
}

int tgm_vm_unmap(struct tgm_vm *vm, uint64_t va, uint64_t range)
{
	return vm_unmap_raw(vm, va, range, PAGE_SHIFT, true);
}

int tgm_vm_unmap_volatile(struct tgm_vm *vm, uint64_t va, uint64_t range)
{
	return vm_unmap_raw(vm, va, range, PAGE_SHIFT, false);
}

/* Debug kernels: the first big view a constructor refused this boot (its error), for the demotion line below */
static int big_view_refused;

static void mem_prepare_big_views(struct tgm_mem *mem)
{
	u32 at = 0;
	if (mem->big_views_ready)
		return;
	mem->big_views_ready = true;
	if (mem->page >= SWITCH_GPU_BIG_SHIFT)
		return;
	while (at <= mem->npages && SWITCH_GPU_BIG_PAGES <= mem->npages - at) {
		u32 first = at;
		struct switch_gpu_memory_view *view;
		struct nvif_mem_ram_v0 args = {.version = 0};
		int ret;
		if (!switch_gpu_mapping_big_page(mem->pages, mem->npages, at)) {
			++at;
			continue;
		}
		do {
			at += SWITCH_GPU_BIG_PAGES;
		} while (switch_gpu_mapping_big_page(mem->pages, mem->npages, at));
		view = kzalloc(sizeof(*view), GFP_KERNEL);
		if (!view)
			continue;
		view->offset = (u64)first << PAGE_SHIFT;
		view->bytes = (u64)(at - first) << PAGE_SHIFT;
		args.dma = (dma_addr_t *)(mem->pages + first);
		ret = nvif_mem_ctor_type(&tgm_gpu.mmu, "big-span", NVIF_CLASS_MEM_GF100,
					 tgm_gpu.mem_type, SWITCH_GPU_BIG_SHIFT, view->bytes, &args,
					 sizeof(args), &view->mem);
		if (ret) {
			int none = 0;
			if (stats_on())
				__atomic_compare_exchange_n(&big_view_refused, &none, ret, 0,
							    __ATOMIC_RELAXED, __ATOMIC_RELAXED);
			kfree(view);
			continue;
		}
		view->next = mem->big_views;
		mem->big_views = view;
	}
}

static struct nvif_mem *mem_mapping_view(struct tgm_mem *mem,
					 struct switch_gpu_mapping_entry *entry, u64 *offset)
{
	struct switch_gpu_memory_view *view;
	*offset = entry->offset;
	if (entry->shift == PAGE_SHIFT || mem->page >= entry->shift)
		return &mem->mem;
	for (view = mem->big_views; view; view = view->next) {
		if (entry->offset >= view->offset && entry->offset - view->offset <= view->bytes &&
		    entry->bytes <= view->bytes - (entry->offset - view->offset)) {
			*offset -= view->offset;
			return &view->mem;
		}
	}
	entry->shift = PAGE_SHIFT;
	return &mem->mem;
}

/*
 * Debug kernels: a volatile map's bytes in 4 KiB and 128 KiB PTEs, and of the 4 KiB ones those its pages had 128 KiB runs
 * for (mem_mapping_view demoted them: no big view of the memory covers the run). The first demotion of a boot names its
 * memory and why.
 */
static void map_volatile_stats(const struct tgm_mem *mem, const struct switch_gpu_mapping *made,
			       u64 offset, u64 range)
{
	static int told;
	const struct switch_gpu_memory_view *view;
	u64 small = 0, big = 0, planned = 0, demoted;
	u32 views = 0, i;
	for (i = 0; i < made->count; ++i) {
		const struct switch_gpu_mapping_entry *entry = &made->entries[i];
		struct switch_gpu_mapping_run run;
		if (entry->shift != PAGE_SHIFT)
			big += entry->bytes;
		else
			small += entry->bytes;
		if (made->compressed || entry->shift != PAGE_SHIFT)
			planned += entry->bytes;
		else if (switch_gpu_mapping_next(mem->pages, mem->npages, entry->va, entry->offset,
						 entry->bytes, &run) &&
			 run.shift != PAGE_SHIFT)
			planned += entry->bytes;
	}
	demoted = planned > big ? planned - big : 0;
	tgm_stats_map(small, big, demoted);
	if (!demoted || __atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
		return;
	for (view = mem->big_views; view; view = view->next)
		++views;
	nvxnu_log("tegra-gm20b: volatile map %llu KiB at %llu of %llu KiB: %llu KiB of 128 KiB "
		  "runs on 4 KiB PTEs; "
		  "%u big views (%s), first refused %d; logged once\n",
		  range >> 10, offset >> 10, mem->bytes >> 10, demoted >> 10, views,
		  mem->big_views_ready ? "prepared" : "never prepared",
		  __atomic_load_n(&big_view_refused, __ATOMIC_RELAXED));
}

int switch_gpu_vm_map_volatile(struct tgm_vm *vm, u64 va, u64 range, struct tgm_mem *mem,
			       u64 offset, u8 kind, int read_only, int vol,
			       struct switch_gpu_mapping **mapping)
{
	struct gf100_vmm_map_v0 args = {
		.version = 0, .vol = !!vol || !l2_on(), .ro = !!read_only, .kind = kind};
	struct switch_gpu_mapping_run run;
	struct switch_gpu_mapping *made;
	u64 at = 0, map_range = 0;
	u32 count = 0, got = 0, i, ordered_scope;
	int ret = 0, failed_get = 0;
	bool compressed, whole_big = false;
	if (!mapping || !vm || !mem || !vm->owner)
		return -EINVAL;
	*mapping = NULL;
	map_range = switch_gpu_vm_mapped_range(mem, va, offset, range, kind);
	if (!map_range || !switch_gpu_vm_volatile_kind_ok(kind, vol))
		return -EINVAL;
	compressed = tgm_gpu.mmu.kind[kind] != kind;
	if (compressed) {
		whole_big = true;
	} else if (!((va | offset | range) & (SWITCH_GPU_BIG_BYTES - 1))) {
		if (mem->page >= SWITCH_GPU_BIG_SHIFT) {
			whole_big = true;
		} else {
			const struct switch_gpu_memory_view *view;
			for (view = mem->big_views; view; view = view->next) {
				if (offset >= view->offset &&
				    !((offset - view->offset) & (SWITCH_GPU_BIG_BYTES - 1)) &&
				    offset - view->offset <= view->bytes &&
				    range <= view->bytes - (offset - view->offset)) {
					whole_big = true;
					break;
				}
			}
		}
	}
	if (whole_big) {
		count = 1;
	} else {
		while (at < range) {
			if (!switch_gpu_mapping_next(mem->pages, mem->npages, va + at, offset + at,
						     range - at, &run))
				return -EINVAL;
			++count;
			at += run.bytes;
		}
	}
	made = kzalloc(sizeof(*made) + count * sizeof(made->entries[0]), GFP_KERNEL);
	if (!made)
		return -ENOMEM;
	made->count = count;
	made->compressed = compressed ? 1 : 0;
	made->l2_writable = (!read_only && !args.vol) ? 1 : 0;
	if (whole_big) {
		made->entries[0] = (struct switch_gpu_mapping_entry){va, offset, map_range,
								     SWITCH_GPU_BIG_SHIFT, 0};
	} else {
		at = 0;
		for (i = 0; i < count; ++i) {
			switch_gpu_mapping_next(mem->pages, mem->npages, va + at, offset + at,
						range - at, &run);
			made->entries[i] = (struct switch_gpu_mapping_entry){
				va + at, offset + at, run.bytes, run.shift, 0};
			at += run.bytes;
		}
	}
	tgm_gate_enter();
	mutex_lock(&vm->map_lock);
	ordered_scope = nvxnu_gpu_ordered_begin();
	for (i = 0; i < count; ++i) {
		struct switch_gpu_mapping_entry *entry = &made->entries[i];
		u64 memory_offset;
		struct nvif_mem *memory = mem_mapping_view(mem, entry, &memory_offset);
		ret = nvif_vmm_raw_get(&vm->vmm, entry->va, entry->bytes, entry->shift);
		if (ret) {
			failed_get = 1;
			break;
		}
		++got;
		ret = nvif_vmm_raw_map(&vm->vmm, entry->va, entry->bytes, entry->shift, &args,
				       sizeof(args), memory, memory_offset);
		if (ret)
			break;
	}
	if (ret) {
		for (i = 0; i < got; ++i) {
			const struct switch_gpu_mapping_entry *entry = &made->entries[i];
			nvif_vmm_raw_unmap(&vm->vmm, entry->va, entry->bytes, entry->shift, false);
			nvif_vmm_raw_put(&vm->vmm, entry->va, entry->bytes, entry->shift);
		}
	}
	nvxnu_gpu_ordered_end(ordered_scope);
	if (ret) {
		if (got || failed_get)
			tgm_tlb_unmapped(&vm->tlb);
	} else {
		tgm_tlb_mapped(&vm->tlb);
	}
	mutex_unlock(&vm->map_lock);
	gate_leave();
	if (ret)
		kfree(made);
	else
		*mapping = made;
	if (!ret && stats_on())
		map_volatile_stats(mem, made, offset, range);
	return ret;
}

int switch_gpu_vm_map(struct tgm_vm *vm, u64 va, u64 range, struct tgm_mem *mem, u64 offset,
		      u8 kind, int read_only, struct switch_gpu_mapping **mapping)
{
	return switch_gpu_vm_map_volatile(vm, va, range, mem, offset, kind, read_only, 0, mapping);
}

int switch_gpu_mapping_installed(const struct switch_gpu_mapping *mapping);

int switch_gpu_mapping_needs_ltc_flush(const struct switch_gpu_mapping *mapping)
{
	if (!mapping || !mapping->l2_writable || mapping->l2_clean)
		return 0;
	return switch_gpu_mapping_installed(mapping);
}

void switch_gpu_mapping_mark_l2_clean(struct switch_gpu_mapping *mapping)
{
	if (mapping && !mapping->compressed)
		mapping->l2_clean = 1;
}

void switch_gpu_mapping_mark_l2_flushed(struct switch_gpu_mapping *mapping)
{
	if (mapping)
		mapping->l2_clean = 1;
}

void switch_gpu_vm_unmap(struct tgm_vm *vm, struct switch_gpu_mapping **mapping)
{
	struct switch_gpu_mapping *made = *mapping;
	u32 i, ordered_scope;
	if (!made)
		return;
	if (!switch_gpu_mapping_installed(made)) {
		kfree(made);
		*mapping = NULL;
		return;
	}
	tgm_gate_enter();
	mutex_lock(&vm->map_lock);
	if (switch_gpu_mapping_needs_ltc_flush(made))
		nvkm_ltc_flush(tgm_gpu.device->ltc);
	ordered_scope = nvxnu_gpu_ordered_begin();
	for (i = 0; i < made->count; ++i) {
		const struct switch_gpu_mapping_entry *entry = &made->entries[i];
		if (entry->pending)
			continue;
		nvif_vmm_raw_unmap(&vm->vmm, entry->va, entry->bytes, entry->shift, false);
		nvif_vmm_raw_put(&vm->vmm, entry->va, entry->bytes, entry->shift);
	}
	nvxnu_gpu_ordered_end(ordered_scope);
	tgm_tlb_unmapped(&vm->tlb);
	mutex_unlock(&vm->map_lock);
	gate_leave();
	kfree(made);
	*mapping = NULL;
}

static struct switch_gpu_mapping *mapping_alloc(u32 count)
{
	struct switch_gpu_mapping *made = NULL;
	if (count) {
		made = kzalloc(sizeof(*made) + count * sizeof(made->entries[0]), GFP_KERNEL);
		if (!made)
			return NULL;
		made->count = 0;
	}
	return made;
}

static void mapping_add(struct switch_gpu_mapping *part, u64 va, u64 offset, u64 bytes, u8 shift)
{
	part->entries[part->count++] =
		(struct switch_gpu_mapping_entry){va, offset, bytes, shift, 0};
}

static void mapping_add_pending(struct switch_gpu_mapping *part, u64 va, u64 offset, u64 bytes,
				u8 shift, u8 pending)
{
	mapping_add(part, va, offset, bytes, shift);
	part->entries[part->count - 1].pending = pending;
}

int switch_gpu_vm_split(struct tgm_vm *vm, struct switch_gpu_mapping **mapping, struct tgm_mem *mem,
			u8 kind, int read_only, int vol, u64 va, u64 range,
			struct switch_gpu_mapping **below, struct switch_gpu_mapping **taken,
			struct switch_gpu_mapping **above)
{
	struct switch_gpu_mapping *old = mapping ? *mapping : NULL;
	struct switch_gpu_mapping *parts[3] = {NULL, NULL, NULL};
	u32 counts[3] = {0, 0, 0}, i, p;
	const u64 end = va + range;
	(void)read_only;
	(void)vol;
	if (!old || !vm || (!mem && !old->sparse) || !range || ((va | range) & (PAGE_SIZE - 1)) ||
	    end < va)
		return -EINVAL;
	for (i = 0; i < old->count; ++i) {
		const struct switch_gpu_mapping_entry *e = &old->entries[i];
		const u64 e_end = e->va + e->bytes;
		const bool cut = e->va < end && va < e_end && (e->va < va || e_end > end);
		if (cut && e->shift != PAGE_SHIFT && tgm_gpu.mmu.kind[kind] != kind)
			return -EINVAL;
		counts[0] += e->va < va;
		counts[2] += e_end > end;
		counts[1] +=
			e->va < end && va < e_end && !(cut && e->pending && e->shift != PAGE_SHIFT);
	}
	for (p = 0; p < 3; ++p) {
		parts[p] = mapping_alloc(counts[p]);
		if (counts[p] && !parts[p]) {
			while (p--)
				kfree(parts[p]);
			return -ENOMEM;
		}
		if (parts[p]) {
			parts[p]->sparse = old->sparse;
			parts[p]->l2_writable = old->l2_writable;
			parts[p]->compressed = old->compressed;
		}
	}
	for (i = 0; i < old->count; ++i) {
		const struct switch_gpu_mapping_entry *e = &old->entries[i];
		const u64 e_end = e->va + e->bytes;
		const bool cut = e->va < end && va < e_end && (e->va < va || e_end > end);
		/* a 128 KiB page an edge cuts keeps its PTE, whole, with the range's part until that retires; what stays
		 * outside the range waits, as 4 KiB entries, for switch_gpu_vm_install once the big PTE is gone */
		const bool big = cut && e->shift != PAGE_SHIFT;
		const u8 kept = big ? PAGE_SHIFT : e->shift, pending = big ? 1 : e->pending;
		const u64 low = e->va > va ? e->va : va, high = e_end < end ? e_end : end;
		if (e->va < va)
			mapping_add_pending(parts[0], e->va, e->offset,
					    (e_end < va ? e_end : va) - e->va, kept, pending);
		if (big && !e->pending)
			mapping_add_pending(parts[1], e->va, e->offset, e->bytes, e->shift, 0);
		else if (e->va < end && va < e_end && !big)
			mapping_add_pending(parts[1], low, e->offset + (low - e->va), high - low,
					    e->shift, e->pending);
		if (e_end > end) {
			const u64 from = e->va > end ? e->va : end;
			mapping_add_pending(parts[2], from, e->offset + (from - e->va),
					    e_end - from, kept, pending);
		}
	}
	for (p = 0; p < 3; ++p) {
		if (parts[p] && !parts[p]->count) {
			kfree(parts[p]);
			parts[p] = NULL;
		}
	}
	kfree(old);
	*mapping = NULL;
	*below = parts[0];
	*taken = parts[1];
	*above = parts[2];
	return 0;
}

int switch_gpu_vm_prepare(struct tgm_vm *vm, u64 va, u64 range, struct tgm_mem *mem, u64 offset,
			  u8 kind, struct switch_gpu_mapping **mapping)
{
	struct switch_gpu_mapping_run run;
	struct switch_gpu_mapping *made;
	u64 at = 0, map_range = 0;
	u32 count = 0;
	if (!mapping || !vm || !mem || !vm->owner)
		return -EINVAL;
	*mapping = NULL;
	map_range = switch_gpu_vm_mapped_range(mem, va, offset, range, kind);
	if (!map_range)
		return -EINVAL;
	if (tgm_gpu.mmu.kind[kind] != kind) {
		made = mapping_alloc(1);
		if (!made)
			return -ENOMEM;
		made->compressed = 1;
		mapping_add_pending(made, va, offset, map_range, SWITCH_GPU_BIG_SHIFT, 1);
		*mapping = made;
		return 0;
	}
	for (at = 0; at < range; at += run.bytes, ++count)
		if (!switch_gpu_mapping_next(mem->pages, mem->npages, va + at, offset + at,
					     range - at, &run))
			return -EINVAL;
	made = mapping_alloc(count);
	if (!made)
		return -ENOMEM;
	for (at = 0; at < range; at += run.bytes) {
		switch_gpu_mapping_next(mem->pages, mem->npages, va + at, offset + at, range - at,
					&run);
		mapping_add_pending(made, va + at, offset + at, run.bytes, run.shift, 1);
	}
	*mapping = made;
	return 0;
}

int switch_gpu_mapping_pending(const struct switch_gpu_mapping *mapping);

/* nvkm writes the sparse PTE (VALID false, VOL: vmmgm200.c gm200_vmm_pgt_sparse, nvgpu's __update_pte_sparse)
 * through its unmap with sparse set, over PTEs nvif_vmm_raw_get took. Where it goes there was no translation, so it is
 * GPU-ordered as a map is. */
static int sparse_ptes(struct tgm_vm *vm, const struct switch_gpu_mapping_entry *e)
{
	return nvif_vmm_raw_unmap(&vm->vmm, e->va, e->bytes, e->shift, true);
}

int switch_gpu_vm_install(struct tgm_vm *vm, struct switch_gpu_mapping *mapping,
			  struct tgm_mem *mem, u8 kind, int read_only, int vol)
{
	struct gf100_vmm_map_v0 args = {
		.version = 0, .vol = !!vol || !l2_on(), .ro = !!read_only, .kind = kind};
	u32 i, ordered_scope, failed = 0, failed_get = 0, installed_any = 0;
	int ret = 0;
	if (!switch_gpu_vm_volatile_kind_ok(kind, vol))
		return -EINVAL;
	if (!switch_gpu_mapping_pending(mapping))
		return 0;
	if (!mapping->sparse)
		mem_prepare_big_views(mem);
	tgm_gate_enter();
	mutex_lock(&vm->map_lock);
	ordered_scope = nvxnu_gpu_ordered_begin();
	for (i = 0; i < mapping->count; ++i) {
		struct switch_gpu_mapping_entry *e = &mapping->entries[i];
		u64 memory_offset = 0;
		struct nvif_mem *memory = NULL;
		if (!e->pending)
			continue;
		if (!mapping->sparse)
			memory = mem_mapping_view(mem, e, &memory_offset);
		ret = nvif_vmm_raw_get(&vm->vmm, e->va, e->bytes, e->shift);
		failed_get |= ret != 0;
		if (!ret) {
			ret = mapping->sparse
				      ? sparse_ptes(vm, e)
				      : nvif_vmm_raw_map(&vm->vmm, e->va, e->bytes, e->shift, &args,
							 sizeof(args), memory, memory_offset);
			if (ret)
				e->pending =
					2; /* got, not mapped: put below, outside the ordered scope */
		}
		if (!ret) {
			e->pending = 0;
			installed_any = 1;
		} else {
			++failed;
		}
	}
	/* an entry that could not be mapped stays unmapped and leaves the mapping */
	for (i = 0; failed && i < mapping->count;) {
		struct switch_gpu_mapping_entry *e = &mapping->entries[i];
		if (!e->pending) {
			++i;
			continue;
		}
		if (e->pending == 2)
			nvif_vmm_raw_put(&vm->vmm, e->va, e->bytes, e->shift);
		memmove(e, e + 1, (mapping->count - i - 1) * sizeof(*e));
		--mapping->count;
	}
	nvxnu_gpu_ordered_end(ordered_scope);
	if (installed_any && !mapping->sparse) {
		if (tgm_gpu.mmu.kind[kind] != kind)
			mapping->compressed = 1;
		if (!read_only && !args.vol) {
			mapping->l2_writable = 1;
			mapping->l2_clean = 0;
		}
	}
	tgm_tlb_mapped(&vm->tlb);
	if (failed || failed_get)
		tgm_tlb_unmapped(&vm->tlb);
	mutex_unlock(&vm->map_lock);
	gate_leave();
	return failed ? -ENOMEM : 0;
}

int switch_gpu_mapping_installed(const struct switch_gpu_mapping *mapping)
{
	u32 i;
	for (i = 0; mapping && i < mapping->count; ++i)
		if (!mapping->entries[i].pending)
			return 1;
	return 0;
}

int switch_gpu_mapping_pending(const struct switch_gpu_mapping *mapping)
{
	u32 i;
	for (i = 0; mapping && i < mapping->count; ++i)
		if (mapping->entries[i].pending)
			return 1;
	return 0;
}

int switch_gpu_mapping_span(const struct switch_gpu_mapping *mapping, u64 *va, u64 *bytes)
{
	if (!mapping || !mapping->count)
		return -EINVAL;
	*va = mapping->entries[0].va;
	*bytes = mapping->entries[mapping->count - 1].va +
		 mapping->entries[mapping->count - 1].bytes - *va;
	return 0;
}

void switch_gpu_mapping_describe(const struct switch_gpu_mapping *mapping, char *out, size_t size)
{
	size_t at = 0;
	u32 i;
	if (!size)
		return;
	out[0] = 0;
	for (i = 0; mapping && i < mapping->count && at + 1 < size; ++i) {
		const struct switch_gpu_mapping_entry *e = &mapping->entries[i];
		const int n =
			snprintf(out + at, size - at, "%s%#llx+%#llx/%u", i ? " " : "",
				 (unsigned long long)e->va, (unsigned long long)e->bytes, e->shift);
		if (n < 0)
			break;
		at += (size_t)n < size - at ? (size_t)n : size - at - 1;
	}
}

int tgm_vm_kmap(struct tgm_vm *vm, struct tgm_mem *mem, uint64_t bytes, uint64_t *va)
{
	return tgm_vm_kmap_raw(vm, mem, bytes, 0, va);
}

int tgm_vm_kmap_raw(struct tgm_vm *vm, struct tgm_mem *mem, uint64_t bytes, int read_only,
		    uint64_t *va)
{
	struct gf100_vmm_map_v0 args = {
		.version = 0, .vol = 1, .ro = !!read_only, .priv = 0, .kind = 0};
	struct tgm_kmap *k = kzalloc(sizeof(*k), GFP_KERNEL);
	struct nvkm_instobj_batch ltc_batch = {0, NULL};
	int ret = 0;
	if (!k)
		return -ENOMEM;
	tgm_gate_enter();
	mutex_lock(&vm->map_lock);
	nvkm_instobj_batch_begin(tgm_gpu.device);
	ret = nvif_vmm_get(&vm->vmm, ADDR, false, PAGE_SHIFT, 0, bytes, &k->vma);
	if (!ret) {
		ret = nvif_vmm_map(&vm->vmm, k->vma.addr, bytes, &args, sizeof(args), &mem->mem, 0);
		if (ret)
			nvif_vmm_put(&vm->vmm, &k->vma);
	}
	if (!ret)
		list_add(&k->head, &vm->kmaps);
	ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
	mutex_unlock(&vm->map_lock);
	nvkm_instobj_batch_flush(tgm_gpu.device, ltc_batch);
	gate_leave();
	if (ret) {
		kfree(k);
		return ret;
	}
	*va = k->vma.addr;
	return 0;
}
