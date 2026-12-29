#ifndef HQ_ENTITY_CANOPEN_H
#define HQ_ENTITY_CANOPEN_H

#include <stddef.h>
#include <stdint.h>

#include "hq_can.h"
#include "hq_entity.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HQ_ENTITY_CANOPEN_DEFAULT_COMMAND_QUEUE_SIZE 8u
#define HQ_ENTITY_CANOPEN_MAX_COMMAND_QUEUE_SIZE 64u

typedef enum hq_entity_canopen_result {
	HQ_ENTITY_CANOPEN_OK = 0,
	HQ_ENTITY_CANOPEN_ERR_INVALID_ARGUMENT = -1,
	HQ_ENTITY_CANOPEN_ERR_NOT_INITIALIZED = -2,
	HQ_ENTITY_CANOPEN_ERR_ALREADY_INITIALIZED = -3,
	HQ_ENTITY_CANOPEN_ERR_NO_RESOURCE = -4,
	HQ_ENTITY_CANOPEN_ERR_OD = -5,
	HQ_ENTITY_CANOPEN_ERR_CANOPEN = -6,
	HQ_ENTITY_CANOPEN_ERR_COMMAND = -7,
} hq_entity_canopen_result_t;

typedef struct hq_entity_canopen_config {
	hq_can_t *can;
	uint8_t node_id; /**< Run-time CANopen node ID, 1..127. */
	uint32_t vendor_id;
	uint32_t product_code;
	uint32_t contract_rev;
	uint32_t serial_number;
	/** Identity of this boot, read by the master beside the events (object
	 *  0x2004:9). Zero draws a random number; tests set a known one. */
	uint32_t boot_id;
	size_t command_queue_size; /**< Zero selects the default of eight. */
} hq_entity_canopen_config_t;

/**
 * Start the process-wide CANopen adapter for one initialized entity device.
 *
 * The product must link CANopenNode's CANopen.c and the OD.c generated from
 * the same contract as dev. The adapter derives object indices, command and
 * parameter order, event layouts and TPDO numbers from dev->desc. It installs
 * OD extensions, initializes the stack in pre-operational state and switches
 * the CAN driver to normal mode. Identity object 0x1018 is filled from config;
 * in particular, subindex 3 is contract_rev and subindex 4 is serial_number.
 *
 * Only one device can be attached because the generated OD and CANopenNode
 * instance are process-wide. The OD holds TPDO COB-ID bases; start adds
 * config->node_id to them and stores it as the SDO server node ID, so one
 * generated OD serves any node ID (one per process). All descriptors and
 * config->can must remain valid until hq_entity_canopen_stop().
 */
hq_entity_canopen_result_t hq_entity_canopen_start(
	hq_entity_t *dev, const hq_entity_canopen_config_t *config);

/**
 * Run one iteration in the entity device's single stepping task.
 *
 * The CANopen stack processes SDO and NMT work first. Command triggers only
 * snapshot their parameters and enqueue work in the OD write callback; this
 * function performs the corresponding hq_entity_dispatch() calls. Parameter
 * and 0x2001 writes are applied synchronously by their OD callbacks, so SDO
 * rejection can return an abort in the same stack iteration. A changed
 * parameter is saved later, one a step, so that the SDO answer does not wait
 * for the store. State and event
 * callbacks update OD storage immediately and request the mapped TPDO where
 * applicable. RPDO and TPDO processing surrounds the queued command drain.
 *
 * now_ms is a wrap-safe monotonic millisecond clock. The first error is
 * returned after pending work has been attempted; a rejected command maps to
 * HQ_ENTITY_CANOPEN_ERR_COMMAND.
 */
hq_entity_canopen_result_t hq_entity_canopen_step(hq_entity_t *dev,
						  uint32_t now_ms);

/**
 * The state or event field "uid" is hex text in the entity runtime and a length
 * byte with up to 7 raw bytes in the dictionary. A longer or non-hex uid is
 * refused as a whole: the object reads as empty and no record is written for
 * its event. Returns how many were refused since start.
 */
uint32_t hq_entity_canopen_rejected_uids(const hq_entity_t *dev);

/**
 * How many parameters written over SDO could not be saved since start. The
 * value is in use all the same; writing it again retries the save.
 */
uint32_t hq_entity_canopen_param_save_failures(const hq_entity_t *dev);

/**
 * Every event of the device is queued in the event FIFO (object 0x2004,
 * CONFIG_HQ_ENTITY_CANOPEN_EVENT_FIFO records) until the master acknowledges
 * it. An event that finds the FIFO full is dropped; returns how many were
 * since start. The dictionary and the state document of the gateway (member
 * events_lost) report the same number, saturated at 65535.
 */
uint32_t hq_entity_canopen_events_lost(const hq_entity_t *dev);

/**
 * Unregister entity callbacks, delete the CANopen node and release the adapter.
 *
 * A string parameter that references adapter decode storage is reset to a static
 * empty string before that storage is released, so hq_entity_param_get(), state
 * reads and a later restart remain safe. The reset uses hq_entity_param_set()
 * and therefore saves and reports a real change. If storage rejects the reset,
 * the affected buffers are retained for the process lifetime rather than freed
 * while the runtime still references them.
 */
void hq_entity_canopen_stop(hq_entity_t *dev);

#ifdef __cplusplus
}
#endif

#endif /* HQ_ENTITY_CANOPEN_H */
