#include "osal_timer_meta.h"

#include <string.h>

enum {
	OSAL_TIMER_META_FREE = 0, /* pool slot, allocatable */
	OSAL_TIMER_META_LIVE, /* armed, admits dispatches of its owner */
	OSAL_TIMER_META_CLOSING, /* admission closed, delete not queued yet */
	OSAL_TIMER_META_QUEUED, /* delete command queued, acknowledgment owed */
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

/** The metadata slots of the timers; never freed. */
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

bool osal_timer_meta_dispatch_begin(struct osal_timer_meta *meta,
				    const void *owner, uint32_t *generation)
{
	bool begun = false;

	if (meta == NULL || owner == NULL || generation == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_LIVE && meta->owner == owner &&
	    meta->callback != NULL) {
		*generation = meta->generation;
		begun = true;
	}
	osal_timer_meta_unlock();

	return begun;
}

bool osal_timer_meta_admit(struct osal_timer_meta *meta, uint32_t generation,
			   void (**callback)(osal_timer_id_t))
{
	bool admitted = false;

	if (meta == NULL || callback == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_LIVE &&
	    meta->generation == generation && meta->callback != NULL &&
	    !meta->admitted) {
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

bool osal_timer_meta_retire_locked(struct osal_timer_meta *meta,
				    const void *owner, uint32_t *generation,
				    bool *fresh)
{
	bool retired = false;

	if (meta == NULL || generation == NULL || fresh == NULL ||
	    owner == NULL) {
		return false;
	}

	/* The platform lock is held by the caller, which looked @p meta up as
	 * the slot the owner's timer handle names in this same lock hold: the
	 * owner validation and the generation capture below are therefore
	 * atomic with that lookup. */
	if (meta->owner == owner) {
		if (meta->state == OSAL_TIMER_META_LIVE) {
			meta->state = OSAL_TIMER_META_CLOSING;
			*fresh = true;
			*generation = meta->generation;
			retired = true;
		} else if (meta->state == OSAL_TIMER_META_CLOSING ||
			   meta->state == OSAL_TIMER_META_QUEUED) {
			/* A concurrent deleter found a retirement in
			 * progress: it must wait for it and never queue a
			 * second delete command or acknowledgment. */
			*fresh = false;
			*generation = meta->generation;
			retired = true;
		}
	}

	return retired;
}

bool osal_timer_meta_mark_queued(struct osal_timer_meta *meta,
				 uint32_t generation)
{
	bool queued = false;

	if (meta == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_CLOSING &&
	    meta->generation == generation) {
		meta->state = OSAL_TIMER_META_QUEUED;
		queued = true;
	}
	osal_timer_meta_unlock();

	return queued;
}

bool osal_timer_meta_unretire(struct osal_timer_meta *meta,
			      uint32_t generation)
{
	bool restored = false;

	if (meta == NULL) {
		return false;
	}

	osal_timer_meta_lock();
	/* Only a closing retirement can be reopened: a queued delete command
	 * cannot be withdrawn, and no reclamation was acknowledged for a
	 * retirement whose command was never queued. */
	if (meta->state == OSAL_TIMER_META_CLOSING &&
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
	retiring = ((meta->state == OSAL_TIMER_META_CLOSING ||
		     meta->state == OSAL_TIMER_META_QUEUED) &&
		    meta->generation == generation);
	osal_timer_meta_unlock();

	return retiring;
}

osal_timer_meta_result_t osal_timer_meta_resolve(struct osal_timer_meta *meta,
						  uint32_t generation)
{
	osal_timer_meta_result_t result;

	if (meta == NULL) {
		return OSAL_TIMER_META_RESULT_REPLACED;
	}

	osal_timer_meta_lock();
	if (meta->generation != generation) {
		/* The slot was released and armed again after @p generation: it
		 * belongs to another timer now. */
		result = OSAL_TIMER_META_RESULT_REPLACED;
	} else if (meta->state == OSAL_TIMER_META_FREE) {
		result = OSAL_TIMER_META_RESULT_RECLAIMED;
	} else if (meta->state == OSAL_TIMER_META_CLOSING ||
		   meta->state == OSAL_TIMER_META_QUEUED) {
		result = OSAL_TIMER_META_RESULT_RETIRING;
	} else if (meta->owner != NULL) {
		/* Live again for the arm of @p generation: the delete command
		 * was never queued, so the timer is alive. This round closes
		 * the slot for admission again - in the same lock hold that
		 * classified it, so no third deleter can slip in between the
		 * classification and the takeover - and the caller owns
		 * queueing the delete command from here on. */
		meta->state = OSAL_TIMER_META_CLOSING;
		result = OSAL_TIMER_META_RESULT_REOPENED;
	} else {
		/* Live without an owner: the slot was handed to the next timer
		 * and is not armed yet. */
		result = OSAL_TIMER_META_RESULT_REPLACED;
	}
	osal_timer_meta_unlock();

	return result;
}

void osal_timer_meta_reclaim(struct osal_timer_meta *meta, uint32_t generation)
{
	if (meta == NULL) {
		return;
	}

	osal_timer_meta_lock();
	if (meta->state == OSAL_TIMER_META_QUEUED &&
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
