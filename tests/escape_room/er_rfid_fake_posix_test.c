#define _POSIX_C_SOURCE 200809L

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "er_rfid_fake_posix.h"
#include "unity.h"

static er_rfid_fake_t s_fake;
static int s_pipe[2] = { -1, -1 };

void setUp(void)
{
	memset(&s_fake, 0, sizeof(s_fake));
	(void)unsetenv("ER_RFID_UID");
}

void tearDown(void)
{
	er_rfid_fake_deinit(&s_fake);
	if (s_pipe[0] >= 0) {
		(void)close(s_pipe[0]);
	}
	if (s_pipe[1] >= 0) {
		(void)close(s_pipe[1]);
	}
	s_pipe[0] = -1;
	s_pipe[1] = -1;
	(void)unsetenv("ER_RFID_UID");
}

static bool poll_fake(uint8_t *uid, size_t *len)
{
	return er_rfid_fake_driver.poll(&s_fake, uid, len);
}

static void test_environment_uid_is_fixed_and_case_insensitive(void)
{
	static const uint8_t expected[] = { 0x01u, 0xabu, 0xffu };
	uint8_t uid[HQ_RFID_UID_MAX_LEN] = { 0 };
	size_t len = sizeof(uid);

	(void)setenv("ER_RFID_UID", "01aBff", 1);
	TEST_ASSERT_TRUE(er_rfid_fake_init(&s_fake, -1));
	TEST_ASSERT_TRUE(poll_fake(uid, &len));
	TEST_ASSERT_EQUAL_UINT(sizeof(expected), len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, uid, sizeof(expected));
}

static void test_invalid_environment_uid_is_rejected(void)
{
	(void)setenv("ER_RFID_UID", "0", 1);
	TEST_ASSERT_FALSE(er_rfid_fake_init(&s_fake, -1));
	(void)setenv("ER_RFID_UID", "gg", 1);
	TEST_ASSERT_FALSE(er_rfid_fake_init(&s_fake, -1));
	(void)setenv("ER_RFID_UID", "000000000000000000000", 1);
	TEST_ASSERT_FALSE(er_rfid_fake_init(&s_fake, -1));
}

static void test_stdin_lines_present_replace_and_remove_tag(void)
{
	static const uint8_t expected[] = { 0x01u, 0x02u, 0x03u };
	uint8_t uid[HQ_RFID_UID_MAX_LEN] = { 0 };
	size_t len;

	TEST_ASSERT_EQUAL_INT(0, pipe(s_pipe));
	TEST_ASSERT_TRUE(er_rfid_fake_init(&s_fake, s_pipe[0]));
	TEST_ASSERT_EQUAL_INT(4, write(s_pipe[1], "0102", 4u));
	len = sizeof(uid);
	TEST_ASSERT_FALSE(poll_fake(uid, &len));

	TEST_ASSERT_EQUAL_INT(3, write(s_pipe[1], "03\n", 3u));
	len = sizeof(uid);
	TEST_ASSERT_TRUE(poll_fake(uid, &len));
	TEST_ASSERT_EQUAL_UINT(sizeof(expected), len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, uid, sizeof(expected));

	TEST_ASSERT_EQUAL_INT(3, write(s_pipe[1], "zz\n", 3u));
	len = sizeof(uid);
	TEST_ASSERT_TRUE(poll_fake(uid, &len));
	TEST_ASSERT_EQUAL_UINT(sizeof(expected), len);
	TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, uid, sizeof(expected));

	TEST_ASSERT_EQUAL_INT(1, write(s_pipe[1], "\n", 1u));
	len = sizeof(uid);
	TEST_ASSERT_FALSE(poll_fake(uid, &len));
	TEST_ASSERT_EQUAL_UINT(0u, len);
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_environment_uid_is_fixed_and_case_insensitive);
	RUN_TEST(test_invalid_environment_uid_is_rejected);
	RUN_TEST(test_stdin_lines_present_replace_and_remove_tag);
	return UNITY_END();
}
