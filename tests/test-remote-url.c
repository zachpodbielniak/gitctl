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

	return g_test_run();
}
