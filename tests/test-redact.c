/*
 * test-redact.c - Tests for what gitctl prints of a URL (VENTURE #953, #957)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include "core/gitctl-redact-private.h"

/* a text, and what may be printed of it */
typedef struct {
	const gchar *text;
	const gchar *shown;
} Row;

static const Row url_rows[] = {
	{ "https://a.test/o/r", "https://a.test/o/r" },
	{ "https://bob:pw@a.test:8443/o/r", "https://a.test:8443/o/r" },
	{ "https://a.test/o/r?t=pw#pw", "https://a.test/o/r" },
	{ "https://a.test/o/r#pw?x", "https://a.test/o/r" },
	/* a password with a reserved character that was not encoded */
	{ "https://bob:p/w@a.test/o/r", "https://a.test/o/r" },
	{ "https://bob:p?w@a.test/o/r", "https://a.test/o/r" },
	{ "https://bob:p#w@a.test/o/r?q", "https://a.test/o/r" },
	{ "https://bob:p@w@a.test/o/r", "https://a.test/o/r" },
	/* no scheme of its own: the "://" is in the password or the query */
	{ "bob:p@w://x@a.test/o/r", "a.test/o/r" },
	{ "a.test/o/r?next=https://b.test/pw", "a.test/o/r" },
	{ "", "" }
};

static const Row arg_rows[] = {
	{ "https://bob:pw@a.test/o/r?pw", "https://a.test/o/r" },
	{ "HTTPS:/bob:pw@a.test/o/r", "a.test/o/r" },
	{ "ssh://git@a.test/o/r", "ssh://a.test/o/r" },
	{ "bob:pw@a.test/o/r", "a.test/o/r" },
	{ "bob:pw@a.test", "a.test" },
	{ "pw@a.test/o/r", "a.test/o/r" },
	{ "//bob:pw@a.test/o/r", "a.test/o/r" },
	{ "pw@a.test:o/r", "a.test:o/r" },
	{ "o/r?private_token=pw", "o/r" },
	/* no address, or nothing secret in it */
	{ "git@a.test:o/r.git", "git@a.test:o/r.git" },
	{ "me@a.test", "me@a.test" },
	{ "@scope/x", "@scope/x" },
	{ "v1@{2}", "v1@{2}" },
	{ "o/r", "o/r" },
	{ "why?", "why?" },
	{ "ask bob@a.test/x", "ask bob@a.test/x" },
	{ "", "" }
};

/* with the query left out */
static const Row text_rows[] = {
	{ "cannot reach 'https://bob:pw@a.test/o?t=pw' now",
	  "cannot reach 'https://a.test/o' now" },
	{ "https://b:pw@a.test/ and http://c:pw@d.test/x#pw",
	  "https://a.test/ and http://d.test/x" },
	{ "{\"u\":\"https:\\/\\/bob:pw@a.test\\/o?t=pw\",\"n\":1}",
	  "{\"u\":\"https:\\/\\/a.test\\/o\",\"n\":1}" },
	{ "mail bob@a.test? yes", "mail bob@a.test? yes" },
	{ "", "" }
};

/* and with the query kept */
static const Row text_query_rows[] = {
	{ "see https://bob:pw@a.test/o?page=2#x",
	  "see https://a.test/o?page=2#x" },
	{ "see https://a.test/o?page=2", "see https://a.test/o?page=2" }
};

static const Row request_rows[] = {
	{ "https://a.test/api/v1/x?page=2&per_page=5",
	  "https://a.test/api/v1/x?page=2&per_page=5" },
	{ "http://bob:pw@a.test:3000/api/v1/x?page=2",
	  "http://a.test:3000/api/v1/x?page=2" },
	{ "https://a.test/x?private_token=pw&page=2",
	  "https://a.test/x?private_token=***&page=2" },
	{ "https://a.test/x?page=2;client%5Fsecret=pw",
	  "https://a.test/x?page=2;client%5Fsecret=***" },
	{ "https://a.test/x?PASSWORD=pw", "https://a.test/x?PASSWORD=***" },
	{ "https://a.test/x?url=https%3A%2F%2Fbob:pw%40b.test%2Fy%3Ft=pw&p=1",
	  "https://a.test/x?url=https://b.test/y&p=1" },
	{ "https://a.test/x?url=https://bob:p&w@b.test/y&p=1",
	  "https://a.test/x?url=***&p=1" },
	{ "https://a.test/x?page=2#pw", "https://a.test/x?page=2" },
	{ "https://a.test/x?url=https://bob:p#w@b.test/y",
	  "https://a.test/x?url=***" },
	{ "https://a.test/pulls/https://bob:pw@b.test/o?t=pw",
	  "https://a.test/pulls/https://b.test/o" },
	{ "https://a.test/pulls/https%3A%2F%2Fbob:pw%40b.test%2Fo",
	  "https://a.test/pulls/https://b.test/o" },
	/* one that cannot be sent */
	{ "https://bob:pw@a.test:x/y?pw", "https://a.test:x/y" },
	{ "bob:pw@a.test/y", "a.test/y" }
};

static void
check_row(const Row *row, gchar *shown)
{
	if (g_strcmp0(shown, row->shown) != 0)
		g_error("of \"%s\" is shown \"%s\", not \"%s\"",
			row->text, shown, row->shown);
	g_free(shown);
}

static void
test_url(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(url_rows); i++)
		check_row(&url_rows[i], gctl_url_for_message(url_rows[i].text));
}

static void
test_arg(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(arg_rows); i++)
		check_row(&arg_rows[i], gctl_arg_for_message(arg_rows[i].text));
	g_assert_null(gctl_arg_for_message(NULL));
}

static void
test_text(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(text_rows); i++)
		check_row(&text_rows[i],
			gctl_text_for_message(text_rows[i].text, TRUE));
	for (i = 0; i < G_N_ELEMENTS(text_query_rows); i++)
		check_row(&text_query_rows[i], gctl_text_for_message(
			text_query_rows[i].text, FALSE));
	g_assert_null(gctl_text_for_message(NULL, TRUE));
}

static void
test_request_url(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(request_rows); i++)
		check_row(&request_rows[i],
			gctl_request_url_for_message(request_rows[i].text));
}

/* GOption quotes the argument, or only a part of it */
static void
test_option_error(void)
{
	gchar *argv[] = {
		(gchar *)"gitctl", (gchar *)"--limit=bob:pw1@a.test/x",
		(gchar *)"-lbob:pw2@a.test/x", (gchar *)"bob:pw3@a.test/x",
		NULL
	};
	static const Row rows[] = {
		{ "Cannot parse 'bob:pw1@a.test/x' for --limit",
		  "Cannot parse 'a.test/x' for --limit" },
		{ "Cannot parse 'bob:pw2@a.test/x' for -l",
		  "Cannot parse 'a.test/x' for -l" },
		{ "Cannot parse 'bob:pw3@a.test/x' for --limit",
		  "Cannot parse 'a.test/x' for --limit" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
		check_row(&rows[i],
			gctl_option_error_for_message(rows[i].text, argv));
}

/* the value of an alias */
static void
test_words(void)
{
	static const Row rows[] = {
		{ "pr list --limit=5", "pr list --limit=5" },
		{ "api GET /x?private_token=pw", "api GET /x" },
		{ "mirror add --token pw --url https://bob:pw@a.test/o/r",
		  "mirror add --token *** --url https://a.test/o/r" },
		{ "mirror add --token=pw=pw -p", "mirror add --token=*** -p" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
		check_row(&rows[i], gctl_words_for_message(rows[i].text));
}

/* what --verbose prints of a request body */
static void
test_body(void)
{
	static const Row rows[] = {
		{ "{\"remote_address\":\"https://bob:pw@a.test/o/r?t=pw\"}",
		  "{\"remote_address\":\"https://a.test/o/r\"}" },
		{ "{\"a\":[{\"u\":\"bob:pw@a.test/o/r\"},\"https://pw@b.test/\"]}",
		  "{\"a\":[{\"u\":\"a.test/o/r\"},\"https://b.test/\"]}" },
		{ "{\"body\":\"see https://bob:pw@a.test/o?page=2 now\"}",
		  "{\"body\":\"see https://a.test/o?page=2 now\"}" },
		{ "{\"auth_token\":\"pw\",\"Client_Secret\":\"pw\"}",
		  "{\"auth_token\":\"***\",\"Client_Secret\":\"***\"}" },
		{ "{\"passwd\":\"pw\",\"passphrase\":\"pw\",\"api_key\":\"pw\"}",
		  "{\"passwd\":\"***\",\"passphrase\":\"***\","
		  "\"api_key\":\"***\"}" },
		{ "{\"apikey\":\"pw\",\"private_key\":\"pw\",\"credentials\":"
		  "\"pw\",\"key\":\"ssh-rsa AAAA\"}",
		  "{\"apikey\":\"***\",\"private_key\":\"***\","
		  "\"credentials\":\"***\",\"key\":\"ssh-rsa AAAA\"}" },
		/* nothing to leave out: byte for byte */
		{ "{ \"title\" : \"a?b\", \"n\" : 1.0 }",
		  "{ \"title\" : \"a?b\", \"n\" : 1.0 }" },
		/* not JSON */
		{ "url=https://bob:pw@a.test/o", "url=https://a.test/o" },
		{ "{\"password\":\"pw\"",
		  "(not JSON, and it may hold a secret: not shown)" },
		{ "plain text", "plain text" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++)
		check_row(&rows[i], gctl_api_json_redact(rows[i].text));
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/redact/url", test_url);
	g_test_add_func("/redact/argument", test_arg);
	g_test_add_func("/redact/text", test_text);
	g_test_add_func("/redact/request-url", test_request_url);
	g_test_add_func("/redact/option-error", test_option_error);
	g_test_add_func("/redact/words", test_words);
	g_test_add_func("/redact/body", test_body);

	return g_test_run();
}
