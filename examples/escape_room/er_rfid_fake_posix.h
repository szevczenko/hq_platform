#ifndef ER_RFID_FAKE_POSIX_H
#define ER_RFID_FAKE_POSIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "hq_entity_blocks.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Caller-owned fake; its fields are private to er_rfid_fake_posix.c. */
typedef struct er_rfid_fake {
	int input_fd;
	int original_flags;
	bool restore_flags;
	bool initialized;
	bool input_eof;
	bool discard_line;
	bool present;
	uint8_t uid[HQ_RFID_UID_MAX_LEN];
	size_t uid_len;
	char line[64];
	size_t line_len;
} er_rfid_fake_t;

extern const hq_rfid_driver_t er_rfid_fake_driver;

/**
 * Use ER_RFID_UID as a fixed hexadecimal UID when it is non-empty. Otherwise
 * read hexadecimal UIDs from input_fd; an empty line removes the current tag.
 * The descriptor remains owned by the caller and is made nonblocking.
 */
bool er_rfid_fake_init(er_rfid_fake_t *fake, int input_fd);
void er_rfid_fake_deinit(er_rfid_fake_t *fake);

#ifdef __cplusplus
}
#endif

#endif /* ER_RFID_FAKE_POSIX_H */
