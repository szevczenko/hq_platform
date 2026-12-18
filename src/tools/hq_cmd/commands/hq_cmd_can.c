/**
 *******************************************************************************
 * @file    hq_cmd_can.c
 * @brief   CLI commands for the CAN service (hq_can)
 *
 *   can status [bus]                  health, bus state and counters
 *   can send <bus> <id> [-e] [bytes]  transmit one frame (hex id and bytes)
 *   can dump <bus> [ms]               print received frames for a while
 *
 * <bus> is the HAL controller index. The commands address the instance that
 * is running on that controller (hq_can_find()); they do not own one.
 *******************************************************************************
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hq_can.h"
#include "hq_cmd.h"
#include "osal_task.h"

#define DUMP_CAPACITY 32u
#define DUMP_DEFAULT_MS 1000u
#define DUMP_MAX_MS 60000u

static void print_line(const char *fmt, ...)
{
	char line[160];
	va_list ap;

	va_start(ap, fmt);
	(void)vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	hq_cmd_print(line);
}

static bool parse_hex(const char *text, uint32_t max, uint32_t *out)
{
	char *end = NULL;
	unsigned long value;

	if (text == NULL || *text == '\0')
		return false;
	value = strtoul(text, &end, 16);
	if (*end != '\0' || value > max)
		return false;
	*out = (uint32_t)value;
	return true;
}

static bool parse_dec(const char *text, uint32_t max, uint32_t *out)
{
	char *end = NULL;
	unsigned long value;

	if (text == NULL || *text == '\0')
		return false;
	value = strtoul(text, &end, 10);
	if (*end != '\0' || value > max)
		return false;
	*out = (uint32_t)value;
	return true;
}

static bool parse_bus(const char *text, hal_can_controller_t *bus)
{
	char *end = NULL;
	unsigned long value;

	if (text == NULL || *text == '\0')
		return false;
	value = strtoul(text, &end, 10);
	if (*end != '\0' || value >= HAL_CAN_MAX_CONTROLLERS)
		return false;
	*bus = (hal_can_controller_t)value;
	return true;
}

static hq_can_t *bus_instance(const char *text)
{
	hal_can_controller_t bus;
	hq_can_t *can;

	if (!parse_bus(text, &bus)) {
		print_line("bus must be 0..%u", (unsigned)HAL_CAN_MAX_CONTROLLERS - 1u);
		return NULL;
	}
	can = hq_can_find(bus);
	if (can == NULL)
		print_line("can%u: not running", (unsigned)bus);
	return can;
}

static const char *state_name(hal_can_state_t state)
{
	switch (state) {
	case HAL_CAN_STATE_ERROR_ACTIVE:
		return "error-active";
	case HAL_CAN_STATE_ERROR_PASSIVE:
		return "error-passive";
	case HAL_CAN_STATE_BUS_OFF:
		return "bus-off";
	}
	return "unknown";
}

static void print_status(hal_can_controller_t bus, hq_can_t *can)
{
	hq_can_info_t info;

	if (hq_can_get_info(can, &info) != HQ_CAN_OK) {
		print_line("can%u: no information", (unsigned)bus);
		return;
	}
	print_line("can%u: health=%s state=%s tec=%u rec=%u", (unsigned)bus,
		   hq_can_health_name(info.health), state_name(info.hal.state),
		   (unsigned)info.hal.tx_error_counter,
		   (unsigned)info.hal.rx_error_counter);
	print_line("  rx=%u unmatched=%u rx_overflow=%u tx=%u tx_full=%u tx_err=%u tx_pending=%u",
		   (unsigned)info.rx_frames, (unsigned)info.rx_unmatched,
		   (unsigned)info.hal.rx_overflow_count,
		   (unsigned)info.tx_frames, (unsigned)info.tx_queue_full,
		   (unsigned)info.tx_errors, (unsigned)info.hal.tx_pending);
	print_line("  bus_off_events=%u recovery_attempts=%u streak=%u",
		   (unsigned)info.bus_off_events,
		   (unsigned)info.recovery_attempts,
		   (unsigned)info.recovery_streak);
}

static void cmd_status(char *args)
{
	if (hq_cmd_get_token_count(args) >= 2u) {
		hal_can_controller_t bus;
		hq_can_t *can = bus_instance(hq_cmd_get_token(args, 2));

		if (can != NULL && parse_bus(hq_cmd_get_token(args, 2), &bus))
			print_status(bus, can);
		return;
	}
	for (hal_can_controller_t bus = 0; bus < HAL_CAN_MAX_CONTROLLERS; bus++) {
		hq_can_t *can = hq_can_find(bus);

		if (can != NULL)
			print_status(bus, can);
		else
			print_line("can%u: not running", (unsigned)bus);
	}
}

static void cmd_send(char *args)
{
	uint16_t count = hq_cmd_get_token_count(args);
	hq_can_t *can;
	hal_can_frame_t frame;
	uint32_t id;
	uint16_t pos = 4;
	hq_can_result_t result;

	if (count < 3u) {
		hq_cmd_print("usage: can send <bus> <id> [-e] [byte ...]");
		return;
	}
	can = bus_instance(hq_cmd_get_token(args, 2));
	if (can == NULL)
		return;

	memset(&frame, 0, sizeof(frame));
	if (!parse_hex(hq_cmd_get_token(args, 3), HAL_CAN_EXT_ID_MAX, &id)) {
		hq_cmd_print("invalid identifier (hex, up to 1FFFFFFF)");
		return;
	}
	frame.id = id;
	frame.extended = id > HAL_CAN_STD_ID_MAX;
	if (pos <= count && strcmp(hq_cmd_get_token(args, pos), "-e") == 0) {
		frame.extended = true;
		pos++;
	}
	for (; pos <= count; pos++) {
		uint32_t byte;

		if (frame.len >= HAL_CAN_MAX_DATA_LEN ||
		    !parse_hex(hq_cmd_get_token(args, pos), 0xFFu, &byte)) {
			hq_cmd_print("data: up to 8 hex bytes (00..FF)");
			return;
		}
		frame.data[frame.len++] = (uint8_t)byte;
	}

	result = hq_can_send(can, &frame, 100u);
	if (result == HQ_CAN_OK)
		hq_cmd_print("sent");
	else
		print_line("send failed (%d)", (int)result);
}

struct dump_buffer {
	hal_can_frame_t frames[DUMP_CAPACITY];
	volatile uint32_t count; /* single writer: the receive task */
	volatile uint32_t dropped;
};

/* One dump at a time: the buffer is static (a callback that is still running
 * after hq_can_unsubscribe() must not write into a finished stack frame), so
 * a second shell must not reset it while the first one collects frames. */
static bool s_dump_busy;

static void dump_rx(hq_can_t *can, const hal_can_frame_t *frame, void *user)
{
	struct dump_buffer *buffer = user;
	uint32_t n = buffer->count;

	(void)can;
	if (n < DUMP_CAPACITY) {
		buffer->frames[n] = *frame;
		__atomic_store_n(&buffer->count, n + 1u, __ATOMIC_RELEASE);
	} else {
		buffer->dropped++;
	}
}

static void print_frame(const hal_can_frame_t *frame)
{
	char text[64];
	size_t used;
	uint8_t i;

	used = (size_t)snprintf(text, sizeof(text), frame->extended ?
					    "%08X" : "%03X",
				(unsigned)frame->id);
	if (frame->remote) {
		(void)snprintf(text + used, sizeof(text) - used, " RTR dlc=%u",
			       (unsigned)frame->len);
	} else {
		for (i = 0; i < frame->len && used + 3u < sizeof(text); i++)
			used += (size_t)snprintf(text + used,
						 sizeof(text) - used, " %02X",
						 (unsigned)frame->data[i]);
	}
	hq_cmd_print(text);
}

static void cmd_dump(char *args)
{
	static struct dump_buffer buffer;
	hal_can_filter_t any_std = { .id = 0, .mask = 0, .extended = false };
	hal_can_filter_t any_ext = { .id = 0, .mask = 0, .extended = true };
	hq_can_consumer_t c_std;
	hq_can_consumer_t c_ext;
	uint32_t duration = DUMP_DEFAULT_MS;
	uint32_t shown;
	uint32_t i;
	hq_can_t *can;

	if (hq_cmd_get_token_count(args) < 2u) {
		hq_cmd_print("usage: can dump <bus> [ms]");
		return;
	}
	can = bus_instance(hq_cmd_get_token(args, 2));
	if (can == NULL)
		return;
	if (hq_cmd_get_token_count(args) >= 3u &&
	    (!parse_dec(hq_cmd_get_token(args, 3), DUMP_MAX_MS, &duration) ||
	     duration == 0u)) {
		print_line("duration: milliseconds, 1..%u", (unsigned)DUMP_MAX_MS);
		return;
	}
	if (__atomic_exchange_n(&s_dump_busy, true, __ATOMIC_ACQ_REL)) {
		hq_cmd_print("another dump is running");
		return;
	}

	memset(&buffer, 0, sizeof(buffer));
	if (hq_can_subscribe(can, &any_std, dump_rx, &buffer, &c_std) !=
	    HQ_CAN_OK) {
		hq_cmd_print("no free consumer slot");
		__atomic_store_n(&s_dump_busy, false, __ATOMIC_RELEASE);
		return;
	}
	if (hq_can_subscribe(can, &any_ext, dump_rx, &buffer, &c_ext) !=
	    HQ_CAN_OK) {
		(void)hq_can_unsubscribe(can, c_std);
		hq_cmd_print("no free consumer slot");
		__atomic_store_n(&s_dump_busy, false, __ATOMIC_RELEASE);
		return;
	}

	(void)osal_task_delay_ms(duration);
	(void)hq_can_unsubscribe(can, c_std);
	(void)hq_can_unsubscribe(can, c_ext);

	shown = __atomic_load_n(&buffer.count, __ATOMIC_ACQUIRE);
	for (i = 0; i < shown; i++)
		print_frame(&buffer.frames[i]);
	print_line("%u frame(s) shown, %u dropped", (unsigned)shown,
		   (unsigned)buffer.dropped);
	__atomic_store_n(&s_dump_busy, false, __ATOMIC_RELEASE);
}

static void can_handler(hq_cmd_cli_t *cli, char *args, void *context)
{
	const char *sub;

	(void)cli;
	(void)context;

	sub = (args != NULL && hq_cmd_get_token_count(args) >= 1u) ?
		      hq_cmd_get_token(args, 1) :
		      NULL;
	if (sub == NULL || strcmp(sub, "status") == 0)
		cmd_status(args);
	else if (strcmp(sub, "send") == 0)
		cmd_send(args);
	else if (strcmp(sub, "dump") == 0)
		cmd_dump(args);
	else
		hq_cmd_print("usage: can status [bus] | send <bus> <id> [-e] [byte ...] | dump <bus> [ms]");
}

void hq_cmd_can_register(void)
{
	hq_cmd_binding_t binding = {
		.name = "can",
		.help = "CAN bus: status [bus] | send <bus> <id> [-e] [bytes] | dump <bus> [ms]",
		.tokenize_args = true,
		.context = NULL,
		.handler = can_handler,
	};

	(void)hq_cmd_register(&binding);
}
