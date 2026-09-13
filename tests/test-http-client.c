/*
 * test-http-client.c - Tests for GctlHttpClient dry-run and local SoupServer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <string.h>

static void
test_dry_run_does_not_touch_network(void)
{
	g_autoptr(GctlHttpClient) client = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;

	client = gctl_http_client_new(NULL);
	gctl_http_client_set_dry_run(client, TRUE);

	req = gctl_http_request_new(
		"GET", "https://example.invalid/nope", NULL);
	result = gctl_http_client_send(
		client, req, GCTL_FORGE_TYPE_GITHUB, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(gctl_command_result_get_exit_code(result), ==, 0);
}

static void
test_timeout_property(void)
{
	g_autoptr(GctlHttpClient) client = NULL;

	client = gctl_http_client_new(NULL);
	g_assert_cmpint(gctl_http_client_get_timeout(client), ==, 30);
	gctl_http_client_set_timeout(client, 5);
	g_assert_cmpint(gctl_http_client_get_timeout(client), ==, 5);
	gctl_http_client_set_timeout(client, 0);
	g_assert_cmpint(gctl_http_client_get_timeout(client), ==, 0);
}

static void
test_http_request_copy(void)
{
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GctlHttpRequest) copy = NULL;

	req = gctl_http_request_new("POST", "https://example/x", "{\"a\":1}");
	copy = gctl_http_request_copy(req);

	g_assert_cmpstr(gctl_http_request_get_method(copy), ==, "POST");
	g_assert_cmpstr(gctl_http_request_get_url(copy), ==, "https://example/x");
	g_assert_cmpstr(gctl_http_request_get_body(copy), ==, "{\"a\":1}");
}

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/http-client/dry-run",
		test_dry_run_does_not_touch_network);
	g_test_add_func("/http-client/timeout",
		test_timeout_property);
	g_test_add_func("/http-request/copy",
		test_http_request_copy);

	return g_test_run();
}
