#include "er_device.h"

#include <stdio.h>
#include <string.h>

#include "hal_pwm.h"
#include "hq_entity_blocks.h"
#include "hq_storage.h"
#include "osal_file.h"
#include "osal_mount.h"
#include "osal_task.h"

/*
 * A stored parameter is one type byte followed by the value: the raw bytes of a
 * bool or number, or the characters of a string or enum without terminator.
 */
#define STORED_RECORD_CAPACITY (1u + ER_DEVICE_STORED_TEXT_CAPACITY)

bool er_device_storage_start(const char *device, const char *mount_point)
{
	const hq_storage_config_t config = {
		.partition_label = device,
		.mount_point = mount_point,
	};

	if (hq_storage_init(&config) == HQ_STORAGE_OK) {
		return true;
	}
	printf("er-device: mounting storage failed; formatting it\n");
	if (osal_mkfs(NULL, device, mount_point, 0u, 0u) != OSAL_SUCCESS) {
		return false;
	}
	return hq_storage_init(&config) == HQ_STORAGE_OK;
}

static bool param_path(const er_device_param_store_t *store, const char *key,
		       char *path, size_t capacity)
{
	int length = snprintf(path, capacity, "%s/%s", store->dir, key);

	return length >= 0 && (size_t)length < capacity;
}

static size_t scalar_size(enum hq_entity_value_type type)
{
	switch (type) {
	case HQ_ENTITY_VALUE_BOOL:
		return 1u;
	case HQ_ENTITY_VALUE_UINT:
	case HQ_ENTITY_VALUE_INT:
	case HQ_ENTITY_VALUE_FLOAT:
		return 4u;
	default:
		return 0u;
	}
}

/*
 * A missing, empty or outdated record (other type or size) counts as not
 * stored. A file that exists but cannot be read is an error.
 */
static hq_entity_status_t param_load(void *context, const char *key,
				     hq_entity_value_t *value)
{
	er_device_param_store_t *store = context;
	char path[OSAL_MAX_PATH_LEN];
	uint8_t record[STORED_RECORD_CAPACITY];
	osal_fstat_t info;
	osal_file_id_t file;
	size_t length = 0u;
	int32_t result;

	if (!param_path(store, key, path, sizeof(path))) {
		return HQ_ENTITY_ERR_STORE;
	}
	result = osal_stat(path, &info);
	if (result == OSAL_FS_ERR_PATH_INVALID) {
		return HQ_ENTITY_ERR_NOT_FOUND;
	}
	if (result != OSAL_SUCCESS) {
		return HQ_ENTITY_ERR_STORE;
	}
	file = osal_open_create(path, OSAL_FILE_FLAG_NONE, OSAL_READ_ONLY);
	if (file < 0) {
		return HQ_ENTITY_ERR_STORE;
	}
	do {
		result = osal_read(file, &record[length],
				   sizeof(record) - length);
		if (result > 0) {
			length += (size_t)result;
		}
	} while (result > 0 && length < sizeof(record));
	(void)osal_close(file);
	if (result < 0) {
		return HQ_ENTITY_ERR_STORE;
	}

	if (length == 0u || record[0] != (uint8_t)value->type) {
		return HQ_ENTITY_ERR_NOT_FOUND;
	}
	length--;
	if (value->type == HQ_ENTITY_VALUE_STRING ||
	    value->type == HQ_ENTITY_VALUE_ENUM) {
		if (length >= sizeof(store->text)) {
			return HQ_ENTITY_ERR_NOT_FOUND;
		}
		memcpy(store->text, &record[1], length);
		store->text[length] = '\0';
		value->as.string = store->text;
		return HQ_ENTITY_OK;
	}
	if (length != scalar_size(value->type)) {
		return HQ_ENTITY_ERR_NOT_FOUND;
	}
	if (value->type == HQ_ENTITY_VALUE_BOOL) {
		value->as.boolean = record[1] != 0u;
	} else {
		memcpy(&value->as, &record[1], length);
	}
	return HQ_ENTITY_OK;
}

/* littlefs commits a rewritten file on close, so a power cut keeps the old one. */
static hq_entity_status_t param_save(void *context, const char *key,
				     const hq_entity_value_t *value)
{
	const er_device_param_store_t *store = context;
	char path[OSAL_MAX_PATH_LEN];
	uint8_t record[STORED_RECORD_CAPACITY];
	osal_file_id_t file;
	size_t length;
	int32_t written;
	int32_t closed;

	if (!param_path(store, key, path, sizeof(path))) {
		return HQ_ENTITY_ERR_STORE;
	}
	record[0] = (uint8_t)value->type;
	if (value->type == HQ_ENTITY_VALUE_STRING ||
	    value->type == HQ_ENTITY_VALUE_ENUM) {
		length = strlen(value->as.string);
		if (length >= ER_DEVICE_STORED_TEXT_CAPACITY) {
			return HQ_ENTITY_ERR_STORE;
		}
		memcpy(&record[1], value->as.string, length);
	} else {
		length = scalar_size(value->type);
		if (value->type == HQ_ENTITY_VALUE_BOOL) {
			record[1] = value->as.boolean ? 1u : 0u;
		} else {
			memcpy(&record[1], &value->as, length);
		}
	}
	length++;

	file = osal_open_create(path,
				OSAL_FILE_FLAG_CREATE | OSAL_FILE_FLAG_TRUNCATE,
				OSAL_WRITE_ONLY);
	if (file < 0) {
		return HQ_ENTITY_ERR_STORE;
	}
	written = osal_write(file, record, length);
	closed = osal_close(file);
	return written == (int32_t)length && closed == OSAL_SUCCESS ?
		       HQ_ENTITY_OK :
		       HQ_ENTITY_ERR_STORE;
}

static bool load_parameters(er_device_t *device, const char *storage_dir)
{
	const hq_entity_param_store_t store = {
		.context = &device->param_store,
		.load = param_load,
		.save = param_save,
	};
	hq_entity_status_t status;

	if (strlen(storage_dir) >= sizeof(device->param_store.dir)) {
		return false;
	}
	strcpy(device->param_store.dir, storage_dir);
	if (hq_storage_ensure_dir(storage_dir) != HQ_STORAGE_OK) {
		printf("er-device: parameter storage is not available\n");
		return false;
	}
	status = hq_entity_param_load(&device->dev, &store);
	if (status == HQ_ENTITY_ERR_INVALID_PARAM) {
		/* The contract changed: that parameter keeps its default. */
		printf("er-device: ignored an invalid stored parameter\n");
		return true;
	}
	/* Unknown polarity must not reach a pin. */
	return status == HQ_ENTITY_OK;
}

static uint32_t osal_now_ms(void *context)
{
	(void)context;
	return osal_task_get_time_ms();
}

static uint32_t er_device_now_ms(const er_device_t *device)
{
	return device->clock.now_ms(device->clock.context);
}

static void keep_first_error(int *first, int result)
{
	if (*first == 0 && result != 0) {
		*first = result;
	}
}

static bool find_entity_index(const er_device_t *device, const char *entity_id,
			      size_t *result)
{
	size_t index;

	if (entity_id == NULL) {
		return false;
	}
	for (index = 0; index < device->dev.desc->entity_count; index++) {
		if (strcmp(device->dev.desc->entities[index].id, entity_id) == 0) {
			*result = index;
			return true;
		}
	}
	return false;
}

void er_device_on_controller_heartbeat(er_device_t *device, uint32_t seq)
{
	(void)seq;
	if (hq_entity_is_game_active(&device->dev)) {
		if (hq_entity_is_failsafe(&device->dev)) {
			(void)hq_entity_clear_failsafe(&device->dev);
		}
		(void)hq_liveness_heartbeat(&device->liveness);
	}
}

static void on_liveness_timeout(hq_liveness_t *liveness,
				hq_liveness_policy_t policy, void *user)
{
	er_device_t *device = user;

	(void)liveness;
	(void)policy;
	/* The game stays active, so a returning heartbeat can clear the latch. */
	(void)hq_entity_enter_failsafe(&device->dev);
}

static void detach_blocks(er_device_t *device)
{
	size_t index;
	uint32_t now_ms = device->clock.now_ms != NULL ?
				  er_device_now_ms(device) :
				  0u;

	if (!device->dev.initialized) {
		return;
	}
	for (index = 0; index < device->dev.desc->entity_count; index++) {
		const char *entity_id = device->dev.desc->entities[index].id;

		if (device->input_initialized[index]) {
			(void)hq_entity_on_param_changed(&device->dev, entity_id,
							 NULL, NULL);
		}
		if (device->output_initialized[index]) {
			(void)hq_entity_register_handler(&device->dev, entity_id,
							 NULL, NULL);
			(void)hq_entity_on_param_changed(&device->dev, entity_id,
							 NULL, NULL);
			(void)hq_entity_on_failsafe(&device->dev, entity_id,
						    NULL, NULL);
		}
		if (device->rfid_initialized[index]) {
			(void)hq_entity_register_handler(&device->dev, entity_id,
							 NULL, NULL);
			device->rfid_initialized[index] = false;
		}
	}
	/* The block registry has no detach call; clearing its handlers makes the
	 * next poll release every attachment belonging to this device. */
	hq_blocks_poll(&device->dev, now_ms);

	for (index = 0; index < device->dev.desc->entity_count; index++) {
		if (device->input_initialized[index]) {
			hq_level_input_deinit(&device->inputs[index]);
			device->input_initialized[index] = false;
		}
		if (device->output_initialized[index]) {
			hq_output_t *output = &device->outputs[index];

			if (output->config.kind == HQ_OUTPUT_KIND_GPIO) {
				(void)hal_gpio_deinit(output->config.pin);
			} else {
				(void)hal_pwm_deinit(output->config.pin);
			}
			memset(output, 0, sizeof(*output));
			device->output_initialized[index] = false;
		}
	}
}

static int start_integration(er_device_t *device)
{
	return device->integration.start(&device->dev, device->integration.context);
}

static int step_integration(er_device_t *device, uint32_t now_ms)
{
	return device->integration.step(&device->dev, now_ms,
					device->integration.context);
}

static void stop_integration(er_device_t *device)
{
	device->integration.stop(&device->dev, device->integration.context);
}

static void cleanup(er_device_t *device)
{
	if (device->integration_started) {
		stop_integration(device);
		device->integration_started = false;
	}
	detach_blocks(device);
	if (device->liveness.initialized) {
		hq_liveness_deinit(&device->liveness);
	}
}

bool er_device_init(er_device_t *device, const er_device_config_t *config)
{
	hq_liveness_config_t liveness_config;
	bool mapped[ER_DEVICE_MAX_CHANNELS] = { false };
	size_t channel_index;
	size_t entity_index;

	if (device == NULL) {
		return false;
	}
	memset(device, 0, sizeof(*device));
	if (config == NULL || config->contract == NULL ||
	    config->contract->entity_count == 0u ||
	    config->contract->entity_count > ER_DEVICE_MAX_CHANNELS ||
	    config->channels == NULL || config->channel_count == 0u ||
	    config->channel_count > ER_DEVICE_MAX_CHANNELS ||
	    config->integration == NULL || config->integration->start == NULL ||
	    config->integration->step == NULL || config->integration->stop == NULL) {
		return false;
	}
	device->integration = *config->integration;
	device->clock.now_ms = config->now_ms != NULL ? config->now_ms : osal_now_ms;
	device->clock.context = config->now_ms_context;
	if (hq_entity_init(&device->dev, config->contract, config->storage,
			   config->storage_capacity) != HQ_ENTITY_OK) {
		return false;
	}
	if (config->storage_dir != NULL &&
	    !load_parameters(device, config->storage_dir)) {
		goto fail;
	}

	memset(&liveness_config, 0, sizeof(liveness_config));
	liveness_config.clock = &device->clock;
	liveness_config.timeout_ms = config->heartbeat_timeout_ms;
	liveness_config.policy = HQ_LIVENESS_POLICY_FAIL_SAFE;
	liveness_config.on_timeout = on_liveness_timeout;
	liveness_config.on_timeout_user_data = device;
	if (hq_liveness_init(&device->liveness, &liveness_config) != HQ_LIVENESS_OK) {
		goto fail;
	}

	for (channel_index = 0; channel_index < config->channel_count;
	     channel_index++) {
		const er_device_channel_t *channel = &config->channels[channel_index];
		const hq_entity_desc_t *entity;

		if (!find_entity_index(device, channel->entity_id, &entity_index) ||
		    mapped[entity_index]) {
			goto fail;
		}
		entity = &config->contract->entities[entity_index];
		if (strcmp(entity->type, "input") == 0) {
			hq_level_input_config_t input_config = {
				.pin = channel->pin,
				.pull = channel->pull,
			};

			if (hq_level_input_init(&device->inputs[entity_index],
						&input_config) != HAL_OK) {
				goto fail;
			}
			device->input_initialized[entity_index] = true;
			if (hq_block_input_attach(&device->dev, entity->id,
						  &device->inputs[entity_index]) !=
			    HQ_ENTITY_OK) {
				goto fail;
			}
		} else if (strcmp(entity->type, "output") == 0) {
			hq_output_config_t output_config = {
				.kind = channel->pwm_frequency_hz != 0u ?
						HQ_OUTPUT_KIND_PWM :
						HQ_OUTPUT_KIND_GPIO,
				.pin = channel->pin,
				.frequency_hz = channel->pwm_frequency_hz,
			};

			if (hq_block_output_configure(&device->dev, entity->id,
						      &output_config) !=
				    HQ_ENTITY_OK ||
			    hq_output_init(&device->outputs[entity_index],
					   &output_config) != HQ_OUTPUT_OK) {
				goto fail;
			}
			device->output_initialized[entity_index] = true;
			if (hq_block_output_attach(&device->dev, entity->id,
						   &device->outputs[entity_index]) !=
			    HQ_ENTITY_OK) {
				goto fail;
			}
		} else if (strcmp(entity->type, "rfid_reader") == 0) {
			if (channel->rfid_driver == NULL ||
			    hq_block_rfid_attach(&device->dev, entity->id,
						 channel->rfid_driver,
						 channel->rfid_context) != HQ_ENTITY_OK) {
				goto fail;
			}
			device->rfid_initialized[entity_index] = true;
		} else {
			goto fail;
		}
		mapped[entity_index] = true;
	}
	for (entity_index = 0; entity_index < config->contract->entity_count;
	     entity_index++) {
		if (!mapped[entity_index]) {
			goto fail;
		}
	}

	if (start_integration(device) != 0) {
		goto fail;
	}
	device->integration_started = true;
	device->initialized = true;
	return true;

fail:
	cleanup(device);
	memset(device, 0, sizeof(*device));
	return false;
}

void er_device_deinit(er_device_t *device)
{
	if (device == NULL) {
		return;
	}
	cleanup(device);
	memset(device, 0, sizeof(*device));
}

int er_device_step(er_device_t *device)
{
	int result;
	uint32_t now_ms;
	bool was_failsafe;

	if (device == NULL || !device->initialized) {
		return -1;
	}
	now_ms = er_device_now_ms(device);
	was_failsafe = hq_entity_is_failsafe(&device->dev);

	hq_blocks_poll(&device->dev, now_ms);
	if (device->integration.take_heartbeat != NULL &&
	    device->integration.take_heartbeat(device->integration.context)) {
		er_device_on_controller_heartbeat(device, 0u);
	}
	result = step_integration(device, now_ms);
	if (hq_entity_is_game_active(&device->dev)) {
		/* "reset" cleared the latch without a heartbeat: supervise anew. */
		if (hq_liveness_is_timed_out(&device->liveness) &&
		    !hq_entity_is_failsafe(&device->dev)) {
			(void)hq_liveness_reset(&device->liveness);
		}
		(void)hq_liveness_poll(&device->liveness);
	} else {
		(void)hq_liveness_reset(&device->liveness);
	}
	if (was_failsafe != hq_entity_is_failsafe(&device->dev)) {
		keep_first_error(&result, step_integration(device, now_ms));
	}
	return result;
}
