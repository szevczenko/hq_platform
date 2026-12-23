#include "osal_timer_meta.h"

#include <string.h>

enum {
	OSAL_TIMER_META_FREE = 0, /* pool slot, allocatable */
	OSAL_TIMER_META_LIVE, /* armed, admits dispatches of its owner */
	OSAL_TIMER_META_RETIRING, /* delete queued, closed for admission */
};

struct osal_timer_meta {
	void (*callback)(osal_timer_id_t);
	void *context;
	void *dispatch_context;
	const void *owner;
	uint32_t generation;
	uint8_t state;
	bool admitted;
	bool reclaim_pending;
};

/** Slots of the timers created without a pre-allocated arena; never freed. */
static struct osal_timer_meta s_pool[OSAL_TIMER_META_POOL_SIZE];

static void meta_clear(struct osal_timer_meta *meta)
{
	/* The generation is kept: a teardown acknowledgment that arrives after
	 * the slot was recycled must not release a later owner's slot. */
	uint32_t generation = meta->generation;

	memset(meta, 0, sizeof(*meta));
	meta->generation = generation;
	meta->state = OSAL_TIMER_META_FREE;
}

struct osal_timer_meta *osal_timer_meta_alloc(void)
{
	struct osal_timer_meta *meta = NULL;

	osal_timer_meta_lock();
	for (size_t index = 0u; index < OSAL_TIMER_META_POOL_SIZE; index++) {
		if (s_pool[index].state == OSAL_TIMER_META_FREE) {
			meta = &s_pool[index];
			meta_clear(meta);
			meta->state = OSAL_TIMER_META_LIVE;
			break;
		}
	}
	osal_timer_meta_unlock();

	return meta;
}

bool osal_timer_meta_is_pooled(const struct osal_timer_meta *meta)
{
	/* The pool is static storage, so the range test needs no lock. */
	uintptr_t address = (uintptr_t)meta;

	return meta != NULL &&
	       address >= (uintptr_t)&s_pool[0] &&
	       address <= (uintptr_t)&s_pool[OSAL_TIMER_META_POOL_SIZE - 1u];
}

struct osal_timer_meta *osal_timer_meta_place(void *arena, size_t arena_size)
{
	uintptr_t addr = (uintptr_t)arena;
	uintptr_t align = (uintptr_t)sizeof(void *);
	struct osal_timer_meta *meta;

	if (arena == NULL) {
		return NULL;
	}

	addr = (addr + (align - 1u)) & ~(align - 1u);
	if (addr + sizeof(struct osal_timer_meta) >
	    (uintptr_t)arena + arena_size) {
		return NULL;
	}

	meta = (struct osal_timer_meta *)addr;
	memset(meta, 0, sizeof(*meta));
	meta->state = OSAL_TIMER_META_LIVE;
	return meta;
}

bool osal_timer_meta_arm(struct osal_timer_meta *meta, const void *owner,
			 void (*callback)(osal_timer_id_t), void *context)
{
	bool armed = false;

	if (meta == NULL || owner == NULL || callback == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_LIVE && meta->owner == NULL) {
		meta->callback = callback;
		meta->context = context;
		meta->owner = owner;
		meta->generation++;
		if (meta->generation == 0u) {
			meta->generation = 1u;
		}
		armed = true;
	}
	osal_timer_meta_unlock();

	return armed;
}

bool osal_timer_meta_admit(struct osal_timer_meta *meta, const void *owner,
			   void (**callback)(osal_timer_id_t))
{
	bool admitted = false;

	if (meta == NULL || callback == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_LIVE && meta->owner == owner &&
	    meta->callback != NULL && !meta->admitted) {
		meta->admitted = true;
		meta->dispatch_context = meta->context;
		*callback = meta->callback;
		admitted = true;
	}
	osal_timer_meta_unlock();

	return admitted;
}

void osal_timer_meta_admitted_return(struct osal_timer_meta *meta)
{
	if (meta == NULL) {
		return;
	}

	osal_timer_meta_lock();
	if (meta->admitted) {
		meta->admitted = false;
		meta->dispatch_context = NULL;
		if (meta->reclaim_pending) {
			/* The timer service acknowledged the delete while this
			 * dispatch was still running; the slot is reusable now. */
			meta_clear(meta);
		}
	}
	osal_timer_meta_unlock();
}

bool osal_timer_meta_retire(struct osal_timer_meta *meta, const void *owner,
			    uint32_t *generation, bool *fresh)
{
	bool retired = false;

	if (meta == NULL || generation == NULL || fresh == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	if (meta->owner == owner &&
	    (meta->state == OSAL_TIMER_META_LIVE ||
	     /* A retry of a delete whose reclamation is still owed: the same
	      * retirement is handed back, never a fresh one, and the caller
	      * learns that its delete command is queued already. */
	     meta->state == OSAL_TIMER_META_RETIRING)) {
		*fresh = (meta->state == OSAL_TIMER_META_LIVE);
		meta->state = OSAL_TIMER_META_RETIRING;
		*generation = meta->generation;
		retired = true;
	}
	osal_timer_meta_unlock();

	return retired;
}

struct osal_timer_meta *osal_timer_meta_find_retiring(const void *owner,
						      uint32_t *generation)
{
	struct osal_timer_meta *meta = NULL;

	if (owner == NULL || generation == NULL) {
		return NULL;
	}

	osal_timer_meta_lock();
	for (size_t index = 0u; index < OSAL_TIMER_META_POOL_SIZE; index++) {
		if (s_pool[index].state == OSAL_TIMER_META_RETIRING &&
		    s_pool[index].owner == owner) {
			meta = &s_pool[index];
			*generation = meta->generation;
			break;
		}
	}
	osal_timer_meta_unlock();

	return meta;
}

bool osal_timer_meta_unretire(struct osal_timer_meta *meta,
			      uint32_t generation)
{
	bool restored = false;

	if (meta == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	/* reclaim_pending cannot be set: no reclamation was ever acknowledged
	 * for a retirement whose delete command was never queued. */
	if (meta->state == OSAL_TIMER_META_RETIRING &&
	    meta->generation == generation && !meta->reclaim_pending) {
		meta->state = OSAL_TIMER_META_LIVE;
		restored = true;
	}
	osal_timer_meta_unlock();

	return restored;
}

bool osal_timer_meta_is_retiring(struct osal_timer_meta *meta,
				 uint32_t generation)
{
	bool retiring = false;

	if (meta == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	retiring = (meta->state == OSAL_TIMER_META_RETIRING &&
		    meta->generation == generation);
	osal_timer_meta_unlock();

	return retiring;
}

void osal_timer_meta_reclaim(struct osal_timer_meta *meta, uint32_t generation)
{
	if (meta == NULL) {
		return;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_RETIRING &&
	    meta->generation == generation) {
		if (!meta->admitted) {
			meta_clear(meta);
		} else {
			/* A dispatch is still running: its epilogue releases
			 * the slot once it returns. */
			meta->reclaim_pending = true;
		}
	}
	osal_timer_meta_unlock();
}

void osal_timer_meta_discard(struct osal_timer_meta *meta)
{
	if (meta == NULL) {
		return;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_LIVE && meta->owner == NULL) {
		meta_clear(meta);
	}
	osal_timer_meta_unlock();
}

void *osal_timer_meta_get_context(struct osal_timer_meta *meta,
				  const void *owner)
{
	void *context = NULL;

	if (meta == NULL || owner == NULL) {
		return NULL;
	}

	osal_timer_meta_lock();
	if (meta->owner == owner) {
		if (meta->admitted) {
			context = meta->dispatch_context;
		} else if (meta->state == OSAL_TIMER_META_LIVE) {
			context = meta->context;
		}
	}
	osal_timer_meta_unlock();

	return context;
}

bool osal_timer_meta_set_context(struct osal_timer_meta *meta,
				 const void *owner, void *context)
{
	bool updated = false;

	if (meta == NULL || owner == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_LIVE && meta->owner == owner) {
		meta->context = context;
		updated = true;
	}
	osal_timer_meta_unlock();

	return updated;
}
