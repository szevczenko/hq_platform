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
 * A slot moves through three states, all of them guarded by the platform
 * lock (osal_timer_meta_lock()/osal_timer_meta_unlock()):
 *
 *   FREE      - a pool slot that is allocatable.
 *   LIVE      - allocated and armed with an owner, a callback and a context;
 *               the only state in which osal_timer_meta_admit() dispatches.
 *               A slot admits at most one dispatch at a time
 *               (osal_timer_meta_admit() refuses a second concurrent dispatch),
 *               because the timer service dispatches the callbacks of one
 *               timer serially.
 *   RETIRING  - the owner asked for a deletion: admission is closed, and the
 *               slot is not allocatable again until the timer service has
 *               acknowledged the delete (osal_timer_meta_reclaim()) and the
 *               admitted callback (if any) has returned.
 *
 * The dispatch protocol keeps a straggler callback of a deleted timer from
 * reaching its slot's next owner:
 *
 * - the owner identity is part of the admission check, so a callback
 *   delivered through a stale handle never dispatches the callback the slot
 *   was armed with later;
 * - the callback and its context are snapshotted once at admission (the
 *   context stays available to that running callback through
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
 * @brief Whether @p meta is one of the pool slots
 *
 * Distinguishes a pool slot, whose reclamation the timer service task owes,
 * from a slot placed in caller-owned memory, which the caller keeps alive
 * and which must never be touched by a deferred reclamation after the
 * deleting call returned.
 */
bool osal_timer_meta_is_pooled(const struct osal_timer_meta *meta);

/**
 * @brief Create a slot in caller-provided memory
 * @param[in] arena       Start of the usable memory
 * @param[in] arena_size  Size of that memory in bytes
 * @return The slot, or NULL when the memory is too small
 * @note The slot is not part of the pool: retiring it never makes it
 *       allocatable for anybody else, the caller owns the memory.
 */
struct osal_timer_meta *osal_timer_meta_place(void *arena, size_t arena_size);

/**
 * @brief Arm a slot with the callback, context and owner of a timer
 * @return true when the slot was armed
 */
bool osal_timer_meta_arm(struct osal_timer_meta *meta, const void *owner,
			 void (*callback)(osal_timer_id_t), void *context);

/**
 * @brief Admit one dispatch of @p owner's callback
 *
 * Snapshots the callback under the lock; on false nothing may be
 * dispatched. A slot admits at most one dispatch at a time: while one is
 * running (until the paired osal_timer_meta_admitted_return()) another
 * osal_timer_meta_admit() of the same slot is refused. The timer service
 * dispatches the callbacks of one timer serially, so this single-admission
 * invariant is sufficient and keeps the context snapshot of the running
 * dispatch unambiguous.
 *
 * @param[out] callback  Snapshot of the callback to run, never reloaded
 * @return true when the dispatch is admitted
 */
bool osal_timer_meta_admit(struct osal_timer_meta *meta, const void *owner,
			   void (**callback)(osal_timer_id_t));

/**
 * @brief Close an admitted dispatch
 *
 * Releases the slot when the timer service already acknowledged the delete
 * and this was the admitted dispatch.
 */
void osal_timer_meta_admitted_return(struct osal_timer_meta *meta);

/**
 * @brief Close the slot for further admissions after a delete was queued
 * @param[out] generation  Token that identifies this retirement
 * @param[out] fresh       true when this call started the retirement, false
 *                         when @p owner already retired the slot (the delete
 *                         command was queued by an earlier call already)
 * @return true when @p owner still owned the slot, or owns a retirement the
 *         same owner started already (a retry of a delete whose slot is
 *         still retiring, which re-identifies the same retirement)
 * @note The callback, context and owner stay readable so a dispatch that is
 *       admitted already runs to completion with consistent metadata.
 * @note The idempotence lets the deleting backend retry the deferred
 *       reclamation after it failed to queue it: a second call on a slot that
 *         is still retiring hands out the same generation and reports
 *         @p fresh false, so the retry queues no second delete command.
 */
bool osal_timer_meta_retire(struct osal_timer_meta *meta, const void *owner,
			    uint32_t *generation, bool *fresh);

/**
 * @brief Find the pool slot a deleted timer still holds
 * @param[out] generation  Token of the retirement that was found
 * @return The retiring pool slot whose owner is @p owner, or NULL
 *
 * The lookup scans the OSAL-owned pool and never dereferences @p owner: a
 * retry of a delete whose command the timer service task may have processed
 * already must not read through the timer handle, which the service task
 * may have released. A slot placed in caller memory is not part of the pool
 * and is never returned.
 */
struct osal_timer_meta *osal_timer_meta_find_retiring(
	const void *owner, uint32_t *generation);

/**
 * @brief Reopen a retirement whose delete command could not be queued
 * @return true when the slot was put back to live
 *
 * Only valid for the retirement @p generation identifies and before any
 * reclamation was acknowledged: the backend calls it when xTimerDelete()
 * failed, so no delete command is queued and the timer stays fully usable.
 */
bool osal_timer_meta_unretire(struct osal_timer_meta *meta,
			      uint32_t generation);

/**
 * @brief Whether @p generation is still retiring
 */
bool osal_timer_meta_is_retiring(struct osal_timer_meta *meta,
				 uint32_t generation);

/**
 * @brief Acknowledge that the timer service completed the delete
 *
 * Called once the timer service task has processed the delete command (a
 * task that cannot deliver a callback of the timer any more). The slot
 * becomes allocatable again as soon as no dispatch is admitted. A late
 * acknowledgment of a slot that was reclaimed and armed again is ignored,
 * @p generation keeps it from releasing the new owner's slot.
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
