/*
 * hq_ota_http tests (POSIX).
 *
 * The HTTP OTA transport is exercised end to end against the real Mongoose
 * HTTP client and the real OSAL POSIX OTA slot. A minimal loopback HTTP server
 * (raw sockets, ephemeral port) serves the "firmware" blob, so no external
 * tooling and no network access is required:
 *  - a complete, correctly checksummed image is streamed into OSAL and the
 *    session is finished, both when the response arrives in one segment and
 *    when the header block is split across TCP segments;
 *  - a wrong SHA256 digest fails verification and aborts the session;
 *  - an image larger than the descriptor total size is rejected by the OSAL
 *    write path;
 *  - a non-200 answer and a body truncated before the announced size fail
 *    without leaving an OTA session behind;
 *  - an unreachable endpoint fails without leaving an OTA session behind;
 *  - argument validation, including the rejection of non-http:// URLs.
 */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#include "hq_ota_http.h"
#include "osal_ota.h"
#include "unity.h"

#ifdef ESP_PLATFORM
#error "hq_ota_http_test.c targets POSIX only"
#endif

#define TEST_FIRMWARE "ABCDEFGH"
#define TEST_FIRMWARE_LEN (sizeof(TEST_FIRMWARE) - 1U)

/* SHA256("ABCDEFGH") */
#define TEST_FIRMWARE_SHA256 \
	"9ac2197d9258257b1ae8463e4214e4cd0a578bc1517f2415928b91be4283fc48"

/* Same length, one different nibble: must not verify. */
#define TEST_FIRMWARE_BAD_SHA256 \
	"0ac2197d9258257b1ae8463e4214e4cd0a578bc1517f2415928b91be4283fc48"

#define TEST_URL_LEN 96U
#define TEST_SERVER_POLL_US 100000
/* Long enough for the client to poll the first segment on its own. */
#define TEST_SERVER_SPLIT_DELAY_US 100000U

/** One-shot loopback HTTP server: serves a fixed response to one client. */
typedef struct {
	int listen_fd;
	uint16_t port;
	pthread_t thread;
	volatile bool stop;
	bool running;
	char *response;
	size_t response_len;
	/** Bytes of the response sent before the delay; 0 sends it all at once. */
	size_t split_at;
} test_http_server_t;

static void *test_http_server_thread(void *arg)
{
	test_http_server_t *server = (test_http_server_t *)arg;
	int client_fd = -1;

	while (!server->stop) {
		fd_set read_fds;
		struct timeval timeout = { 0, TEST_SERVER_POLL_US };
		int ready;

		FD_ZERO(&read_fds);
		FD_SET(server->listen_fd, &read_fds);
		ready = select(server->listen_fd + 1, &read_fds, NULL, NULL,
			       &timeout);
		if (ready > 0) {
			client_fd = accept(server->listen_fd, NULL, NULL);
			break;
		}
	}

	if (client_fd >= 0) {
		char request[512];
		size_t sent = 0;

		(void)recv(client_fd, request, sizeof(request), 0);
		if (server->split_at > 0U &&
		    server->split_at < server->response_len) {
			ssize_t written = send(client_fd, server->response,
					       server->split_at, 0);
			if (written > 0) {
				sent = (size_t)written;
			}
			/* Deliver the head and the rest in separate TCP segments
			 * so the client has to cope with a partial header
			 * block. */
			usleep(TEST_SERVER_SPLIT_DELAY_US);
		}
		while (sent < server->response_len) {
			ssize_t written = send(client_fd,
					       server->response + sent,
					       server->response_len - sent, 0);
			if (written <= 0) {
				break;
			}
			sent += (size_t)written;
		}
		close(client_fd);
	}

	return NULL;
}

/* start a server answering @p status_line and @p body_send_len of @p body,
 * delivering the first @p split_at bytes separately (0 sends everything in one
 * go) */
static bool test_http_server_start_ex(test_http_server_t *server,
				      const char *status_line, const char *body,
				      size_t body_len, size_t body_send_len,
				      size_t split_at)
{
	struct sockaddr_in addr;
	socklen_t addr_len = sizeof(addr);
	int reuse = 1;
	int written = 0;
	size_t buffer_len = 0;

	memset(server, 0, sizeof(*server));
	server->listen_fd = -1;

	if (body_send_len > body_len) {
		return false;
	}

	buffer_len = strlen(status_line) + body_send_len + 96U;
	server->response = malloc(buffer_len);
	if (server->response == NULL) {
		return false;
	}
	written = snprintf(server->response, buffer_len,
			   "%s\r\nContent-Length: %zu\r\n"
			   "Connection: close\r\n\r\n",
			   status_line, body_len);
	if (written < 0) {
		free(server->response);
		server->response = NULL;
		return false;
	}
	memcpy(server->response + written, body, body_send_len);
	server->response_len = (size_t)written + body_send_len;

	server->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (server->listen_fd < 0) {
		free(server->response);
		server->response = NULL;
		return false;
	}
	(void)setsockopt(server->listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
			 sizeof(reuse));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(server->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) !=
		    0 ||
	    listen(server->listen_fd, 1) != 0 ||
	    getsockname(server->listen_fd, (struct sockaddr *)&addr,
			&addr_len) != 0) {
		close(server->listen_fd);
		server->listen_fd = -1;
		free(server->response);
		server->response = NULL;
		return false;
	}

	server->port = ntohs(addr.sin_port);
	server->stop = false;
	server->split_at = split_at;
	if (pthread_create(&server->thread, NULL, test_http_server_thread,
			   server) != 0) {
		close(server->listen_fd);
		server->listen_fd = -1;
		free(server->response);
		server->response = NULL;
		return false;
	}
	server->running = true;
	return true;
}

static void test_http_server_stop(test_http_server_t *server)
{
	if (server->running) {
		server->stop = true;
		pthread_join(server->thread, NULL);
		server->running = false;
	}
	if (server->listen_fd >= 0) {
		close(server->listen_fd);
		server->listen_fd = -1;
	}
	free(server->response);
	server->response = NULL;
}

static bool test_http_server_start(test_http_server_t *server,
				   const char *status_line, const char *body,
				   size_t body_len, size_t body_send_len)
{
	return test_http_server_start_ex(server, status_line, body, body_len,
					 body_send_len, 0U);
}

static void test_format_url(char *url, size_t url_len,
			    const test_http_server_t *server)
{
	snprintf(url, url_len, "http://127.0.0.1:%u/firmware.bin",
		 (unsigned)server->port);
}

static void test_request_init(hq_ota_http_request_t *request, const char *url,
			      const char *checksum_algorithm,
			      const char *checksum, size_t total_size)
{
	memset(request, 0, sizeof(*request));
	request->url = url;
	request->descriptor.title = "hq_ota_http_test";
	request->descriptor.version = "1.0.0";
	request->descriptor.checksum_algorithm = checksum_algorithm;
	request->descriptor.checksum = checksum;
	request->descriptor.total_size = total_size;
	request->timeout_ms = 2000u;
}

/* The session must not be left open by any failure path. */
static void test_assert_no_ota_session(void)
{
	size_t written = 99U;
	size_t total = 99U;

	TEST_ASSERT_EQUAL(OSAL_SUCCESS,
			  osal_ota_get_progress(&written, &total));
	TEST_ASSERT_EQUAL_UINT32(0U, (uint32_t)written);
	TEST_ASSERT_EQUAL_UINT32(0U, (uint32_t)total);
	TEST_ASSERT_EQUAL(OSAL_ERR_INCORRECT_OBJ_STATE,
			  osal_ota_write((const uint8_t *)"X", 1U));
}

void setUp(void)
{
	(void)osal_ota_abort();
}

void tearDown(void)
{
	(void)osal_ota_abort();
}

static void test_download_success(void)
{
	test_http_server_t server;
	hq_ota_http_request_t request;
	char url[TEST_URL_LEN];
	size_t written = 99U;
	size_t total = 99U;

	TEST_ASSERT_TRUE(test_http_server_start(
		&server, "HTTP/1.0 200 OK", TEST_FIRMWARE, TEST_FIRMWARE_LEN,
		TEST_FIRMWARE_LEN));
	test_format_url(url, sizeof(url), &server);
	test_request_init(&request, url, "SHA256", TEST_FIRMWARE_SHA256,
			  TEST_FIRMWARE_LEN);

	TEST_ASSERT_EQUAL(OSAL_SUCCESS, hq_ota_http_download(&request));
	test_http_server_stop(&server);

	/* The session was finished: the slot is free again and the written
	 * image was accounted for (the POSIX slot is a dummy that verifies the
	 * SHA256 checksum before finishing). */
	TEST_ASSERT_EQUAL(OSAL_SUCCESS,
			  osal_ota_get_progress(&written, &total));
	TEST_ASSERT_EQUAL_UINT32(0U, (uint32_t)written);
	TEST_ASSERT_EQUAL_UINT32(0U, (uint32_t)total);
}

static void test_download_split_header_block_succeeds(void)
{
	test_http_server_t server;
	hq_ota_http_request_t request;
	char url[TEST_URL_LEN];

	/* Only "HTTP/1.0" arrives in the first segment: the response head is
	 * incomplete, so those bytes must not be written into the OTA slot. */
	TEST_ASSERT_TRUE(test_http_server_start_ex(
		&server, "HTTP/1.0 200 OK", TEST_FIRMWARE, TEST_FIRMWARE_LEN,
		TEST_FIRMWARE_LEN, 8U));
	test_format_url(url, sizeof(url), &server);
	test_request_init(&request, url, "SHA256", TEST_FIRMWARE_SHA256,
			  TEST_FIRMWARE_LEN);

	TEST_ASSERT_EQUAL(OSAL_SUCCESS, hq_ota_http_download(&request));
	test_http_server_stop(&server);
}

static void test_download_checksum_mismatch_aborts_session(void)
{
	test_http_server_t server;
	hq_ota_http_request_t request;
	char url[TEST_URL_LEN];

	TEST_ASSERT_TRUE(test_http_server_start(
		&server, "HTTP/1.0 200 OK", TEST_FIRMWARE, TEST_FIRMWARE_LEN,
		TEST_FIRMWARE_LEN));
	test_format_url(url, sizeof(url), &server);
	test_request_init(&request, url, "SHA256", TEST_FIRMWARE_BAD_SHA256,
			  TEST_FIRMWARE_LEN);

	TEST_ASSERT_NOT_EQUAL(OSAL_SUCCESS, hq_ota_http_download(&request));
	test_http_server_stop(&server);
	test_assert_no_ota_session();
}

static void test_download_oversized_image_rejected(void)
{
	test_http_server_t server;
	hq_ota_http_request_t request;
	char url[TEST_URL_LEN];

	/* The descriptor announces 4 bytes; the server sends 8. */
	TEST_ASSERT_TRUE(test_http_server_start(
		&server, "HTTP/1.0 200 OK", TEST_FIRMWARE, TEST_FIRMWARE_LEN,
		TEST_FIRMWARE_LEN));
	test_format_url(url, sizeof(url), &server);
	test_request_init(&request, url, "SHA256", TEST_FIRMWARE_SHA256, 4U);

	TEST_ASSERT_NOT_EQUAL(OSAL_SUCCESS, hq_ota_http_download(&request));
	test_http_server_stop(&server);
	test_assert_no_ota_session();
}

static void test_download_truncated_body_aborts_session(void)
{
	test_http_server_t server;
	hq_ota_http_request_t request;
	char url[TEST_URL_LEN];

	/* 8 bytes announced, 4 sent, then the connection closes. */
	TEST_ASSERT_TRUE(test_http_server_start(&server, "HTTP/1.0 200 OK",
						TEST_FIRMWARE,
						TEST_FIRMWARE_LEN, 4U));
	test_format_url(url, sizeof(url), &server);
	test_request_init(&request, url, "SHA256", TEST_FIRMWARE_SHA256,
			  TEST_FIRMWARE_LEN);

	TEST_ASSERT_NOT_EQUAL(OSAL_SUCCESS, hq_ota_http_download(&request));
	test_http_server_stop(&server);
	test_assert_no_ota_session();
}

static void test_download_http_error_status_aborts_session(void)
{
	test_http_server_t server;
	hq_ota_http_request_t request;
	char url[TEST_URL_LEN];

	TEST_ASSERT_TRUE(test_http_server_start(
		&server, "HTTP/1.0 404 Not Found", "", 0U, 0U));
	test_format_url(url, sizeof(url), &server);
	test_request_init(&request, url, "SHA256", TEST_FIRMWARE_SHA256,
			  TEST_FIRMWARE_LEN);

	TEST_ASSERT_NOT_EQUAL(OSAL_SUCCESS, hq_ota_http_download(&request));
	test_http_server_stop(&server);
	test_assert_no_ota_session();
}

static void test_download_unreachable_endpoint_aborts_session(void)
{
	test_http_server_t server;
	hq_ota_http_request_t request;
	char url[TEST_URL_LEN];

	/* Reserve and immediately release an ephemeral port: nothing listens
	 * on it, so the connection is refused. */
	TEST_ASSERT_TRUE(
		test_http_server_start(&server, "HTTP/1.0 200 OK", "", 0U, 0U));
	server.stop = true;
	pthread_join(server.thread, NULL);
	server.running = false;
	close(server.listen_fd);
	test_format_url(url, sizeof(url), &server);
	free(server.response);
	server.response = NULL;

	test_request_init(&request, url, "SHA256", TEST_FIRMWARE_SHA256,
			  TEST_FIRMWARE_LEN);
	request.timeout_ms = 1000u;

	TEST_ASSERT_NOT_EQUAL(OSAL_SUCCESS, hq_ota_http_download(&request));
	test_assert_no_ota_session();
}

static void test_download_invalid_arguments(void)
{
	hq_ota_http_request_t request;

	TEST_ASSERT_EQUAL(OSAL_INVALID_POINTER, hq_ota_http_download(NULL));

	test_request_init(&request, NULL, "SHA256", TEST_FIRMWARE_SHA256,
			  TEST_FIRMWARE_LEN);
	TEST_ASSERT_EQUAL(OSAL_INVALID_POINTER, hq_ota_http_download(&request));

	test_request_init(&request, "http://127.0.0.1:1/firmware.bin", "SHA256",
			  NULL, TEST_FIRMWARE_LEN);
	TEST_ASSERT_EQUAL(OSAL_INVALID_POINTER, hq_ota_http_download(&request));

	test_request_init(&request, "", "SHA256", TEST_FIRMWARE_SHA256,
			  TEST_FIRMWARE_LEN);
	TEST_ASSERT_EQUAL(OSAL_ERR_INVALID_ARGUMENT,
			  hq_ota_http_download(&request));

	test_assert_no_ota_session();
}

static void test_download_rejects_non_http_url(void)
{
	hq_ota_http_request_t request;

	/* No TLS in this transport: an https:// URL must be refused before a
	 * session is opened. */
	test_request_init(&request, "https://127.0.0.1:1/firmware.bin",
			  "SHA256", TEST_FIRMWARE_SHA256, TEST_FIRMWARE_LEN);
	TEST_ASSERT_EQUAL(OSAL_ERR_OPERATION_NOT_SUPPORTED,
			  hq_ota_http_download(&request));

	test_request_init(&request, "ftp://127.0.0.1/firmware.bin", "SHA256",
			  TEST_FIRMWARE_SHA256, TEST_FIRMWARE_LEN);
	TEST_ASSERT_EQUAL(OSAL_ERR_OPERATION_NOT_SUPPORTED,
			  hq_ota_http_download(&request));

	test_assert_no_ota_session();
}

static void test_download_rejects_unsupported_descriptor(void)
{
	hq_ota_http_request_t request;

	test_request_init(&request, "http://127.0.0.1:1/firmware.bin", "MD5",
			  TEST_FIRMWARE_SHA256, TEST_FIRMWARE_LEN);
	TEST_ASSERT_EQUAL(OSAL_ERR_INVALID_ARGUMENT,
			  hq_ota_http_download(&request));

	test_assert_no_ota_session();
}

/* ------------------------------------------------------------------ */

static void hq_ota_http_tests_run(void)
{
	RUN_TEST(test_download_success);
	RUN_TEST(test_download_split_header_block_succeeds);
	RUN_TEST(test_download_checksum_mismatch_aborts_session);
	RUN_TEST(test_download_oversized_image_rejected);
	RUN_TEST(test_download_truncated_body_aborts_session);
	RUN_TEST(test_download_http_error_status_aborts_session);
	RUN_TEST(test_download_unreachable_endpoint_aborts_session);
	RUN_TEST(test_download_invalid_arguments);
	RUN_TEST(test_download_rejects_non_http_url);
	RUN_TEST(test_download_rejects_unsupported_descriptor);
}

#ifdef ESP_PLATFORM
void app_main(void)
{
	UNITY_BEGIN();
	hq_ota_http_tests_run();
	UNITY_END();
}
#else
int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	UNITY_BEGIN();
	hq_ota_http_tests_run();
	return UNITY_END();
}
#endif
