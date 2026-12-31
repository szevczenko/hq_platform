#ifndef OSAL_TIMER_H
#define OSAL_TIMER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "osal_common_type.h"
#include "osal_error.h"
#include "osal_impl_timer.h"
#include "osal_task.h"

/**
 * @brief Create a software timer
 * @param[out] timer_id       Returned timer ID
 * @param[in]  name           Timer name for debugging (optional)
 * @param[in]  period_ms      Timer period in milliseconds
 * @param[in]  auto_reload    true for auto-reload, false for one-shot
 * @param[in]  callback       Function to call when timer expires
 * @param[in]  callback_arg   Argument passed to callback function
 * @param[in]  stack_pointer  Pointer to pre-allocated timer buffer, or NULL for dynamic allocation
 * @param[in]  stack_size     Size of the pre-allocated buffer in bytes (ignored when stack_pointer is NULL)
 * @return OSAL status code
 *
 * @note If stack_pointer is NULL, the system allocates the timer control block dynamically.
 * @note If stack_pointer is non-NULL, the buffer must be large enough to hold the
 *       platform-specific timer structure (e.g., StaticTimer_t on FreeRTOS).
 * @note The ESP (FreeRTOS) backend keeps the per-timer callback metadata of every
 *       timer - static or dynamic - in a static pool of 16 slots, because
 *       xTimerDelete() only queues the delete command and a still running or
 *       pending callback reads the metadata after osal_timer_delete() returns;
 *       the pool bounds how many timers exist at once. A slot stays allocated
 *       to its timer until the timer service task has processed the deletion
 *       and every callback of the timer has returned, and only then becomes
 *       available to the next osal_timer_create(); a create may therefore fail
 *       with OSAL_ERROR while 16 timers exist. The pool storage is OSAL-owned,
 *       so nothing about a timer outlives the call that completed its deletion.
 */
osal_status_t osal_timer_create(osal_timer_id_t *timer_id, const char *name,
				uint32_t period_ms, bool auto_reload,
				void (*callback)(osal_timer_id_t),
				void *callback_arg,
				osal_stackptr_t stack_pointer,
				size_t stack_size);

/**
 * @brief Start a timer (task context)
 * @param[in] timer_id     Timer ID
 * @param[in] timeout_ms   Max time to wait if command queue is full
 * @return OSAL status code
 * @note Transitions a dormant timer to the active state.
 *       To restart an already-active timer, use osal_timer_reset().
 */
osal_status_t osal_timer_start(osal_timer_id_t timer_id, uint32_t timeout_ms);

/**
 * @brief Reset a running timer (task context)
 *
 * Resets the timer's expiry time so it is recalculated relative to
 * when osal_timer_reset() is called, not when the timer was originally
 * started. If the timer is dormant (not running), this function starts it.
 *
 * @param[in] timer_id     Timer ID
 * @param[in] timeout_ms   Max time to wait if command queue is full
 * @return OSAL status code
 *
 * @note FreeRTOS: Maps to xTimerReset()
 */
osal_status_t osal_timer_reset(osal_timer_id_t timer_id, uint32_t timeout_ms);

/**
 * @brief Stop a timer (task context)
 * @param[in] timer_id     Timer ID
 * @param[in] timeout_ms   Max time to wait if command queue is full
 * @return OSAL status code
 */
osal_status_t osal_timer_stop(osal_timer_id_t timer_id, uint32_t timeout_ms);

/**
 * @brief Delete/destroy a timer
 * @param[in] timer_id     Timer ID
 * @param[in] timeout_ms   Max time to wait if command queue is full
 * @return OSAL status code
 *
 * @note Contract of the call on every OSAL: when it returns OSAL_SUCCESS the
 *       deletion is complete - the backend's timer service has processed it,
 *       and no callback of the timer is running or pending any more. The
 *       caller may therefore release everything the callback used - the
 *       context handed to osal_timer_create() or set with
 *       osal_timer_set_context(), and the pre-allocated buffer of a timer
 *       created with @p stack_pointer - as soon as the call returns; an
 *       integration does not need a callback admission protocol of its own.
 * @note Contexts that cannot run that completion wait are rejected with
 *       OSAL_TIMER_ERR_INTERNAL before anything is queued, and the timer
 *       stays alive and usable: a timer callback (on FreeRTOS the timer
 *       service task must not wait on itself, so no timer may be deleted from
 *       any timer callback; on POSIX the timer thread cannot join itself),
 *       and a caller before the FreeRTOS scheduler has started. Delete the
 *       timer from a task context with the scheduler running instead. There
 *       is no exception to the OSAL_SUCCESS guarantee, not even for the
 *       callback that wants its own timer gone: it cannot wait for itself, so
 *       it must ask a task to delete the timer.
 * @note OSAL_TIMER_ERR_INTERNAL is also returned when the delete command
 *       could not be queued. In that case nothing is committed and the timer
 *       stays fully usable. Once the backend accepted the delete command the
 *       call does not return an error any more: it waits for the deletion to
 *       complete and returns OSAL_SUCCESS.
 * @note Two tasks deleting the same timer serialize: the one whose call closed
 *       the timer's callback admission first queues the delete command, waits
 *       its teardown out and returns OSAL_SUCCESS. The other call queues
 *       neither a delete command nor an acknowledgment; it waits for that
 *       retirement to resolve. If the first call could not queue the delete
 *       command it reopens the timer and the waiting call takes the deletion
 *       over. If the waited retirement completed, the waiting call returns
 *       OSAL_ERR_INVALID_ID instead: it did not queue the deletion, so it must
 *       not report it, and the backend's timer service has destroyed the id's
 *       handle by then, so it could not be validated any more either. The same
 *       OSAL_ERR_INVALID_ID is returned when the id stopped naming the timer
 *       it was created with (the timer was deleted and its slot handed to
 *       another timer meanwhile): repeating the call with that id would name
 *       that other timer, not this one.
 * @note Because the call waits for a running callback of the timer to finish,
 *       do not call it from a context that callback can block on, i.e. while
 *       holding a lock that the timer's callback takes.
 * @note @p timeout_ms only bounds the wait for the timer command queue of the
 *       backend (FreeRTOS); it does not shorten the wait for the deletion
 *       itself.
 */
osal_status_t osal_timer_delete(osal_timer_id_t timer_id, uint32_t timeout_ms);

/**
 * @brief Whether the calling context can complete a deletion of @p timer_id
 * @param[in] timer_id  Timer ID
 * @return true when osal_timer_delete() can run the completion wait for this
 *         timer from the calling context, false when the call would be
 *         refused with OSAL_TIMER_ERR_INTERNAL
 *
 * @note This reports the caller precondition of osal_timer_delete(): false
 *       from a timer callback of @p timer_id itself, before the FreeRTOS
 *       scheduler has started, or when the backend has no way to acknowledge
 *       the deletion (INCLUDE_xTimerPendFunctionCall). Retrying a delete in
 *       such a context cannot succeed; the timer stays alive and usable, so a
 *       caller that gets false keeps its handle and deletes it later from a
 *       task context.
 */
bool osal_timer_delete_can_complete(osal_timer_id_t timer_id);

/**
 * @brief Change timer period (task context)
 * @param[in] timer_id      Timer ID
 * @param[in] new_period_ms New period in milliseconds
 * @param[in] timeout_ms    Max time to wait if command queue is full
 * @return OSAL status code
 * @note This also starts the timer if it's dormant
 */
osal_status_t osal_timer_change_period(osal_timer_id_t timer_id,
				       uint32_t new_period_ms,
				       uint32_t timeout_ms);

/**
 * @brief Check if timer is active
 * @param[in] timer_id  Timer ID
 * @return true if timer is active, false if dormant
 */
bool osal_timer_is_active(osal_timer_id_t timer_id);

/**
 * @brief Start a timer from ISR context
 * @param[in] timer_id  Timer ID
 * @return OSAL status code
 * @note Platform-specific ISR context switching is handled internally
 */
osal_status_t osal_timer_start_from_isr(osal_timer_id_t timer_id);

/**
 * @brief Stop a timer from ISR context
 * @param[in] timer_id  Timer ID
 * @return OSAL status code
 * @note Platform-specific ISR context switching is handled internally
 */
osal_status_t osal_timer_stop_from_isr(osal_timer_id_t timer_id);

/**
 * @brief Reset a running timer from ISR context
 *
 * ISR-safe variant of osal_timer_reset(). Recalculates the timer's
 * expiry time relative to now. If the timer is dormant, starts it.
 *
 * @param[in] timer_id  Timer ID
 * @return OSAL status code
 * @note Platform-specific ISR context switching is handled internally
 * @note FreeRTOS: Maps to xTimerResetFromISR()
 */
osal_status_t osal_timer_reset_from_isr(osal_timer_id_t timer_id);

/**
 * @brief Get the user context associated with a timer
 *
 * @param[in] timer_id  Timer ID
 * @return Pointer to user context, or NULL if none was set
 */
void *osal_timer_get_context(osal_timer_id_t timer_id);

/**
 * @brief Set or update the user context associated with a timer
 *
 * @param[in] timer_id  Timer ID
 * @param[in] context   Pointer to user data (may be NULL to clear)
 * @return OSAL status code
 * @retval OSAL_SUCCESS         Context set successfully
 * @retval OSAL_ERR_INVALID_ID  Invalid timer ID
 */
osal_status_t osal_timer_set_context(osal_timer_id_t timer_id, void *context);

#endif /* OSAL_TIMER_H */
