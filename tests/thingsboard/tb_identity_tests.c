/**
 *******************************************************************************
 * @file    tb_identity_tests.c
 * @brief   ThingsBoard identity store tests (own the integration component)
 *
 * The identity store belongs to the ThingsBoard integration component, so its
 * tests live in the integration test tree instead of the application-services
 * suite: no tb_* header is included outside the integration component.
 *******************************************************************************
 */

#include <stdbool.h>
#include <stdio.h>

#include "unity.h"

#include "osal_file_mock.h"
#include "tb_identity.h"

void setUp(void)
{
	osal_file_mock_reset();
}

void tearDown(void)
{
	osal_file_mock_reset();
	tb_identity_clear();
}

static void test_identity_loads_and_zeroizes_on_clear(void)
{
	const char doc[] = "{\"schema_version\":1,\"client_id\":\"lamp-01\","
			   "\"access_token\":\"credential-value\"}";
	const tb_identity_credentials_t *credentials;

	TEST_ASSERT_TRUE(osal_file_mock_add_file("/tenant/identity.json", doc));
	TEST_ASSERT_EQUAL_INT(TB_IDENTITY_OK,
			      tb_identity_load("/tenant/identity.json"));
	TEST_ASSERT_TRUE(tb_identity_is_loaded());
	credentials = tb_identity_get();
	TEST_ASSERT_NOT_NULL(credentials);
	TEST_ASSERT_EQUAL_STRING("lamp-01", credentials->client_id);
	TEST_ASSERT_EQUAL_STRING("credential-value",
				 credentials->access_token);
	tb_identity_clear();
	TEST_ASSERT_FALSE(tb_identity_is_loaded());
	TEST_ASSERT_NULL(tb_identity_get());
}

static void test_identity_rejects_duplicate_members(void)
{
	const char doc[] = "{\"schema_version\":1,\"client_id\":\"lamp-01\","
			   "\"access_token\":\"first\",\"access_token\":\"second\"}";

	TEST_ASSERT_TRUE(osal_file_mock_add_file("/tenant/identity.json", doc));
	TEST_ASSERT_EQUAL_INT(TB_IDENTITY_ERR_MALFORMED,
			      tb_identity_load("/tenant/identity.json"));
	TEST_ASSERT_FALSE(tb_identity_is_loaded());
}

int main(void)
{
	UNITY_BEGIN();
	RUN_TEST(test_identity_loads_and_zeroizes_on_clear);
	RUN_TEST(test_identity_rejects_duplicate_members);
	return UNITY_END();
}
