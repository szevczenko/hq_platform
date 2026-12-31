#define _POSIX_C_SOURCE 200809L

#include "er_rfid_fake_posix.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int hex_digit(char digit)
{
	if (digit >= '0' && digit <= '9') {
		return digit - '0';
	}
	if (digit >= 'a' && digit <= 'f') {
		return digit - 'a' + 10;
	}
	if (digit >= 'A' && digit <= 'F') {
		return digit - 'A' + 10;
	}
	return -1;
}

static bool parse_uid(const char *text, size_t length, uint8_t *uid,
		      size_t *uid_len)
{
	size_t index;

	if (length == 0u || (length & 1u) != 0u ||
	    length > HQ_RFID_UID_MAX_LEN * 2u) {
		return false;
	}
	for (index = 0u; index < length / 2u; index++) {
		int high = hex_digit(text[index * 2u]);
		int low = hex_digit(text[index * 2u + 1u]);

		if (high < 0 || low < 0) {
			return false;
		}
		uid[index] = (uint8_t)((high << 4) | low);
	}
	*uid_len = length / 2u;
	return true;
}

static void consume_line(er_rfid_fake_t *fake)
{
	size_t length = fake->line_len;

	if (length > 0u && fake->line[length - 1u] == '\r') {
		length--;
	}
	if (length == 0u) {
		fake->present = false;
		fake->uid_len = 0u;
	} else {
		uint8_t uid[HQ_RFID_UID_MAX_LEN];
		size_t uid_len = 0u;

		if (parse_uid(fake->line, length, uid, &uid_len)) {
			memcpy(fake->uid, uid, uid_len);
			fake->uid_len = uid_len;
			fake->present = true;
		}
	}
	fake->line_len = 0u;
}

static void read_input(er_rfid_fake_t *fake)
{
	char buffer[64];

	while (!fake->input_eof) {
		ssize_t count = read(fake->input_fd, buffer, sizeof(buffer));
		ssize_t index;

		if (count > 0) {
			for (index = 0; index < count; index++) {
				char digit = buffer[index];

				if (fake->discard_line) {
					if (digit == '\n') {
						fake->discard_line = false;
					}
					continue;
				}
				if (digit == '\n') {
					consume_line(fake);
				} else if (fake->line_len < sizeof(fake->line)) {
					fake->line[fake->line_len++] = digit;
				} else {
					fake->line_len = 0u;
					fake->discard_line = true;
				}
			}
			continue;
		}
		if (count == 0) {
			fake->input_eof = true;
			if (fake->line_len > 0u) {
				consume_line(fake);
			}
			return;
		}
		if (errno == EINTR) {
			continue;
		}
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			return;
		}
		fake->input_eof = true;
		return;
	}
}

static bool fake_poll(void *context, uint8_t *uid, size_t *len)
{
	er_rfid_fake_t *fake = context;
	size_t capacity;

	if (fake == NULL || uid == NULL || len == NULL || !fake->initialized) {
		return false;
	}
	capacity = *len;
	if (fake->input_fd >= 0) {
		read_input(fake);
	}
	if (!fake->present) {
		*len = 0u;
		return false;
	}
	*len = fake->uid_len;
	if (capacity < fake->uid_len) {
		return true;
	}
	memcpy(uid, fake->uid, fake->uid_len);
	return true;
}

const hq_rfid_driver_t er_rfid_fake_driver = {
	.poll = fake_poll,
};

bool er_rfid_fake_init(er_rfid_fake_t *fake, int input_fd)
{
	const char *fixed_uid;
	int flags;

	if (fake == NULL) {
		return false;
	}
	memset(fake, 0, sizeof(*fake));
	fake->input_fd = -1;
	fake->original_flags = -1;
	fixed_uid = getenv("ER_RFID_UID");
	if (fixed_uid != NULL && fixed_uid[0] != '\0') {
		if (!parse_uid(fixed_uid, strlen(fixed_uid), fake->uid,
			       &fake->uid_len)) {
			return false;
		}
		fake->present = true;
		fake->initialized = true;
		return true;
	}
	if (input_fd < 0) {
		return false;
	}
	flags = fcntl(input_fd, F_GETFL);
	if (flags < 0 || fcntl(input_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		return false;
	}
	fake->input_fd = input_fd;
	fake->original_flags = flags;
	fake->restore_flags = true;
	fake->initialized = true;
	return true;
}

void er_rfid_fake_deinit(er_rfid_fake_t *fake)
{
	if (fake == NULL) {
		return;
	}
	if (fake->restore_flags) {
		(void)fcntl(fake->input_fd, F_SETFL, fake->original_flags);
	}
	memset(fake, 0, sizeof(*fake));
}
