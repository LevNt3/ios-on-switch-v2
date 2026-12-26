// SPDX-License-Identifier: MIT
// Pure parser, patcher, sizing, and slot-ring state machine for GM20B gpu2cde.bin (L4T R32.7.6 v1).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SWITCH_GPU_CDE_FW_VERSION 1u
#define SWITCH_GPU_CDE_REQUIRED_CLASS 0xb1c0u
#define SWITCH_GPU_CDE_MAX_BUFS 10u
#define SWITCH_GPU_CDE_MAX_REPLACES 32u
#define SWITCH_GPU_CDE_MAX_PARAMS 64u
#define SWITCH_GPU_CDE_MAX_USER_PARAMS 40u
#define SWITCH_GPU_CDE_MAX_ARRAY_ENTRIES 9u
#define SWITCH_GPU_CDE_MAX_CMDS 8u
#define SWITCH_GPU_CDE_RING_SLOTS 4u
#define SWITCH_GPU_CDE_MAX_EXTENT 4096u
#define SWITCH_GPU_CDE_ROW_STRIDE 128u
#define SWITCH_GPU_CDE_PREAMBLE_DWORDS 25u

enum switch_gpu_cde_mode {
	SWITCH_GPU_CDE_MODE_NONE = 0u,
	SWITCH_GPU_CDE_MODE_H = 1u << 0,
	SWITCH_GPU_CDE_MODE_V = 1u << 1,
};

enum switch_gpu_cde_elem_type {
	SWITCH_GPU_CDE_ELEM_BUF = 0u,
	SWITCH_GPU_CDE_ELEM_REPLACE = 1u,
	SWITCH_GPU_CDE_ELEM_PARAM = 2u,
	SWITCH_GPU_CDE_ELEM_REQUIRED_CLASS = 3u,
	SWITCH_GPU_CDE_ELEM_COMMAND = 4u,
	SWITCH_GPU_CDE_ELEM_ARRAY = 5u,
};

enum switch_gpu_cde_data_type {
	SWITCH_GPU_CDE_TYPE_U32 = 0u,
	SWITCH_GPU_CDE_TYPE_U64_LITTLE = 1u,
	SWITCH_GPU_CDE_TYPE_U64_BIG = 2u,
};

enum switch_gpu_cde_cmd_op {
	SWITCH_GPU_CDE_CMD_INIT = 0u,
	SWITCH_GPU_CDE_CMD_CONVERT = 1u,
};

enum switch_gpu_cde_array_id {
	SWITCH_GPU_CDE_ARRAY_PROGRAM_OFFSET = 0u,
	SWITCH_GPU_CDE_ARRAY_REGISTER_COUNT = 1u,
	SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND = 2u,
	SWITCH_GPU_CDE_ARRAY_COUNT = 3u,
};

enum switch_gpu_cde_program {
	SWITCH_GPU_CDE_PROG_HPASS = 0u,
	SWITCH_GPU_CDE_PROG_VPASS_LARGE = 1u,
	SWITCH_GPU_CDE_PROG_VPASS_SMALL = 2u,
};

enum switch_gpu_cde_param_id {
	SWITCH_GPU_CDE_PARAM_COMPTAGS_PER_CACHELINE = 0u,
	SWITCH_GPU_CDE_PARAM_GPU_CONFIGURATION = 1u,
	SWITCH_GPU_CDE_PARAM_FIRSTPAGEOFFSET = 2u,
	SWITCH_GPU_CDE_PARAM_NUMPAGES = 3u,
	SWITCH_GPU_CDE_PARAM_BACKINGSTORE = 4u,
	SWITCH_GPU_CDE_PARAM_DESTINATION = 5u,
	SWITCH_GPU_CDE_PARAM_DESTINATION_SIZE = 6u,
	SWITCH_GPU_CDE_PARAM_BACKINGSTORE_SIZE = 7u,
	SWITCH_GPU_CDE_PARAM_SOURCE_SMMU_ADDR = 8u,
	SWITCH_GPU_CDE_PARAM_BACKINGSTORE_BASE_HW = 9u,
	SWITCH_GPU_CDE_PARAM_GOBS_PER_COMPTAGLINE_PER_SLICE = 10u,
	SWITCH_GPU_CDE_PARAM_SCATTERBUFFER = 11u,
	SWITCH_GPU_CDE_PARAM_SCATTERBUFFER_SIZE = 12u,
	SWITCH_GPU_CDE_NUM_RESERVED_PARAMS = 1024u,

	SWITCH_GPU_CDE_PATCH_H_QMD_CTA_RASTER_WIDTH = 1024u,
	SWITCH_GPU_CDE_PATCH_H_QMD_CTA_RASTER_HEIGHT = 1025u,
	SWITCH_GPU_CDE_PATCH_QMD_CTA_THREAD_DIMENSION0 = 1027u,
	SWITCH_GPU_CDE_PATCH_QMD_CTA_THREAD_DIMENSION1 = 1028u,
	SWITCH_GPU_CDE_PATCH_USER_CONST_BLOCKHEIGHTLOG2 = 1032u,
	SWITCH_GPU_CDE_PATCH_H_VPC_CURRENT_GRID_SIZE_X = 1035u,
	SWITCH_GPU_CDE_PATCH_H_VPC_CURRENT_GRID_SIZE_Y = 1036u,
	SWITCH_GPU_CDE_PATCH_H_VPC_CURRENT_GRID_SIZE_Z = 1037u,
	SWITCH_GPU_CDE_PATCH_VPC_CURRENT_GROUP_SIZE_X = 1038u,
	SWITCH_GPU_CDE_PATCH_VPC_CURRENT_GROUP_SIZE_Y = 1039u,
	SWITCH_GPU_CDE_PATCH_VPC_CURRENT_GROUP_SIZE_Z = 1040u,
	SWITCH_GPU_CDE_PATCH_USER_CONST_XBLOCKS = 1041u,
	SWITCH_GPU_CDE_PATCH_H_USER_CONST_DSTOFFSET = 1042u,
	SWITCH_GPU_CDE_PATCH_V_QMD_CTA_RASTER_WIDTH = 1043u,
	SWITCH_GPU_CDE_PATCH_V_QMD_CTA_RASTER_HEIGHT = 1044u,
	SWITCH_GPU_CDE_PATCH_V_USER_CONST_DSTOFFSET = 1045u,
	SWITCH_GPU_CDE_PATCH_V_VPC_CURRENT_GRID_SIZE_X = 1046u,
	SWITCH_GPU_CDE_PATCH_V_VPC_CURRENT_GRID_SIZE_Y = 1047u,
	SWITCH_GPU_CDE_PATCH_V_VPC_CURRENT_GRID_SIZE_Z = 1048u,
	SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD1 = 1049u,
	SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD2 = 1050u,
	SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD1 = 1051u,
	SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD2 = 1052u,
	SWITCH_GPU_CDE_PATCH_H_QMD_PROGRAM_OFFSET = 1053u,
	SWITCH_GPU_CDE_PATCH_H_QMD_REGISTER_COUNT = 1054u,
	SWITCH_GPU_CDE_PATCH_V_QMD_PROGRAM_OFFSET = 1055u,
	SWITCH_GPU_CDE_PATCH_V_QMD_REGISTER_COUNT = 1056u,
};

struct switch_gpu_cde_hdr_buf {
	uint64_t data_byte_offset;
	uint64_t num_bytes;
};

struct switch_gpu_cde_hdr_replace {
	uint32_t target_buf;
	uint32_t source_buf;
	int32_t shift;
	uint32_t type;
	uint64_t target_byte_offset;
	uint64_t source_byte_offset;
	uint64_t mask;
};

struct switch_gpu_cde_hdr_param {
	uint32_t id;
	uint32_t target_buf;
	int32_t shift;
	uint32_t type;
	int64_t data_offset;
	uint64_t target_byte_offset;
	uint64_t mask;
};

struct switch_gpu_cde_hdr_command {
	uint32_t op;
	uint32_t num_entries;
	uint64_t data_byte_offset;
};

struct switch_gpu_cde_cmd_elem {
	uint32_t target_buf;
	uint32_t padding;
	uint64_t target_byte_offset;
	uint64_t num_bytes;
};

struct switch_gpu_cde_hdr_array {
	uint32_t id;
	uint32_t data[SWITCH_GPU_CDE_MAX_ARRAY_ENTRIES];
};

struct switch_gpu_cde_hdr_elem {
	uint32_t type;
	uint32_t padding;
	union {
		struct switch_gpu_cde_hdr_buf buf;
		struct switch_gpu_cde_hdr_replace replace;
		struct switch_gpu_cde_hdr_param param;
		uint32_t required_class;
		struct switch_gpu_cde_hdr_command command;
		struct switch_gpu_cde_hdr_array array;
	};
};

#ifdef __cplusplus
static_assert(sizeof(struct switch_gpu_cde_hdr_elem) == 48, "gpu2cde.bin header element size");
static_assert(sizeof(struct switch_gpu_cde_cmd_elem) == 24, "gpu2cde.bin command element size");
#endif

struct switch_gpu_cde_image {
	uint32_t version;
	uint32_t required_class;
	uint32_t num_bufs;
	uint32_t num_replaces;
	uint32_t num_params;
	uint32_t num_init_cmds;
	uint32_t num_convert_cmds;
	struct switch_gpu_cde_hdr_buf bufs[SWITCH_GPU_CDE_MAX_BUFS];
	struct switch_gpu_cde_hdr_replace replaces[SWITCH_GPU_CDE_MAX_REPLACES];
	struct switch_gpu_cde_hdr_param params[SWITCH_GPU_CDE_MAX_PARAMS];
	struct switch_gpu_cde_cmd_elem init_cmds[SWITCH_GPU_CDE_MAX_CMDS];
	struct switch_gpu_cde_cmd_elem convert_cmds[SWITCH_GPU_CDE_MAX_CMDS];
	uint32_t arrays[SWITCH_GPU_CDE_ARRAY_COUNT][SWITCH_GPU_CDE_MAX_ARRAY_ENTRIES];
	bool has_array[SWITCH_GPU_CDE_ARRAY_COUNT];
};

struct switch_gpu_cde_job_params {
	uint32_t comptags_per_cacheline;
	uint64_t gpu_configuration;
	uint32_t gobs_per_comptagline_per_slice;
	uint32_t comptag_offset;
	uint32_t comptag_lines;
	uint64_t backingstore_va;
	uint64_t backingstore_size;
	uint32_t backingstore_base_hw;
	uint64_t source_pre_smmu_addr;
	uint64_t destination_va;
	uint64_t destination_size;
	uint64_t compbits_hoffset;
	uint64_t compbits_voffset;
	uint32_t width;
	uint32_t height;
	uint32_t block_height_log2;
	uint32_t mode;
};

enum switch_gpu_cde_slot_state {
	SWITCH_GPU_CDE_SLOT_FREE = 0u,
	SWITCH_GPU_CDE_SLOT_RESERVED = 1u,
	SWITCH_GPU_CDE_SLOT_SUBMITTED = 2u,
};

struct switch_gpu_cde_ring {
	uint32_t seqno[SWITCH_GPU_CDE_RING_SLOTS];
	uint8_t state[SWITCH_GPU_CDE_RING_SLOTS];
	uint32_t cursor;
	bool init_executed;
};

/* HPASS/VPASS shaders address compbits at a fixed 128 B/row stride (4096 px max width/height). */
static inline uint32_t switch_gpu_cde_pass_bytes(uint32_t tiles)
{
	const uint32_t raw = ((tiles + 7u) & ~7u) * SWITCH_GPU_CDE_ROW_STRIDE;
	return (raw + 4095u) & ~4095u;
}

static inline uint32_t switch_gpu_cde_compbits_bytes(uint32_t width, uint32_t height, uint32_t mode)
{
	const uint32_t mask = mode & (SWITCH_GPU_CDE_MODE_H | SWITCH_GPU_CDE_MODE_V);
	uint32_t total = 0;
	if (!width || !height || width > SWITCH_GPU_CDE_MAX_EXTENT ||
	    height > SWITCH_GPU_CDE_MAX_EXTENT || !mask)
		return 0;
	if (mask & SWITCH_GPU_CDE_MODE_H)
		total += switch_gpu_cde_pass_bytes((height + 7u) >> 3);
	if (mask & SWITCH_GPU_CDE_MODE_V)
		total += switch_gpu_cde_pass_bytes((width + 7u) >> 3);
	return total;
}

static inline uint32_t switch_gpu_cde_compbits_pages(uint32_t width, uint32_t height, uint32_t mode)
{
	return switch_gpu_cde_compbits_bytes(width, height, mode) >> 12;
}

static inline size_t switch_gpu_cde_type_bytes(uint32_t type)
{
	if (type == SWITCH_GPU_CDE_TYPE_U32)
		return 4u;
	if (type == SWITCH_GPU_CDE_TYPE_U64_LITTLE || type == SWITCH_GPU_CDE_TYPE_U64_BIG)
		return 8u;
	return 0u;
}

static inline int switch_gpu_cde_parse(const void *data, size_t size,
				       struct switch_gpu_cde_image *out)
{
	const uint8_t *bytes = (const uint8_t *)data;
	uint32_t header[2] = {0, 0};
	uint32_t num_elems = 0;
	size_t table_bytes = 0;
	uint32_t i = 0;

	if (!data || !out || size < sizeof(header))
		return -22;
	memset(out, 0, sizeof(*out));
	memcpy(header, bytes, sizeof(header));
	out->version = header[0];
	num_elems = header[1];
	if (out->version != SWITCH_GPU_CDE_FW_VERSION || !num_elems)
		return -22;
	if ((size_t)num_elems > (size - sizeof(header)) / sizeof(struct switch_gpu_cde_hdr_elem))
		return -22;
	table_bytes = sizeof(header) + (size_t)num_elems * sizeof(struct switch_gpu_cde_hdr_elem);

	for (i = 0; i < num_elems; ++i) {
		struct switch_gpu_cde_hdr_elem elem;
		memcpy(&elem, bytes + sizeof(header) + (size_t)i * sizeof(elem), sizeof(elem));
		switch (elem.type) {
		case SWITCH_GPU_CDE_ELEM_BUF: {
			if (out->num_bufs >= SWITCH_GPU_CDE_MAX_BUFS || !elem.buf.num_bytes)
				return -22;
			if (elem.buf.data_byte_offset != 0) {
				if (elem.buf.data_byte_offset > size ||
				    elem.buf.num_bytes > size - elem.buf.data_byte_offset ||
				    elem.buf.data_byte_offset < table_bytes)
					return -22;
			}
			out->bufs[out->num_bufs++] = elem.buf;
			break;
		}
		case SWITCH_GPU_CDE_ELEM_REPLACE: {
			const size_t width = switch_gpu_cde_type_bytes(elem.replace.type);
			if (out->num_replaces >= SWITCH_GPU_CDE_MAX_REPLACES || !width ||
			    elem.replace.target_buf >= out->num_bufs ||
			    elem.replace.source_buf >= out->num_bufs ||
			    (elem.replace.target_byte_offset & 3u) != 0)
				return -22;
			if (elem.replace.target_byte_offset >
				    out->bufs[elem.replace.target_buf].num_bytes ||
			    width > out->bufs[elem.replace.target_buf].num_bytes -
					    elem.replace.target_byte_offset ||
			    elem.replace.source_byte_offset >
				    out->bufs[elem.replace.source_buf].num_bytes)
				return -22;
			out->replaces[out->num_replaces++] = elem.replace;
			break;
		}
		case SWITCH_GPU_CDE_ELEM_PARAM: {
			const size_t width = switch_gpu_cde_type_bytes(elem.param.type);
			if (out->num_params >= SWITCH_GPU_CDE_MAX_PARAMS || !width ||
			    elem.param.target_buf >= out->num_bufs ||
			    (elem.param.target_byte_offset & 3u) != 0 ||
			    elem.param.id >= SWITCH_GPU_CDE_NUM_RESERVED_PARAMS +
						     SWITCH_GPU_CDE_MAX_USER_PARAMS)
				return -22;
			if (elem.param.target_byte_offset >
				    out->bufs[elem.param.target_buf].num_bytes ||
			    width > out->bufs[elem.param.target_buf].num_bytes -
					    elem.param.target_byte_offset)
				return -22;
			out->params[out->num_params++] = elem.param;
			break;
		}
		case SWITCH_GPU_CDE_ELEM_REQUIRED_CLASS:
			out->required_class = elem.required_class;
			break;
		case SWITCH_GPU_CDE_ELEM_COMMAND: {
			struct switch_gpu_cde_cmd_elem *dst = NULL;
			uint32_t *dst_count = NULL;
			uint32_t j = 0;
			if (!elem.command.num_entries ||
			    elem.command.num_entries > SWITCH_GPU_CDE_MAX_CMDS)
				return -22;
			if (elem.command.data_byte_offset > size ||
			    (size_t)elem.command.num_entries *
					    sizeof(struct switch_gpu_cde_cmd_elem) >
				    size - elem.command.data_byte_offset)
				return -22;
			if (elem.command.op == SWITCH_GPU_CDE_CMD_INIT) {
				dst = out->init_cmds;
				dst_count = &out->num_init_cmds;
			} else if (elem.command.op == SWITCH_GPU_CDE_CMD_CONVERT) {
				dst = out->convert_cmds;
				dst_count = &out->num_convert_cmds;
			} else {
				return -22;
			}
			for (j = 0; j < elem.command.num_entries; ++j) {
				struct switch_gpu_cde_cmd_elem c;
				memcpy(&c,
				       bytes + elem.command.data_byte_offset +
					       (size_t)j * sizeof(c),
				       sizeof(c));
				if (c.target_buf >= out->num_bufs || !c.num_bytes ||
				    (c.target_byte_offset & 3u) != 0 || (c.num_bytes & 3u) != 0 ||
				    c.target_byte_offset > out->bufs[c.target_buf].num_bytes ||
				    c.num_bytes > out->bufs[c.target_buf].num_bytes -
							  c.target_byte_offset)
					return -22;
				dst[j] = c;
			}
			*dst_count = elem.command.num_entries;
			break;
		}
		case SWITCH_GPU_CDE_ELEM_ARRAY:
			if (elem.array.id >= SWITCH_GPU_CDE_ARRAY_COUNT)
				return -22;
			memcpy(out->arrays[elem.array.id], elem.array.data,
			       sizeof(elem.array.data));
			out->has_array[elem.array.id] = true;
			break;
		default:
			return -22;
		}
	}

	if (out->required_class != SWITCH_GPU_CDE_REQUIRED_CLASS || out->num_bufs < 3u ||
	    !out->num_init_cmds || !out->num_convert_cmds ||
	    !out->has_array[SWITCH_GPU_CDE_ARRAY_PROGRAM_OFFSET] ||
	    !out->has_array[SWITCH_GPU_CDE_ARRAY_REGISTER_COUNT] ||
	    !out->has_array[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND])
		return -22;
	return 0;
}

static inline int switch_gpu_cde_patch_value(uint8_t *buf, size_t buf_size, uint64_t offset,
					     uint32_t type, int32_t shift, uint64_t mask,
					     uint64_t value)
{
	const size_t width = switch_gpu_cde_type_bytes(type);
	uint64_t shifted = 0;
	uint64_t current = 0;
	uint64_t merged = 0;

	if (!buf || !width || offset > buf_size || width > buf_size - offset)
		return -22;
	if (shift >= 0)
		shifted = shift < 64 ? (value << shift) : 0ULL;
	else
		shifted = -shift < 64 ? (value >> -shift) : 0ULL;
	shifted &= mask;

	if (type == SWITCH_GPU_CDE_TYPE_U32) {
		uint32_t w = 0;
		if ((mask & 0xffffffffULL) != 0xffffffffULL) {
			memcpy(&w, buf + offset, sizeof(w));
			current = w;
		}
		merged = (current & ~mask) | shifted;
		w = (uint32_t)merged;
		memcpy(buf + offset, &w, sizeof(w));
		return 0;
	}

	/* Offsets in gpu2cde.bin QMD fields (e.g. 0x4974) are 4-byte aligned, not 8-byte. */
	if (type == SWITCH_GPU_CDE_TYPE_U64_LITTLE) {
		if (mask != ~0ULL)
			memcpy(&current, buf + offset, sizeof(current));
		merged = (current & ~mask) | shifted;
		memcpy(buf + offset, &merged, sizeof(merged));
		return 0;
	}

	memcpy(&current, buf + offset, sizeof(current));
	current = (current >> 32) | (current << 32);
	merged = (current & ~mask) | shifted;
	merged = (merged >> 32) | (merged << 32);
	memcpy(buf + offset, &merged, sizeof(merged));
	return 0;
}

static inline int switch_gpu_cde_init_slot(const struct switch_gpu_cde_image *img,
					   const uint8_t *fw_bytes, uint8_t *const slot_bufs[],
					   const uint64_t slot_vas[], uint32_t num_bufs)
{
	uint32_t i = 0;

	if (!img || !fw_bytes || !slot_bufs || !slot_vas || num_bufs < img->num_bufs)
		return -22;
	for (i = 0; i < img->num_bufs; ++i) {
		if (!slot_bufs[i] || !slot_vas[i])
			return -22;
		if (img->bufs[i].data_byte_offset != 0)
			memcpy(slot_bufs[i], fw_bytes + img->bufs[i].data_byte_offset,
			       (size_t)img->bufs[i].num_bytes);
		else
			memset(slot_bufs[i], 0, (size_t)img->bufs[i].num_bytes);
	}
	for (i = 0; i < img->num_replaces; ++i) {
		const struct switch_gpu_cde_hdr_replace *r = &img->replaces[i];
		const uint64_t vaddr = slot_vas[r->source_buf] + r->source_byte_offset;
		const int err = switch_gpu_cde_patch_value(
			slot_bufs[r->target_buf], (size_t)img->bufs[r->target_buf].num_bytes,
			r->target_byte_offset, r->type, r->shift, r->mask, vaddr);
		if (err)
			return err;
	}
	return 0;
}

static inline int switch_gpu_cde_patch_job(const struct switch_gpu_cde_image *img,
					   uint8_t *const slot_bufs[], uint32_t num_bufs,
					   const struct switch_gpu_cde_job_params *job)
{
	uint32_t user[SWITCH_GPU_CDE_MAX_USER_PARAMS];
	const uint32_t wgx = 8u;
	const uint32_t wgy = 8u;
	const uint32_t xalign = 4u * wgx;
	const uint32_t yalign = wgy;
	uint32_t xtiles = 0;
	uint32_t ytiles = 0;
	uint32_t gridw_h = 0;
	uint32_t gridh_h = 0;
	uint32_t gridw_v = 0;
	uint32_t gridh_v = 0;
	uint32_t xblocks = 0;
	uint32_t voffset = 0;
	uint32_t hprog = SWITCH_GPU_CDE_PROG_HPASS;
	uint32_t vprog = 0;
	uint32_t i = 0;

	if (!img || !slot_bufs || !job || num_bufs < img->num_bufs || !job->width ||
	    !job->height || job->width > SWITCH_GPU_CDE_MAX_EXTENT ||
	    job->height > SWITCH_GPU_CDE_MAX_EXTENT || job->block_height_log2 > 5u ||
	    !(job->mode & (SWITCH_GPU_CDE_MODE_H | SWITCH_GPU_CDE_MODE_V)) ||
	    !job->source_pre_smmu_addr || !job->backingstore_va || !job->backingstore_size ||
	    !job->destination_va || !job->destination_size ||
	    job->compbits_voffset < job->compbits_hoffset)
		return -22;

	memset(user, 0, sizeof(user));
	xtiles = (job->width + 7u) >> 3;
	ytiles = (job->height + 7u) >> 3;
	gridw_h = (xtiles + xalign - 1u) / xalign;
	gridh_h = (ytiles + yalign - 1u) / yalign;
	gridw_v = (ytiles + xalign - 1u) / xalign;
	gridh_v = (xtiles + yalign - 1u) / yalign;
	xblocks = (xtiles + 1u) >> 1;
	voffset = (uint32_t)(job->compbits_voffset - job->compbits_hoffset);
	vprog = job->block_height_log2 >= 2u ? SWITCH_GPU_CDE_PROG_VPASS_LARGE
					     : SWITCH_GPU_CDE_PROG_VPASS_SMALL;

#define CDE_SET_USER(ID, VAL) user[(ID) - SWITCH_GPU_CDE_NUM_RESERVED_PARAMS] = (uint32_t)(VAL)
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_USER_CONST_XBLOCKS, xblocks);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_USER_CONST_BLOCKHEIGHTLOG2, job->block_height_log2);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_QMD_CTA_THREAD_DIMENSION0, wgx);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_QMD_CTA_THREAD_DIMENSION1, wgy);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_VPC_CURRENT_GROUP_SIZE_X, wgx);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_VPC_CURRENT_GROUP_SIZE_Y, wgy);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_VPC_CURRENT_GROUP_SIZE_Z, 1u);

	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_QMD_CTA_RASTER_WIDTH, gridw_h);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_QMD_CTA_RASTER_HEIGHT, gridh_h);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_USER_CONST_DSTOFFSET, 0u);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_VPC_CURRENT_GRID_SIZE_X, gridw_h);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_VPC_CURRENT_GRID_SIZE_Y, gridh_h);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_VPC_CURRENT_GRID_SIZE_Z, 1u);

	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_QMD_CTA_RASTER_WIDTH, gridw_v);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_QMD_CTA_RASTER_HEIGHT, gridh_v);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_USER_CONST_DSTOFFSET, voffset);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_VPC_CURRENT_GRID_SIZE_X, gridw_v);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_VPC_CURRENT_GRID_SIZE_Y, gridh_v);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_VPC_CURRENT_GRID_SIZE_Z, 1u);

	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_QMD_PROGRAM_OFFSET,
		     img->arrays[SWITCH_GPU_CDE_ARRAY_PROGRAM_OFFSET][hprog]);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_QMD_REGISTER_COUNT,
		     img->arrays[SWITCH_GPU_CDE_ARRAY_REGISTER_COUNT][hprog]);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_QMD_PROGRAM_OFFSET,
		     img->arrays[SWITCH_GPU_CDE_ARRAY_PROGRAM_OFFSET][vprog]);
	CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_QMD_REGISTER_COUNT,
		     img->arrays[SWITCH_GPU_CDE_ARRAY_REGISTER_COUNT][vprog]);

	if (job->mode & SWITCH_GPU_CDE_MODE_H) {
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD1,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][0]);
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD2,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][1]);
	} else {
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD1,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][2]);
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_H_LAUNCH_WORD2,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][3]);
	}
	if (job->mode & SWITCH_GPU_CDE_MODE_V) {
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD1,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][0]);
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD2,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][1]);
	} else {
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD1,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][2]);
		CDE_SET_USER(SWITCH_GPU_CDE_PATCH_V_LAUNCH_WORD2,
			     img->arrays[SWITCH_GPU_CDE_ARRAY_LAUNCH_COMMAND][3]);
	}
#undef CDE_SET_USER

	for (i = 0; i < img->num_params; ++i) {
		const struct switch_gpu_cde_hdr_param *p = &img->params[i];
		uint64_t val = 0;
		int err = 0;

		switch (p->id) {
		case SWITCH_GPU_CDE_PARAM_COMPTAGS_PER_CACHELINE:
			val = job->comptags_per_cacheline;
			break;
		case SWITCH_GPU_CDE_PARAM_GPU_CONFIGURATION:
			val = job->gpu_configuration;
			break;
		case SWITCH_GPU_CDE_PARAM_FIRSTPAGEOFFSET:
			val = job->comptag_offset;
			break;
		case SWITCH_GPU_CDE_PARAM_NUMPAGES:
			val = job->comptag_lines;
			break;
		case SWITCH_GPU_CDE_PARAM_BACKINGSTORE:
			val = job->backingstore_va;
			break;
		case SWITCH_GPU_CDE_PARAM_DESTINATION:
			val = job->destination_va + job->compbits_hoffset;
			break;
		case SWITCH_GPU_CDE_PARAM_DESTINATION_SIZE:
			val = job->destination_size;
			break;
		case SWITCH_GPU_CDE_PARAM_BACKINGSTORE_SIZE:
			val = job->backingstore_size;
			break;
		case SWITCH_GPU_CDE_PARAM_SOURCE_SMMU_ADDR:
			val = job->source_pre_smmu_addr;
			break;
		case SWITCH_GPU_CDE_PARAM_BACKINGSTORE_BASE_HW:
			val = job->backingstore_base_hw;
			break;
		case SWITCH_GPU_CDE_PARAM_GOBS_PER_COMPTAGLINE_PER_SLICE:
			val = job->gobs_per_comptagline_per_slice;
			break;
		case SWITCH_GPU_CDE_PARAM_SCATTERBUFFER:
		case SWITCH_GPU_CDE_PARAM_SCATTERBUFFER_SIZE:
			val = 0;
			break;
		default:
			if (p->id < SWITCH_GPU_CDE_NUM_RESERVED_PARAMS ||
			    p->id >= SWITCH_GPU_CDE_NUM_RESERVED_PARAMS +
					     SWITCH_GPU_CDE_MAX_USER_PARAMS)
				return -22;
			val = user[p->id - SWITCH_GPU_CDE_NUM_RESERVED_PARAMS];
			break;
		}

		/* Add data_offset (e.g. -1 for TIC1 width/height) before applying shift. */
		val = (uint64_t)((int64_t)val + p->data_offset);
		err = switch_gpu_cde_patch_value(
			slot_bufs[p->target_buf], (size_t)img->bufs[p->target_buf].num_bytes,
			p->target_byte_offset, p->type, p->shift, p->mask, val);
		if (err)
			return err;
	}
	return 0;
}

/* Per-slot preamble before BUF[1]: zeroes MEM_OP_C after WFI, points program/TIC/TSC pools to this
 * slot's BUF[2], and invalidates compute caches so a reused slot never reads stale TIC/CONST/QMD. */
static inline uint32_t switch_gpu_cde_emit_preamble(uint32_t *out, uint32_t cap_dwords,
						    uint64_t slot_buf2_va)
{
	const uint64_t tic_va = slot_buf2_va + 0x5d00ULL;
	const uint64_t tsc_va = slot_buf2_va + 0x5e00ULL;
	uint32_t n = 0;

	if (!out || cap_dwords < SWITCH_GPU_CDE_PREAMBLE_DWORDS)
		return 0;

	out[n++] = 0x2001001eu; /* NVB06F_WFI */
	out[n++] = 0u;
	out[n++] = 0x2001000cu; /* NVB06F_MEM_OP_C */
	out[n++] = 0u;

	out[n++] = 0x20022582u; /* NVB1C0_SET_PROGRAM_REGION_A..B (subch 1) */
	out[n++] = (uint32_t)(slot_buf2_va >> 32) & 0xffu;
	out[n++] = (uint32_t)slot_buf2_va;

	out[n++] = 0x2003255du; /* NVB1C0_SET_TEX_HEADER_POOL_A..C */
	out[n++] = (uint32_t)(tic_va >> 32) & 0xffu;
	out[n++] = (uint32_t)tic_va;
	out[n++] = 1u;

	out[n++] = 0x20032557u; /* NVB1C0_SET_TEX_SAMPLER_POOL_A..C */
	out[n++] = (uint32_t)(tsc_va >> 32) & 0xffu;
	out[n++] = (uint32_t)tsc_va;
	out[n++] = 1u;

	out[n++] = 0x20012091u; /* NVB1C0_INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI */
	out[n++] = 0u;
	out[n++] = 0x20012509u; /* NVB1C0_INVALIDATE_SAMPLER_CACHE_NO_WFI */
	out[n++] = 0u;
	out[n++] = 0x200125a6u; /* NVB1C0_INVALIDATE_SHADER_CACHES_NO_WFI (I|D|C) */
	out[n++] = 0x1011u;
	out[n++] = 0x200120a6u; /* NVB1C0_INVALIDATE_SKED_CACHES */
	out[n++] = 0u;
	out[n++] = 0x2001001eu; /* NVB06F_WFI before BUF[1] L2_CLEAN_COMPTAGS */
	out[n++] = 0u;
	return n;
}

static inline int switch_gpu_cde_ring_acquire(struct switch_gpu_cde_ring *ring,
					      uint32_t completed_seqno)
{
	uint32_t i = 0;
	if (!ring)
		return -1;
	for (i = 0; i < SWITCH_GPU_CDE_RING_SLOTS; ++i) {
		const uint32_t slot = (ring->cursor + i) % SWITCH_GPU_CDE_RING_SLOTS;
		if (ring->state[slot] == SWITCH_GPU_CDE_SLOT_FREE ||
		    (ring->state[slot] == SWITCH_GPU_CDE_SLOT_SUBMITTED &&
		     (int32_t)(completed_seqno - ring->seqno[slot]) >= 0)) {
			ring->state[slot] = SWITCH_GPU_CDE_SLOT_RESERVED;
			ring->cursor = (slot + 1u) % SWITCH_GPU_CDE_RING_SLOTS;
			return (int)slot;
		}
	}
	return -1;
}

static inline void switch_gpu_cde_ring_commit(struct switch_gpu_cde_ring *ring, int slot,
					      uint32_t seqno)
{
	if (!ring || slot < 0 || slot >= (int)SWITCH_GPU_CDE_RING_SLOTS)
		return;
	ring->seqno[slot] = seqno;
	ring->state[slot] = SWITCH_GPU_CDE_SLOT_SUBMITTED;
	ring->init_executed = true;
}

static inline void switch_gpu_cde_ring_abort(struct switch_gpu_cde_ring *ring, int slot)
{
	if (!ring || slot < 0 || slot >= (int)SWITCH_GPU_CDE_RING_SLOTS)
		return;
	ring->state[slot] = SWITCH_GPU_CDE_SLOT_FREE;
}

static inline void switch_gpu_cde_ring_suspend(struct switch_gpu_cde_ring *ring)
{
	uint32_t i = 0;
	if (!ring)
		return;
	ring->init_executed = false;
	for (i = 0; i < SWITCH_GPU_CDE_RING_SLOTS; ++i)
		ring->state[i] = SWITCH_GPU_CDE_SLOT_FREE;
}

#ifdef __cplusplus
}
#endif
