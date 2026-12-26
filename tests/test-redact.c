/*
 * test-redact.c - Tests for what gitctl prints of a URL (VENTURE #953, #957)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include "core/gitctl-redact-private.h"

#include <string.h>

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
	/* with '?' or '#' nobody can tell which part is the secret */
	{ "https://bob:p?w@a.test/o/r", "https://***" },
	{ "https://bob:p#w@a.test/o/r?q", "https://***" },
	{ "https://a.test/o/r?token=pw@pw", "https://***" },
	{ "a.test/o/r#pw@pw", "***" },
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
	{ "bob:p?w@a.test/o/r", "***" },
	{ "git@a.test:/o/r?token=pw@pw", "***" },
	{ "git@a.test:r?token=pw@pw", "***" },
	/* a slash is missing, or it is inside of a refspec */
	{ "ssh:/bob:pw@a.test/o", "a.test/o" },
	{ "pull/http:/bob:pw@a.test/o/head:pr-http:/bob:pw@a.test/o",
	  "a.test/o" },
	/* no address, or nothing secret in it */
	{ "git@a.test:o/r.git", "git@a.test:o/r.git" },
	{ "me@a.test", "me@a.test" },
	{ "@scope/x", "@scope/x" },
	{ "v1@{2}", "v1@{2}" },
	{ "o/r", "o/r" },
	{ "a.test:/srv/r.git", "a.test:/srv/r.git" },
	{ "git@a.test:/srv/r.git", "git@a.test:/srv/r.git" },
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
	/* one slash only */
	{ "of 'http:/bob:pw@a.test/o?t=pw' and HTTPS:/pw@b.test/",
	  "of 'http:/a.test/o' and HTTPS:/b.test/" },
	{ "{\"u\":\"http:\\/bob:pw@a.test\\/o\"}",
	  "{\"u\":\"http:\\/a.test\\/o\"}" },
	{ "http: x@y a:/b@c :/d@e", "http: x@y a:/b@c :/d@e" },
	/* more than one in a word, and an '@' before the first */
	{ "a@b://c@d://e@f?g://h i://j@k", "a@b://f i://k" },
	{ "a@b://c://d?e'://f?g", "a@b://c://d'://f" },
	{ "x://a@b?c'://d", "x://b'://d" },
	{ "of 'https://a.test/o?token=pw@pw' now", "of 'https://*** now" },
	{ "https://bob:p#w@a.test/o", "https://***" },
	/* a '"' in a password, and one that closes a string (VENTURE #1003) */
	{ "of 'https://bob:p\"w@a.test/o' now", "of 'https://a.test/o' now" },
	{ "https://bob:p\"\"w@a.test/o", "https://a.test/o" },
	{ "https://bob:p\",w@a.test/o?t=p\"w", "https://a.test/o" },
	{ "{\"u\":\"https://a.test/o?t=pw\",\"m\":\"x@y\"}",
	  "{\"u\":\"https://a.test/o\",\"m\":\"x@y\"}" },
	{ "[\"https://a.test/o\"],{\"m\":\"x@y\"}",
	  "[\"https://a.test/o\"],{\"m\":\"x@y\"}" },
	{ "{\\\"u\\\":\\\"https://a.test/o\\\",\\\"m\\\":\\\"x@y\\\"}",
	  "{\\\"u\\\":\\\"https://a.test/o\\\",\\\"m\\\":\\\"x@y\\\"}" },
	{ "see \"https://a.test/o\". Ask x@y", "see \"https://a.test/o\". Ask x@y" },
	{ "x://", "x://" },
	{ "x://@", "x://" },
	{ "x:// y@z", "x:// y@z" },
	{ "", "" }
};

/* and with the query kept */
static const Row text_query_rows[] = {
	{ "see https://bob:pw@a.test/o?page=2#x",
	  "see https://a.test/o?page=2#x" },
	{ "see https://a.test/o?page=2", "see https://a.test/o?page=2" },
	{ "x://a@b://c x://d", "x://b://c x://d" },
	{ "of https://a.test/o?token=pw@pw now", "of https://*** now" },
	{ "https://bob:p?w@a.test/o", "https://***" }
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
	/* a slash is missing */
	{ "https://a.test/pulls/http:%2Fbob:pw%40b.test%2Fo",
	  "https://a.test/pulls/b.test/o" },
	{ "https://a.test/pulls/http:/bob:p?w@b.test/o",
	  "https://a.test/pulls/***" },
	{ "https://a.test/repos/a:b@c/issues?token=pw@pw",
	  "https://a.test/repos/***" },
	{ "https://a.test/x/http:/h/a?token=pw@pw", "https://a.test/x/***" },
	/* a '#' in the password (VENTURE #987) */
	{ "https://a.test/pulls/bob:pw#pw@b.test/o",
	  "https://a.test/pulls/***" },
	{ "https://a.test/pulls/bob%3Apw#pw%40b.test/o",
	  "https://a.test/pulls/***" },
	{ "https://a.test/x?clone=u:pw#https://z@h/o",
	  "https://a.test/x?clone=***" },
	{ "https://a.test/x?page=2&clone=u:pw#pw@h",
	  "https://a.test/x?page=2&clone=***" },
	{ "https://a.test/x#token=http:/pw@z", "https://a.test/x" },
	{ "https://a.test/x?a=1#token=http:/pw@z", "https://a.test/x?a=1" },
	{ "https://a.test/x?url=http:/bob:pw%40b.test/y&p=1",
	  "https://a.test/x?url=b.test/y&p=1" },
	{ "https://a.test/x?url=http:/bob:pw@b.test/y&p=1",
	  "https://a.test/x?url=***&p=1" },
	{ "https://a.test/x?url=http:/bob:p#w@b.test/y",
	  "https://a.test/x?url=***" },
	{ "https://a.test/x?a=b:/c#pw@x", "https://a.test/x?a=b:/c" },
	/* nor a scheme */
	{ "https://a.test/pulls/bob:pw%40b.test%2Fo",
	  "https://a.test/pulls/b.test/o" },
	{ "https://a.test/pulls/pw%40b.test%2Fo?page=2",
	  "https://a.test/pulls/b.test/o?page=2" },
	{ "https://a.test/pulls/o%2Fr%3Ftoken%3Dpw/x",
	  "https://a.test/pulls/o/r/x" },
	/* nor a scheme in a query value (VENTURE #1003) */
	{ "https://a.test/x?created_by=bob%3Apw%40b.test%2Fo&p=1",
	  "https://a.test/x?created_by=b.test/o&p=1" },
	{ "https://a.test/x?created_by=pw%40b.test%2Fo",
	  "https://a.test/x?created_by=b.test/o" },
	/* an '@' that starts a component is no user info */
	{ "https://a.test/contents/@types/node?ref=v1",
	  "https://a.test/contents/%40types/node?ref=v1" },
	{ "https://a.test/contents/pw@b.test/@types",
	  "https://a.test/contents/pw@b.test/%40types" },
	/* nothing secret: byte for byte */
	{ "https://a.test/projects/g%2Fs%2Fr/x%20y/v1%40%7B2%7D",
	  "https://a.test/projects/g%2Fs%2Fr/x%20y/v1%40%7B2%7D" },
	{ "https://a.test/u/me%40b.test/compare/a...bob:b?author=me@b.test",
	  "https://a.test/u/me%40b.test/compare/a...bob:b?author=me@b.test" },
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
		{ "{\"token\":[\"pw\"],\"secret\":{\"a\":\"pw\"},"
		  "\"password\":5,\"api_key\":null}",
		  "{\"token\":\"***\",\"secret\":\"***\","
		  "\"password\":\"***\",\"api_key\":null}" },
		{ "{\"passwd\":\"pw\",\"passphrase\":\"pw\",\"api_key\":\"pw\"}",
		  "{\"passwd\":\"***\",\"passphrase\":\"***\","
		  "\"api_key\":\"***\"}" },
		{ "{\"apikey\":\"pw\",\"private_key\":\"pw\",\"credentials\":"
		  "\"pw\",\"key\":\"ssh-rsa AAAA\"}",
		  "{\"apikey\":\"***\",\"private_key\":\"***\","
		  "\"credentials\":\"***\",\"key\":\"ssh-rsa AAAA\"}" },
		{ "{\"access_key\":\"pw\",\"private-key\":\"pw\","
		  "\"clientKey\":\"pw\",\"db_pass\":\"pw\"}",
		  "{\"access_key\":\"***\",\"private-key\":\"***\","
		  "\"clientKey\":\"***\",\"db_pass\":\"***\"}" },
		/* nothing to leave out: the same values, serialized again */
		{ "{ \"title\" : \"a?b\", \"n\" : 1.5 }",
		  "{\"title\":\"a?b\",\"n\":1.5}" },
		/* twice the same member: the parser keeps the last one */
		{ "{\"password\":\"pw\",\"password\":null}",
		  "{\"password\":null}" },
		{ "{\"pass\\u0077ord\":\"pw\",\"password\":null}",
		  "{\"password\":null}" },
		{ "{\"u\":\"https://bob:pw@a.test/\",\"u\":1}", "{\"u\":1}" },
		{ "", "" },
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

/* the names that are taken for those of a secret (VENTURE #1003) */
static void
test_names(void)
{
	static const gchar *secret[] = {
		"pwd", "DB_PWD", "pass", "smtp-pass", "access_key",
		"accessKey", "secret_access_key", "api-key", "X-Api-Key",
		"private-key", "client_key", "auth", "http_auth",
		"signature", "X-Amz-Signature", "auth_username", "private_token"
	};
	static const gchar *plain[] = {
		"author", "authors", "author_id", "created_by", "bypass",
		"passed", "key", "keys", "public_key", "sign", "assignee",
		"assignee_username", ""
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(secret); i++) {
		if (!gctl_name_is_secret(secret[i]))
			g_error("\"%s\" is not taken for a secret", secret[i]);
	}
	for (i = 0; i < G_N_ELEMENTS(plain); i++) {
		if (gctl_name_is_secret(plain[i]))
			g_error("\"%s\" is taken for a secret", plain[i]);
	}
}

/* what is printed of a request passes the filter of stderr as well */
static void
test_request_on_stderr(void)
{
	static const Row rows[] = {
		{ "https://a.test/contents/@types/node",
		  "GET https://a.test/contents/%40types/node" },
		{ "https://a.test/x/pw@b.test/@types",
		  "GET https://b.test/%40types" },
		{ "https://a.test/x?created_by=bob%3Apw%40b.test%2Fo",
		  "GET https://a.test/x?created_by=b.test/o" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *shown = NULL;
		g_autofree gchar *line = NULL;

		shown = gctl_request_url_for_message(rows[i].text);
		line = g_strconcat("GET ", shown, NULL);
		check_row(&rows[i], gctl_text_for_message(line, FALSE));
	}
}

/* a repository whose owner or name is any word */
static void
test_repo(void)
{
	static const struct {
		const gchar *owner;
		const gchar *repo;
		const gchar *shown;
	} rows[] = {
		{ "o", "r", "o/r" },
		{ "g/s", "r", "g/s/r" },
		{ "pw@a.test", "r", "a.test/r" },
		{ "o", "r?token=pw", "o/r" },
		{ "https://bob:pw@a.test/o?t=pw", "r", "https://a.test/o" },
		{ "o", "https://bob:pw@a.test/x#pw", "o/https://a.test/x" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *shown = NULL;

		shown = gctl_repo_for_message(rows[i].owner, rows[i].repo);
		g_assert_cmpstr(shown, ==, rows[i].shown);
	}
}

/*
 * A password with a '?' in it, and a token with an '@' in it: no function
 * prints a part of either (VENTURE #983).
 */
static void
test_ambiguous(void)
{
	static const gchar *urls[] = {
		"https://u:QQPW?QQPW@h.test/a",
		"https://h.test/a?token=QQPW@QQPW"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(urls); i++) {
		g_autofree gchar *option = g_strconcat("--url=", urls[i], NULL);
		g_autofree gchar *said = g_strdup_printf("no '%s'", urls[i]);
		gchar *argv[] = { (gchar *)"gitctl", option, NULL };
		gchar *shown[] = {
			gctl_url_for_message(urls[i]),
			gctl_arg_for_message(urls[i]),
			gctl_arg_for_message(option),
			gctl_repo_for_message(urls[i], "r"),
			gctl_repo_for_message("o", urls[i]),
			gctl_text_for_message(said, TRUE),
			gctl_text_for_message(said, FALSE),
			gctl_text_hide_arg(said, urls[i]),
			gctl_option_error_for_message(said, argv),
			gctl_request_url_for_message(urls[i]),
			gctl_words_for_message(option)
		};
		guint j;

		for (j = 0; j < G_N_ELEMENTS(shown); j++) {
			if (strstr(shown[j], "QQPW") != NULL)
				g_error("function %u of \"%s\" shows \"%s\"",
					j, urls[i], shown[j]);
			g_free(shown[j]);
		}
	}
}

/* ── the time grows with the length only ─────────────────────────────────── */

/*
 * So generous that a loaded machine does not reach it, and so big that
 * looking for something up to the end each time takes minutes.
 */
#define BIG_LIMIT (60 * G_USEC_PER_SEC)
#define BIG_SIZE (8 * 1024 * 1024)

static gchar *
show_text(const gchar *text)
{
	return gctl_text_for_message(text, FALSE);
}

static gchar *
show_text_no_query(const gchar *text)
{
	return gctl_text_for_message(text, TRUE);
}

static gchar *
show_hidden_arg(const gchar *text)
{
	return gctl_text_hide_arg(text, "bob:pw@a.test/x");
}

/* a body with as many secret members as @text has characters / 16 */
static gchar *
show_many_secrets(const gchar *text)
{
	g_autoptr(GString) body = NULL;
	gsize n;
	gsize i;

	body = g_string_new("{\"a\":1");
	n = strlen(text) / 16;
	for (i = 0; i < n; i++)
		g_string_append_printf(body, ",\"token%u\":\"x\"", (guint)i);
	g_string_append_c(body, '}');
	return gctl_api_json_redact(body->str);
}

typedef struct {
	const gchar *name;
	gchar *(*show)(const gchar *text);
	const gchar *head;
	const gchar *unit;	/* repeated until the text is that big */
} BigText;

#define BIG_TEXT(name, head, unit) \
	{ name "/with-query", show_text, head, unit }, \
	{ name "/no-query", show_text_no_query, head, unit }

static const BigText big_texts[] = {
	BIG_TEXT("plain", "", "a"),
	BIG_TEXT("separator", "", "://"),
	BIG_TEXT("separator-query", "", "://?'"),
	BIG_TEXT("separator-at", "", "://@"),
	BIG_TEXT("escaped", "", ":\\/\\/"),
	BIG_TEXT("colon", "", ":"),
	BIG_TEXT("quote", "x://", "\""),
	BIG_TEXT("quote-comma", "x://a\"", ","),
	BIG_TEXT("quote-separator", "", "://\",a"),
	BIG_TEXT("one-slash", "", "http:/"),
	BIG_TEXT("query", "?a=://", "&a=://"),
	{ "request/query", gctl_request_url_for_message,
	  "https://a.test/x?a=://", "&a=://" },
	{ "request/query-at", gctl_request_url_for_message,
	  "https://a.test/x?a=://@", "&a=://" },
	{ "request/path", gctl_request_url_for_message,
	  "https://a.test/x", "/a:b" },
	{ "argument/at", gctl_arg_for_message, "", "@" },
	{ "argument/separator", gctl_arg_for_message, "", "://@" },
	{ "words", gctl_words_for_message, "", "a@b/c " },
	{ "hidden-argument", show_hidden_arg, "", "bob:pw@a.test/" },
	{ "body-secrets", show_many_secrets, "", "x" },
	{ "body", gctl_api_json_redact, "{\"a\":\"x ", "://" }
};

static void
test_big_text(gconstpointer data)
{
	const BigText *c = data;

	if (g_test_subprocess()) {
		g_autoptr(GString) text = NULL;
		g_autofree gchar *shown = NULL;

		text = g_string_new(c->head);
		while (text->len < BIG_SIZE)
			g_string_append(text, c->unit);
		shown = c->show(text->str);
		g_assert_nonnull(shown);
		return;
	}
	/* a time limit needs another process */
	g_test_trap_subprocess(NULL, BIG_LIMIT, G_TEST_SUBPROCESS_DEFAULT);
	g_test_trap_assert_passed();
}

int
main(int argc, char *argv[])
{
	guint i;

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/redact/url", test_url);
	g_test_add_func("/redact/argument", test_arg);
	g_test_add_func("/redact/text", test_text);
	g_test_add_func("/redact/request-url", test_request_url);
	g_test_add_func("/redact/option-error", test_option_error);
	g_test_add_func("/redact/words", test_words);
	g_test_add_func("/redact/body", test_body);
	g_test_add_func("/redact/names", test_names);
	g_test_add_func("/redact/request-on-stderr", test_request_on_stderr);
	g_test_add_func("/redact/repo", test_repo);
	g_test_add_func("/redact/ambiguous", test_ambiguous);
	for (i = 0; i < G_N_ELEMENTS(big_texts); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/redact/big/", big_texts[i].name, NULL);
		g_test_add_data_func(path, &big_texts[i], test_big_text);
	}

	return g_test_run();
}
