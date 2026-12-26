// SPDX-License-Identifier: MIT
#include <stdlib.h>

#include "drivers/TegraGM20B/test/gm20b_instmem_batch_stubs.h"
#include "drivers/TegraGM20B/nouveau/include/nvkm/subdev/instmem.h"
#include "drivers/TegraGM20B/test/instmem_batch_source.h"

struct nvkm_instmem *gm20b_test_instmem_init(struct nvkm_device *device, struct device *dev,
					     struct nvkm_ltc *ltc, unsigned long attrs)
{
	struct gk20a_instmem *imem = calloc(1, sizeof(*imem));

	imem->base.subdev.device = device;
	imem->attrs = attrs;
	device->dev = dev;
	device->imem = &imem->base;
	device->ltc = ltc;
	return &imem->base;
}

void gm20b_test_instmem_destroy(struct nvkm_instmem *imem)
{
	free(gk20a_instmem(imem));
}

struct nvkm_memory *gm20b_test_instobj_dma_new(struct nvkm_instmem *imem, u32 pages, void *vaddr,
					       dma_addr_t handle, bool page_table, bool write_only)
{
	struct gk20a_instobj_dma *node = calloc(1, sizeof(*node));

	node->base.base.memory.switch_page_table = page_table;
	node->base.base.memory.switch_wo = write_only;
	node->base.imem = gk20a_instmem(imem);
	node->base.vaddr = vaddr;
	node->handle = handle;
	node->r.offset = (u32)(handle >> PAGE_SHIFT);
	node->r.length = pages;
	node->base.mn = &node->r;
	return &node->base.base.memory;
}

void *gm20b_test_instobj_acquire_dma(struct nvkm_memory *memory)
{
	return gk20a_instobj_acquire_dma(memory);
}

void gm20b_test_instobj_release_dma(struct nvkm_memory *memory)
{
	gk20a_instobj_release_dma(memory);
}

bool gm20b_test_instobj_dtor_dma_deferred(struct nvkm_memory *memory)
{
	void *freed = gk20a_instobj_dtor_dma(memory);

	kfree(freed);
	return freed == NULL;
}
