/**
 * @file hq_can.h
 * @brief CAN service: the interface protocol stacks and applications use
 *        instead of the HAL.
 *
 * One #hq_can_t instance owns one HAL controller (hal_can.h). There is no
 * process-wide state a caller has to know about: every call takes the
 * instance handle, so a gateway with two CAN buses simply starts two
 * instances on two controller indices.
 *
 * Responsibilities
 * ----------------
 *   - Ownership: hq_can_start() opens the controller and starts one receive
 *     task, hq_can_stop() stops the task and closes the controller. A
 *     controller can be owned by one running instance at a time.
 *   - Dispatch: received frames are delivered to registered consumers by
 *     identifier and mask. The consumer table has a fixed size
 *     (CONFIG_HQ_CAN_MAX_CONSUMERS) and lives inside the instance; nothing
 *     is allocated for it.
 *   - Transmit: hq_can_send() is serialised, so frames from several tasks
 *     reach the HAL one at a time and each task's frames keep their order.
 *   - Bus-off policy: the receive task watches the controller. After bus-off
 *     it requests recovery after a back-off, at most
 *     hq_can_config_t::recovery_max_retries times in a row. When the budget
 *     is spent the instance reports #HQ_CAN_HEALTH_FAILED and stops trying
 *     until hq_can_recover() is called. The budget is restored after the bus
 *     has been error-active for hq_can_config_t::recovery_stable_ms.
 *   - Diagnostics: hq_can_get_info() returns health, controller status and
 *     frame counters.
 *
 * Threading
 * ---------
 * hq_can_send(), hq_can_subscribe(), hq_can_unsubscribe(), hq_can_get_info()
 * and hq_can_recover() may be called from any task and from a consumer
 * callback. hq_can_init(), hq_can_start(), hq_can_stop() and hq_can_deinit()
 * for one instance must not race with each other, and must not be called from
 * a callback.
 *
 * Consumer callbacks run on the receive task, one at a time, in the order the
 * frames arrived. Keep them short; a slow callback delays all consumers of the
 * instance. After hq_can_unsubscribe() returns no new delivery to that
 * consumer starts, but one that is already running may still finish; once
 * hq_can_stop() has returned no callback is running.
 */

#ifndef HQ_CAN_H
#define HQ_CAN_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hal_can.h"
#include "hq_config.h"
#include "osal_bin_sem.h"
#include "osal_mutex.h"
#include "osal_task.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Consumers one instance can hold (CONFIG_HQ_CAN_MAX_CONSUMERS). */
#define HQ_CAN_MAX_CONSUMERS ((size_t)CONFIG_HQ_CAN_MAX_CONSUMERS)

typedef enum hq_can_result {
	HQ_CAN_OK = 0,
	HQ_CAN_ERR_INVALID_ARGUMENT = -1,
	HQ_CAN_ERR_STATE = -2, /**< Wrong lifecycle state, or controller already owned. */
	HQ_CAN_ERR_NO_RESOURCE = -3, /**< Consumer table full, or task/lock creation failed. */
	HQ_CAN_ERR_QUEUE_FULL = -4, /**< Transmit queue full; the frame was not accepted. */
	HQ_CAN_ERR_BUS_OFF = -5, /**< The controller is bus-off; nothing can be sent. */
	HQ_CAN_ERR_REFUSED = -6, /**< The controller refuses to transmit (listen-only). */
	HQ_CAN_ERR_HAL = -7 /**< The HAL reported another failure. */
} hq_can_result_t;

/** Bus health as seen by the service. */
typedef enum hq_can_health {
	HQ_CAN_HEALTH_STOPPED = 0, /**< Not running. */
	HQ_CAN_HEALTH_OK, /**< Error-active. */
	HQ_CAN_HEALTH_DEGRADED, /**< Error-passive: the bus works but errors accumulate. */
	HQ_CAN_HEALTH_RECOVERING, /**< Bus-off; recovery is pending or being attempted. */
	HQ_CAN_HEALTH_FAILED /**< Bus-off and the recovery budget is spent. */
} hq_can_health_t;

typedef struct hq_can hq_can_t;

/**
 * Called on every health change with no hq_can lock held: from the receive
 * task, and once from hq_can_start()/hq_can_stop() for the change out of and
 * into #HQ_CAN_HEALTH_STOPPED. Calls into the same instance are allowed from
 * the receive task.
 */
typedef void (*hq_can_health_cb_t)(hq_can_t *can, hq_can_health_t previous,
				   hq_can_health_t current, void *user);

/** Called for every received frame that matches the consumer's filter. */
typedef void (*hq_can_rx_cb_t)(hq_can_t *can, const hal_can_frame_t *frame,
			       void *user);

typedef struct hq_can_config {
	hal_can_controller_t controller; /**< HAL controller index. */
	hal_can_config_t hal; /**< Bitrate, mode and queue bounds for the HAL. */
	uint8_t recovery_max_retries; /**< Consecutive recovery attempts; 0 disables automatic recovery. */
	uint32_t recovery_backoff_ms; /**< Wait before attempt n is n * this value. */
	uint32_t recovery_stable_ms; /**< Error-active time that restores the retry budget. */
	uint32_t rx_poll_ms; /**< Longest wait for a frame; also the supervision period. */
	hq_can_health_cb_t on_health; /**< Optional. */
	void *on_health_user;
} hq_can_config_t;

/** Counters and state returned by hq_can_get_info(). */
typedef struct hq_can_info {
	hq_can_health_t health;
	hal_can_status_t hal; /**< Last controller status read by the service. */
	uint32_t rx_frames; /**< Frames read from the HAL. */
	uint32_t rx_unmatched; /**< Frames no consumer accepted. */
	uint32_t tx_frames; /**< Frames accepted by the HAL. */
	uint32_t tx_queue_full; /**< hq_can_send() calls that ended in queue-full. */
	uint32_t tx_errors; /**< hq_can_send() calls that failed for another reason. */
	uint32_t bus_off_events; /**< Times the controller entered bus-off. */
	uint32_t recovery_attempts; /**< Recovery requests made, in total. */
	uint8_t recovery_streak; /**< Recovery requests since the budget was last restored. */
} hq_can_info_t;

/** Handle of one consumer registration. */
typedef int8_t hq_can_consumer_t;
#define HQ_CAN_CONSUMER_INVALID ((hq_can_consumer_t)-1)

/**
 * Instance storage. The members are private: the type is public only so the
 * caller can place the instance in static storage, which keeps the service
 * free of dynamic allocation. Never read or write them directly.
 */
struct hq_can {
	hq_can_config_t config;
	atomic_int state; /* 0 = unused, 1 = initialized, 2 = running */
	osal_mutex_id_t lock; /* consumers, counters, health */
	osal_mutex_id_t tx_lock; /* serialises hq_can_send() */
	osal_bin_sem_id_t exited; /* given by the receive task when it ends */
	osal_task_id_t task;
	atomic_bool stop_requested;
	hq_can_health_t health;
	hq_can_info_t info;
	uint32_t next_recovery_ms;
	uint32_t active_since_ms;
	bool active_seen;
	struct {
		bool used;
		hal_can_filter_t filter;
		hq_can_rx_cb_t cb;
		void *user;
	} consumers[CONFIG_HQ_CAN_MAX_CONSUMERS];
};

/**
 * @brief Fill @p config with defaults: 500 kbit/s, normal mode, HAL queue
 *        defaults, 5 recovery attempts, 100 ms back-off, 2 s stable time,
 *        20 ms poll.
 */
void hq_can_config_default(hq_can_config_t *config,
			   hal_can_controller_t controller);

/**
 * @brief Prepare an instance. No hardware is touched. The storage must be
 *        zero-initialized (static storage is) or have been deinitialized.
 */
hq_can_result_t hq_can_init(hq_can_t *can, const hq_can_config_t *config);

/** @brief Stop the instance if it is running and release its locks. */
hq_can_result_t hq_can_deinit(hq_can_t *can);

/** @brief Open the controller and start the receive task. */
hq_can_result_t hq_can_start(hq_can_t *can);

/** @brief Stop the receive task and close the controller. Consumers stay registered. */
hq_can_result_t hq_can_stop(hq_can_t *can);

/**
 * @brief Register a consumer.
 *
 * A frame matches when `(frame.id & filter->mask) == (filter->id & filter->mask)`
 * and its extended flag equals `filter->extended`. A mask of 0 matches every
 * frame of that format. A frame is delivered to every consumer it matches.
 * May be called before or after hq_can_start().
 *
 * @return #HQ_CAN_OK; #HQ_CAN_ERR_NO_RESOURCE when the table is full.
 */
hq_can_result_t hq_can_subscribe(hq_can_t *can, const hal_can_filter_t *filter,
				 hq_can_rx_cb_t cb, void *user,
				 hq_can_consumer_t *consumer);

hq_can_result_t hq_can_unsubscribe(hq_can_t *can, hq_can_consumer_t consumer);

/**
 * @brief Transmit one frame.
 *
 * Calls are serialised. With @p timeout_ms == 0 a full transmit queue returns
 * #HQ_CAN_ERR_QUEUE_FULL at once; otherwise the call retries for up to
 * @p timeout_ms before returning it. While one task waits, other senders wait
 * behind it, which keeps the order of the frames.
 */
hq_can_result_t hq_can_send(hq_can_t *can, const hal_can_frame_t *frame,
			    uint32_t timeout_ms);

/**
 * @brief Request recovery now and restore the retry budget.
 *
 * The way out of #HQ_CAN_HEALTH_FAILED. Does nothing when the bus is not
 * bus-off.
 */
hq_can_result_t hq_can_recover(hq_can_t *can);

hq_can_result_t hq_can_get_info(hq_can_t *can, hq_can_info_t *info);

/**
 * @brief The running instance that owns @p controller, or NULL. For
 *        diagnostics (hq_cmd); do not use it to share one instance between
 *        modules.
 */
hq_can_t *hq_can_find(hal_can_controller_t controller);

const char *hq_can_health_name(hq_can_health_t health);

#ifdef __cplusplus
}
#endif

#endif /* HQ_CAN_H */
