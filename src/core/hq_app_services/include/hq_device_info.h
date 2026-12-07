#ifndef HQ_DEVICE_INFO_H
#define HQ_DEVICE_INFO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hq_json_doc.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Device-info documents are versioned per file. Version 2 is the current
 * schema: the device identifier is the integration-neutral "integration_id"
 * member. There is no data migration; a file written for version 1 is
 * rejected with HQ_JSON_DOC_ERR_UNSUPPORTED.
 */
#define HQ_DEVICE_INFO_SCHEMA_VERSION 2U
#define HQ_DEVICE_MANUFACTURING_SCHEMA_VERSION 1U

#define HQ_DEVICE_INFO_PRODUCT_MAX_LEN 32U
#define HQ_DEVICE_INFO_HARDWARE_REVISION_MAX_LEN 16U
#define HQ_DEVICE_INFO_SERIAL_MAX_LEN 32U
#define HQ_DEVICE_INFO_INTEGRATION_ID_MAX_LEN 64U
#define HQ_DEVICE_INFO_MAX_FILE_BYTES 2048U

typedef enum hq_device_manufacturing_state {
	HQ_DEVICE_UNPROVISIONED = 0,
	HQ_DEVICE_PROVISIONED = 1,
	HQ_DEVICE_QUARANTINED = 2
} hq_device_manufacturing_state_t;

typedef enum hq_device_credential_mode {
	HQ_DEVICE_CREDENTIAL_NONE = 0,
	HQ_DEVICE_CREDENTIAL_PSK = 1,
	HQ_DEVICE_CREDENTIAL_MTLS = 2
} hq_device_credential_mode_t;

typedef struct hq_device_info {
	uint32_t schema_version;
	char product[HQ_DEVICE_INFO_PRODUCT_MAX_LEN + 1U];
	char hardware_revision[HQ_DEVICE_INFO_HARDWARE_REVISION_MAX_LEN + 1U];
	char serial[HQ_DEVICE_INFO_SERIAL_MAX_LEN + 1U];
	/* Identifier of this device inside the selected integration. */
	char integration_id[HQ_DEVICE_INFO_INTEGRATION_ID_MAX_LEN + 1U];
} hq_device_info_t;

typedef struct hq_device_manufacturing_info {
	uint32_t schema_version;
	hq_device_manufacturing_state_t manufacturing_state;
	hq_device_credential_mode_t credential_mode;
} hq_device_manufacturing_info_t;

/* Paths are supplied by the caller; this service has no product mount policy. */
hq_json_doc_status_t hq_device_info_load(const char *path,
					 hq_device_info_t *out_info);
hq_json_doc_status_t
hq_device_manufacturing_load(const char *path,
			     hq_device_manufacturing_info_t *out_info);
bool hq_device_info_is_provisioned(
	const hq_device_manufacturing_info_t *manufacturing);

#ifdef __cplusplus
}
#endif

#endif