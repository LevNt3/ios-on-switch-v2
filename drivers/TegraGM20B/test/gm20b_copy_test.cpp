// SPDX-License-Identifier: MIT
// TegraGM20BCopyPush.h on the host, through gm20b_ce_model.h: a plane copy's push leaves the destination exactly the source's
// rows at the new pitch (pitch sources of every alignment CoreVideo gives, a block-linear surface read as its rows, both
// planes of a two-plane picture) and nothing else, waits for the source's GPU writers and the asked syncpoint before the
// copy, and increments the asked syncpoint only after the copy is in DRAM.
#include <cstdint>
#include <cstring>
#include <vector>
#include <gtest/gtest.h>
#include "drivers/TegraGM20B/TegraGM20BCopyPush.h"
#include "drivers/TegraGM20B/TegraGM20BLayout.h"
#include "gm20b_ce_model.h"

namespace
{
constexpr uint64_t kSrcVa = 8ull << 32, kDstVa = 9ull << 32;
constexpr uint8_t kUntouched = 0xa5;

std::vector<uint8_t> pattern(size_t n, uint32_t seed)
{
	std::vector<uint8_t> v(n);
	for (size_t i = 0; i < n; i++)
		v[i] = uint8_t(i * 2654435761u >> 11 ^ seed);
	return v;
}

// Runs `job` (its VAs filled in here) over `src` into a destination of `dstBytes`
std::vector<uint8_t> copy(tgm_copy_job job, const std::vector<uint8_t> &src, uint64_t srcOffset,
			  uint64_t dstBytes, uint64_t dstOffset,
			  const std::vector<tgm_relayout_wait> &waits = {},
			  std::vector<CopyEngine::Syncpt> *syncpts = nullptr)
{
	std::vector<uint8_t> s = src, d(dstBytes, kUntouched);
	Memory memory;
	memory.map(kSrcVa, s);
	memory.map(kDstVa, d);
	job.src_va = kSrcVa + srcOffset;
	job.dst_va = kDstVa + dstOffset;
	uint32_t w[TGM_COPY_DWORDS];
	const uint32_t n = tgm_copy_push(w, &job, waits.data(), uint32_t(waits.size()));
	EXPECT_LE(n, TGM_COPY_DWORDS);
	CopyEngine ce(memory);
	ce.run(w, n);
	EXPECT_FALSE(ce.fault);
	EXPECT_EQ(ce.launches, 1u);
	EXPECT_EQ(ce.acquires.size(), waits.size());
	for (size_t i = 0; i < waits.size() && i < ce.acquires.size(); i++)
		EXPECT_EQ(ce.acquires[i], std::make_pair(waits[i].va, waits[i].seqno));
	if (syncpts)
		*syncpts = ce.syncpts;
	EXPECT_EQ(s, src) << "the source is never written";
	return d;
}

tgm_copy_job rowsJob(uint32_t srcPitch, uint32_t dstPitch, uint32_t rowBytes, uint32_t rows)
{
	return {0,
		0,
		srcPitch,
		dstPitch,
		rowBytes,
		rows,
		nullptr,
		nullptr,
		TEGRA_GM20B_CE_NO_SYNCPT,
		0,
		TEGRA_GM20B_CE_NO_SYNCPT,
		0};
}

void expectRows(const std::vector<uint8_t> &d, uint64_t dstOffset, uint32_t dstPitch,
		const uint8_t *want, uint32_t wantPitch, uint32_t rowBytes, uint32_t rows)
{
	for (uint64_t i = 0; i < d.size(); i++) {
		const bool inside = i >= dstOffset && (i - dstOffset) % dstPitch < rowBytes &&
				    (i - dstOffset) / dstPitch < rows;
		if (!inside) {
			ASSERT_EQ(d[i], kUntouched) << "byte " << i << " outside the plane";
			continue;
		}
		const uint64_t y = (i - dstOffset) / dstPitch, x = (i - dstOffset) % dstPitch;
		ASSERT_EQ(d[i], want[y * wantPitch + x]) << "row " << y << " byte " << x;
	}
}

// CoreVideo's 64-byte row alignment (and 16, 192, and an unaligned one) into VIC's 256-byte pitch, and back
TEST(Copy, RowsLandAtTheNewPitch)
{
	struct Shape {
		uint32_t rowBytes, srcPitch, rows;
	};

	for (const Shape c :
	     {Shape{720, 768, 9}, Shape{1280, 1280, 4}, Shape{1920 * 4, 1920 * 4 + 64, 3},
	      Shape{360, 384, 7}, Shape{100, 112, 5}, Shape{48, 64, 1}, Shape{4, 16, 6}}) {
		for (const bool toVic : {true, false}) {
			const uint32_t vicPitch = (c.rowBytes + 255) & ~255u;
			const uint32_t from = toVic ? c.srcPitch : vicPitch,
				       to = toVic ? vicPitch : c.srcPitch;
			const uint64_t srcOffset = 48, dstOffset = 4096;
			const std::vector<uint8_t> src =
				pattern(srcOffset + uint64_t(from) * c.rows, c.rowBytes);
			const std::vector<uint8_t> d =
				copy(rowsJob(from, to, c.rowBytes, c.rows), src, srcOffset,
				     dstOffset + uint64_t(to) * c.rows + 512, dstOffset);
			SCOPED_TRACE(testing::Message() << c.rowBytes << " bytes x " << c.rows
							<< ", " << from << " -> " << to);
			expectRows(d, dstOffset, to, src.data() + srcOffset, from, c.rowBytes,
				   c.rows);
		}
	}
}

// NV12: the luma plane and the half-height chroma plane after it, each its own copy into the bounce's two planes
TEST(Copy, BothPlanesOfATwoPlanePicture)
{
	const uint32_t w = 720, h = 480, srcPitch = 768, dstPitch = 768;
	const uint64_t chroma = uint64_t(srcPitch) * h, dstChroma = uint64_t(dstPitch) * h;
	const std::vector<uint8_t> src = pattern(chroma + uint64_t(srcPitch) * h / 2, 7);
	const std::vector<uint8_t> luma =
		copy(rowsJob(srcPitch, dstPitch, w, h), src, 0, dstChroma, 0);
	expectRows(luma, 0, dstPitch, src.data(), srcPitch, w, h);
	const std::vector<uint8_t> cbcr = copy(rowsJob(srcPitch, dstPitch, w, h / 2), src, chroma,
					       uint64_t(dstPitch) * h / 2, 0);
	expectRows(cbcr, 0, dstPitch, src.data() + chroma, srcPitch, w, h / 2);
}

// A block-linear surface (the kernel tiled it) is read as the rows a CPU lock sees
TEST(Copy, ABlockLinearSurfaceIsReadAsItsRows)
{
	struct Shape {
		uint32_t w, h, bpp;
	};

	for (const Shape c : {Shape{720, 1280, 4}, Shape{64, 64, 4}, Shape{100, 60, 2},
			      Shape{33, 43, 1}, Shape{86, 86, 8}}) {
		tgm_layout l;
		ASSERT_TRUE(tgm_layout_tiled(c.w, c.h, c.bpp, &l));
		const uint32_t rowBytes = c.w * c.bpp, dstPitch = (rowBytes + 255) & ~255u;
		const std::vector<uint8_t> rows = pattern(uint64_t(rowBytes) * c.h, c.w);
		std::vector<uint8_t> texels(l.bytes, 0);
		tgm_layout_write(&l, texels.data(), 0, 0, c.w, c.h, rows.data(), rowBytes);
		tgm_copy_job job = rowsJob(0, dstPitch, rowBytes, c.h);
		job.src_tiled = &l;
		const std::vector<uint8_t> d = copy(job, texels, 0, uint64_t(dstPitch) * c.h, 0);
		SCOPED_TRACE(testing::Message() << c.w << "x" << c.h << " bpp " << c.bpp);
		expectRows(d, 0, dstPitch, rows.data(), rowBytes, rowBytes, c.h);
	}
}

// VIC's rows into a block-linear destination surface: its texels are what a CPU lock's rows would write back
TEST(Copy, ABlockLinearDestinationGetsTheRowsAsItsTexels)
{
	struct Shape {
		uint32_t w, h, bpp;
	};

	for (const Shape c : {Shape{720, 1280, 4}, Shape{64, 64, 4}, Shape{100, 60, 2},
			      Shape{33, 43, 1}, Shape{86, 86, 8}}) {
		tgm_layout l;
		ASSERT_TRUE(tgm_layout_tiled(c.w, c.h, c.bpp, &l));
		const uint32_t rowBytes = c.w * c.bpp, srcPitch = (rowBytes + 255) & ~255u;
		const std::vector<uint8_t> src = pattern(uint64_t(srcPitch) * c.h, c.h);
		tgm_copy_job job = rowsJob(srcPitch, 0, rowBytes, c.h);
		job.dst_tiled = &l;
		const std::vector<uint8_t> d = copy(job, src, 0, l.bytes, 0);
		std::vector<uint8_t> want(l.bytes, kUntouched);
		tgm_layout_write(&l, want.data(), 0, 0, c.w, c.h, src.data(), srcPitch);
		SCOPED_TRACE(testing::Message() << c.w << "x" << c.h << " bpp " << c.bpp);
		EXPECT_EQ(d, want);
	}
}

TEST(Copy, ComponentRemapsUseEachSidesStrideAndKeepUnwrittenBytes)
{
	struct Remap {
		uint32_t bits, srcBytes, dstBytes, unit, from, to;
	};

	for (const Remap c : {Remap{0x01006660, 1, 2, 1, 0, 0}, Remap{0x03016066, 2, 8, 2, 0, 2},
			      Remap{0x00316662, 8, 2, 2, 2, 0}, Remap{0x00106660, 2, 1, 1, 0, 0}}) {
		for (const bool srcPitch : {false, true})
			for (const bool dstPitch : {false, true}) {
				SCOPED_TRACE(testing::Message() << std::hex << c.bits << " pitch "
								<< srcPitch << '/' << dstPitch);
				tgm_layout sl, dl;
				ASSERT_TRUE(tgm_layout_tiled(13, 11, c.srcBytes, &sl));
				ASSERT_TRUE(tgm_layout_tiled(13, 11, c.dstBytes, &dl));
				std::vector<uint8_t> s = pattern(sl.bytes, c.bits),
						     d(dl.bytes, kUntouched), want = d;
				const auto offset = [](const tgm_layout &l, bool pitch,
						       uint32_t bpp, uint32_t x, uint32_t y,
						       uint32_t byte) {
					return pitch ? uint64_t(y) * l.row_bytes + x * bpp + byte
						     : tgm_layout_offset_of(l.row_bytes, l.y_log2,
									    x * bpp + byte, y);
				};
				for (uint32_t y = 0; y < 5; ++y)
					for (uint32_t x = 0; x < 7; ++x)
						for (uint32_t byte = 0; byte < c.unit; ++byte)
							want[offset(dl, dstPitch, c.dstBytes, x + 4,
								    y + 5, c.to * c.unit + byte)] =
								s[offset(sl, srcPitch, c.srcBytes,
									 x + 2, y + 3,
									 c.from * c.unit + byte)];
				Memory memory;
				memory.map(kSrcVa, s, true);
				memory.map(kDstVa, d);
				CopyEngine ce(memory);
				ce.src = {0x1000u | uint32_t(sl.y_log2) << 4,
					  sl.row_bytes / c.srcBytes,
					  11,
					  1,
					  0,
					  2u | 3u << 16};
				ce.dst = {0x1000u | uint32_t(dl.y_log2) << 4,
					  dl.row_bytes / c.dstBytes,
					  11,
					  1,
					  0,
					  4u | 5u << 16};
				ce.m = {{0x0400, uint32_t(kSrcVa >> 32)},
					{0x0404, srcPitch ? 3 * sl.row_bytes + 2 * c.srcBytes : 0},
					{0x0408, uint32_t(kDstVa >> 32)},
					{0x040c, dstPitch ? 5 * dl.row_bytes + 4 * c.dstBytes : 0},
					{0x0410, sl.row_bytes},
					{0x0414, dl.row_bytes},
					{0x0418, 7},
					{0x041c, 5},
					{0x0708, c.bits}};
				ce.method(kCopySubchannel, 0x0300,
					  2u | 1u << 2 | 1u << 10 | (srcPitch ? 1u << 7 : 0) |
						  (dstPitch ? 1u << 8 : 0));
				ASSERT_FALSE(ce.fault);
				EXPECT_EQ(ce.launches, 1u);
				EXPECT_EQ(d, want);
				EXPECT_EQ(s, pattern(sl.bytes, c.bits));
			}
	}
}

// The source's GPU writers and VIC's syncpoint first, then the copy; the increment after the copy and the L2's write-back
TEST(Copy, WaitsComeFirstAndTheIncrementLast)
{
	tgm_copy_job job = rowsJob(768, 768, 720, 4);
	job.wait_syncpt = 21;
	job.wait_threshold = 1234;
	job.incr_syncpt = 22;
	const std::vector<tgm_relayout_wait> waits = {{0x100000040ull, 7, 5},
						      {0x100000080ull, 9, 6}};
	const std::vector<uint8_t> src = pattern(768 * 4, 3);
	std::vector<CopyEngine::Syncpt> syncpts;
	const std::vector<uint8_t> d = copy(job, src, 0, 768 * 4, 0, waits, &syncpts);
	expectRows(d, 0, 768, src.data(), 768, 720, 4);
	ASSERT_EQ(syncpts.size(), 1u + TGM_SYNCPT_INCRS);
	const CopyEngine::Syncpt first = syncpts.front(), last = syncpts.back();
	EXPECT_FALSE(first.incr);
	EXPECT_EQ(first.id, 21u);
	EXPECT_EQ(first.threshold, 1234u);
	EXPECT_EQ(first.launchesBefore, 0u);
	EXPECT_TRUE(last.incr);
	EXPECT_EQ(last.id, 22u);
	EXPECT_EQ(last.launchesBefore, 1u);
	EXPECT_TRUE(last.flushedBefore);
}

TEST(Copy, NoSyncpointMethodsWhenNoneIsAsked)
{
	const std::vector<uint8_t> src = pattern(64 * 2, 5);
	std::vector<CopyEngine::Syncpt> syncpts;
	copy(rowsJob(64, 256, 48, 2), src, 0, 512, 0, {}, &syncpts);
	EXPECT_TRUE(syncpts.empty());
}
}  // namespace

TEST(Copy, SyncpointReleaseFitsItsExactAdvertisedStorage)
{
	std::vector<uint32_t> words(TGM_SYNCPT_INCR_DWORDS);
	EXPECT_EQ(tgm_syncpt_incr(words.data(), 22), words.size());
	EXPECT_EQ(words[words.size() - 2], tgm_syncpt_header(0x0074));
	EXPECT_EQ(words.back(), (22u << 8) | 1u);
}

namespace
{
void checkLeanChannel(const uint32_t *words, uint32_t count)
{
	for (uint32_t at = 0; at < count;) {
		const uint32_t header = words[at++];
		const uint32_t subchannel = (header >> 13) & 7;
		const uint32_t method = (header & 0x1fff) * 4;
		const bool immediate = header >> 29 == 4;
		const uint32_t arguments = immediate ? 1 : (header >> 16) & 0x1fff;
		ASSERT_TRUE(immediate || header >> 29 == 1u);
		ASSERT_GT(arguments, 0u);
		ASSERT_LE(immediate ? 0 : arguments, count - at);
		if (subchannel == 0)
			EXPECT_LT(method + (arguments - 1) * 4, 0x100u);
		else {
			EXPECT_EQ(subchannel, 4u);
			EXPECT_GE(method, 0x100u);
		}
		at += immediate ? 0 : arguments;
	}
}
}

TEST(Copy, AllCopyAndRelayoutPacketsUseOnlyFifoMethodsAndCeSubchannel)
{
	const tgm_relayout_wait waits[] = {{0x400000, 7, 1}, {0x800000, 9, 2}};
	uint32_t words[TGM_COPY_DWORDS + TGM_RELAYOUT_DWORDS] = {};
	auto job = rowsJob(256, 256, 128, 16);
	job.wait_syncpt = 165;
	job.wait_threshold = 0xf0100000;
	job.incr_syncpt = 166;
	tgm_layout layout = {};
	ASSERT_TRUE(tgm_layout_tiled(64, 32, 4, &layout));
	for (unsigned variant = 0; variant < 4; ++variant) {
		job.src_tiled = (variant == 1 || variant == 3) ? &layout : nullptr;
		job.dst_tiled = (variant == 2 || variant == 3) ? &layout : nullptr;
		checkLeanChannel(words, tgm_copy_push(words, &job, waits, 2));
	}
	for (unsigned operation = TGM_RELAYOUT_TO_ROWS; operation <= TGM_RELAYOUT_UNTILE_IN_PLACE;
	     ++operation) {
		const tgm_relayout_move move = {
			0x100000, 0x200000, 0x300000, 256, tgm_relayout_op(operation),
			16384,    0x400000};
		checkLeanChannel(words, tgm_relayout_push(words, &layout, &move, waits, 2));
	}
	tgm_fill_job fill = {0x100000, 256, 128, 16, nullptr, 0x12345678u, 0, 165, 99, 166};
	uint32_t fillWords[TGM_FILL_DWORDS] = {};
	checkLeanChannel(fillWords, tgm_fill_push(fillWords, &fill, waits, 2));
	fill.dst_pitch = fill.row_bytes = 300 * 1024 + 3;
	fill.rows = 1;
	fill.byte_fill = 1;
	fill.dst_va = 0x100001;
	checkLeanChannel(fillWords, tgm_fill_push(fillWords, &fill, waits, 2));
	fill.dst_va = 0x100000;
	fill.dst_tiled = &layout;
	fill.byte_fill = 0;
	checkLeanChannel(fillWords, tgm_fill_push(fillWords, &fill, waits, 2));
}

TEST(Copy, BlockLinearToBlockLinearCopiesAcrossLayoutsAndBpp)
{
	struct Shape {
		uint32_t w, h, bpp;
	};

	for (const Shape c : {Shape{72, 96, 4}, Shape{64, 48, 16}, Shape{45, 33, 8},
			      Shape{100, 60, 2}, Shape{33, 43, 1}}) {
		tgm_layout srcLayout = {}, dstLayout = {};
		ASSERT_TRUE(tgm_layout_tiled(c.w, c.h, c.bpp, &srcLayout));
		dstLayout = srcLayout;
		dstLayout.y_log2 = srcLayout.y_log2 ? uint8_t(srcLayout.y_log2 - 1) : 1;
		dstLayout.row_bytes = srcLayout.row_bytes + 64;
		const uint32_t dstBlockRows = 8u << dstLayout.y_log2;
		dstLayout.rows = (c.h + dstBlockRows - 1) / dstBlockRows * dstBlockRows;
		dstLayout.align = std::max<uint64_t>(512ULL << dstLayout.y_log2, 4096);
		dstLayout.bytes =
			((uint64_t)dstLayout.row_bytes * dstLayout.rows + dstLayout.align - 1) /
			dstLayout.align * dstLayout.align;

		const uint32_t rowBytes = c.w * c.bpp;
		const std::vector<uint8_t> rows = pattern(uint64_t(rowBytes) * c.h, c.w ^ c.bpp);
		std::vector<uint8_t> srcTiled(srcLayout.bytes, 0);
		tgm_layout_write(&srcLayout, srcTiled.data(), 0, 0, c.w, c.h, rows.data(),
				 rowBytes);

		tgm_copy_job job = rowsJob(0, 0, rowBytes, c.h);
		job.src_tiled = &srcLayout;
		job.dst_tiled = &dstLayout;
		const std::vector<uint8_t> dstTiled = copy(job, srcTiled, 0, dstLayout.bytes, 0);
		std::vector<uint8_t> gotRows(uint64_t(rowBytes) * c.h, 0);
		tgm_layout_read(&dstLayout, dstTiled.data(), 0, 0, c.w, c.h, gotRows.data(),
				rowBytes);
		SCOPED_TRACE(testing::Message() << c.w << "x" << c.h << " bpp " << c.bpp);
		EXPECT_EQ(gotRows, rows);
	}
}

TEST(Copy, OffloadThresholdMatchesSixtyFourKiB)
{
	EXPECT_EQ(TEGRA_GM20B_CE_OFFLOAD_MIN_BYTES, 64u << 10);
	EXPECT_FALSE(tgm_ce_should_offload(0));
	EXPECT_FALSE(tgm_ce_should_offload((64u << 10) - 1));
	EXPECT_TRUE(tgm_ce_should_offload(64u << 10));
	EXPECT_TRUE(tgm_ce_should_offload(1u << 20));
}

TEST(Copy, FillBytesCoversUnalignedAndMultiLineRanges)
{
	struct Case {
		uint64_t offset, bytes;
		uint8_t value;
		uint32_t expectedLaunches;
	};

	for (const Case c : {
		     Case{1, 1, 0x5c, 1},
		     Case{1, 2, 0x5c, 1},
		     Case{3, 5, 0x7a, 2},
		     Case{1, 10, 0x3e, 3},
		     Case{0, TEGRA_GM20B_CE_OFFLOAD_MIN_BYTES, 0x00, 1},
		     Case{0, TGM_FILL_MAX_LINE_BYTES, 0x91, 1},
		     Case{0, 2u * TGM_FILL_MAX_LINE_BYTES, 0x42, 1},
		     Case{1, 2u * TGM_FILL_MAX_LINE_BYTES + 129, 0xe7, 4},
	     }) {
		const uint64_t pad = 64;
		std::vector<uint8_t> dst(c.offset + c.bytes + pad, kUntouched);
		Memory memory;
		memory.map(kDstVa, dst);
		uint32_t w[TGM_FILL_BYTES_DWORDS] = {};
		const uint32_t n = tgm_fill_bytes(w, kDstVa + c.offset, c.bytes, c.value);
		ASSERT_GT(n, 0u);
		ASSERT_LE(n, TGM_FILL_BYTES_DWORDS);
		checkLeanChannel(w, n);
		CopyEngine ce(memory);
		ce.run(w, n);
		ASSERT_FALSE(ce.fault);
		EXPECT_EQ(ce.launches, c.expectedLaunches)
			<< "offset=" << c.offset << " bytes=" << c.bytes;
		for (uint64_t i = 0; i < dst.size(); ++i) {
			const uint8_t want =
				(i >= c.offset && i < c.offset + c.bytes) ? c.value : kUntouched;
			ASSERT_EQ(dst[i], want) << "at " << i;
		}
	}
	uint32_t w[TGM_FILL_BYTES_DWORDS] = {};
	EXPECT_EQ(tgm_fill_bytes(w, kDstVa, 0, 0), 0u);
	EXPECT_EQ(tgm_fill_bytes(w, kDstVa,
				 uint64_t(TGM_FILL_MAX_LINE_BYTES) * TGM_FILL_MAX_LINES + 1, 0),
		  0u);
}

TEST(Copy, FillWordsHandlesLargeMultiLinePatternsAndAlignmentGuards)
{
	const uint32_t value = 0x11223344u;
	for (const uint64_t bytes :
	     {uint64_t(4), uint64_t(TEGRA_GM20B_CE_OFFLOAD_MIN_BYTES),
	      uint64_t(TGM_FILL_MAX_LINE_BYTES), uint64_t(2u * TGM_FILL_MAX_LINE_BYTES + 20)}) {
		std::vector<uint8_t> dst(bytes + 64, kUntouched);
		Memory memory;
		memory.map(kDstVa, dst);
		uint32_t w[TGM_FILL_WORDS_DWORDS] = {};
		const uint32_t n = tgm_fill_words(w, kDstVa + 16, bytes, value);
		ASSERT_GT(n, 0u);
		ASSERT_LE(n, TGM_FILL_WORDS_DWORDS);
		checkLeanChannel(w, n);
		CopyEngine ce(memory);
		ce.run(w, n);
		ASSERT_FALSE(ce.fault);
		EXPECT_EQ(ce.launches, uint32_t(bytes >= TGM_FILL_MAX_LINE_BYTES) +
					       uint32_t((bytes % TGM_FILL_MAX_LINE_BYTES) != 0));
		for (uint64_t i = 0; i < dst.size(); ++i) {
			const uint8_t want = (i >= 16 && i < 16 + bytes)
						     ? uint8_t(value >> (8 * ((i - 16) & 3)))
						     : kUntouched;
			ASSERT_EQ(dst[i], want) << "at " << i;
		}
	}
	uint32_t w[TGM_FILL_WORDS_DWORDS] = {};
	EXPECT_EQ(tgm_fill_words(w, kDstVa + 2, 16, value), 0u);
	EXPECT_EQ(tgm_fill_words(w, kDstVa, 6, value), 0u);
	EXPECT_EQ(tgm_fill_words(w, kDstVa, 0, value), 0u);
}

TEST(Copy, FillRowsFillsAlignedAndUnalignedStridedRects)
{
	{
		const uint32_t pitch = 256, rowBytes = 100, rows = 7, value = 0xdeadbeefu;
		std::vector<uint8_t> dst(pitch * rows + 64, kUntouched);
		Memory memory;
		memory.map(kDstVa, dst);
		uint32_t w[TGM_FILL_ROWS_DWORDS] = {};
		const uint32_t n = tgm_fill_rows(w, kDstVa + 16, pitch, rowBytes, rows, value, 0);
		ASSERT_GT(n, 0u);
		ASSERT_LE(n, TGM_FILL_ROWS_DWORDS);
		CopyEngine ce(memory);
		ce.run(w, n);
		ASSERT_FALSE(ce.fault);
		EXPECT_EQ(ce.launches, 1u);
		for (uint64_t i = 0; i < dst.size(); ++i) {
			const bool inside =
				i >= 16 && (i - 16) / pitch < rows && (i - 16) % pitch < rowBytes;
			const uint8_t want =
				inside ? uint8_t(value >> (8 * (((i - 16) % pitch) & 3)))
				       : kUntouched;
			ASSERT_EQ(dst[i], want) << "at " << i;
		}
	}
	{
		const uint32_t pitch = 37, rowBytes = 19, rows = 5;
		std::vector<uint8_t> dst(pitch * rows + 32, kUntouched);
		Memory memory;
		memory.map(kDstVa, dst);
		uint32_t w[TGM_FILL_ROWS_DWORDS] = {};
		const uint32_t n = tgm_fill_rows(w, kDstVa + 3, pitch, rowBytes, rows, 0x6b, 1);
		ASSERT_GT(n, 0u);
		CopyEngine ce(memory);
		ce.run(w, n);
		ASSERT_FALSE(ce.fault);
		EXPECT_EQ(ce.launches, 1u);
		for (uint64_t i = 0; i < dst.size(); ++i) {
			const bool inside =
				i >= 3 && (i - 3) / pitch < rows && (i - 3) % pitch < rowBytes;
			ASSERT_EQ(dst[i], inside ? 0x6b : kUntouched) << "at " << i;
		}
		EXPECT_EQ(tgm_fill_rows(w, kDstVa + 3, pitch, rowBytes, rows, 0x12345678u, 0), 0u);
	}
}

TEST(Copy, FillTiledFillsAllBlockLinearFormats)
{
	struct Case {
		uint32_t w, h, bpp, value;
	};

	for (const Case c :
	     {Case{33, 43, 1, 0x5au}, Case{64, 32, 2, 0x3344u}, Case{96, 86, 4, 0x11223344u},
	      Case{48, 36, 8, 0x55667788u}, Case{32, 24, 16, 0x99aabbccu}}) {
		tgm_layout layout = {};
		ASSERT_TRUE(tgm_layout_tiled(c.w, c.h, c.bpp, &layout));
		std::vector<uint8_t> dst(layout.bytes, kUntouched);
		Memory memory;
		memory.map(kDstVa, dst);
		uint32_t w[TGM_FILL_TILED_DWORDS] = {};
		const uint32_t n = tgm_fill_tiled(w, &layout, kDstVa, c.value);
		ASSERT_EQ(n, TGM_FILL_TILED_DWORDS);
		checkLeanChannel(w, n);
		CopyEngine ce(memory);
		ce.run(w, n);
		ASSERT_FALSE(ce.fault);
		EXPECT_EQ(ce.launches, 1u);

		const uint32_t rowBytes = c.w * c.bpp;
		std::vector<uint8_t> wantRows(uint64_t(rowBytes) * c.h);
		const uint32_t unit = c.bpp < 4 ? c.bpp : 4;
		for (uint32_t y = 0; y < c.h; ++y)
			for (uint32_t x = 0; x < rowBytes; ++x)
				wantRows[uint64_t(y) * rowBytes + x] =
					uint8_t(c.value >> (8 * (x % unit)));
		std::vector<uint8_t> gotRows(wantRows.size(), 0);
		tgm_layout_read(&layout, dst.data(), 0, 0, c.w, c.h, gotRows.data(), rowBytes);
		SCOPED_TRACE(testing::Message() << c.w << "x" << c.h << " bpp " << c.bpp);
		EXPECT_EQ(gotRows, wantRows);
	}
}

TEST(Copy, FillPushOrdersWaitsSyncptsAndCompletion)
{
	tgm_fill_job job = {kDstVa, 256, 256, 64, nullptr, 0x89abcdefu, 0, 21, 777, 22};
	const std::vector<tgm_relayout_wait> waits = {{0x200000040ull, 11, 3}};
	std::vector<uint8_t> dst(256 * 64, kUntouched);
	Memory memory;
	memory.map(kDstVa, dst);
	uint32_t w[TGM_FILL_DWORDS] = {};
	const uint32_t n = tgm_fill_push(w, &job, waits.data(), uint32_t(waits.size()));
	ASSERT_GT(n, 0u);
	ASSERT_LE(n, TGM_FILL_DWORDS);
	checkLeanChannel(w, n);
	CopyEngine ce(memory);
	ce.run(w, n);
	ASSERT_FALSE(ce.fault);
	ASSERT_EQ(ce.acquires.size(), 1u);
	EXPECT_EQ(ce.acquires[0], std::make_pair(waits[0].va, waits[0].seqno));
	ASSERT_EQ(ce.syncpts.size(), 1u + TGM_SYNCPT_INCRS);
	EXPECT_FALSE(ce.syncpts.front().incr);
	EXPECT_EQ(ce.syncpts.front().id, 21u);
	EXPECT_EQ(ce.syncpts.front().threshold, 777u);
	EXPECT_EQ(ce.syncpts.front().launchesBefore, 0u);
	EXPECT_TRUE(ce.syncpts.back().incr);
	EXPECT_EQ(ce.syncpts.back().id, 22u);
	EXPECT_EQ(ce.syncpts.back().launchesBefore, 1u);
	EXPECT_TRUE(ce.syncpts.back().flushedBefore);
	for (size_t i = 0; i < dst.size(); ++i)
		ASSERT_EQ(dst[i], uint8_t(job.value >> (8 * (i & 3))));
}
