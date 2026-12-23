/*
 * test-remote-url.c - Tests for owner/repo path splitting
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include "core/gitctl-remote-url-private.h"
#include "commands/gitctl-cmd-common-private.h"

static void
assert_split_ok(
	const gchar *slug,
	const gchar *expect_owner,
	const gchar *expect_repo
){
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;

	g_assert_true(gctl_split_owner_repo_slug(slug, &owner, &repo));
	g_assert_cmpstr(owner, ==, expect_owner);
	g_assert_cmpstr(repo, ==, expect_repo);
}

static void
test_split_two_segment(void)
{
	assert_split_ok("alice/tools", "alice", "tools");
	assert_split_ok("alice/tools.git", "alice", "tools");
}

static void
test_split_nested_namespace(void)
{
	assert_split_ok("group/sub/tools", "group/sub", "tools");
	assert_split_ok("group/sub/deep/tools.git", "group/sub/deep", "tools");
}

static void
test_split_rejects_short(void)
{
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;

	g_assert_false(gctl_split_owner_repo_slug("onlyrepo", &owner, &repo));
	g_assert_false(gctl_split_owner_repo_slug("", &owner, &repo));
	g_assert_false(gctl_split_owner_repo_slug(NULL, &owner, &repo));
	g_assert_false(gctl_split_owner_repo_slug("owner/", &owner, &repo));
	g_assert_false(gctl_split_owner_repo_slug("/repo", &owner, &repo));
}

static void
test_split_path_segments_trailing_empty(void)
{
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;

	parts = g_strsplit("group/sub/tools.git/", "/", 0);
	g_assert_true(gctl_split_owner_repo(parts, &owner, &repo));
	g_assert_cmpstr(owner, ==, "group/sub");
	g_assert_cmpstr(repo, ==, "tools");
}

static void
test_json_escape(void)
{
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *slash = NULL;
	g_autofree gchar *nl = NULL;
	g_autofree gchar *empty = NULL;

	quoted = gctl_api_json_escape("say \"hi\"");
	g_assert_cmpstr(quoted, ==, "say \\\"hi\\\"");

	slash = gctl_api_json_escape("a\\b");
	g_assert_cmpstr(slash, ==, "a\\\\b");

	nl = gctl_api_json_escape("a\nb");
	g_assert_cmpstr(nl, ==, "a\\nb");

	empty = gctl_api_json_escape(NULL);
	g_assert_cmpstr(empty, ==, "");
}

/*
 * What git reads as a repository on a server, and nothing else
 * (VENTURE #959).  @want is "host owner repo", or NULL if @url is refused.
 */
static void
test_mirror_url(void)
{
	static const struct {
		const gchar *url;
		const gchar *want;
	} rows[] = {
		{ "https://h.test/dst/copy.git", "h.test dst copy" },
		{ "http://h.test/dst/copy", "h.test dst copy" },
		{ "https://h.test/group/sub/copy.git/", "h.test group/sub copy" },
		{ "https://h.test:8443/dst/copy.git", "h.test dst copy" },
		{ "https://bob:p%40w@h.test/dst/copy.git", "h.test dst copy" },
		{ "HTTPS://u@h.test:443/dst/copy.git", "h.test dst copy" },
		{ "Http://h.test/dst/copy.git", "h.test dst copy" },
		{ "SSH://git@h.test:2222/dst/copy.git", "h.test dst copy" },
		{ "ssh://h.test/dst/copy.git", "h.test dst copy" },
		{ "git@h.test:dst/copy.git", "h.test dst copy" },
		{ "h.test:dst/copy.git", "h.test dst copy" },
		{ "git@h.test:/dst/copy.git", "h.test dst copy" },
		{ "git@[::1]:dst/copy.git", "::1 dst copy" },
		{ "[::1]:dst/copy.git", "::1 dst copy" },
		{ "ssh://git@[::1]:22/dst/copy.git", "::1 dst copy" },

		{ "file:///srv/pub@h.test:dst/copy.git", NULL },
		{ "FILE:///srv/dst/copy.git", NULL },
		{ "/srv/a@h.test:dst/copy.git", NULL },
		{ "./a@h.test:dst/copy.git", NULL },
		{ "../dst/copy.git", NULL },
		{ "srv/a@h.test:dst/copy.git", NULL },
		{ "C:/dst/copy.git", NULL },
		{ "ext::sh@h.test:dst/copy", NULL },
		{ "ext::sh -c x% h.test:dst/copy", NULL },
		{ "https::https://h.test/dst/copy.git", NULL },
		{ "::h.test/dst/copy", NULL },
		{ "git://h.test/dst/copy.git", NULL },
		{ "git://a@h.test:dst/copy.git", NULL },
		{ "git+ssh://git@h.test/dst/copy.git", NULL },
		{ "ftp://h.test/dst/copy.git", NULL },
		{ "://h.test/dst/copy.git", NULL },
		{ "a@h.test:x://dst/copy.git", NULL },
		{ "https://h.test/copy.git", NULL },
		{ "https:///dst/copy.git", NULL },
		{ "https://h.test/dst/../pub/copy.git", NULL },
		{ "https://h.test/dst/%2e%2e/pub/copy.git", NULL },
		{ "https://h.test/dst%2Fcopy/x.git", NULL },
		{ "https://h.test/dst/copy.git?a=/b/c", NULL },
		{ "https://h.test/dst/copy#/b/c", NULL },
		{ "ssh://h.test%2Fdst%2Fpub@x.test/dst/copy.git", NULL },
		{ "git@h.test:dst/../pub/copy.git", NULL },
		{ "git@:dst/copy.git", NULL },
		{ "[evil.test]@h.test:dst/copy.git", NULL },
		{ "@[evil.test]@h.test:dst/copy.git", NULL },
		{ "a@[evil.test]b@h.test:dst/copy.git", NULL },
		{ "evil]@h.test:dst/copy.git", NULL },
		{ "[git@h.test:22]:dst/copy.git", NULL },
		{ "[git@h.test]:dst/copy.git", NULL },
		{ "ssh://[evil.test]@h.test/dst/copy.git", NULL },
		{ "ssh://a@[evil.test]@h.test/dst/copy.git", NULL },
		/* behind the last '@', in the owner or the name */
		{ "git@git.mine.test:me/x@[evil.test]:c.git", NULL },
		{ "ssh://git@git.mine.test/me/a@[evil.test]/b/c.git", NULL },
		{ "git@h.test:me[x/copy.git", NULL },
		{ "git@h.test:me]x/copy.git", NULL },
		{ "git@h.test:me/co[py.git", NULL },
		{ "git@h.test:me/co]py.git", NULL },
		{ "copy", NULL },
		{ "", NULL }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *host = NULL;
		g_autofree gchar *owner = NULL;
		g_autofree gchar *repo = NULL;
		g_autofree gchar *got = NULL;

		if (gctl_cmd_parse_mirror_url(rows[i].url, &host, &owner,
		                              &repo))
			got = g_strjoin(" ", host, owner, repo, NULL);
		else
			g_assert_true(host == NULL && owner == NULL &&
			              repo == NULL);
		if (g_strcmp0(got, rows[i].want) != 0)
			g_error("%s: got %s, not %s", rows[i].url,
				got != NULL ? got : "nothing",
				rows[i].want != NULL ? rows[i].want : "nothing");
	}
}

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/remote-url/two-segment", test_split_two_segment);
	g_test_add_func("/remote-url/nested-namespace", test_split_nested_namespace);
	g_test_add_func("/remote-url/rejects-short", test_split_rejects_short);
	g_test_add_func("/remote-url/trailing-empty", test_split_path_segments_trailing_empty);
	g_test_add_func("/remote-url/json-escape", test_json_escape);
	g_test_add_func("/remote-url/mirror-url", test_mirror_url);

	return g_test_run();
}
