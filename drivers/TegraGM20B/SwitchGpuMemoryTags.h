// SPDX-License-Identifier: MIT
#pragma once

static inline void nvkm_memory_tags_clear_batch(struct nvkm_device *device, struct nvkm_tags *batch,
						void (*clr)(struct nvkm_device *, u32, u32))
{
	struct nvkm_tags *tags;
	for (tags = batch; tags; tags = tags->next)
		if (clr && tags->mn)
			clr(device, tags->mn->offset, tags->mn->length);
}

static inline void nvkm_memory_tags_free_batch_locked(struct nvkm_fb *fb, struct nvkm_tags *batch)
{
	while (batch) {
		struct nvkm_tags *next = batch->next;
		nvkm_mm_free(&fb->tags.mm, &batch->mn);
		kfree(batch);
		batch = next;
	}
}

void nvkm_memory_tags_drain(struct nvkm_device *device, void (*clr)(struct nvkm_device *, u32, u32))
{
	struct nvkm_fb *fb = device->fb;
	for (;;) {
		struct nvkm_tags *batch;
		mutex_lock(&fb->tags.mutex);
		batch = fb->tags.dirty;
		fb->tags.dirty = NULL;
		mutex_unlock(&fb->tags.mutex);
		if (!batch)
			return;
		nvkm_memory_tags_clear_batch(device, batch, clr);
		mutex_lock(&fb->tags.mutex);
		nvkm_memory_tags_free_batch_locked(fb, batch);
		mutex_unlock(&fb->tags.mutex);
	}
}

void nvkm_memory_tags_put(struct nvkm_memory *memory, struct nvkm_device *device,
			  struct nvkm_tags **ptags)
{
	struct nvkm_fb *fb = device->fb;
	struct nvkm_tags *tags = *ptags;
	void (*schedule)(struct nvkm_device *) = NULL;
	if (tags) {
		mutex_lock(&fb->tags.mutex);
		if (refcount_dec_and_test(&tags->refcount)) {
			memory->tags = NULL;
			memory->switch_tags_held = false;
			if (fb->tags.precleared && tags->mn && fb->tags.clear_async) {
				tags->next = fb->tags.dirty;
				fb->tags.dirty = tags;
				schedule = fb->tags.clear_async;
			} else {
				nvkm_mm_free(&fb->tags.mm, &tags->mn);
				kfree(tags);
			}
		}
		mutex_unlock(&fb->tags.mutex);
		if (schedule)
			schedule(device);
		*ptags = NULL;
	}
}

int nvkm_memory_tags_get(struct nvkm_memory *memory, struct nvkm_device *device, u32 nr,
			 void (*clr)(struct nvkm_device *, u32, u32), struct nvkm_tags **ptags)
{
	struct nvkm_fb *fb = device->fb;
	struct nvkm_tags *tags;

	mutex_lock(&fb->tags.mutex);
	if ((tags = memory->tags)) {
		if (tags->mn && tags->mn->length != nr) {
			mutex_unlock(&fb->tags.mutex);
			return -EINVAL;
		}

		refcount_inc(&tags->refcount);
		mutex_unlock(&fb->tags.mutex);
		*ptags = tags;
		return 0;
	}

	if (!(tags = kmalloc_obj(*tags))) {
		mutex_unlock(&fb->tags.mutex);
		return -ENOMEM;
	}

	if (!nvkm_mm_head(&fb->tags.mm, 0, 1, nr, nr, 1, &tags->mn)) {
		if (!fb->tags.precleared && clr)
			clr(device, tags->mn->offset, tags->mn->length);
	} else if (fb->tags.precleared && fb->tags.dirty && clr) {
		struct nvkm_tags *batch = fb->tags.dirty;
		struct nvkm_tags *existing;
		fb->tags.dirty = NULL;
		mutex_unlock(&fb->tags.mutex);
		nvkm_memory_tags_clear_batch(device, batch, clr);
		mutex_lock(&fb->tags.mutex);
		nvkm_memory_tags_free_batch_locked(fb, batch);
		if ((existing = memory->tags)) {
			kfree(tags);
			if (existing->mn && existing->mn->length != nr) {
				mutex_unlock(&fb->tags.mutex);
				return -EINVAL;
			}
			refcount_inc(&existing->refcount);
			mutex_unlock(&fb->tags.mutex);
			*ptags = existing;
			return 0;
		}
		if (nvkm_mm_head(&fb->tags.mm, 0, 1, nr, nr, 1, &tags->mn))
			tags->mn = NULL;
	} else {
		tags->mn = NULL;
	}

	tags->next = NULL;
	refcount_set(&tags->refcount, 1);
	*ptags = memory->tags = tags;
	mutex_unlock(&fb->tags.mutex);
	return 0;
}

void nvkm_memory_tags_hold(struct nvkm_memory *memory, struct nvkm_device *device,
			   struct nvkm_tags **ptags)
{
	struct nvkm_tags *tags = *ptags;
	if (!tags)
		return;
	mutex_lock(&device->fb->tags.mutex);
	if (memory->switch_tags_held)
		WARN_ON(refcount_dec_and_test(&tags->refcount));
	else
		memory->switch_tags_held = true;
	mutex_unlock(&device->fb->tags.mutex);
	*ptags = NULL;
}
