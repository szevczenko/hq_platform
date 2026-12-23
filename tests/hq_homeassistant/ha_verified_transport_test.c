/*
 * hq_homeassistant verified-transport composition (G1) tests.
 *
 * The adapter must never leave a TLS session unverified and must never clobber
 * a verified transport configuration. This suite therefore drives the real
 * adapter (ha_integration.c) against the *real* mqtt_config codec - the one
 * that resolves the `/cert/...` paths, keeps the verified snapshot and
 * installs the configuration-owner gate - while mqtt_app is the recording
 * double of the test tree (MQTT_APP_MOCK_REAL_CONFIG). The certificate files
 * are generated in the mounted test filesystem; no material leaves the
 * process.
 *
 * Covered:
 *
 *   - `mqtts://` init with a CA and a client certificate/key produces a
 *     verified configuration: TLS on, skip-verify off, CA/cert/key installed
 *     as file-path sources with their resolved PEM, and the reconnect gate
 *     registered;
 *   - `mqtts://` without a CA is `HQ_INTEGRATION_ERR_INVALID_ARGUMENT` and
 *     touches no transport state;
 *   - TLS material on an `mqtt://` endpoint is rejected the same way;
 *   - a second `hq_integration_init()` after an external verified apply keeps
 *     the TLS material and the verified snapshot current;
 *   - an `mqtt://` session keeps the historical plaintext configuration.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "hq_integration.h"
#include "smart_home_entities.h"
#include "mqtt_app_mock.h"
#include "mqtt_config.h"
#include "osal_dir.h"
#include "osal_file.h"
#include "osal_mount.h"

#include "unity.h"

#ifdef ESP_PLATFORM
#error "ha_verified_transport_test.c targets POSIX only"
#endif

#define HA_VT_IMAGE_PATH "/tmp/ha_verified_transport_test.img"
#define HA_VT_MOUNT_POINT "/"

/** Certificate store paths of the verified apply (the transport's form). */
#define HA_VT_CA_PATH "/cert/ha_ca.pem"
#define HA_VT_CLIENT_CERT_PATH "/cert/ha_client.crt"
#define HA_VT_CLIENT_KEY_PATH "/cert/ha_client.key"

#define HA_VT_NODE_ID "lamp01"
#define HA_VT_TLS_ENDPOINT "mqtts://broker.local:8883"
#define HA_VT_PLAIN_ENDPOINT "mqtt://broker.local:1883"

static const char k_ca_pem[] = "-----BEGIN CERTIFICATE-----\nCA-DATA\n"
			       "-----END CERTIFICATE-----\n";
static const char k_client_cert_pem[] =
	"-----BEGIN CERTIFICATE-----\nCLIENT-CERT-DATA\n"
	"-----END CERTIFICATE-----\n";
static const char k_client_key_pem[] =
	"-----BEGIN PRIVATE KEY-----\nCLIENT-KEY-DATA\n"
	"-----END PRIVATE KEY-----\n";

static const hq_integration_config_t k_tls_config = {
	.endpoint = HA_VT_TLS_ENDPOINT,
	.integration_id = HA_VT_NODE_ID,
	.credential = "secret",
	.device_name = "Lamp",
	.entities = smart_home_entities,
	.entity_count = SMART_HOME_ENTITY_COUNT,
	.ca_path = HA_VT_CA_PATH,
	.client_cert_path = HA_VT_CLIENT_CERT_PATH,
	.client_key_path = HA_VT_CLIENT_KEY_PATH,
};

/* ------------------------------------------------------------------------- */
/* Filesystem fixture                                                        */
/* ------------------------------------------------------------------------- */

static bool write_test_file(const char *path, const char *content)
{
	osal_file_id_t fd;
	size_t length = strlen(content);
	int32_t written;

	fd = osal_open_create(
		path, OSAL_FILE_FLAG_CREATE | OSAL_FILE_FLAG_TRUNCATE,
		OSAL_WRITE_ONLY);
	if (fd < 0) {
		return false;
	}

	written = osal_write(fd, content, length);
	(void)osal_close(fd);
	return written >= 0 && (size_t)written == length;
}

static bool fs_setup(void)
{
	(void)osal_unmount(HA_VT_MOUNT_POINT);
	(void)osal_rmfs(HA_VT_IMAGE_PATH);

	if (osal_initfs(NULL, HA_VT_IMAGE_PATH, HA_VT_MOUNT_POINT, 4096U, 256U) !=
	    OSAL_SUCCESS) {
		return false;
	}
	if (osal_mkfs(NULL, HA_VT_IMAGE_PATH, HA_VT_MOUNT_POINT, 4096U, 256U) !=
	    OSAL_SUCCESS) {
		return false;
	}
	if (osal_mount(HA_VT_IMAGE_PATH, HA_VT_MOUNT_POINT) != OSAL_SUCCESS) {
		return false;
	}

	/* The certificate store the verified apply reads from. */
	if (osal_mkdir("/cert") != OSAL_SUCCESS) {
		return false;
	}

	return write_test_file(HA_VT_CA_PATH, k_ca_pem) &&
	       write_test_file(HA_VT_CLIENT_CERT_PATH, k_client_cert_pem) &&
	       write_test_file(HA_VT_CLIENT_KEY_PATH, k_client_key_pem);
}

static void fs_teardown(void)
{
	(void)osal_unmount(HA_VT_MOUNT_POINT);
	(void)osal_rmfs(HA_VT_IMAGE_PATH);
}

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static void assert_no_tls_material(void)
{
	mqtt_cert_source_t source = MQTT_CERT_SOURCE_FILE_PATH;

	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(&source, NULL,
						     MQTT_CONFIG_VALUE_CERT));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_NONE, (int)source);
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(
		&source, NULL, MQTT_CONFIG_VALUE_CLIENT_CERT));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_NONE, (int)source);
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(
		&source, NULL, MQTT_CONFIG_VALUE_CLIENT_KEY));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_NONE, (int)source);
}

static void assert_cert_matches(mqtt_config_value_t key, const char *path,
				const char *pem)
{
	mqtt_cert_source_t source = MQTT_CERT_SOURCE_NONE;
	const char *value = NULL;
	const char *resolved;

	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_get_cert_source(&source, &value, key),
				 "certificate source readable");
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_FILE_PATH, (int)source);
	TEST_ASSERT_EQUAL_STRING(path, value);

	/* The verified apply resolves the file into the PEM handed to TLS. */
	resolved = mqtt_config_get_cert(key);
	TEST_ASSERT_NOT_NULL(resolved);
	TEST_ASSERT_EQUAL_STRING(pem, resolved);
}

static void assert_verified_session(const char *address, const char *client_id)
{
	bool ssl_enabled = false;
	bool skip_verify = true;

	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_get_bool(&ssl_enabled,
						      MQTT_CONFIG_VALUE_SSL),
				 "SSL flag readable");
	TEST_ASSERT_TRUE_MESSAGE(ssl_enabled, "TLS is on");
	/* The contract has no way to lower verification: the apply clears it. */
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&skip_verify,
					      MQTT_CONFIG_VALUE_SKIP_VERIFY));
	TEST_ASSERT_FALSE_MESSAGE(skip_verify, "verification is on");

	TEST_ASSERT_EQUAL_STRING(address,
				 mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS));
	TEST_ASSERT_EQUAL_STRING(
		client_id, mqtt_config_get_string(MQTT_CONFIG_VALUE_CLIENT_ID));

	TEST_ASSERT_TRUE_MESSAGE(mqtt_config_verified_is_current(),
				 "the verified snapshot is current");
	TEST_ASSERT_NOT_NULL_MESSAGE(mock_config_validator,
				     "the reconnect gate is registered");
}

/* ------------------------------------------------------------------------- */
/* Tests                                                                     */
/* ------------------------------------------------------------------------- */

static void test_mqtts_init_produces_a_verified_configuration(void)
{
	hq_integration_status_t status;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_init(&k_tls_config));

	/* SSL on, CA/cert/key installed with their resolved PEM. */
	assert_verified_session(HA_VT_TLS_ENDPOINT, HA_VT_NODE_ID);
	assert_cert_matches(MQTT_CONFIG_VALUE_CERT, HA_VT_CA_PATH, k_ca_pem);
	assert_cert_matches(MQTT_CONFIG_VALUE_CLIENT_CERT,
			    HA_VT_CLIENT_CERT_PATH, k_client_cert_pem);
	assert_cert_matches(MQTT_CONFIG_VALUE_CLIENT_KEY, HA_VT_CLIENT_KEY_PATH,
			    k_client_key_pem);

	/* The identity of the contract is preserved on the verified path too. */
	TEST_ASSERT_EQUAL_STRING(
		HA_VT_NODE_ID,
		mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	TEST_ASSERT_EQUAL_STRING("secret",
				 mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));

	/* The adapter still starts the ordinary session around it. */
	TEST_ASSERT_TRUE(mock_connected);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_TRUE(status.initialized);
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_CONNECTION_READY,
			      status.connection);
}

static void test_mqtts_with_server_only_tls_is_verified(void)
{
	hq_integration_config_t config = k_tls_config;
	mqtt_cert_source_t source = MQTT_CERT_SOURCE_FILE_PATH;

	config.client_cert_path = NULL;
	config.client_key_path = NULL;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	assert_verified_session(HA_VT_TLS_ENDPOINT, HA_VT_NODE_ID);
	assert_cert_matches(MQTT_CONFIG_VALUE_CERT, HA_VT_CA_PATH, k_ca_pem);
	/* Server-only TLS installs no client identity. */
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(
		&source, NULL, MQTT_CONFIG_VALUE_CLIENT_CERT));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_NONE, (int)source);
	TEST_ASSERT_TRUE(mqtt_config_get_cert_source(
		&source, NULL, MQTT_CONFIG_VALUE_CLIENT_KEY));
	TEST_ASSERT_EQUAL_INT((int)MQTT_CERT_SOURCE_NONE, (int)source);
}

static void test_mqtts_without_a_ca_is_rejected(void)
{
	hq_integration_config_t config = k_tls_config;
	hq_integration_status_t status;

	config.ca_path = NULL;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	/* No transport state was touched and no reconnect gate appeared. */
	TEST_ASSERT_FALSE(mock_verified.called);
	TEST_ASSERT_NULL(mock_config_validator);
	TEST_ASSERT_FALSE(mqtt_config_verified_is_current());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
}

static void test_mqtts_with_an_unreadable_certificate_is_rejected(void)
{
	hq_integration_config_t config = k_tls_config;
	hq_integration_status_t status;

	/* The transport cannot resolve the CA, so the apply is refused and the
	 * init reports it as a configuration error. */
	config.ca_path = "/cert/absent_ca.pem";

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));
	TEST_ASSERT_FALSE(mqtt_config_verified_is_current());
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_status(&status));
	TEST_ASSERT_FALSE(status.initialized);
}

static void test_tls_material_on_a_plaintext_endpoint_is_rejected(void)
{
	hq_integration_config_t config = k_tls_config;

	config.endpoint = HA_VT_PLAIN_ENDPOINT;
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_ERR_INVALID_ARGUMENT,
			      hq_integration_init(&config));

	TEST_ASSERT_FALSE(mock_verified.called);
	TEST_ASSERT_FALSE(mqtt_config_verified_is_current());
}

static void test_plaintext_endpoint_keeps_the_historical_configuration(void)
{
	hq_integration_config_t config = k_tls_config;
	bool ssl_enabled = true;

	config.endpoint = HA_VT_PLAIN_ENDPOINT;
	config.ca_path = NULL;
	config.client_cert_path = NULL;
	config.client_key_path = NULL;

	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK, hq_integration_init(&config));

	TEST_ASSERT_FALSE(mock_verified.called);
	TEST_ASSERT_NULL(mock_config_validator);
	TEST_ASSERT_FALSE(mqtt_config_verified_is_current());

	TEST_ASSERT_EQUAL_STRING(
		HA_VT_PLAIN_ENDPOINT,
		mqtt_config_get_string(MQTT_CONFIG_VALUE_ADDRESS));
	TEST_ASSERT_EQUAL_STRING(
		HA_VT_NODE_ID,
		mqtt_config_get_string(MQTT_CONFIG_VALUE_CLIENT_ID));
	TEST_ASSERT_EQUAL_STRING(
		HA_VT_NODE_ID,
		mqtt_config_get_string(MQTT_CONFIG_VALUE_USERNAME));
	TEST_ASSERT_EQUAL_STRING("secret",
				 mqtt_config_get_string(MQTT_CONFIG_VALUE_PASSWORD));
	TEST_ASSERT_TRUE(mqtt_config_get_bool(&ssl_enabled,
					      MQTT_CONFIG_VALUE_SSL));
	TEST_ASSERT_FALSE(ssl_enabled);
	assert_no_tls_material();
}

static void
test_second_init_after_an_external_verified_apply_keeps_the_tls_material(void)
{
	mqtt_verified_config_t external;

	/* A consumer that owns a verified session of its own (the product-side
	 * `mqtt_cfg` composition) applies the snapshot first. */
	memset(&external, 0, sizeof(external));
	external.address = HA_VT_TLS_ENDPOINT;
	external.client_id = HA_VT_NODE_ID;
	external.username = HA_VT_NODE_ID;
	external.password = "secret";
	external.ca_path = HA_VT_CA_PATH;
	external.client_cert_path = HA_VT_CLIENT_CERT_PATH;
	external.client_key_path = HA_VT_CLIENT_KEY_PATH;

	TEST_ASSERT_EQUAL_INT(MQTT_VERIFIED_CONFIG_OK,
			      (int)mqtt_config_apply_verified(&external));
	TEST_ASSERT_TRUE(mqtt_config_verified_is_current());

	/* The adapter then initializes with the same contract values: the
	 * material and the verified snapshot survive, nothing is dropped. */
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_init(&k_tls_config));

	assert_verified_session(HA_VT_TLS_ENDPOINT, HA_VT_NODE_ID);
	assert_cert_matches(MQTT_CONFIG_VALUE_CERT, HA_VT_CA_PATH, k_ca_pem);
	assert_cert_matches(MQTT_CONFIG_VALUE_CLIENT_CERT,
			    HA_VT_CLIENT_CERT_PATH, k_client_cert_pem);
	assert_cert_matches(MQTT_CONFIG_VALUE_CLIENT_KEY, HA_VT_CLIENT_KEY_PATH,
			    k_client_key_pem);
	TEST_ASSERT_NOT_NULL(mock_config_validator);
}

static void test_deinit_leaves_no_verified_session_behind(void)
{
	TEST_ASSERT_EQUAL_INT(HQ_INTEGRATION_OK,
			      hq_integration_init(&k_tls_config));
	TEST_ASSERT_TRUE(mqtt_config_verified_is_current());

	hq_integration_deinit();

	/* The snapshot belongs to the adapter's session; after the shutdown the
	 * next session (whatever it is) starts from its own configuration. */
	TEST_ASSERT_FALSE(mqtt_config_verified_is_current());
}

/* ------------------------------------------------------------------------- */
/* Runner                                                                    */
/* ------------------------------------------------------------------------- */

void setUp(void)
{
	mqtt_app_mock_reset();

	/* The verified apply installs and validates a snapshot; start every case
	 * from a closed gate so the cases cannot inherit one from another. */
	mqtt_config_invalidate_verified();

	if (!fs_setup()) {
		TEST_FAIL_MESSAGE("verified transport test filesystem setup "
				  "failed");
	}
}

void tearDown(void)
{
	hq_integration_deinit();
	mqtt_config_invalidate_verified();
	fs_teardown();
}

int main(void)
{
	UNITY_BEGIN();
	/* The plaintext case runs first on purpose: mqtt_config loads its defaults
	 * once per process (as it does on the device), so "a plaintext session
	 * installs no TLS material at all" is only observable before this suite
	 * has applied a snapshot of its own. */
	RUN_TEST(test_plaintext_endpoint_keeps_the_historical_configuration);
	RUN_TEST(test_mqtts_init_produces_a_verified_configuration);
	RUN_TEST(test_mqtts_with_server_only_tls_is_verified);
	RUN_TEST(test_mqtts_without_a_ca_is_rejected);
	RUN_TEST(test_mqtts_with_an_unreadable_certificate_is_rejected);
	RUN_TEST(test_tls_material_on_a_plaintext_endpoint_is_rejected);
	RUN_TEST(
		test_second_init_after_an_external_verified_apply_keeps_the_tls_material);
	RUN_TEST(test_deinit_leaves_no_verified_session_behind);
	return UNITY_END();
}
