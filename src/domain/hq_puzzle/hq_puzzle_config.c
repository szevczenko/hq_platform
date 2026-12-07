/**
 * @file hq_puzzle_config.c
 * @brief Persistent puzzle configuration: defaults, validation and the document
 *        form used by the injected storage.
 *
 * The document is a plain list of `key=value` lines so it fits both NVS blobs
 * and a small file on the gateway filesystem (02-escape-room.md, section 5 and
 * 04-hq-platform-repo-layout.md, section 8).  Parsing is strict: an unknown
 * key, a duplicate key, a malformed value or an unknown schema version is an
 * error - the configuration is never silently replaced by defaults.
 */

#include "hq_puzzle.h"

#include <stdio.h>
#include <string.h>

/** Longest key the parser accepts. */
#define HQ_PUZZLE_CONFIG_KEY_MAX 24u

/** Bits of the "already seen" mask used to detect duplicate keys. */
#define HQ_PUZZLE_CONFIG_SEEN_SCHEMA_VERSION (1u << 0)
#define HQ_PUZZLE_CONFIG_SEEN_TIMEOUT_MS (1u << 1)
#define HQ_PUZZLE_CONFIG_SEEN_MAX_ATTEMPTS (1u << 2)
#define HQ_PUZZLE_CONFIG_SEEN_FAILSAFE (1u << 3)

void hq_puzzle_config_defaults(hq_puzzle_config_t *config)
{
	if (config == NULL) {
		return;
	}
	memset(config, 0, sizeof(*config));
	config->schema_version = HQ_PUZZLE_CONFIG_SCHEMA_VERSION;
	config->timeout_ms = HQ_PUZZLE_DEFAULT_TIMEOUT_MS;
	config->max_attempts = HQ_PUZZLE_DEFAULT_MAX_ATTEMPTS;
	config->failsafe = HQ_PUZZLE_FAILSAFE_FAIL_SAFE;
}

hq_puzzle_status_t hq_puzzle_config_validate(const hq_puzzle_config_t *config)
{
	if (config == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (config->schema_version == 0 || config->timeout_ms == 0 ||
	    config->max_attempts == 0) {
		return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
	}
	if (config->failsafe != HQ_PUZZLE_FAILSAFE_FAIL_SAFE &&
	    config->failsafe != HQ_PUZZLE_FAILSAFE_FAIL_SECURE) {
		return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
	}
	return HQ_PUZZLE_OK;
}

/**
 * Parse an unsigned decimal number of at most @p limit digits.
 *
 * A leading zero, an empty string, a sign, a non-digit or an overflow is
 * rejected: the document is written by the platform, so there is no need to
 * accept the loose forms of strtoul().
 */
static bool config_parse_unsigned(const char *text, size_t length,
				  uint32_t limit, uint32_t *value)
{
	uint32_t result = 0;
	size_t index;

	if (text == NULL || length == 0 || length > 10) {
		return false;
	}
	if (length > 1 && text[0] == '0') {
		return false;
	}
	for (index = 0; index < length; index++) {
		uint32_t digit;

		if (text[index] < '0' || text[index] > '9') {
			return false;
		}
		digit = (uint32_t)(text[index] - '0');
		if (result > (UINT32_MAX - digit) / 10u) {
			return false;
		}
		result = result * 10u + digit;
	}
	if (result > limit) {
		return false;
	}
	*value = result;
	return true;
}

static hq_puzzle_status_t config_parse_failsafe(const char *text, size_t length,
						hq_puzzle_failsafe_t *failsafe)
{
	if (length == strlen("fail_safe") &&
	    memcmp(text, "fail_safe", length) == 0) {
		*failsafe = HQ_PUZZLE_FAILSAFE_FAIL_SAFE;
		return HQ_PUZZLE_OK;
	}
	if (length == strlen("fail_secure") &&
	    memcmp(text, "fail_secure", length) == 0) {
		*failsafe = HQ_PUZZLE_FAILSAFE_FAIL_SECURE;
		return HQ_PUZZLE_OK;
	}
	return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
}

hq_puzzle_status_t hq_puzzle_config_parse(const char *data, size_t length,
					  hq_puzzle_config_t *config)
{
	uint32_t seen = 0;
	size_t position = 0;

	if (data == NULL || config == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	hq_puzzle_config_defaults(config);

	while (position < length) {
		size_t line_end = position;
		size_t line_length;
		size_t separator;
		size_t key_length;
		const char *key;
		const char *value;
		size_t value_length;
		uint32_t number;

		while (line_end < length && data[line_end] != '\n') {
			line_end++;
		}
		line_length = line_end - position;

		/* Tolerate CRLF documents and blank lines. */
		if (line_length > 0 &&
		    data[position + line_length - 1] == '\r') {
			line_length--;
		}
		if (line_length == 0) {
			position = line_end + 1;
			continue;
		}

		for (separator = 0; separator < line_length; separator++) {
			if (data[position + separator] == '=') {
				break;
			}
		}
		if (separator == line_length || separator == 0) {
			return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
		}

		key = &data[position];
		key_length = separator;
		value = &data[position + separator + 1];
		value_length = line_length - separator - 1;
		if (key_length > HQ_PUZZLE_CONFIG_KEY_MAX ||
		    value_length == 0) {
			return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
		}

		if (key_length == strlen("schema_version") &&
		    memcmp(key, "schema_version", key_length) == 0) {
			if ((seen & HQ_PUZZLE_CONFIG_SEEN_SCHEMA_VERSION) !=
			    0) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
			seen |= HQ_PUZZLE_CONFIG_SEEN_SCHEMA_VERSION;
			if (!config_parse_unsigned(value, value_length,
						   UINT16_MAX, &number)) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
			config->schema_version = (uint16_t)number;
		} else if (key_length == strlen("timeout_ms") &&
			   memcmp(key, "timeout_ms", key_length) == 0) {
			if ((seen & HQ_PUZZLE_CONFIG_SEEN_TIMEOUT_MS) != 0) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
			seen |= HQ_PUZZLE_CONFIG_SEEN_TIMEOUT_MS;
			if (!config_parse_unsigned(value, value_length,
						   UINT32_MAX, &number) ||
			    number == 0) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
			config->timeout_ms = number;
		} else if (key_length == strlen("max_attempts") &&
			   memcmp(key, "max_attempts", key_length) == 0) {
			if ((seen & HQ_PUZZLE_CONFIG_SEEN_MAX_ATTEMPTS) != 0) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
			seen |= HQ_PUZZLE_CONFIG_SEEN_MAX_ATTEMPTS;
			if (!config_parse_unsigned(value, value_length,
						   UINT16_MAX, &number) ||
			    number == 0) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
			config->max_attempts = (uint16_t)number;
		} else if (key_length == strlen("failsafe") &&
			   memcmp(key, "failsafe", key_length) == 0) {
			if ((seen & HQ_PUZZLE_CONFIG_SEEN_FAILSAFE) != 0) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
			seen |= HQ_PUZZLE_CONFIG_SEEN_FAILSAFE;
			if (config_parse_failsafe(value, value_length,
						  &config->failsafe) !=
			    HQ_PUZZLE_OK) {
				return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
			}
		} else {
			return HQ_PUZZLE_ERR_INVALID_CONFIGURATION;
		}

		position = line_end + 1;
	}

	return hq_puzzle_config_validate(config);
}

hq_puzzle_status_t hq_puzzle_config_format(const hq_puzzle_config_t *config,
					   char *buffer, size_t capacity,
					   size_t *out_length)
{
	const char *failsafe;
	int written;

	if (config == NULL || buffer == NULL) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}

	failsafe = config->failsafe == HQ_PUZZLE_FAILSAFE_FAIL_SECURE ?
			   "fail_secure" :
			   "fail_safe";

	written = snprintf(
		buffer, capacity,
		"schema_version=%u\ntimeout_ms=%lu\nmax_attempts=%u\nfailsafe=%s\n",
		(unsigned)config->schema_version,
		(unsigned long)config->timeout_ms,
		(unsigned)config->max_attempts, failsafe);
	if (written < 0 || (size_t)written >= capacity) {
		return HQ_PUZZLE_ERR_INVALID_ARGUMENT;
	}
	if (out_length != NULL) {
		*out_length = (size_t)written;
	}
	return HQ_PUZZLE_OK;
}
