/*
 * CANopenNode CAN driver on top of hq_can. See include/CO_driver_target.h.
 *
 * Transmit: CO_CANsend() hands the frame to hq_can_send() without waiting; a
 * frame the service refuses (queue full) stays in its transmit buffer and is
 * retried by CO_CANmodule_process(). Receive: one hq_can consumer accepting
 * every 11-bit frame runs the stack's callbacks on the hq_can receive task.
 */

#include <string.h>

#include "301/CO_driver.h"
#include "osal_task.h"

static void rx_dispatch(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	CO_CANmodule_t *module = user;
	uint16_t ident;

	(void)can;
	if (module == NULL) {
		return;
	}
	atomic_fetch_add(&module->rx_inflight, 1);
	if (frame->extended || !module->CANnormal) {
		atomic_fetch_sub(&module->rx_inflight, 1);
		return;
	}
	ident = (uint16_t)(frame->id & 0x7FFu);
	if (frame->remote) {
		ident |= 0x0800u;
	}
	for (uint16_t i = 0u; i < module->rxSize; i++) {
		CO_CANrx_t *buffer = &module->rxArray[i];

		if (buffer->CANrx_callback != NULL &&
		    (((ident ^ buffer->ident) & buffer->mask) == 0u)) {
			buffer->CANrx_callback(buffer->object, (void *)frame);
			/* A frame may match several objects; the stack's own
			 * tables are disjoint, so the first match wins. */
			break;
		}
	}
	atomic_fetch_sub(&module->rx_inflight, 1);
}

void CO_CANsetConfigurationMode(void *CANptr)
{
	(void)CANptr;
}

void CO_CANsetNormalMode(CO_CANmodule_t *CANmodule)
{
	CANmodule->CANnormal = true;
}

CO_ReturnError_t CO_CANmodule_init(CO_CANmodule_t *CANmodule, void *CANptr,
				   CO_CANrx_t rxArray[], uint16_t rxSize,
				   CO_CANtx_t txArray[], uint16_t txSize,
				   uint16_t CANbitRate)
{
	hal_can_filter_t filter = { .id = 0u, .mask = 0u, .extended = false };

	(void)CANbitRate; /* the bit rate belongs to the hq_can instance */
	if (CANmodule == NULL || CANptr == NULL || rxArray == NULL ||
	    txArray == NULL) {
		return CO_ERROR_ILLEGAL_ARGUMENT;
	}

	memset(CANmodule, 0, sizeof(*CANmodule));
	CANmodule->CANptr = CANptr;
	CANmodule->rxArray = rxArray;
	CANmodule->rxSize = rxSize;
	CANmodule->txArray = txArray;
	CANmodule->txSize = txSize;
	CANmodule->firstCANtxMessage = true;
	CANmodule->consumer = HQ_CAN_CONSUMER_INVALID;

	for (uint16_t i = 0u; i < rxSize; i++) {
		rxArray[i].ident = 0u;
		rxArray[i].mask = 0xFFFFu;
		rxArray[i].object = NULL;
		rxArray[i].CANrx_callback = NULL;
	}
	for (uint16_t i = 0u; i < txSize; i++) {
		txArray[i].bufferFull = false;
	}

	if (osal_mutex_create(&CANmodule->send_lock, "co_send") != OSAL_SUCCESS ||
	    osal_mutex_create(&CANmodule->emcy_lock, "co_emcy") != OSAL_SUCCESS ||
	    osal_mutex_create(&CANmodule->od_lock, "co_od") != OSAL_SUCCESS) {
		CO_CANmodule_disable(CANmodule);
		return CO_ERROR_OUT_OF_MEMORY;
	}
	if (hq_can_subscribe((hq_can_t *)CANptr, &filter, rx_dispatch, CANmodule,
			     &CANmodule->consumer) != HQ_CAN_OK) {
		CO_CANmodule_disable(CANmodule);
		return CO_ERROR_OUT_OF_MEMORY;
	}
	return CO_ERROR_NO;
}

void CO_CANmodule_disable(CO_CANmodule_t *CANmodule)
{
	if (CANmodule == NULL) {
		return;
	}
	CANmodule->CANnormal = false;
	if (CANmodule->consumer != HQ_CAN_CONSUMER_INVALID) {
		(void)hq_can_unsubscribe((hq_can_t *)CANmodule->CANptr,
					 CANmodule->consumer);
		CANmodule->consumer = HQ_CAN_CONSUMER_INVALID;
	}
	/* A callback that started before the unsubscribe may still be running
	 * (hq_can.h); the caller frees the module right after this returns. */
	for (int i = 0; i < 1000 && atomic_load(&CANmodule->rx_inflight) > 0;
	     i++) {
		(void)osal_task_delay_ms(1);
	}
	/* Cover a dispatch that copied the consumer list before unsubscribe but
	 * has not yet entered rx_dispatch. */
	(void)osal_task_delay_ms(2);
	if (CANmodule->send_lock != NULL) {
		(void)osal_mutex_delete(CANmodule->send_lock);
		CANmodule->send_lock = NULL;
	}
	if (CANmodule->emcy_lock != NULL) {
		(void)osal_mutex_delete(CANmodule->emcy_lock);
		CANmodule->emcy_lock = NULL;
	}
	if (CANmodule->od_lock != NULL) {
		(void)osal_mutex_delete(CANmodule->od_lock);
		CANmodule->od_lock = NULL;
	}
}

CO_ReturnError_t CO_CANrxBufferInit(CO_CANmodule_t *CANmodule, uint16_t index,
				    uint16_t ident, uint16_t mask, bool_t rtr,
				    void *object,
				    void (*CANrx_callback)(void *object,
							   void *message))
{
	CO_CANrx_t *buffer;

	if (CANmodule == NULL || object == NULL || CANrx_callback == NULL ||
	    index >= CANmodule->rxSize) {
		return CO_ERROR_ILLEGAL_ARGUMENT;
	}
	buffer = &CANmodule->rxArray[index];
	buffer->object = object;
	buffer->CANrx_callback = CANrx_callback;
	buffer->ident = ident & 0x07FFu;
	if (rtr) {
		buffer->ident |= 0x0800u;
	}
	buffer->mask = (mask & 0x07FFu) | 0x0800u;
	return CO_ERROR_NO;
}

CO_CANtx_t *CO_CANtxBufferInit(CO_CANmodule_t *CANmodule, uint16_t index,
			       uint16_t ident, bool_t rtr, uint8_t noOfBytes,
			       bool_t syncFlag)
{
	CO_CANtx_t *buffer;

	if (CANmodule == NULL || index >= CANmodule->txSize) {
		return NULL;
	}
	buffer = &CANmodule->txArray[index];
	buffer->ident = ((uint32_t)ident & 0x07FFu) |
			((uint32_t)(noOfBytes & 0xFu) << 11) |
			(rtr ? 0x8000u : 0u);
	buffer->DLC = noOfBytes;
	buffer->bufferFull = false;
	buffer->syncFlag = syncFlag;
	return buffer;
}

static bool transmit(CO_CANmodule_t *CANmodule, const CO_CANtx_t *buffer)
{
	hal_can_frame_t frame;

	memset(&frame, 0, sizeof(frame));
	frame.id = buffer->ident & 0x7FFu;
	frame.remote = (buffer->ident & 0x8000u) != 0u;
	frame.len = buffer->DLC > 8u ? 8u : buffer->DLC;
	memcpy(frame.data, buffer->data, frame.len);
	return hq_can_send((hq_can_t *)CANmodule->CANptr, &frame, 0u) ==
	       HQ_CAN_OK;
}

CO_ReturnError_t CO_CANsend(CO_CANmodule_t *CANmodule, CO_CANtx_t *buffer)
{
	CO_ReturnError_t err = CO_ERROR_NO;

	if (buffer->bufferFull) {
		if (!CANmodule->firstCANtxMessage) {
			CANmodule->CANerrorStatus |= CO_CAN_ERRTX_OVERFLOW;
		}
		err = CO_ERROR_TX_OVERFLOW;
	}

	CO_LOCK_CAN_SEND(CANmodule);
	if (CANmodule->CANtxCount == 0u && transmit(CANmodule, buffer)) {
		CANmodule->bufferInhibitFlag = buffer->syncFlag;
		CANmodule->firstCANtxMessage = false;
	} else if (!buffer->bufferFull) {
		/* Not accepted now: kept and retried by CO_CANmodule_process(). */
		buffer->bufferFull = true;
		CANmodule->CANtxCount++;
	}
	CO_UNLOCK_CAN_SEND(CANmodule);
	return err;
}

void CO_CANclearPendingSyncPDOs(CO_CANmodule_t *CANmodule)
{
	bool deleted = false;

	CO_LOCK_CAN_SEND(CANmodule);
	if (CANmodule->bufferInhibitFlag) {
		CANmodule->bufferInhibitFlag = false;
		deleted = true;
	}
	if (CANmodule->CANtxCount != 0u) {
		for (uint16_t i = 0u; i < CANmodule->txSize; i++) {
			CO_CANtx_t *buffer = &CANmodule->txArray[i];

			if (buffer->bufferFull && buffer->syncFlag) {
				buffer->bufferFull = false;
				CANmodule->CANtxCount--;
				deleted = true;
			}
		}
	}
	CO_UNLOCK_CAN_SEND(CANmodule);
	if (deleted) {
		CANmodule->CANerrorStatus |= CO_CAN_ERRTX_PDO_LATE;
	}
}

void CO_CANmodule_process(CO_CANmodule_t *CANmodule)
{
	hq_can_info_t info;
	uint16_t status = CANmodule->CANerrorStatus;

	/* Retry the frames the service refused earlier, oldest buffer first. */
	if (CANmodule->CANtxCount != 0u) {
		CO_LOCK_CAN_SEND(CANmodule);
		for (uint16_t i = 0u; i < CANmodule->txSize; i++) {
			CO_CANtx_t *buffer = &CANmodule->txArray[i];

			if (buffer->bufferFull && transmit(CANmodule, buffer)) {
				buffer->bufferFull = false;
				CANmodule->CANtxCount--;
			}
		}
		CO_UNLOCK_CAN_SEND(CANmodule);
	}

	/* Bus health from the service. */
	status &= (uint16_t)~(CO_CAN_ERRTX_BUS_OFF | CO_CAN_ERRTX_PASSIVE |
			      CO_CAN_ERRRX_PASSIVE);
	if (hq_can_get_info((hq_can_t *)CANmodule->CANptr, &info) == HQ_CAN_OK) {
		if (info.health == HQ_CAN_HEALTH_RECOVERING ||
		    info.health == HQ_CAN_HEALTH_FAILED) {
			status |= CO_CAN_ERRTX_BUS_OFF;
		} else if (info.health == HQ_CAN_HEALTH_DEGRADED) {
			status |= CO_CAN_ERRTX_PASSIVE | CO_CAN_ERRRX_PASSIVE;
		}
	}
	CANmodule->CANerrorStatus = status;
}
