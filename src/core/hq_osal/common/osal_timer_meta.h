#ifndef OSAL_TIMER_META_H
#define OSAL_TIMER_META_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "osal_timer.h"

/**
 * Callback metadata lifetime protocol shared by the OSAL timer backends that
 * cannot destroy a timer synchronously in the call itself (FreeRTOS only
 * queues the delete command, so the timer service task may still deliver a
 * callback of the deleted timer afterwards).
 *
 * Every slot lives in OSAL-owned pool storage, so the memory a slot occupies
 * never goes away: everything below reads and writes pool slots only, and
 * every function may be called at any time with a slot identity captured
 * earlier.
 *
 * A slot moves through four states, all of them guarded by the platform
 * lock (osal_timer_meta_lock()/osal_timer_meta_unlock()):
 *
 *   FREE           - a pool slot that is allocatable.
 *   LIVE           - allocated and armed with an owner, a callback and a
 *                    context; the only state in which
 *                    osal_timer_meta_admit() dispatches. A slot admits at
 *                    most one dispatch at a time
 *                    (osal_timer_meta_admit() refuses a second concurrent
 *                    dispatch), because the timer service dispatches the
 *                    callbacks of one timer serially.
 *   RETIRE_CLOSING - a deleter closed admission and has not queued the
 *                    delete command (xTimerDelete()) yet. Only a deleter
 *                    that moved the slot here from LIVE may queue it; if the
 *                    queueing fails it reopens the slot with
 *                    osal_timer_meta_unretire(). No acknowledgment is owed
 *                    yet.
 *   RETIRE_QUEUED  - the delete command is queued. Only a deleter that moved
 *                    the slot here with osal_timer_meta_mark_queued() owes
 *                    the acknowledgment, and the slot is not allocatable
 *                    again until the timer service acknowledged the delete
 *                    (osal_timer_meta_reclaim()) and the admitted callback
 *                    (if any) has returned.
 *
 * The dispatch protocol keeps a straggler callback of a deleted timer from
 * reaching its slot's next owner:
 *
 * - the pool slot and its generation are the identity of a dispatch as well
 *   as of a retirement. A dispatch snapshots the generation of the arm it
 *   belongs to (osal_timer_meta_dispatch_begin()) and admits with it, so a
 *   dispatch that was taken before the slot was retired and armed again by the
 *   next owner is refused: neither the owner pointer nor any other single
 *   field identifies a timer, because the allocator may hand a freed timer
 *   handle - the owner pointer - out again to the timer that now owns the
 *   slot;
 * - the callback and its context are snapshotted once at admission (the
 *   context stays available to that running dispatch through
 *   osal_timer_meta_get_context() even after the retire), and no field is
 *   rewritten while the dispatch is admitted; the single-admission invariant
 *   makes the snapshot unambiguous, without an admission count whose
 *   dispatches could not be told apart;
 * - a retired slot is only reclaimed after the timer service acknowledged the
 *   deletion, and only once the admitted dispatch has returned: the
 *   reclamation is deferred to the osal_timer_meta_admitted_return() of the
 *   dispatch that is still running when the acknowledgment arrives, so a
 *   delete that lands inside a callback cannot free the slot under the running
 *   callback's feet.
 *
 * A deleting backend captures the identity of a deletion the same way: it
 * looks the slot up that the timer's handle names and calls
 * osal_timer_meta_retire_locked() under ONE hold of the platform lock, so
 * the owner validation and the generation capture cannot be split by a
 * preemption that recycles the slot in between. A handle names its slot only
 * until the delete command is queued - the timer service then destroys the
 * handle of a dynamically created timer, and the allocator may hand its
 * address to the next timer while the old slot is still retiring - so no
 * lookup, owner check or reclamation decision may key on a handle outside
 * that capture: the pool slot and its generation are the only identities.
 */

/** Metadata slots of the timers created without a pre-allocated arena. */
#define OSAL_TIMER_META_POOL_SIZE 16u

struct osal_timer_meta;

/**
 * @brief Take the platform lock that guards the pool and every slot field
 *
 * Provided by the platform timer backend: a critical section on ESP-IDF, a
 * mutex where the timer service runs in its own thread. It is held for a
 * handful of instructions only and never across a blocking call.
 */
void osal_timer_meta_lock(void);
void osal_timer_meta_unlock(void);

/**
 * @brief Allocate a slot from the pool
 * @return The slot, or NULL when every slot is live or retiring
 */
struct osal_timer_meta *osal_timer_meta_alloc(void);

/**
 * @brief Arm a slot with the callback, context and owner of a timer
 * @return true when the slot was armed
 */
bool osal_timer_meta_arm(struct osal_timer_meta *meta, const void *owner,
			 void (*callback)(osal_timer_id_t), void *context);

/**
 * @brief Snapshot the identity of the dispatch a timer callback may run
 * @param[out] generation  Generation of the arm the dispatch belongs to
 * @return true when @p owner owns the slot and it is live
 *
 * The backend calls this at the start of a timer callback and hands the
 * generation to osal_timer_meta_admit() when it admits the dispatch. A slot
 * that was retired and armed again for its next owner in between holds a
 * later generation, so the admission is refused: a callback that was taken
 * before the timer's deletion cannot dispatch the slot's next owner, not even
 * when the allocator handed the freed timer handle out again and the owner
 * pointer is therefore the same. Nothing is admitted here; on false nothing
 * may be dispatched.
 */
bool osal_timer_meta_dispatch_begin(struct osal_timer_meta *meta,
				    const void *owner, uint32_t *generation);

/**
 * @brief Admit one dispatch of @p generation
 *
 * Snapshots the callback and the context under the lock; on false nothing may
 * be dispatched. A slot admits at most one dispatch at a time: while one is
 * running (until the paired osal_timer_meta_admitted_return()) another
 * osal_timer_meta_admit() of the same slot is refused. The timer service
 * dispatches the callbacks of one timer serially, so this single-admission
 * invariant is sufficient and keeps the context snapshot of the running
 * dispatch unambiguous.
 *
 * @param[in]  generation  Token from osal_timer_meta_dispatch_begin()
 * @param[out] callback    Snapshot of the callback to run, never reloaded
 * @return true when the dispatch is admitted
 */
bool osal_timer_meta_admit(struct osal_timer_meta *meta, uint32_t generation,
			   void (**callback)(osal_timer_id_t));

/**
 * @brief Close an admitted dispatch
 *
 * Releases the slot when the timer service already acknowledged the delete
 * and this was the admitted dispatch.
 */
void osal_timer_meta_admitted_return(struct osal_timer_meta *meta);

/**
 * @brief Close the slot for further admissions before the delete is queued
 * @param[out] generation  Token that identifies this retirement
 * @param[out] fresh       true when this call moved the slot from LIVE to
 *                         RETIRE_CLOSING and therefore owns queueing the
 *                         delete command; false when the slot is already
 *                         closing or queued by a concurrent deleter
 * @return true when @p owner still owned the slot, or when a concurrent
 *         deleter already started the retirement of @p owner's slot
 *
 * The caller must hold the platform lock and must have looked @p meta up as
 * the slot the owner's timer handle names in the same lock hold: the owner
 * validation and the generation capture then cannot be split by a
 * preemption that releases and recycles the slot in between, so the identity
 * this call captures is validated against the handle it was looked up
 * through. No decision after the capture may key on that handle any more -
 * the timer service destroys it once the delete command is queued, and the
 * allocator may hand its address to the next timer.
 *
 * @note The callback, context and owner stay readable so a dispatch that is
 *       admitted already runs to completion with consistent metadata.
 * @note A concurrent deleter that receives @p fresh false must wait for the
 *       retirement to resolve and then act on what the slot holds for the
 *       captured generation (see osal_timer_meta_resolve()); it never queues
 *       the delete command or an acknowledgment of a retirement it did not
 *       take over, and never reports a completed deletion while the timer is
 *       still live.
 */
bool osal_timer_meta_retire_locked(struct osal_timer_meta *meta,
				    const void *owner, uint32_t *generation,
				    bool *fresh);

/**
 * @brief Record that the owner of @p generation queued the delete command
 * @return true when the slot was closing for @p generation
 *
 * Only the deleter that received @p fresh true calls this, after
 * xTimerDelete() returned pdPASS and before it queues the acknowledgment.
 * This is the only transition that makes the acknowledgment owed.
 */
bool osal_timer_meta_mark_queued(struct osal_timer_meta *meta,
				 uint32_t generation);

/**
 * @brief Reopen a closing retirement whose delete command was not queued
 * @return true when the slot was put back to live
 *
 * Only valid for a retirement @p generation that is still closing: the
 * backend calls it when xTimerDelete() failed, so no delete command is
 * queued and the timer stays fully usable. A queued retirement is never
 * reopened.
 */
bool osal_timer_meta_unretire(struct osal_timer_meta *meta,
			      uint32_t generation);

/**
 * @brief Whether @p generation is closing or queued, i.e. not resolved yet
 */
bool osal_timer_meta_is_retiring(struct osal_timer_meta *meta,
				 uint32_t generation);

/** What the slot holds for a generation whose retirement was observed */
typedef enum {
	/** The delete command was never queued: the slot was reopened, so
	 * the timer of @p generation is alive and fully usable. A
	 * osal_timer_meta_resolve() that reports this has taken the
	 * retirement over in the same lock hold, so its caller owns queueing
	 * the delete command. */
	OSAL_TIMER_META_RESULT_REOPENED = 0,
	/** The delete command was queued and the timer service completed the
	 * delete: the slot of @p generation was released and the admitted
	 * dispatch, if there was one, has returned. */
	OSAL_TIMER_META_RESULT_RECLAIMED,
	/** The retirement of @p generation is queued and not acknowledged (or
	 * closing) yet. */
	OSAL_TIMER_META_RESULT_RETIRING,
	/** The slot no longer holds @p generation: it was released and armed
	 * for another timer (or allocated to one and not armed yet). */
	OSAL_TIMER_META_RESULT_REPLACED,
} osal_timer_meta_result_t;

/**
 * @brief Resolve a retirement of @p generation, taking a reopened one over
 *
 * One atomic look under the lock, so a concurrent deleter never draws a
 * conclusion from a state a transition of another task invalidated in between
 * - and never loses a takeover to one either. A deleter that found a
 * retirement in progress calls it until it stops reporting
 * OSAL_TIMER_META_RESULT_RETIRING and acts on that single answer:
 *
 * - OSAL_TIMER_META_RESULT_REOPENED: the delete command was never queued and
 *   the slot is live for @p generation again; this call has closed it for
 *   admission in the same lock hold, so the caller owns queueing the delete
 *   command exactly like a deleter whose osal_timer_meta_retire_locked()
 *   returned fresh - and may use the timer handle again, because the timer
 *   of @p generation is alive;
 * - OSAL_TIMER_META_RESULT_RECLAIMED proves the timer of @p generation was
 *   deleted; OSAL_TIMER_META_RESULT_REPLACED proves the slot moved on to
 *   another timer. Neither leaves anything to take over, and a caller that
 *   must not report a deletion it did not queue has no answer to give for
 *   @p generation.
 *
 * The caller keys on the slot and the generation alone: no round of this
 * resolution reads a timer handle, which the timer service task may have
 * destroyed already, and no round re-identifies a retirement through one.
 */
osal_timer_meta_result_t osal_timer_meta_resolve(struct osal_timer_meta *meta,
						 uint32_t generation);

/**
 * @brief Acknowledge that the timer service completed the delete
 *
 * Called once the timer service task has processed the delete command (a
 * task that cannot deliver a callback of the timer any more). Only a queued
 * retirement is acknowledged; the slot becomes allocatable again as soon as
 * no dispatch is admitted. A late acknowledgment of a slot that was reclaimed
 * and armed again is ignored, @p generation keeps it from releasing the new
 * owner's slot.
 */
void osal_timer_meta_reclaim(struct osal_timer_meta *meta, uint32_t generation);

/**
 * @brief Release a slot whose timer was never armed (creation failed)
 */
void osal_timer_meta_discard(struct osal_timer_meta *meta);

/**
 * @brief Context of the timer @p owner, NULL when it has none
 *
 * While a dispatch is admitted this is the context snapshotted at that
 * admission, so a concurrent osal_timer_meta_set_context() cannot change the
 * context of the callback that is already running; the next admission picks
 * up the new context.
 */
void *osal_timer_meta_get_context(struct osal_timer_meta *meta,
				  const void *owner);

/**
 * @brief Replace the context @p owner's next dispatch runs with
 * @return true when @p owner still owns a live slot
 */
bool osal_timer_meta_set_context(struct osal_timer_meta *meta,
				 const void *owner, void *context);

#endif /* OSAL_TIMER_META_H */
