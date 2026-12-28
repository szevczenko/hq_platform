#include "hq_entity_blocks.h"

#include <stddef.h>
#include <string.h>

typedef enum hq_block_kind {
	HQ_BLOCK_EMPTY = 0,
	HQ_BLOCK_INPUT,
	HQ_BLOCK_OUTPUT,
	HQ_BLOCK_RFID
} hq_block_kind_t;

typedef struct hq_block_attachment {
	hq_block_kind_t kind;
	hq_entity_t *dev;
	const hq_entity_desc_t *entity;
	union {
		hq_level_input_t *level_input;
		hq_output_t *output;
		struct {
			const hq_rfid_driver_t *driver;
			void *ctx;
		} rfid;
	} io;
	uint32_t now_ms;
	char rfid_uid[HQ_RFID_UID_HEX_CAPACITY];
	bool rfid_present;
} hq_block_attachment_t;

typedef enum hq_block_failsafe {
	HQ_BLOCK_FAILSAFE_OFF = 0,
	HQ_BLOCK_FAILSAFE_ON,
	HQ_BLOCK_FAILSAFE_HOLD
} hq_block_failsafe_t;

static hq_block_attachment_t s_attachments[HQ_ENTITY_BLOCKS_MAX_ATTACHMENTS];

static hq_entity_status_t find_entity(hq_entity_t *dev, const char *entity_id,
				      const hq_entity_desc_t **result)
{
	size_t index;

	if (dev == NULL || !dev->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	if (entity_id == NULL || result == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	for (index = 0; index < dev->desc->entity_count; index++) {
		if (strcmp(dev->desc->entities[index].id, entity_id) == 0) {
			*result = &dev->desc->entities[index];
			return HQ_ENTITY_OK;
		}
	}
	return HQ_ENTITY_ERR_NOT_FOUND;
}

static hq_block_attachment_t *find_attachment(hq_entity_t *dev,
					      const hq_entity_desc_t *entity)
{
	size_t index;

	for (index = 0; index < HQ_ENTITY_BLOCKS_MAX_ATTACHMENTS; index++) {
		if (s_attachments[index].kind != HQ_BLOCK_EMPTY &&
		    s_attachments[index].dev == dev &&
		    s_attachments[index].entity == entity) {
			return &s_attachments[index];
		}
	}
	return NULL;
}

static hq_entity_status_t acquire_attachment(hq_entity_t *dev,
					     const hq_entity_desc_t *entity,
					     hq_block_kind_t kind,
					     hq_block_attachment_t **result)
{
	hq_block_attachment_t *attachment = find_attachment(dev, entity);
	size_t index;

	if (attachment != NULL) {
		if (attachment->kind != kind) {
			return HQ_ENTITY_ERR_REJECTED;
		}
		*result = attachment;
		return HQ_ENTITY_OK;
	}
	for (index = 0; index < HQ_ENTITY_BLOCKS_MAX_ATTACHMENTS; index++) {
		if (s_attachments[index].kind == HQ_BLOCK_EMPTY) {
			attachment = &s_attachments[index];
			memset(attachment, 0, sizeof(*attachment));
			attachment->kind = kind;
			attachment->dev = dev;
			attachment->entity = entity;
			*result = attachment;
			return HQ_ENTITY_OK;
		}
	}
	return HQ_ENTITY_ERR_INSUFFICIENT_STORAGE;
}

static hq_entity_handler_slot_t *
find_handler_slot(hq_entity_t *dev, const hq_entity_desc_t *entity)
{
	size_t index;

	for (index = 0; index < HQ_ENTITY_MAX_HANDLERS; index++) {
		hq_entity_handler_slot_t *slot = &dev->handlers[index];

		if (slot->entity == entity &&
		    (slot->fn != NULL || slot->on_param_changed != NULL ||
		     slot->on_failsafe != NULL || slot->on_reset != NULL)) {
			return slot;
		}
	}
	return NULL;
}

static bool handler_slot_available(hq_entity_t *dev,
				   const hq_entity_desc_t *entity,
				   const hq_block_attachment_t *attachment)
{
	const hq_entity_handler_slot_t *slot = find_handler_slot(dev, entity);

	if (slot == NULL) {
		return true;
	}
	return (slot->fn == NULL || slot->user == attachment) &&
	       (slot->on_param_changed == NULL ||
		slot->on_param_changed_user == attachment) &&
	       (slot->on_failsafe == NULL ||
		slot->on_failsafe_user == attachment) &&
	       (slot->on_reset == NULL || slot->on_reset_user == attachment);
}

static const hq_entity_value_t *find_value(const hq_entity_value_t *values,
					   size_t count, const char *id)
{
	size_t index;

	for (index = 0; index < count; index++) {
		if (values[index].id != NULL &&
		    strcmp(values[index].id, id) == 0) {
			return &values[index];
		}
	}
	return NULL;
}

static hq_entity_status_t
rfid_command(hq_entity_t *dev, const hq_entity_desc_t *entity,
	     const hq_entity_command_desc_t *command,
	     const hq_entity_value_t *params, size_t count,
	     hq_entity_command_result_t *result, void *user)
{
	(void)dev;
	(void)entity;
	(void)command;
	(void)params;
	(void)count;
	(void)result;
	(void)user;
	return HQ_ENTITY_ERR_UNKNOWN_COMMAND;
}

static void rfid_format_uid(char *hex, const uint8_t *uid, size_t len)
{
	static const char digits[] = "0123456789abcdef";
	size_t index;

	for (index = 0; index < len; index++) {
		hex[index * 2u] = digits[uid[index] >> 4];
		hex[index * 2u + 1u] = digits[uid[index] & 0x0fu];
	}
	hex[len * 2u] = '\0';
}

/* End the current presentation: clear the state, then emit tag_removed. */
static bool rfid_remove(hq_block_attachment_t *attachment)
{
	if (hq_entity_set_bool(attachment->dev, attachment->entity->id,
			       "present", false) != HQ_ENTITY_OK ||
	    hq_entity_set_string(attachment->dev, attachment->entity->id, "uid",
				 "") != HQ_ENTITY_OK) {
		return false;
	}
	attachment->rfid_present = false;
	attachment->rfid_uid[0] = '\0';
	(void)hq_entity_emit(attachment->dev, attachment->entity->id,
			     "tag_removed", NULL, 0u);
	return true;
}

static void rfid_poll_attachment(hq_block_attachment_t *attachment)
{
	uint8_t uid[HQ_RFID_UID_MAX_LEN];
	char hex[HQ_RFID_UID_HEX_CAPACITY];
	size_t len = sizeof(uid);
	bool present = attachment->io.rfid.driver->poll(attachment->io.rfid.ctx,
							uid, &len);
	hq_entity_value_t data = {
		.id = "uid",
		.type = HQ_ENTITY_VALUE_STRING,
		.as.string = attachment->rfid_uid,
	};

	if (!present) {
		if (attachment->rfid_present) {
			(void)rfid_remove(attachment);
		}
		return;
	}
	if (len == 0u || len > sizeof(uid)) {
		return;
	}
	rfid_format_uid(hex, uid, len);
	if (attachment->rfid_present) {
		/* Another card without an empty poll in between. */
		if (strcmp(hex, attachment->rfid_uid) == 0 ||
		    !rfid_remove(attachment)) {
			return;
		}
	}
	memcpy(attachment->rfid_uid, hex, len * 2u + 1u);
	if (hq_entity_set_string(attachment->dev, attachment->entity->id, "uid",
				 attachment->rfid_uid) != HQ_ENTITY_OK ||
	    hq_entity_set_bool(attachment->dev, attachment->entity->id,
			       "present", true) != HQ_ENTITY_OK) {
		return;
	}
	attachment->rfid_present = true;
	(void)hq_entity_emit(attachment->dev, attachment->entity->id,
			     "tag_detected", &data, 1u);
}

static hq_entity_status_t
input_apply_parameters(hq_block_attachment_t *attachment)
{
	hq_level_input_t *input = attachment->io.level_input;
	hq_entity_value_t value;
	hq_entity_status_t status;

	status = hq_entity_param_get(attachment->dev, attachment->entity->id,
				     "invert", &value);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (value.type != HQ_ENTITY_VALUE_BOOL) {
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}
	input->config.invert = value.as.boolean;

	status = hq_entity_param_get(attachment->dev, attachment->entity->id,
				     "debounce_ms", &value);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (value.type != HQ_ENTITY_VALUE_UINT) {
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}
	input->config.debounce_ms = value.as.uint_value;
	return HQ_ENTITY_OK;
}

static hq_entity_status_t output_sync_state(hq_block_attachment_t *attachment)
{
	const hq_output_t *output = attachment->io.output;
	hq_entity_status_t status;

	status = hq_entity_set_bool(attachment->dev, attachment->entity->id,
				    "on", output->on);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	return hq_entity_set_uint(attachment->dev, attachment->entity->id,
				  "level", output->level);
}

static hq_entity_status_t output_invert_param(const hq_entity_t *dev,
					      const char *entity_id,
					      bool *invert)
{
	hq_entity_value_t value;
	hq_entity_status_t status;

	status = hq_entity_param_get(dev, entity_id, "invert", &value);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (value.type != HQ_ENTITY_VALUE_BOOL) {
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}
	*invert = value.as.boolean;
	return HQ_ENTITY_OK;
}

static hq_entity_status_t output_apply_invert(hq_block_attachment_t *attachment)
{
	hq_entity_status_t status;
	bool invert;

	status = output_invert_param(attachment->dev, attachment->entity->id,
				     &invert);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	return hq_output_set_invert(attachment->io.output, invert) ==
			       HQ_OUTPUT_OK ?
		       HQ_ENTITY_OK :
		       HQ_ENTITY_ERR_REJECTED;
}

static hq_entity_status_t
output_failsafe_mode(hq_block_attachment_t *attachment,
		     hq_block_failsafe_t *mode)
{
	hq_entity_value_t value;
	hq_entity_status_t status;

	status = hq_entity_param_get(attachment->dev, attachment->entity->id,
				     "failsafe", &value);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	if (value.type != HQ_ENTITY_VALUE_ENUM || value.as.string == NULL) {
		return HQ_ENTITY_ERR_TYPE_MISMATCH;
	}
	if (strcmp(value.as.string, "off") == 0) {
		*mode = HQ_BLOCK_FAILSAFE_OFF;
	} else if (strcmp(value.as.string, "on") == 0) {
		*mode = HQ_BLOCK_FAILSAFE_ON;
	} else if (strcmp(value.as.string, "hold") == 0) {
		*mode = HQ_BLOCK_FAILSAFE_HOLD;
	} else {
		return HQ_ENTITY_ERR_INVALID_PARAM;
	}
	return HQ_ENTITY_OK;
}

static hq_entity_status_t output_set(hq_block_attachment_t *attachment, bool on,
				     uint32_t level)
{
	if (hq_output_set(attachment->io.output, on, level) != HQ_OUTPUT_OK) {
		return HQ_ENTITY_ERR_REJECTED;
	}
	return output_sync_state(attachment);
}

static void input_changed(bool level, void *context)
{
	hq_block_attachment_t *attachment = context;
	hq_entity_status_t status;

	if (attachment == NULL || attachment->kind != HQ_BLOCK_INPUT) {
		return;
	}
	status = hq_entity_set_bool(attachment->dev, attachment->entity->id,
				    "active", level);
	if (status == HQ_ENTITY_OK) {
		(void)hq_entity_emit(attachment->dev, attachment->entity->id,
				     level ? "activated" : "deactivated", NULL,
				     0u);
	}
}

static void input_param_changed(hq_entity_t *dev,
				const hq_entity_desc_t *entity,
				const hq_entity_field_desc_t *param,
				const hq_entity_value_t *value, void *user)
{
	hq_block_attachment_t *attachment = user;

	if (attachment == NULL || attachment->kind != HQ_BLOCK_INPUT ||
	    attachment->dev != dev || attachment->entity != entity) {
		return;
	}
	if (strcmp(param->id, "invert") == 0 &&
	    value->type == HQ_ENTITY_VALUE_BOOL) {
		attachment->io.level_input->config.invert = value->as.boolean;
	} else if (strcmp(param->id, "debounce_ms") == 0 &&
		   value->type == HQ_ENTITY_VALUE_UINT) {
		attachment->io.level_input->config.debounce_ms =
			value->as.uint_value;
	}
}

static void output_param_changed(hq_entity_t *dev,
				 const hq_entity_desc_t *entity,
				 const hq_entity_field_desc_t *param,
				 const hq_entity_value_t *value, void *user)
{
	hq_block_attachment_t *attachment = user;

	if (attachment == NULL || attachment->kind != HQ_BLOCK_OUTPUT ||
	    attachment->dev != dev || attachment->entity != entity) {
		return;
	}
	if (strcmp(param->id, "invert") == 0 &&
	    value->type == HQ_ENTITY_VALUE_BOOL) {
		(void)hq_output_set_invert(attachment->io.output,
					   value->as.boolean);
	}
}

static void output_failsafe(hq_entity_t *dev, const hq_entity_desc_t *entity,
			    void *user)
{
	hq_block_attachment_t *attachment = user;
	hq_block_failsafe_t mode;
	hq_output_t *output;
	bool on;

	if (attachment == NULL || attachment->kind != HQ_BLOCK_OUTPUT ||
	    attachment->dev != dev || attachment->entity != entity ||
	    output_failsafe_mode(attachment, &mode) != HQ_ENTITY_OK) {
		return;
	}
	output = attachment->io.output;
	/* A running pulse is not a state to hold: it would stay energised. */
	on = mode == HQ_BLOCK_FAILSAFE_ON ||
	     (mode == HQ_BLOCK_FAILSAFE_HOLD &&
	      (output->pulse_active ? output->on_before_pulse : output->on));
	(void)output_set(attachment, on, output->level);
}

static void output_reset(hq_entity_t *dev, const hq_entity_desc_t *entity,
			 void *user)
{
	hq_block_attachment_t *attachment = user;

	if (attachment == NULL || attachment->kind != HQ_BLOCK_OUTPUT ||
	    attachment->dev != dev || attachment->entity != entity) {
		return;
	}
	(void)output_set(attachment, false, attachment->io.output->level);
}

static hq_entity_status_t
output_command(hq_entity_t *dev, const hq_entity_desc_t *entity,
	       const hq_entity_command_desc_t *command,
	       const hq_entity_value_t *params, size_t count,
	       hq_entity_command_result_t *result, void *user)
{
	hq_block_attachment_t *attachment = user;
	const hq_entity_value_t *first;
	const hq_entity_value_t *second;
	hq_output_status_t status;

	(void)result;
	if (attachment == NULL || attachment->kind != HQ_BLOCK_OUTPUT ||
	    attachment->dev != dev || attachment->entity != entity) {
		return HQ_ENTITY_ERR_REJECTED;
	}
	if (strcmp(command->id, "set") == 0) {
		uint32_t level = attachment->io.output->level;

		first = find_value(params, count, "on");
		second = find_value(params, count, "level");
		if (first == NULL || first->type != HQ_ENTITY_VALUE_BOOL ||
		    (second != NULL && second->type != HQ_ENTITY_VALUE_UINT)) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		if (second != NULL) {
			level = second->as.uint_value;
		}
		return output_set(attachment, first->as.boolean, level);
	}
	if (strcmp(command->id, "pulse") == 0) {
		first = find_value(params, count, "ms");
		if (first == NULL || first->type != HQ_ENTITY_VALUE_UINT ||
		    first->as.uint_value == 0u) {
			return HQ_ENTITY_ERR_INVALID_PARAM;
		}
		status = hq_output_pulse(attachment->io.output,
					 first->as.uint_value,
					 attachment->now_ms);
		if (status != HQ_OUTPUT_OK) {
			return HQ_ENTITY_ERR_REJECTED;
		}
		return output_sync_state(attachment);
	}
	return HQ_ENTITY_ERR_UNKNOWN_COMMAND;
}

hq_entity_status_t hq_block_input_attach(hq_entity_t *dev,
					 const char *entity_id,
					 hq_level_input_t *level_input)
{
	const hq_entity_desc_t *entity;
	hq_block_attachment_t *attachment;
	hq_entity_status_t status;

	if (level_input == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (!level_input->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	status = find_entity(dev, entity_id, &entity);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	status = acquire_attachment(dev, entity, HQ_BLOCK_INPUT, &attachment);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	attachment->io.level_input = level_input;
	if (!handler_slot_available(dev, entity, attachment)) {
		memset(attachment, 0, sizeof(*attachment));
		return HQ_ENTITY_ERR_REJECTED;
	}
	status = hq_entity_on_param_changed(dev, entity_id, input_param_changed,
					    attachment);
	if (status == HQ_ENTITY_OK) {
		status = input_apply_parameters(attachment);
	}
	if (status == HQ_ENTITY_OK) {
		status = hq_entity_set_bool(dev, entity_id, "active",
					    level_input->level);
	}
	if (status == HQ_ENTITY_OK) {
		level_input->config.on_change = input_changed;
		level_input->config.context = attachment;
	}
	if (status != HQ_ENTITY_OK) {
		(void)hq_entity_on_param_changed(dev, entity_id, NULL, NULL);
		memset(attachment, 0, sizeof(*attachment));
	}
	return status;
}

hq_entity_status_t hq_block_output_configure(hq_entity_t *dev,
					     const char *entity_id,
					     hq_output_config_t *config)
{
	const hq_entity_desc_t *entity;
	hq_entity_status_t status;

	if (config == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = find_entity(dev, entity_id, &entity);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	return output_invert_param(dev, entity_id, &config->invert);
}

hq_entity_status_t hq_block_output_attach(hq_entity_t *dev,
					  const char *entity_id,
					  hq_output_t *output)
{
	const hq_entity_desc_t *entity;
	hq_block_attachment_t *attachment;
	hq_block_failsafe_t mode;
	hq_entity_status_t status;

	if (output == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	if (!output->initialized) {
		return HQ_ENTITY_ERR_NOT_INITIALIZED;
	}
	status = find_entity(dev, entity_id, &entity);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	status = acquire_attachment(dev, entity, HQ_BLOCK_OUTPUT, &attachment);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	attachment->io.output = output;
	if (!handler_slot_available(dev, entity, attachment)) {
		memset(attachment, 0, sizeof(*attachment));
		return HQ_ENTITY_ERR_REJECTED;
	}
	status = hq_entity_register_handler(dev, entity_id, output_command,
					    attachment);
	if (status == HQ_ENTITY_OK) {
		status = hq_entity_on_param_changed(
			dev, entity_id, output_param_changed, attachment);
	}
	if (status == HQ_ENTITY_OK) {
		status = hq_entity_on_failsafe(dev, entity_id, output_failsafe,
					       attachment);
	}
	if (status == HQ_ENTITY_OK) {
		status = hq_entity_on_reset(dev, entity_id, output_reset,
					    attachment);
	}
	if (status == HQ_ENTITY_OK) {
		status = output_apply_invert(attachment);
	}
	if (status == HQ_ENTITY_OK) {
		status = output_failsafe_mode(attachment, &mode);
	}
	if (status == HQ_ENTITY_OK) {
		status = output_sync_state(attachment);
	}
	if (status != HQ_ENTITY_OK) {
		(void)hq_entity_on_reset(dev, entity_id, NULL, NULL);
		(void)hq_entity_on_failsafe(dev, entity_id, NULL, NULL);
		(void)hq_entity_on_param_changed(dev, entity_id, NULL, NULL);
		(void)hq_entity_register_handler(dev, entity_id, NULL, NULL);
		memset(attachment, 0, sizeof(*attachment));
	}
	return status;
}

hq_entity_status_t hq_block_rfid_attach(hq_entity_t *dev, const char *entity_id,
					const hq_rfid_driver_t *drv, void *ctx)
{
	const hq_entity_desc_t *entity;
	hq_block_attachment_t *attachment;
	hq_entity_status_t status;

	if (drv == NULL || drv->poll == NULL) {
		return HQ_ENTITY_ERR_INVALID_ARGUMENT;
	}
	status = find_entity(dev, entity_id, &entity);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	status = acquire_attachment(dev, entity, HQ_BLOCK_RFID, &attachment);
	if (status != HQ_ENTITY_OK) {
		return status;
	}
	attachment->io.rfid.driver = drv;
	attachment->io.rfid.ctx = ctx;
	attachment->rfid_present = false;
	if (!handler_slot_available(dev, entity, attachment)) {
		memset(attachment, 0, sizeof(*attachment));
		return HQ_ENTITY_ERR_REJECTED;
	}
	/* The command slot tracks attachment ownership even though RFID has no
	 * commands. */
	status = hq_entity_register_handler(dev, entity_id, rfid_command,
					    attachment);
	if (status == HQ_ENTITY_OK) {
		status = hq_entity_set_bool(dev, entity_id, "present", false);
	}
	if (status == HQ_ENTITY_OK) {
		status = hq_entity_set_string(dev, entity_id, "uid", "");
	}
	if (status == HQ_ENTITY_OK) {
		attachment->rfid_uid[0] = '\0';
	}
	if (status != HQ_ENTITY_OK) {
		(void)hq_entity_register_handler(dev, entity_id, NULL, NULL);
		memset(attachment, 0, sizeof(*attachment));
	}
	return status;
}

static bool attachment_is_current(const hq_block_attachment_t *attachment)
{
	const hq_entity_handler_slot_t *slot =
		find_handler_slot(attachment->dev, attachment->entity);

	if (slot == NULL) {
		return false;
	}
	if (attachment->kind == HQ_BLOCK_INPUT) {
		return slot->on_param_changed == input_param_changed &&
		       slot->on_param_changed_user == attachment;
	}
	if (attachment->kind == HQ_BLOCK_OUTPUT) {
		return slot->fn == output_command && slot->user == attachment &&
		       slot->on_param_changed == output_param_changed &&
		       slot->on_param_changed_user == attachment &&
		       slot->on_failsafe == output_failsafe &&
		       slot->on_failsafe_user == attachment &&
		       slot->on_reset == output_reset &&
		       slot->on_reset_user == attachment;
	}
	if (attachment->kind == HQ_BLOCK_RFID) {
		return slot->fn == rfid_command && slot->user == attachment;
	}
	return false;
}

void hq_blocks_poll(hq_entity_t *dev, uint32_t now_ms)
{
	size_t index;

	if (dev == NULL || !dev->initialized) {
		return;
	}
	for (index = 0; index < HQ_ENTITY_BLOCKS_MAX_ATTACHMENTS; index++) {
		hq_block_attachment_t *attachment = &s_attachments[index];

		if (attachment->kind == HQ_BLOCK_EMPTY ||
		    attachment->dev != dev) {
			continue;
		}
		if (!attachment_is_current(attachment)) {
			memset(attachment, 0, sizeof(*attachment));
			continue;
		}
		attachment->now_ms = now_ms;
	}
	for (index = 0; index < HQ_ENTITY_BLOCKS_MAX_ATTACHMENTS; index++) {
		hq_block_attachment_t *attachment = &s_attachments[index];

		if (attachment->kind == HQ_BLOCK_EMPTY ||
		    attachment->dev != dev) {
			continue;
		}
		if (attachment->kind == HQ_BLOCK_INPUT) {
			hq_level_input_poll(attachment->io.level_input, now_ms);
			(void)hq_entity_set_bool(
				dev, attachment->entity->id, "active",
				attachment->io.level_input->level);
		} else if (attachment->kind == HQ_BLOCK_OUTPUT) {
			hq_output_poll(attachment->io.output, now_ms);
			(void)output_sync_state(attachment);
		} else if (attachment->kind == HQ_BLOCK_RFID) {
			rfid_poll_attachment(attachment);
		}
	}
}
