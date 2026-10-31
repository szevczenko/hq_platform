/**
 * @file hq_puzzle_registry.c
 * @brief Static puzzle list and startup configuration loading.
 *
 * The static list is a fixed-size array filled by the constructors emitted by
 * HQ_PUZZLE_STATIC_REGISTER, so it is complete before `main()` runs.  The
 * installation configuration is read through the injected
 * hq_puzzle_store_t; the component has no storage, network or fieldbus
 * dependency of its own (02-escape-room.md, section 5).
 */

#include "hq_puzzle_registry.h"

#include <string.h>

/** The process wide list of descriptors registered at compile time. */
static hq_puzzle_registry_t static_registry;

hq_puzzle_registry_t *hq_puzzle_registry_static(void)
{
	return &static_registry;
}

hq_puzzle_status_t
hq_puzzle_registry_register_static(const hq_puzzle_desc_t *desc)
{
	return hq_puzzle_registry_add(&static_registry, desc);
}

void hq_puzzle_registry_init(hq_puzzle_registry_t *registry)
{
	if (registry == NULL) {
		return;
	}
	memset(registry, 0, sizeof(*registry));
}

hq_puzzle_status_t hq_puzzle_registry_add(hq_puzzle_registry_t *registry,
					  const hq_puzzle_desc_t *desc)
{
	if (registry == NULL || desc == NULL || desc->id == NULL ||
	    desc->name == NULL || desc->type == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (desc->id[0] == '\0' || strlen(desc->id) > HQ_PUZZLE_ID_MAX ||
	    desc->name[0] == '\0' || strlen(desc->name) > HQ_PUZZLE_NAME_MAX ||
	    desc->type[0] == '\0' || strlen(desc->type) > HQ_PUZZLE_NAME_MAX) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (registry->count >= HQ_PUZZLE_REGISTRY_MAX) {
		return HQ_PUZZLE_ERR_FULL;
	}
	if (hq_puzzle_registry_find(registry, desc->id) != NULL) {
		return HQ_PUZZLE_ERR_DUPLICATE_ID;
	}

	memset(&registry->entries[registry->count], 0,
	       sizeof(registry->entries[registry->count]));
	registry->entries[registry->count].desc = desc;
	hq_puzzle_config_defaults(&registry->entries[registry->count].config);
	registry->count++;
	return HQ_PUZZLE_OK;
}

size_t hq_puzzle_registry_count(const hq_puzzle_registry_t *registry)
{
	if (registry == NULL) {
		return 0;
	}
	return registry->count;
}

hq_puzzle_entry_t *hq_puzzle_registry_at(hq_puzzle_registry_t *registry,
					 size_t index)
{
	if (registry == NULL || index >= registry->count) {
		return NULL;
	}
	return &registry->entries[index];
}

hq_puzzle_entry_t *hq_puzzle_registry_find(hq_puzzle_registry_t *registry,
					   const char *puzzle_id)
{
	size_t index;

	if (registry == NULL || puzzle_id == NULL) {
		return NULL;
	}
	for (index = 0; index < registry->count; index++) {
		const hq_puzzle_desc_t *desc = registry->entries[index].desc;

		if (desc != NULL && desc->id != NULL &&
		    strcmp(desc->id, puzzle_id) == 0) {
			return &registry->entries[index];
		}
	}
	return NULL;
}

/**
 * Mark an entry as faulted: the stored document is unusable.
 *
 * The configuration of an attached instance is never replaced by defaults
 * (02-escape-room.md, section 5.3: "bez cichego fallbacku").
 */
static void registry_entry_fault(hq_puzzle_entry_t *entry)
{
	entry->configured = false;
	entry->fault = true;
	if (entry->instance != NULL) {
		(void)hq_puzzle_raise_fault(entry->instance);
	}
}

/**
 * Load and validate the configuration document of one entry.
 *
 * @return #HQ_PUZZLE_OK when the entry is configured (stored value or
 *         defaults), an error code otherwise.
 */
static hq_puzzle_status_t registry_entry_load(hq_puzzle_entry_t *entry,
					      const hq_puzzle_store_t *store)
{
	char buffer[HQ_PUZZLE_CONFIG_DOC_MAX];
	size_t length = 0;
	hq_puzzle_status_t status;
	hq_puzzle_config_t config;

	if (store == NULL || store->load == NULL) {
		/* Nothing is persisted: the documented defaults apply. */
		hq_puzzle_config_defaults(&entry->config);
		entry->configured = true;
		entry->fault = false;
		return HQ_PUZZLE_OK;
	}

	status = store->load(store->context, entry->desc->id, buffer,
			     sizeof(buffer) - 1, &length);
	if (status == HQ_PUZZLE_ERR_NOT_FOUND) {
		hq_puzzle_config_defaults(&entry->config);
		entry->configured = true;
		entry->fault = false;
		return HQ_PUZZLE_OK;
	}
	if (status != HQ_PUZZLE_OK) {
		entry->configured = false;
		entry->fault = false;
		return HQ_PUZZLE_ERR_STORE;
	}
	if (length >= sizeof(buffer)) {
		registry_entry_fault(entry);
		return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
	}
	buffer[length] = '\0';

	status = hq_puzzle_config_parse(buffer, length, &config);
	if (status != HQ_PUZZLE_OK) {
		registry_entry_fault(entry);
		return status;
	}
	if (entry->desc->schema_version != 0 &&
	    config.schema_version != entry->desc->schema_version) {
		/* A document of another version: incompatible, never accepted. */
		registry_entry_fault(entry);
		return HQ_PUZZLE_ERR_UNSUPPORTED;
	}

	entry->config = config;
	entry->configured = true;
	entry->fault = false;
	return HQ_PUZZLE_OK;
}

hq_puzzle_status_t hq_puzzle_registry_load(hq_puzzle_registry_t *registry,
					   const hq_puzzle_store_t *store)
{
	hq_puzzle_status_t result = HQ_PUZZLE_OK;
	size_t index;

	if (registry == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	for (index = 0; index < registry->count; index++) {
		hq_puzzle_entry_t *entry = &registry->entries[index];
		hq_puzzle_status_t status = registry_entry_load(entry, store);

		if (status != HQ_PUZZLE_OK) {
			if (result == HQ_PUZZLE_OK) {
				result = status;
			}
			continue;
		}
		if (entry->instance != NULL) {
			status = hq_puzzle_apply_config(entry->instance,
							&entry->config);
			if (status != HQ_PUZZLE_OK) {
				registry_entry_fault(entry);
				if (result == HQ_PUZZLE_OK) {
					result = status;
				}
			}
		}
	}
	return result;
}

hq_puzzle_status_t hq_puzzle_registry_attach(hq_puzzle_registry_t *registry,
					     const char *puzzle_id,
					     hq_puzzle_t *instance)
{
	hq_puzzle_entry_t *entry;
	hq_puzzle_status_t status;

	if (registry == NULL || puzzle_id == NULL || instance == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	entry = hq_puzzle_registry_find(registry, puzzle_id);
	if (entry == NULL) {
		return HQ_PUZZLE_ERR_NOT_FOUND;
	}
	if (instance->desc == NULL ||
	    strcmp(instance->desc->id, puzzle_id) != 0) {
		/* The instance was initialised with another descriptor. */
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	entry->instance = instance;
	if (entry->fault) {
		(void)hq_puzzle_raise_fault(instance);
		return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
	}
	if (!entry->configured) {
		entry->instance = NULL;
		return HQ_PUZZLE_ERR_NOT_FOUND;
	}

	status = hq_puzzle_apply_config(instance, &entry->config);
	if (status != HQ_PUZZLE_OK) {
		entry->instance = NULL;
		return status;
	}
	return HQ_PUZZLE_OK;
}

hq_puzzle_status_t hq_puzzle_registry_save(hq_puzzle_registry_t *registry,
					   const hq_puzzle_store_t *store,
					   const char *puzzle_id)
{
	hq_puzzle_entry_t *entry;
	hq_puzzle_config_t config;
	char buffer[HQ_PUZZLE_CONFIG_DOC_MAX];
	size_t length = 0;
	hq_puzzle_status_t status;

	if (registry == NULL || store == NULL || store->save == NULL ||
	    puzzle_id == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	entry = hq_puzzle_registry_find(registry, puzzle_id);
	if (entry == NULL) {
		return HQ_PUZZLE_ERR_NOT_FOUND;
	}

	if (entry->instance != NULL) {
		if (entry->instance->state != HQ_PUZZLE_STATE_ARMED &&
		    entry->instance->state != HQ_PUZZLE_STATE_INIT) {
			/* Configuration changes need the safe state. */
			return HQ_PUZZLE_ERR_INVALID_STATE;
		}
		config = entry->instance->config;
	} else {
		config = entry->config;
	}

	status = hq_puzzle_config_format(&config, buffer, sizeof(buffer),
					 &length);
	if (status != HQ_PUZZLE_OK) {
		return status;
	}

	status = store->save(store->context, puzzle_id, buffer, length);
	if (status != HQ_PUZZLE_OK) {
		return HQ_PUZZLE_ERR_STORE;
	}

	entry->config = config;
	entry->configured = true;
	entry->fault = false;
	return HQ_PUZZLE_OK;
}
