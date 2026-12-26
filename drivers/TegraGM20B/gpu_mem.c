// SPDX-License-Identifier: MIT
// The pool, address spaces, memory objects and their import notes.
#include "gpu_internal.h"
#include <subdev/mmu/vmm.h>

/* Pool BOs are mapped into processes, and a process maps whole VM pages (four pool pages): each BO starts on one and is
 * padded to one, so its mapping never reaches another BO. */
static uint64_t pool_bo_bytes(uint64_t bytes)
{
	const uint64_t vm_page = nvxnu_vm_page_size();
	return (bytes + vm_page - 1) & ~(vm_page - 1);
}

void *tgm_pool_alloc(uint64_t bytes, uint64_t align, uint64_t *pa)
{
	unsigned long long h = 0;
	void *va = nvxnu_pool_alloc_clean(pool_bo_bytes(bytes),
					  max_t(u64, align, nvxnu_vm_page_size()), &h);
	*pa = va ? h : 0;
	return va;
}

void *tgm_pool_alloc_ready(uint64_t bytes, uint64_t align, uint64_t reserve, uint64_t *pa)
{
	unsigned long long physical = 0;
	void *va = nvxnu_pool_alloc_ready(
		pool_bo_bytes(bytes), max_t(u64, align, nvxnu_vm_page_size()), reserve, &physical);
	*pa = va ? physical : 0;
	return va;
}

#if TGM_STATS
/* stats: freed pool BOs the CPU zeroed for the copy engine (tgm_pool_free_zeroed) */
u64 tgm_cpu_zeroes, tgm_cpu_zero_bytes;
/* stats: retirement batches that took tgm_mem_del_finish's CPU-waited L2 flush and invalidate, the memory objects
 * they covered, and the CPU time the invalidates took */
u64 tgm_retire_invalidates, tgm_retire_objects, tgm_retire_invalidate_ns, tgm_retire_gpu_flushes;

#endif
void tgm_pool_free_zeroed(void *va, uint64_t bytes, uint64_t pa)
{
	bytes = pool_bo_bytes(bytes); /* the padding too: the owner's mapping covered it */
	if (TGM_STATS) {
		__atomic_fetch_add(&tgm_cpu_zeroes, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tgm_cpu_zero_bytes, bytes, __ATOMIC_RELAXED);
	}
	memset(va, 0, bytes);
	/* the write-combining buffers drained before the pages are handed out again */
	__asm__ volatile("dsb oshst" ::: "memory");
	nvxnu_pool_free_zeroed(pa, bytes);
}

/* Back dirty: the scrubber zeroes it on the GPU (see "pool scrub") unless an allocation takes it first and zeroes it. */
void tgm_pool_free(void *va, uint64_t bytes, uint64_t pa)
{
	dma_free_attrs(&tgm_gpu_pdev.dev, pool_bo_bytes(bytes), va, pa, 0);
	scrub_kick();
}

int tgm_pool_alloc_chunks(uint64_t bytes, uint64_t *pas)
{
	if (!bytes || (bytes & (TGM_COMP_BYTES - 1)))
		return -EINVAL;
	return nvxnu_pool_alloc_chunks(bytes >> TGM_COMP_SHIFT, pas);
}

uint64_t tgm_pool_clean_chunks(void)
{
	return nvxnu_pool_clean_chunks();
}

void tgm_pool_free_chunks(const uint64_t *pas, uint32_t npages)
{
	u64 lo = 0;
	u64 bytes = 0;
	uint32_t i = 0;
	for (i = 0; i < npages; i += TGM_COMP_PAGES) {
		const u64 pa = pas[i];
		if (bytes && pa + TGM_COMP_BYTES == lo) {
			lo = pa;
		} else if (!bytes || pa != lo + bytes) {
			if (bytes)
				dma_free_attrs(&tgm_gpu_pdev.dev, bytes, NULL, lo, 0);
			lo = pa;
			bytes = 0;
		}
		bytes += TGM_COMP_BYTES;
	}
	if (bytes)
		dma_free_attrs(&tgm_gpu_pdev.dev, bytes, NULL, lo, 0);
	scrub_kick();
}

/* What BoAlloc's pool allocations can take: free pages the scrubber has zeroed. A freed page waits for it. */
uint64_t tgm_pool_avail(void)
{
	return (u64)nvxnu_pool_ready_pages() << PAGE_SHIFT;
}

struct switch_gpu_mapping_entry {
	u64 va, offset, bytes;
	u8 shift;
	u8 pending; /* no PTEs yet: switch_gpu_vm_install maps it */
};

struct switch_gpu_mapping {
	u32 count;
	u8 sparse; /* switch_gpu_vm_sparse's: no memory behind any entry */
	u8 l2_writable;
	u8 compressed;
	u8 l2_clean;
	struct switch_gpu_mapping_entry entries[];
};

struct tgm_kmap {
	struct list_head head;
	struct nvif_vma vma;
};

/* The present channel's fence page (see "GPU present"): one pool page, made with the present's address space and kept
 * for good. */
struct pfence_state tgm_pfence;

static DEFINE_MUTEX(pfence_lock);

int tgm_pfence_get(struct tgm_vm *vm)
{
	int ret = 0;
	mutex_lock(&pfence_lock);
	if (!tgm_pfence.mem) {
		if (!tgm_pfence.va)
			tgm_pfence.va = tgm_pool_alloc(PAGE_SIZE, 0, &tgm_pfence.pa);
		ret = tgm_pfence.va ? tgm_mem_new(vm, &tgm_pfence.pa, 1, &tgm_pfence.mem) : -ENOMEM;
	}
	mutex_unlock(&pfence_lock);
	return ret;
}

int tgm_vm_new(struct tgm_vm **pvm)
{
	/* bigpage selects the big-page size, 16 (64 KiB) or 17 (128 KiB, nouveau's default); anything else is -EINVAL
	 * (vmmgm200.c gm200_vmm_new_; 0 fails M3). 4 KiB pages stay available for fragmented ranges and tails. */
	struct gm200_vmm_v0 args = {.version = 0, .bigpage = 16};
	struct tgm_vm *vm = NULL;
	int ret = 0;

	if (tgm_gpu.stage < 2)
		return -ENODEV;
	vm = kzalloc(sizeof(*vm), GFP_KERNEL);
	if (!vm)
		return -ENOMEM;
	mutex_init(&vm->map_lock);
	INIT_LIST_HEAD(&vm->kmaps);
	tgm_tlb_space_init(&vm->tlb);
	{
		struct nvkm_instobj_batch ltc_batch = {0, NULL};
		tgm_gate_enter();
		mutex_lock(&tgm_gpu.vm_lock);
		nvkm_instobj_batch_begin(tgm_gpu.device);
		/* RAW: the client manages [0, 1<<39) with raw binds; nvkm allocates in [1<<39, 1<<40) */
		ret = nvif_vmm_ctor(&tgm_gpu.mmu, "uvmm", NVIF_CLASS_VMM_GM200, RAW, TGM_KERNEL_VA,
				    TGM_VA_LIMIT - TGM_KERNEL_VA, &args, sizeof(args), &vm->vmm);
		if (!ret) {
			struct nvkm_vmm *vmm =
				nvkm_uvmm_search((struct nvkm_client *)tgm_gpu.client.object.priv,
						 vm->vmm.object.handle);

			if (!IS_ERR_OR_NULL(vmm)) {
				if (vmm->pd && vmm->pd->pt[0]) {
					struct nvkm_mmu_pt *pd = vmm->pd->pt[0];
					u32 target = 2;

					switch (nvkm_memory_target(pd->memory)) {
					case NVKM_MEM_TARGET_VRAM:
						target = 0;
						break;
					case NVKM_MEM_TARGET_HOST:
						target = 2;
						break;
					case NVKM_MEM_TARGET_NCOH:
						target = 3;
						break;
					default:
						target = 2;
						break;
					}
					vm->tlb_mem_op_c =
						(u32)(pd->addr & 0xfffff000u) | (target << 10);
					vm->tlb_mem_op_d =
						(u32)((pd->addr >> 32) & 0xffu) |
						NVB06F_MEM_OP_D_OPERATION_MMU_TLB_INVALIDATE;
					vm->pd_inval_addr = (u32)((pd->addr >> 12) << 4) | target;
				}
				nvkm_vmm_unref(&vmm);
			}
		}
		ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
		mutex_unlock(&tgm_gpu.vm_lock);
		nvkm_instobj_batch_flush(tgm_gpu.device, ltc_batch);
		gate_leave();
	}
	if (ret) {
		mutex_destroy(&vm->map_lock);
		kfree(vm);
		return ret;
	}
	/* every channel's acquires on another channel's fence (task order, ownership dependencies) read this view */
	ret = tgm_fences_map(vm);
	if (ret) {
		tgm_vm_del(&vm);
		return ret;
	}
	*pvm = vm;
	return 0;
}

/* The caller holds tgm_gpu.lock or the SC7 gate. LTC/MMU locks serialize hardware maintenance. */
static void mmu_invalidate_pdb(u32 pd_inval_addr)
{
	struct nvkm_device *device = tgm_gpu.device;
	u32 type = 0x00000001; /* PAGE_ALL */

	nvkm_ltc_invalidate(device->ltc);
	mutex_lock(&device->mmu->mutex);
	/* nouveau's nvkm_msec assigns in its polling loop's condition. */
	/* NOLINTNEXTLINE(bugprone-assignment-in-if-condition) */
	if (nvkm_msec(device, 2000, if (nvkm_rd32(device, 0x100c80) & 0x00ff0000) break;) < 0) {
		nvxnu_panic("tegra-gm20b: MMU invalidate: no free slot after 2 s (0x100c80 %08x)",
			    nvkm_rd32(device, 0x100c80));
	}
	if (pd_inval_addr)
		nvkm_wr32(device, 0x100cb8, pd_inval_addr);
	else
		type |= 0x00000002; /* ALL_PDB */
	nvkm_wr32(device, 0x100cbc, 0x80000000 | type);
	/* nouveau's nvkm_msec assigns in its polling loop's condition. */
	/* NOLINTNEXTLINE(bugprone-assignment-in-if-condition) */
	if (nvkm_msec(device, 2000, if (nvkm_rd32(device, 0x100c80) & 0x00008000) break;) < 0) {
		nvxnu_panic(
			"tegra-gm20b: MMU invalidate not acknowledged after 2 s (0x100c80 %08x)",
			nvkm_rd32(device, 0x100c80));
	}
	mutex_unlock(&device->mmu->mutex);
}

int nvxnu_pt_quarantine_ready(void)
{
	return __atomic_load_n(&tgm_gpu.stage, __ATOMIC_ACQUIRE) >= 3;
}

int nvxnu_pt_quarantine_flush(void (*fn)(void *arg, int status), void *arg)
{
	return switch_gpu_copy_l2_flush_queued(fn, arg, 1);
}

void nvxnu_mmu_invalidate_all_locked(void)
{
	if (!tgm_gpu.device || !tgm_gpu.device->mmu || !tgm_gpu.device->ltc)
		return;
	mmu_invalidate_pdb(0);
}

void nvxnu_mmu_invalidate_all(void)
{
	if (!tgm_gpu.device || !tgm_gpu.device->mmu || !tgm_gpu.device->ltc)
		return;
	tgm_gate_enter();
	mmu_invalidate_pdb(0);
	gate_leave();
}

void tgm_ltc_flush(void)
{
	if (!tgm_gpu.device || !tgm_gpu.device->ltc)
		return;
	tgm_gate_enter();
	nvkm_ltc_flush(tgm_gpu.device->ltc);
	gate_leave();
}

static DEFINE_MUTEX(tgm_tags_work_lock);
static void *tgm_tags_work;

static void tgm_tags_clear_work(void *arg)
{
	(void)arg;
	if (!tgm_gpu.device || !tgm_gpu.device->fb || !tgm_gpu.device->ltc)
		return;
	if (!gate_try())
		return;
	nvkm_memory_tags_drain(tgm_gpu.device, nvkm_ltc_tags_clear);
	gate_leave();
}

void nvxnu_tags_clear_schedule(void)
{
	void *work = __atomic_load_n(&tgm_tags_work, __ATOMIC_ACQUIRE);

	if (!work) {
		mutex_lock(&tgm_tags_work_lock);
		work = tgm_tags_work;
		if (!work) {
			work = nvxnu_work_alloc_low(tgm_tags_clear_work, NULL);
			__atomic_store_n(&tgm_tags_work, work, __ATOMIC_RELEASE);
		}
		mutex_unlock(&tgm_tags_work_lock);
	}
	if (work)
		nvxnu_work_schedule(work);
	else
		tgm_tags_clear_work(NULL);
}

/* The owner has drained mapping callers and its retirement worker before destroying the VM. */
void tgm_vm_del(struct tgm_vm **pvm)
{
	struct tgm_vm *vm = *pvm;
	struct tgm_kmap *k = NULL;
	struct tgm_kmap *t = NULL;
	struct nvkm_instobj_batch ltc_batch = {0, NULL};
	u32 pd_addr = 0;
	if (!vm)
		return;
	pd_addr = vm->pd_inval_addr;
	tgm_gate_enter();
	mutex_lock(&vm->map_lock);
	nvkm_instobj_batch_begin(tgm_gpu.device);
	list_for_each_entry_safe(k, t, &vm->kmaps, head)
	{
		nvif_vmm_put(&vm->vmm, &k->vma);
		list_del(&k->head);
		kfree(k);
	}
	ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
	mutex_unlock(&vm->map_lock);
	/* mmu_invalidate_pdb performs nvkm_ltc_invalidate before PDB_ONLY TLB invalidate. */
	mmu_invalidate_pdb(pd_addr);
	nvkm_instobj_batch_release(ltc_batch);
	mutex_lock(&tgm_gpu.vm_lock);
	nvkm_instobj_batch_begin(tgm_gpu.device);
	nvif_vmm_dtor(&vm->vmm);
	ltc_batch = nvkm_instobj_batch_end(tgm_gpu.device);
	mutex_unlock(&tgm_gpu.vm_lock);
	nvkm_instobj_batch_flush(tgm_gpu.device, ltc_batch);
	gate_leave();
	mutex_destroy(&vm->map_lock);
	kfree(vm);
	*pvm = NULL;
}

void tgm_vm_claim(struct tgm_vm *vm, const void *owner)
{
	vm->owner = owner;
}

void tgm_vm_claim_connection(struct tgm_vm *vm, const void *connection)
{
	vm->owner = connection;
	vm->connection = connection;
}

static void mem_prepare_big_views(struct tgm_mem *mem);

static int mem_smmu_pages_unique(const uint64_t *pas, uint32_t npages)
{
	uint32_t small_table[64] = {0};
	const uint32_t cap = switch_gpu_smmu_pfn_table_cap(npages);
	uint32_t *table = NULL;
	int unique = 0;
	if (!cap)
		return 0;
	if (cap <= 64u)
		return switch_gpu_smmu_pages_unique(pas, npages, small_table, 64u);
	table = kzalloc((size_t)cap * sizeof(*table), GFP_KERNEL);
	if (!table)
		return 0;
	unique = switch_gpu_smmu_pages_unique(pas, npages, table, cap);
	kfree(table);
	return unique;
}

/* The GPU's pool is RAM the kernel never gives the VM (xnu_glue.cpp nvxnu_pool_init): the one memory the GPU reaches
 * with a[34] = 0, which no SMMU can confine. */
static int mem_pool_page(u64 pa)
{
	return pa - nvxnu_pool_base_pa() < nvxnu_pool_size();
}

/* Pages [from, npages) of pas that are not the pool's reach the GPU through GPUB's view of RAM (SwitchGpuSmmu.h),
 * held until the memory object goes (mem_release_ram): a GPU access to such a page after that faults at the MC. pages
 * gets their encoded addresses; it may be NULL when none needs one. */
static int mem_hold_ram(const uint64_t *pas, uint32_t from, uint32_t npages, u64 **pages)
{
	u64 *ram = NULL;
	u32 count = 0;
	u32 i = 0;
	int all_ram = 0;
	int ret = 0;
	if (!switch_gpu_smmu_ram_ready())
		return 0;
	for (i = from; i < npages; ++i)
		count += !mem_pool_page(pas[i]);
	if (!count)
		return 0;
	all_ram = count == npages - from;
	if (!*pages) {
		*pages = kmalloc_array(npages, sizeof(**pages), GFP_KERNEL);
		if (!*pages)
			return -ENOMEM;
		if (!all_ram || from)
			memcpy(*pages, pas, (size_t)npages * sizeof(**pages));
	}
	if (all_ram) {
		ret = switch_gpu_smmu_hold(pas + from, count);
	} else {
		ram = kmalloc_array(count, sizeof(*ram), GFP_KERNEL);
		if (!ram)
			return -ENOMEM;
		count = 0;
		for (i = from; i < npages; ++i) {
			if (!mem_pool_page(pas[i]))
				ram[count++] = pas[i];
		}
		ret = switch_gpu_smmu_hold(ram, count);
		kfree(ram);
	}
	if (ret)
		return ret;
	if (all_ram) {
		for (i = from; i < npages; ++i)
			(*pages)[i] = switch_gpu_smmu_ram_pa(pas[i]);
	} else {
		for (i = from; i < npages; ++i) {
			if (!mem_pool_page(pas[i]))
				(*pages)[i] = switch_gpu_smmu_ram_pa(pas[i]);
		}
	}
	return 0;
}

/* The holds mem_hold_ram took, found again from the encoded addresses: one commit for the whole object. */
static void mem_release_ram(const u64 *pages, u32 npages)
{
	if (pages)
		switch_gpu_smmu_release_ram(pages, npages);
}

static int mem_holds_ram(const struct tgm_mem *mem)
{
	u32 i = 0;
	for (i = 0; mem->smmu_pages && i < mem->npages; ++i) {
		if (switch_gpu_smmu_is_ram_pa(mem->smmu_pages[i]))
			return 1;
	}
	return 0;
}

static int mem_new(const uint64_t *pas, uint32_t npages, u8 page, int compute_comp, int smmu_mode,
		   struct tgm_mem **pmem, uint64_t *lock_wait_ns)
{
	struct nvif_mem_ram_v0 args = {.version = 0, .dma = NULL, .sgl = NULL};
	struct tgm_mem *mem = NULL;
	const uint64_t *effective = pas;
	u64 smmu_iova = 0;
	u32 smmu_npages = 0;
	u64 *smmu_pages = NULL;
	u32 comp_pages = npages;
	u64 ctor_bytes = 0;
	u64 asked = 0;
	int ret = 0;
	if (tgm_gpu.stage < 2)
		return -ENODEV;
	mem = kzalloc(sizeof(*mem), GFP_KERNEL);
	if (!mem)
		return -ENOMEM;
	/* GM20B's L2 sits upstream of Tegra SMMU and tags lines by pre-SMMU address (BIT(34)|iova
	 * vs direct PA). Only canonical backing-owned memory acquires an SMMU IOVA: mode 1 compacts
	 * compressible allocations >= 64 KiB (tail-padding non-64 KiB multiples with the shared SMMU
	 * sink page); mode 2 compacts the 64 KiB-aligned prefix of uncompressed allocations under
	 * the headroom reserve, keeping any tail on direct PA. */
	if (smmu_mode == 1 && compute_comp && switch_gpu_smmu_should_map(pas, npages) &&
	    mem_smmu_pages_unique(pas, npages)) {
		const u32 padded = switch_gpu_smmu_padded_pages(npages);
		if (padded) {
			smmu_iova = padded > npages
					    ? switch_gpu_smmu_map_padded(pas, npages, padded)
					    : switch_gpu_smmu_map(pas, npages);
			if (smmu_iova)
				smmu_npages = padded;
		}
	} else if (smmu_mode == 2 && switch_gpu_smmu_should_map_big(pas, npages) &&
		   mem_smmu_pages_unique(pas, npages)) {
		const u32 prefix = switch_gpu_smmu_prefix_pages(npages);
		smmu_iova = switch_gpu_smmu_map_reserved(pas, prefix,
							 SWITCH_GPU_SMMU_UNCOMPRESSED_RESERVE);
		if (smmu_iova)
			smmu_npages = prefix;
	}
	if (smmu_iova) {
		const u32 alloc_pages = smmu_npages > npages ? smmu_npages : npages;
		smmu_pages = kmalloc_array(alloc_pages, sizeof(*smmu_pages), GFP_KERNEL);
		if (smmu_pages) {
			uint32_t i = 0;
			for (i = 0; i < smmu_npages; ++i) {
				const u64 page_iova = smmu_iova + ((u64)i << PAGE_SHIFT);
				smmu_pages[i] = switch_gpu_smmu_pa(page_iova);
			}
			for (; i < npages; ++i)
				smmu_pages[i] = pas[i];
		} else {
			switch_gpu_smmu_unmap(smmu_iova, smmu_npages);
			smmu_iova = 0;
			smmu_npages = 0;
		}
	}
	ret = mem_hold_ram(pas, smmu_npages, npages, &smmu_pages);
	if (ret) {
		if (smmu_iova)
			switch_gpu_smmu_unmap(smmu_iova, smmu_npages);
		kfree(smmu_pages);
		kfree(mem);
		return ret;
	}
	if (smmu_pages)
		effective = smmu_pages;
	if (smmu_npages > npages)
		comp_pages = smmu_npages;
	if (compute_comp)
		page = (u8)tgm_comp_page_shift(effective, comp_pages);
	args.dma = (dma_addr_t *)effective;
	mem->bytes = (u64)npages << PAGE_SHIFT;
	mem->page = page;
	mem->pages = effective;
	mem->npages = npages;
	mem->smmu_iova = smmu_iova;
	mem->smmu_npages = smmu_npages;
	mem->smmu_pages = smmu_pages;
	ctor_bytes = (page >= TGM_COMP_SHIFT && smmu_npages > npages)
			     ? ((u64)smmu_npages << PAGE_SHIFT)
			     : mem->bytes;
	asked = stats_on() && lock_wait_ns ? nvxnu_nanotime() : 0;
	tgm_gate_enter();
	mutex_lock(&tgm_gpu.mem_lock);
	if (asked)
		*lock_wait_ns = nvxnu_nanotime() - asked;
	ret = nvif_mem_ctor_type(&tgm_gpu.mmu, "bo", NVIF_CLASS_MEM_GF100, tgm_gpu.mem_type, page,
				 ctor_bytes, &args, sizeof(args), &mem->mem);
	if (!ret)
		mem_prepare_big_views(mem);
	mutex_unlock(&tgm_gpu.mem_lock);
	gate_leave();
	if (ret) {
		mem_release_ram(smmu_pages, npages);
		if (smmu_iova)
			switch_gpu_smmu_unmap(smmu_iova, smmu_npages);
		kfree(smmu_pages);
		kfree(mem);
		return ret;
	}
	*pmem = mem;
	return 0;
}

int tgm_mem_new(struct tgm_vm *vm, const uint64_t *pas, uint32_t npages, struct tgm_mem **pmem)
{
	(void)vm;
	return mem_new(pas, npages, PAGE_SHIFT, 0, 0, pmem, NULL);
}

int tgm_mem_new_waited(struct tgm_vm *vm, const uint64_t *pas, uint32_t npages,
		       struct tgm_mem **pmem, uint64_t *lock_wait_ns)
{
	(void)vm;
	return mem_new(pas, npages, PAGE_SHIFT, 0, 0, pmem, lock_wait_ns);
}

/* The common backing retains this memory object and its tag reference through final physical retirement.
 * Imports use ordinary memory objects and cannot create an independently tagged view of these pages. */
int tgm_mem_new_exclusive(struct tgm_vm *vm, const uint64_t *pas, uint32_t npages,
			  struct tgm_mem **pmem)
{
	const int comp = tgm_gpu.stage >= 2 && tgm_gpu.device->ltc->num_tags;
	(void)vm;
	return mem_new(pas, npages, PAGE_SHIFT, comp, 0, pmem, NULL);
}

int tgm_mem_new_exclusive_smmu(struct tgm_vm *vm, const uint64_t *pas, uint32_t npages,
			       struct tgm_mem **pmem)
{
	const int comp = tgm_gpu.stage >= 2 && tgm_gpu.device->ltc->num_tags;
	(void)vm;
	return mem_new(pas, npages, PAGE_SHIFT, comp, comp ? 1 : 0, pmem, NULL);
}

int tgm_mem_new_smmu_big(struct tgm_vm *vm, const uint64_t *pas, uint32_t npages,
			 struct tgm_mem **pmem)
{
	(void)vm;
	return mem_new(pas, npages, PAGE_SHIFT, 0, 2, pmem, NULL);
}

int tgm_mem_can_compress(const struct tgm_mem *mem)
{
	return mem && mem->page >= TGM_COMP_SHIFT;
}

int tgm_mem_is_smmu(const struct tgm_mem *mem)
{
	return mem && mem->smmu_iova != 0;
}

void tgm_mem_del(struct tgm_mem **pmem)
{
	struct tgm_mem *mem = *pmem;
	u64 smmu_iova = 0;
	if (!mem)
		return;
	smmu_iova = mem->smmu_iova;
	tgm_gate_enter();
	mutex_lock(&tgm_gpu.mem_lock);
	mem_big_views_drop(mem);
	nvif_mem_dtor(&mem->mem);
	mutex_unlock(&tgm_gpu.mem_lock);
	/* L2 lines are tagged by the pre-SMMU address: none may outlive the IOVA's mapping. nvkm_ltc_invalidate flushes
	 * first. */
	if (smmu_iova && l2_on())
		nvkm_ltc_invalidate(tgm_gpu.device->ltc);
	gate_leave();
	mem_release_ram(mem->smmu_pages, mem->npages);
	if (smmu_iova)
		switch_gpu_smmu_unmap(smmu_iova, mem->smmu_npages);
	kfree(mem->smmu_pages);
	kfree(mem);
	*pmem = NULL;
}

/* A retirement batch's memory whose pages the GPU reaches through the SMMU (a window IOVA, or holds in GPUB's view of RAM)
 * keeps them mapped until the batch's L2 invalidate, which flushes first: a dirty line it writes back must find its page
 * still mapped. The backing's pages go back to the VM only after that (SwitchGpuAllocatedMemory.cpp flushed() /
 * switch_gpu_backing_release_retired). */
void tgm_mem_del_later(struct tgm_mem **pmem, struct tgm_mem **later)
{
	struct tgm_mem *mem = *pmem;
	if (!mem || (!mem->smmu_iova && !mem_holds_ram(mem))) {
		tgm_mem_del(pmem);
		return;
	}
	tgm_gate_enter();
	mutex_lock(&tgm_gpu.mem_lock);
	mem_big_views_drop(mem);
	nvif_mem_dtor(&mem->mem);
	mutex_unlock(&tgm_gpu.mem_lock);
	gate_leave();
	mem->later = *later;
	*later = mem;
	*pmem = NULL;
}

void tgm_mem_del_release(struct tgm_mem *later)
{
	while (later) {
		struct tgm_mem *next = later->later;
		if (TGM_STATS)
			__atomic_fetch_add(&tgm_retire_objects, 1, __ATOMIC_RELAXED);
		mem_release_ram(later->smmu_pages, later->npages);
		if (later->smmu_iova)
			switch_gpu_smmu_unmap(later->smmu_iova, later->smmu_npages);
		kfree(later->smmu_pages);
		kfree(later);
		later = next;
	}
}

void tgm_mem_del_finish(struct tgm_mem *later)
{
	if (!later)
		return;
	if (l2_on()) {
		const u64 began = TGM_STATS ? nvxnu_nanotime() : 0;

		tgm_gate_enter();
		nvkm_ltc_invalidate(tgm_gpu.device->ltc);
		gate_leave();
		if (TGM_STATS) {
			__atomic_fetch_add(&tgm_retire_invalidates, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&tgm_retire_invalidate_ns, nvxnu_nanotime() - began,
					   __ATOMIC_RELAXED);
		}
	}
	tgm_mem_del_release(later);
}

#include "SwitchGpuVmMap.h"
#include "SwitchGpuVmSparse.h"

int tgm_cbc_info(struct tgm_cbc_info *out)
{
	struct nvkm_ltc *ltc = NULL;
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (tgm_gpu.stage < 2 || !tgm_gpu.device || !tgm_gpu.device->ltc)
		return -ENODEV;
	ltc = tgm_gpu.device->ltc;
	if (!ltc->num_tags || !ltc->cbc_pa || !ltc->cbc_bytes)
		return -ENODEV;
	out->pa = ltc->cbc_pa;
	out->bytes = ltc->cbc_bytes;
	out->tag_base = ltc->tag_base;
	out->num_tags = ltc->num_tags;
	out->ltc_nr = ltc->ltc_nr;
	out->lts_nr = ltc->lts_nr;
	out->param = ltc->cbc_param;
	return 0;
}

int tgm_mem_comptags(struct tgm_mem *mem, uint32_t *offset, uint32_t *lines,
		     uint64_t *pre_smmu_base, bool *contiguous)
{
	struct nvkm_memory *memory = NULL;
	bool contig = false;
	uint32_t off = 0;
	uint32_t len = 0;
	int ret = -ENOENT;

	if (!mem || !mem->pages || !mem->npages || !tgm_gpu.device || !tgm_gpu.device->fb)
		return -EINVAL;
	if (mem->smmu_iova && mem->smmu_npages >= mem->npages) {
		contig = true;
	} else {
		uint32_t i = 0;
		contig = true;
		for (i = 1; i < mem->npages; ++i) {
			if (mem->pages[i] != mem->pages[0] + ((uint64_t)i << PAGE_SHIFT)) {
				contig = false;
				break;
			}
		}
	}
	if (pre_smmu_base)
		*pre_smmu_base = mem->pages[0];
	if (contiguous)
		*contiguous = contig;
	memory = nvkm_umem_search((struct nvkm_client *)tgm_gpu.client.object.priv,
				  mem->mem.object.handle);
	if (IS_ERR_OR_NULL(memory))
		return -ENOENT;
	mutex_lock(&tgm_gpu.device->fb->tags.mutex);
	if (memory->tags && memory->tags->mn && memory->tags->mn->length) {
		off = memory->tags->mn->offset;
		len = memory->tags->mn->length;
		ret = 0;
	}
	mutex_unlock(&tgm_gpu.device->fb->tags.mutex);
	nvkm_memory_unref(&memory);
	if (!ret) {
		if (offset)
			*offset = off;
		if (lines)
			*lines = len;
	}
	return ret;
}

/* Every user channel, so a CPU reader outside the GPU client can wait for all GPU work (tegra_gm20b_sync_for_cpu). */
/* An empty list head points at itself. */
/* NOLINTNEXTLINE(misc-static-initialization-cycle) */
LIST_HEAD(tgm_live_chans);
DEFINE_MUTEX(tgm_live_lock);
u64 tgm_live_ids;
