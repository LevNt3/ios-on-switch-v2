// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint64_t dma_addr_t;

typedef struct {
	int locked;
} spinlock_t;

struct mutex {
	int locked;
};

struct list_head {
	struct list_head *next;
	struct list_head *prev;
};

enum nvkm_subdev_type {
	NVKM_SUBDEV_INSTMEM = 0,
};

struct device {
	int id;
};

struct iommu_domain;
struct nvkm_mm;
struct nvkm_instmem;
struct nvkm_instmem_func;

struct nvkm_ltc {
	int id;
};
struct nvkm_ramht;
struct nvkm_ramro;
struct nvkm_ramfc;

struct nvkm_device {
	struct device *dev;
	struct nvkm_instmem *imem;
	struct nvkm_ltc *ltc;
};

struct nvkm_subdev {
	struct nvkm_device *device;
};

struct nvkm_mm_node {
	u32 offset;
	u32 length;
	u8 type;
};

struct nvkm_memory {
	bool switch_page_table;
	bool switch_wo;
};

struct nvkm_instobj {
	struct nvkm_memory memory;
};

#define PAGE_SHIFT 12
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define unlikely(x) (x)
#define __iomem

#define spin_lock_irqsave(lock, flags) \
	do {                           \
		(void)(lock);          \
		(flags) = 0;           \
	} while (0)
#define spin_unlock_irqrestore(lock, flags) \
	do {                                \
		(void)(lock);               \
		(void)(flags);              \
	} while (0)
#define wmb() \
	do {  \
	} while (0)

u64 nvxnu_current_thread(void);
int nvxnu_gpu_ordered(void);
void nvkm_ltc_flush(struct nvkm_ltc *ltc);
void nvkm_ltc_invalidate(struct nvkm_ltc *ltc);
void nvkm_ltc_invalidate_only(struct nvkm_ltc *ltc);
void dma_free_attrs(struct device *dev, size_t size, void *vaddr, dma_addr_t handle,
		    unsigned long attrs);
void kfree(void *ptr);

struct nvkm_instmem *gm20b_test_instmem_init(struct nvkm_device *device, struct device *dev,
					     struct nvkm_ltc *ltc, unsigned long attrs);
void gm20b_test_instmem_destroy(struct nvkm_instmem *imem);
struct nvkm_memory *gm20b_test_instobj_dma_new(struct nvkm_instmem *imem, u32 pages, void *vaddr,
					       dma_addr_t handle, bool page_table, bool write_only);
void *gm20b_test_instobj_acquire_dma(struct nvkm_memory *memory);
void gm20b_test_instobj_release_dma(struct nvkm_memory *memory);
bool gm20b_test_instobj_dtor_dma_deferred(struct nvkm_memory *memory);

#ifdef __cplusplus
}
#endif
