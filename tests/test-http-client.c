/*
 * test-http-client.c - Tests for GctlHttpClient dry-run and local SoupServer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include "core/gitctl-http-redirect-private.h"

#include <glib/gstdio.h>
#include <libsoup/soup.h>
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

/*
 * The fake servers of the other tests speak only http, so what happens
 * between https addresses is asked of the decision functions.
 */
#define HTTPS_START "https://git.fake.test/api/v1/start"

typedef struct {
	const gchar *from;
	const gchar *method;
	gboolean     has_body;
	guint        status;
	const gchar *location;
	const gchar *next;		/* "METHOD URL", or NULL */
	const gchar *error;		/* a part of the message, or NULL */
} HopCase;

static const HopCase hop_cases[] = {
	/* https to http is refused, also on the same host and for a GET */
	{ HTTPS_START, "GET", FALSE, 302, "http://git.fake.test/api/v1/end",
	  NULL, "http://git.fake.test:80, which is not https" },
	{ HTTPS_START, "GET", FALSE, 301, "http://store.fake.test/x", NULL,
	  "http://store.fake.test:80, which is not https" },
	{ HTTPS_START, "POST", TRUE, 307, "http://git.fake.test/api/v1/end",
	  NULL, "which is not https" },
	{ HTTPS_START, "DELETE", FALSE, 307, "http://git.fake.test/x", NULL,
	  "which is not https" },
	{ HTTPS_START, "GET", FALSE, 302,
	  "http://bob:hunter2@store.fake.test/hunter2?hunter2", NULL,
	  "http://store.fake.test:80, which is not https" },

	/* a download from a storage host, and http to https */
	{ HTTPS_START, "GET", FALSE, 302, "https://store.fake.test/x?sig=1",
	  "GET https://store.fake.test/x?sig=1", NULL },
	{ HTTPS_START, "HEAD", FALSE, 303, "https://store.fake.test/x",
	  "HEAD https://store.fake.test/x", NULL },
	{ "http://git.fake.test/a", "GET", FALSE, 301,
	  "https://git.fake.test/a", "GET https://git.fake.test/a", NULL },
	/* http to https is another origin for a body */
	{ "http://git.fake.test/a", "POST", TRUE, 307,
	  "https://git.fake.test/a", NULL, "https://git.fake.test:443" },
	{ HTTPS_START, "POST", TRUE, 308, "https://[::1]:8443/a", NULL,
	  "https://[::1]:8443: not followed" },

	/* the same origin, also with its default port and in capitals */
	{ HTTPS_START, "POST", TRUE, 303, "https://GIT.fake.test:443/e",
	  "GET https://GIT.fake.test/e", NULL },
	{ HTTPS_START, "HEAD", FALSE, 301, "/e",
	  "HEAD https://git.fake.test/e", NULL },
	{ HTTPS_START, "GET", TRUE, 307, "/e",
	  "GET+body https://git.fake.test/e", NULL },
	/* a write is repeated, or it is an error */
	{ HTTPS_START, "POST", TRUE, 307, "/e",
	  "POST+body https://git.fake.test/e", NULL },
	{ HTTPS_START, "DELETE", FALSE, 308, "/e",
	  "DELETE https://git.fake.test/e", NULL },
	{ HTTPS_START, "DELETE", FALSE, 301, "/e", NULL,
	  "the DELETE request to https://git.fake.test:443: gitctl did not" },
	{ HTTPS_START, "PUT", TRUE, 302,
	  "https://bob:hunter2@git.fake.test/hunter2?hunter2", NULL,
	  "the PUT request to https://git.fake.test:443: gitctl did not" },
	/* a 3xx that is not followed is no result */
	{ HTTPS_START, "GET", FALSE, 302, NULL, NULL, "no Location" },
	{ HTTPS_START, "HEAD", FALSE, 304, "/e", NULL, "HTTP 304" },
	{ HTTPS_START, "GET", FALSE, 305, "/e", NULL, "HTTP 305" },
	{ HTTPS_START, "POST", TRUE, 399, NULL, NULL, "HTTP 399" },
	/* but for "there was nothing to change" */
	{ HTTPS_START, "DELETE", FALSE, 304, NULL, NULL, NULL },
	/* not a redirect */
	{ HTTPS_START, "POST", TRUE, 201, "https://x.fake.test/e", NULL, NULL }
};

static void
test_redirect_decision(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(hop_cases); i++) {
		const HopCase *c = &hop_cases[i];
		g_autoptr(GUri) from = NULL;
		g_autoptr(GUri) next = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *got = NULL;
		GctlHttpHop hop;
		gboolean ok;

		g_test_message("%s %s -> %u %s", c->method, c->from,
			c->status, c->location);
		from = g_uri_parse(c->from, SOUP_HTTP_URI_FLAGS, NULL);
		ok = gctl_http_redirect_next(from, c->method, c->has_body,
			c->status, c->location, &hop, &error);
		next = hop.uri;

		if (c->error != NULL) {
			g_assert_false(ok);
			g_assert_error(error, GCTL_ERROR, GCTL_ERROR_HTTP);
			g_assert_nonnull(strstr(error->message, c->error));
			g_assert_null(strstr(error->message, "hunter2"));
			g_assert_null(strstr(error->message, "bob"));
			g_assert_null(next);
			continue;
		}
		g_assert_no_error(error);
		g_assert_true(ok);
		if (next != NULL) {
			g_autofree gchar *url = NULL;

			url = g_uri_to_string(next);
			got = g_strdup_printf("%s%s %s", hop.method,
				hop.keep_body ? "+body" : "", url);
		}
		g_assert_cmpstr(got, ==, c->next);
	}
}

/* Which https address gets the token of a request to @HTTPS_START. */
static void
test_redirect_token(void)
{
	static const struct {
		const gchar *url;
		gboolean     takes;
	} cases[] = {
		{ "https://git.fake.test/api/v1/end", TRUE },
		{ "https://git.fake.test:443/api/v1/end?page=2", TRUE },
		/* the default host's derived address is the token's too */
		{ "https://git.fake.test/api/v4/end", TRUE },
		{ "https://git.fake.test/api/v1/%2e%2e/x", FALSE },
		{ "https://git.fake.test/api/v1/..%2fx", FALSE },
		{ "https://git.fake.test/api/v10/end", FALSE },
		{ "https://git.fake.test/raw/end", FALSE },
		{ "https://git.fake.test:8443/api/v1/end", FALSE },
		{ "http://git.fake.test/api/v1/end", FALSE },
		{ "https://store.fake.test/api/v1/end", FALSE },
		/* a token of another host is not the request's */
		{ "https://own.fake.test/api/v1/end", FALSE }
	};
	g_autofree gchar *path = NULL;
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlHttpClient) client = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *hosts[] = { "git.fake.test", NULL };
	gsize i;
	gsize h;
	gint fd;

	fd = g_file_open_tmp("gitctl-redirect-XXXXXX.yaml", &path, &error);
	g_assert_no_error(error);
	g_close(fd, NULL);
	g_assert_true(g_file_set_contents(path,
		"forges:\n  gitlab:\n    hosts:\n      - git.fake.test\n"
		"      - { host: own.fake.test, token: own-tok,\n"
		"          api_url: \"https://own.fake.test/api/v1\" }\n"
		"    api_url: https://git.fake.test/api/v1\n"
		"    token: shared-tok\n", -1, NULL));
	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, path, &error));
	g_assert_no_error(error);
	g_unlink(path);

	client = gctl_http_client_new(config);
	/* the request names its host, or not */
	for (h = 0; h < G_N_ELEMENTS(hosts); h++) {
		for (i = 0; i < G_N_ELEMENTS(cases); i++) {
			g_autoptr(GUri) uri = NULL;

			g_test_message("%s", cases[i].url);
			uri = g_uri_parse(cases[i].url, SOUP_HTTP_URI_FLAGS,
				NULL);
			g_assert_cmpint(gctl_http_client_hop_takes_token(
				client, GCTL_FORGE_TYPE_GITLAB, hosts[h], uri,
				"shared-tok"), ==, cases[i].takes);
		}
	}
}

/*
 * Which address gets a write or a body of a request to @HTTPS_START that
 * has no token.  Only an address of the forge-level token does: for the
 * other hosts the config does not say what belongs together.
 */
static void
test_redirect_without_token(void)
{
	static const struct {
		const gchar *host;
		const gchar *url;
		gboolean     takes;
	} cases[] = {
		{ "git.fake.test", "https://git.fake.test/api/v1/end", TRUE },
		{ NULL, "https://git.fake.test/api/v1/end", TRUE },
		{ "git.fake.test", "https://git.fake.test/raw/end", FALSE },
		{ "git.fake.test", "https://git.fake.test/api/v1/%2e%2e/x",
		  FALSE },
		{ "own.fake.test", "https://own.fake.test/api/v1/end", FALSE },
		{ "own.fake.test", "https://git.fake.test/api/v1/end", FALSE }
	};
	static const gchar *vars[] = {
		"GITCTL_GITLAB_TOKEN", "GITLAB_TOKEN", "GLAB_TOKEN"
	};
	g_autofree gchar *path = NULL;
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlHttpClient) client = NULL;
	g_autoptr(GError) error = NULL;
	gsize i;
	gint fd;

	for (i = 0; i < G_N_ELEMENTS(vars); i++)
		g_unsetenv(vars[i]);

	fd = g_file_open_tmp("gitctl-redirect-XXXXXX.yaml", &path, &error);
	g_assert_no_error(error);
	g_close(fd, NULL);
	g_assert_true(g_file_set_contents(path,
		"forges:\n  gitlab:\n    hosts:\n      - git.fake.test\n"
		"      - { host: own.fake.test,\n"
		"          api_url: \"https://own.fake.test/api/v1\" }\n"
		"    api_url: https://git.fake.test/api/v1\n", -1, NULL));
	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, path, &error));
	g_assert_no_error(error);
	g_unlink(path);

	client = gctl_http_client_new(config);
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GUri) uri = NULL;

		g_test_message("%s", cases[i].url);
		uri = g_uri_parse(cases[i].url, SOUP_HTTP_URI_FLAGS, NULL);
		g_assert_cmpint(gctl_http_client_hop_takes_token(
			client, GCTL_FORGE_TYPE_GITLAB, cases[i].host, uri,
			NULL), ==, cases[i].takes);
	}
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

	g_test_add_func("/http-client/redirect-decision",
		test_redirect_decision);
	g_test_add_func("/http-client/redirect-token",
		test_redirect_token);
	g_test_add_func("/http-client/redirect-without-token",
		test_redirect_without_token);

	return g_test_run();
}
