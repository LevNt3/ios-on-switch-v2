// SPDX-License-Identifier: MIT
// Where the user client's memory work runs, which no host model of it runs: spares of 128 KiB units are made by the
// refill thread alone; BoAlloc and BoImport make their BO without the connection lock and publish it without closing the
// submit gate, a VmBind closes it only to cut, SubmitJob reads only published tables, and retirement frees what left
// them only after taking every submit lock once.
#include <gtest/gtest.h>

#include <string>

#include "bazel/testing/source_text.h"

using switch_ios::test::Block;
using switch_ios::test::CodeText;
using switch_ios::test::SourceText;

namespace
{
std::string unit(const char *name)
{
	return SourceText(std::string("../") + name);
}
}  // namespace

TEST(GM20BMemSource, OnlyTheRefillThreadMakesSparesOfUnits)
{
	const std::string pool = unit("TegraGM20BUserClientSpares.cpp");
	const CodeText make = Block(
		pool, "bool spareBuffer(SparePool *p, switch_gpu_spare_kind kind, uint64_t bytes,");
	EXPECT_TRUE(make.before("switch_gpu_cached_buffer_units(bytes, buffer)",
				"switch_gpu_cached_buffer_pages(bytes, buffer)"));
	EXPECT_EQ(CodeText(pool).count("spareMake("), 2u)
		<< "its definition and spareRefillWork's call";
	EXPECT_TRUE(Block(pool, "void spareRefillWork(SparePool *p)").has("spareMake(p, slot)"));
	const CodeText alloc =
		Block(unit("TegraGM20BUserClientBo.cpp"), "IOReturn AGXDeviceUserClient::boAlloc(");
	EXPECT_FALSE(alloc.has("switch_gpu_cached_buffer_units"));
	EXPECT_TRUE(alloc.has("if (in->flags & TegraGM20BBoContiguous) options |= "
			      "kIOMemoryPhysicallyContiguous;"));
	EXPECT_EQ(alloc.count("kIOMemoryPhysicallyContiguous"), 1u);
}

TEST(GM20BMemSource, AUnitIsOneAlignedContiguousRun)
{
	const std::string buffer = unit("SwitchGpuCachedBuffer.cpp");
	EXPECT_TRUE(Block(buffer, "bool switch_gpu_cached_buffer_units(")
			    .has("freshBuffer(bytes, SWITCH_GPU_SPARE_UNIT_BYTES, "
				 "SWITCH_IOKIT_FRESH_CACHED, out)"));
	EXPECT_TRUE(Block(buffer, "bool switch_gpu_cached_buffer_alone(")
			    .has("getRetainCount() == (buffer.map ? 2 : 1)"));
}

// K17: a BoImport wire blocked past 50 ms (25 Nov: 658 ms at 0% CPU) names its VM wait through the kernel's stall
// watch, debug kernels only, armed for the wire alone
// S5's comment names the order the GPU runs (review-memory3 should-fix 4): a host-written job's acquire writes the L2
// back and invalidates it with no drain unless the TLB changed, and the external fence drains and writes back again
TEST(GM20BMemSource, TheRetirementFlushIsDocumentedInTheOrderItIsEmitted)
{
	const std::string header = SourceText("../TegraGM20BGpu.h");
	EXPECT_NE(
		header.find(
			"acquire runs L2_FLUSH_DIRTY then L2_SYSMEM_INVALIDATE\n * with no drain"),
		std::string::npos);
	EXPECT_EQ(
		header.find("WFI, FB_FLUSH, L2_FLUSH_DIRTY, FB_FLUSH\n * and L2_SYSMEM_INVALIDATE"),
		std::string::npos);
	const std::string exec = SourceText("../gpu_exec.c");
	const size_t acquire = exec.find("if (l2_inval) {");
	ASSERT_NE(acquire, std::string::npos);
	const size_t flush = exec.find("NVB06F_MEM_OP_D_OPERATION_L2_FLUSH_DIRTY", acquire);
	const size_t invalidate =
		exec.find("NVB06F_MEM_OP_D_OPERATION_L2_SYSMEM_INVALIDATE", acquire);
	const size_t drain = exec.find("if (tlb_full) {", acquire);
	ASSERT_NE(invalidate, std::string::npos);
	EXPECT_LT(flush, invalidate);
	EXPECT_LT(drain, flush)
		<< "the WFI and FB_FLUSH ahead of the flush are the unmap TLB change's alone";
	EXPECT_NE(exec.find("PUSH_NVSQ(&chan->chan.push, NV906F, NVB06F_WFI, 0);", drain),
		  std::string::npos);
}

TEST(GM20BMemSource, ABlockedImportWireNamesItsWait)
{
	const CodeText import = Block(unit("TegraGM20BUserClientImport.cpp"),
				      "IOReturn AGXDeviceUserClient::boImport(");
	EXPECT_TRUE(
		import.before("switch_stall_watch_begin(current_thread(), 50000000ULL,",
			      "wire[i] = bo->wired ? bo->wired->prepare() : kIOReturnNoMemory;"));
	EXPECT_TRUE(import.before("wire[i] = bo->wired ? bo->wired->prepare() : kIOReturnNoMemory;",
				  "switch_stall_watch_end(watch);"));
	EXPECT_TRUE(import.before("switch_stall_watch_end(watch);", "lap(0);"));
}

TEST(GM20BMemSource, BoAllocAndBoImportBuildOutsideTheConnectionLock)
{
	const CodeText run = Block(unit("TegraGM20BUserClientDispatch.cpp"),
				   "IOReturn AGXDeviceUserClient::run(");
	EXPECT_TRUE(run.before("return boAlloc(", "switch_gpu_method_closes_gate(method)"));
	EXPECT_TRUE(run.before("return boImport(", "switch_gpu_method_closes_gate(method)"));
	EXPECT_EQ(run.count("boAlloc("), 1u);
	EXPECT_EQ(run.count("boImport("), 1u);
	const CodeText import = Block(unit("TegraGM20BUserClientImport.cpp"),
				      "IOReturn AGXDeviceUserClient::boImport(");
	EXPECT_EQ(import.count("IOLockLock(lock_);"), 1u);
	EXPECT_TRUE(import.before("bo->wired->prepare()", "IOLockLock(lock_);"));
	EXPECT_TRUE(import.before("tgm_mem_new_waited(", "IOLockLock(lock_);"));
	EXPECT_TRUE(import.before("lap(3);", "IOLockLock(lock_);"));
	EXPECT_TRUE(import.between("IOLockLock(lock_);", "IOLockUnlock(lock_);")
			    .has("publishBo(bo, false)"));
	EXPECT_FALSE(import.has("beginMutation"));
	const std::string bo = unit("TegraGM20BUserClientBo.cpp");
	const CodeText alloc = Block(bo, "IOReturn AGXDeviceUserClient::boAlloc(");
	EXPECT_EQ(alloc.count("IOLockLock(lock_);"), 2u);
	EXPECT_TRUE(alloc.between("IOLockLock(lock_);", "IOLockUnlock(lock_);")
			    .has("const BoCharge charge = chargeBo(in);"));
	EXPECT_TRUE(alloc.before("const BoCharge charge = chargeBo(in);",
				 "spareTake(in->bytes, spareKind, charge.critical)"));
	EXPECT_TRUE(alloc.before("cleanZeros(va, backing);",
				 "ret = settleBo(in, charge, bo, ret, chunksRefused, system);"));
	EXPECT_FALSE(alloc.has("beginMutation"));
	EXPECT_TRUE(
		Block(bo, "IOReturn AGXDeviceUserClient::settleBo(").has("publishBo(bo, true)"));
	const CodeText publish = Block(bo, "IOReturn AGXDeviceUserClient::publishBo(");
	EXPECT_TRUE(publish.before("submitGate_.closed()", "boIndex_.insert(bo->handle, bo);"));
	EXPECT_FALSE(publish.has("beginMutation"));
}

TEST(GM20BMemSource, VmBindPublishesSnapshotsWithoutClosingSubmitGate)
{
	const std::string channel = unit("TegraGM20BUserClientChannel.cpp");
	const CodeText bind = Block(channel, "IOReturn AGXDeviceUserClient::vmBind(");
	EXPECT_FALSE(bind.has("beginMutation"));
	EXPECT_TRUE(bind.before("BindingTable::prepare(nbinds_ + 2 * count)",
				"bindOp(in->ops[i], changed)"));
	EXPECT_TRUE(bind.before("bindOp(in->ops[i], changed)", "publishBindings(snapshot);"));
	const CodeText ensure = Block(channel, "void AGXDeviceUserClient::ensurePitchRowsLocked(");
	EXPECT_TRUE(ensure.has("tgm_tiled_untile_for_pitch(coh, 2)"));
	EXPECT_FALSE(ensure.has("tgm_coherency_layout("));
	EXPECT_FALSE(ensure.has("bo->layoutAsked ||"));
	const CodeText op = Block(channel, "IOReturn AGXDeviceUserClient::bindOp(");
	EXPECT_TRUE(op.has("switch_refusal(\"vm-bind\", \"tiled-as-pitch\""));
	EXPECT_TRUE(Block(channel, "const uint32_t *AGXDeviceUserClient::pushView(")
			    .has("hit = bindTable_.find(va, bytes);"));
}

TEST(GM20BMemSource, SubmitJobReadsOnlyPublishedTables)
{
	const CodeText uses = Block(unit("TegraGM20BUserClientJobSubmit.cpp"),
				    "IOReturn AGXDeviceUserClient::runJobUses(");
	EXPECT_TRUE(uses.has("BindingTable::findIn(bindSnap, use.handle, bytes ? bytes : 1)"));
	EXPECT_TRUE(uses.has("findBo(use.handle)"));
	EXPECT_FALSE(uses.has("binds_"));
	EXPECT_FALSE(uses.has("bos_"));
}

TEST(GM20BMemSource, RetirementFreesWhatLeftTheTablesAfterEverySubmitLock)
{
	const std::string retirement = unit("SwitchGpuClientRetirement.h");
	const CodeText batch = Block(retirement, "void AGXDeviceUserClient::retireBatch()");
	EXPECT_TRUE(batch.before("Left left = {release, boIndex_.takeRetired(), "
				 "bindTable_.takeRetired()",
				 "IOLockWakeup(lock_, &retired_, false); IOLockUnlock(lock_);"));
	EXPECT_TRUE(batch.before("IOLockWakeup(lock_, &retired_, false); IOLockUnlock(lock_);",
				 "if (!left.bos && !left.indexes && !left.bindings)"));
	EXPECT_TRUE(batch.has("const bool mutation = submitGate_.mutating();"));
	EXPECT_TRUE(
		batch.has("if (!mutation && passSubmitters(false)) { dropLeft(left); return; }"));
	EXPECT_TRUE(batch.before("keepLeft(left);", "thread_call_enter(releaseCall_);"));
	EXPECT_FALSE(batch.has("passSubmitters(true)"))
		<< "retireBatch never waits for a submit lock";
	const CodeText left = Block(retirement, "void AGXDeviceUserClient::releaseLeft()");
	EXPECT_TRUE(left.before("left_ = {};", "IOLockUnlock(lock_);"));
	EXPECT_TRUE(left.between("left_ = {};", "IOLockUnlock(lock_);")
			    .has("submitGate_.waitMutationEnd(lock_);"));
	EXPECT_TRUE(left.before("passSubmitters(true);", "dropLeft(left);"));
	EXPECT_FALSE(Block(retirement, "bool AGXDeviceUserClient::passSubmitters(bool wait)")
			     .has("lock_"));
	const CodeText free = Block(retirement, "IOReturn AGXDeviceUserClient::freeBo(Bo **p)");
	const CodeText gated = Block(retirement, "IOReturn AGXDeviceUserClient::boFree(");
	EXPECT_FALSE(gated.has("beginMutation"));
	EXPECT_TRUE(gated.has("freeBo(p)"));
	EXPECT_TRUE(free.before("boIndex_.erase(bo->handle);", "queueZombie(bo);"));
	EXPECT_TRUE(free.before("publishBindings(snapshot);", "queueZombie(bo);"));
	EXPECT_TRUE(free.before("BindingTable::prepare(nbinds_)", "*p = bo->next;"));
	EXPECT_EQ(CodeText(retirement).count("releaseBo("), 2u)
		<< "dropLeft's, after a pass of the submit locks, and reap's at close";
}

// A new surface's zero-filled pages are cleaned by the prefault's thread call, which keeps them wired for the first
// import; that import cleans on the CPU only when tegra_gm20b_import_cleans says so (gm20b_prefault_test).
TEST(GM20BMemSource, TheFirstImportOfASurfaceCleanedAtCreationCleansNothing)
{
	const std::string prefault = unit("TegraGM20BSurfacePrefault.cpp");
	const CodeText fault = Block(prefault, "void faultIn(Prefault *p, const Created &c)");
	EXPECT_TRUE(fault.before("memory->prepare(kIODirectionInOut)", "pmap_clear_modify(page)"));
	EXPECT_TRUE(fault.before("pmap_clear_modify(page)", "clean(memory)"));
	EXPECT_TRUE(
		fault.has("if (record && watched && !pressure() && clean(memory)) hold(p, memory, "
			  "record); else memory->complete(kIODirectionInOut);"));
	const CodeText hold = Block(prefault, "void hold(Prefault *p, IOMemoryDescriptor *memory,");
	EXPECT_TRUE(hold.before("p->held.hold(memory, deadline)", "tgm_record_imported(record)"));
	const CodeText take =
		Block(prefault, "extern \"C\" IOMemoryDescriptor *tegra_gm20b_prefault_take(");
	EXPECT_TRUE(take.before("p->held.take(memory)", "pmap_is_modified(page)"));
	EXPECT_TRUE(take.has("if (!written) return held; giveBack(held); return nullptr;"));
	const CodeText import = Block(unit("TegraGM20BUserClientImport.cpp"),
				      "IOReturn AGXDeviceUserClient::boImport(");
	EXPECT_TRUE(import.before("const CreationWiring creation(in->surface_id, task_);",
				  "bo->wired->prepare()"));
	EXPECT_TRUE(import.has(
		"const bool cleans = tegra_gm20b_import_cleans(covered, creation.held(), "
		"fresh != 0, gpuWrites != 0); if (cleans) { if (bo->readOnly) "
		"tgm_cpu_clean_pages(bo->pas, bo->npages); else "
		"tgm_cpu_clean_inval_pages(bo->pas, bo->npages); }"));
	EXPECT_EQ(CodeText(unit("TegraGM20BRecord.cpp")).count("__ATOMIC_SEQ_CST"), 2u);
}

TEST(GM20BMemSource, TiledPagesNeverBypassFaultHookViaPrefaultOrWire)
{
	const CodeText remap =
		Block(unit("TegraGM20BSurfaceClient.cpp"), "extern \"C\" int tgm_cpu_view_remap(");
	EXPECT_TRUE(remap.has("kIOMapAnywhere | kIOMapPrefault"));

	const CodeText import = Block(unit("TegraGM20BUserClientImport.cpp"),
				      "IOReturn AGXDeviceUserClient::boImport(");
	EXPECT_TRUE(import.before("bo->coh = tgm_coherency_add(",
				  "tgm_cpu_disconnect_pages(bo->pas, bo->npages)"));

	const CodeText channel = Block(unit("TegraGM20BUserClientChannel.cpp"),
				       "IOReturn AGXDeviceUserClient::bindOp(");
	EXPECT_TRUE(channel.has("!tgm_coh_pitch_mapped(bo->coh)"));

	for (const char *tree : {"xnu-10063.141.1", "xnu-12377.121.6"}) {
		SCOPED_TRACE(tree);
		const std::string vmMap =
			SourceText(std::string("../../../kernel/") + tree + "/osfmk/vm/vm_map.c");
		EXPECT_NE(vmMap.find("switch_vm_tiled_page_maybe(UPL_PHYS_PAGE(page_list, i))"),
			  std::string::npos);

		const std::string vmFault =
			SourceText(std::string("../../../kernel/") + tree + "/osfmk/vm/vm_fault.c");
		const CodeText enter = Block(vmFault, "vm_fault_enter(");
		EXPECT_TRUE(enter.before("switch_vm_tiled_page_maybe(VM_PAGE_GET_PHYS_PAGE(m))",
					 "vm_fault_pmap_enter_with_object_lock("));
		EXPECT_FALSE(enter.has("wired && pmap != PMAP_NULL"));
		const CodeText wireFast = Block(vmFault, "vm_fault_wire_fast(");
		EXPECT_TRUE(wireFast.before("switch_vm_tiled_page_maybe(VM_PAGE_GET_PHYS_PAGE(m))",
					    "vm_fault_enter("));
		const CodeText faultInt = Block(vmFault, "vm_fault_internal(");
		EXPECT_FALSE(faultInt.has("!caller_pmap && !wired &&"));
	}
}
