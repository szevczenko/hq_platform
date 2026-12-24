/**
 * @file CO_driver_target.h
 * @brief CANopenNode driver target for hq_platform (on top of hq_can).
 *
 * CANopenNode (third_party/CANopenNode, Apache-2.0) includes this header
 * through 301/CO_driver.h. The target is the glue between the stack and the CAN
 * service: frames are sent with hq_can_send() and received through one hq_can
 * consumer that dispatches to the stack's receive table.
 */

#ifndef CO_DRIVER_TARGET_H
#define CO_DRIVER_TARGET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>

#include "hal_can.h"
#include "hq_can.h"
#include "hq_config.h"
#include "osal_mutex.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Features this platform does not provide (see docs/CAN.md, CANopen). */
#define CO_CONFIG_STORAGE 0
#define CO_CONFIG_LEDS 0
#define CO_CONFIG_LSS 0
#ifdef CONFIG_HQ_CANOPEN_SDO_CLIENT
#define CO_CONFIG_SDO_CLI (CO_CONFIG_SDO_CLI_ENABLE | CO_CONFIG_SDO_CLI_SEGMENTED)
#define CO_CONFIG_FIFO (CO_CONFIG_FIFO_ENABLE)
#else
#define CO_CONFIG_SDO_CLI (0)
#define CO_CONFIG_FIFO (0)
#endif

#define CO_LITTLE_ENDIAN
#define CO_SWAP_16(x) x
#define CO_SWAP_32(x) x
#define CO_SWAP_64(x) x

typedef uint_fast8_t bool_t;
typedef float float32_t;
typedef double float64_t;

/* The stack hands received frames to its callbacks as a hal_can_frame_t. */
#define CO_CANrxMsg_readIdent(msg) ((uint16_t)(((const hal_can_frame_t *)(msg))->id))
#define CO_CANrxMsg_readDLC(msg) ((uint8_t)(((const hal_can_frame_t *)(msg))->len))
#define CO_CANrxMsg_readData(msg) ((const uint8_t *)(((const hal_can_frame_t *)(msg))->data))

typedef struct {
	uint16_t ident;
	uint16_t mask;
	void *object;
	void (*CANrx_callback)(void *object, void *message);
} CO_CANrx_t;

typedef struct {
	uint32_t ident;
	uint8_t DLC;
	uint8_t data[8];
	volatile bool_t bufferFull;
	volatile bool_t syncFlag;
} CO_CANtx_t;

typedef struct {
	void *CANptr; /* hq_can_t * */
	CO_CANrx_t *rxArray;
	uint16_t rxSize;
	CO_CANtx_t *txArray;
	uint16_t txSize;
	uint16_t CANerrorStatus;
	volatile bool_t CANnormal;
	volatile bool_t useCANrxFilters;
	volatile bool_t bufferInhibitFlag;
	volatile bool_t firstCANtxMessage;
	volatile uint16_t CANtxCount;
	uint32_t errOld;
	hq_can_consumer_t consumer;
	atomic_int rx_inflight; /* rx_dispatch calls running; disable waits for 0 */
	osal_mutex_id_t send_lock;
	osal_mutex_id_t emcy_lock;
	osal_mutex_id_t od_lock;
} CO_CANmodule_t;

typedef struct {
	void *addr;
	size_t len;
	uint8_t subIndexOD;
	uint8_t attr;
	void *addrNV;
} CO_storage_entry_t;

/* Critical sections: three mutexes of the CAN module, created by
 * CO_CANmodule_init(). The receive callbacks run on the hq_can receive task,
 * the stack's process function on the application task. */
#define CO_LOCK_CAN_SEND(CAN_MODULE) (void)osal_mutex_take((CAN_MODULE)->send_lock)
#define CO_UNLOCK_CAN_SEND(CAN_MODULE) (void)osal_mutex_give((CAN_MODULE)->send_lock)
#define CO_LOCK_EMCY(CAN_MODULE) (void)osal_mutex_take((CAN_MODULE)->emcy_lock)
#define CO_UNLOCK_EMCY(CAN_MODULE) (void)osal_mutex_give((CAN_MODULE)->emcy_lock)
#define CO_LOCK_OD(CAN_MODULE) (void)osal_mutex_take((CAN_MODULE)->od_lock)
#define CO_UNLOCK_OD(CAN_MODULE) (void)osal_mutex_give((CAN_MODULE)->od_lock)

#define CO_MemoryBarrier() __sync_synchronize()
#define CO_FLAG_READ(rxNew) ((rxNew) != NULL)
#define CO_FLAG_SET(rxNew)                                                    \
	{                                                                     \
		CO_MemoryBarrier();                                           \
		rxNew = (void *)1L;                                           \
	}
#define CO_FLAG_CLEAR(rxNew)                                                  \
	{                                                                     \
		CO_MemoryBarrier();                                           \
		rxNew = NULL;                                                 \
	}

#ifdef __cplusplus
}
#endif

#endif /* CO_DRIVER_TARGET_H */
