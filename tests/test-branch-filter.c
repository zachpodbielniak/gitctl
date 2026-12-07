/*
 * test-branch-filter.c - Tests for mirror branch filter helpers
 *
 * Covers gctl_cmd_normalize_branch_filter(), which folds every
 * --branches occurrence into the comma-separated form Forgejo stores,
 * and gctl_cmd_branch_filter_to_regex(), which translates that glob
 * filter into the regex GitLab matches branch names against.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include "commands/gitctl-cmd-common-private.h"

/* ── Helpers ─────────────────────────────────────────────────────────── */

/*
 * make_strv:
 *
 * Builds a NULL-terminated string vector from up to three literals,
 * mimicking what G_OPTION_ARG_STRING_ARRAY hands back for a repeated
 * flag.  Pass NULL to end the list early.
 */
static gchar **
make_strv(const gchar *a, const gchar *b, const gchar *c)
{
	g_autoptr(GPtrArray) items = NULL;

	items = g_ptr_array_new_with_free_func(g_free);

	if (a != NULL)
		g_ptr_array_add(items, g_strdup(a));
	if (b != NULL)
		g_ptr_array_add(items, g_strdup(b));
	if (c != NULL)
		g_ptr_array_add(items, g_strdup(c));

	g_ptr_array_add(items, NULL);

	return (gchar **)g_ptr_array_free(g_steal_pointer(&items), FALSE);
}

/* ── normalize ───────────────────────────────────────────────────────── */

/* A single branch name passes through unchanged */
static void
test_normalize_single(void)
{
	g_auto(GStrv) input = NULL;
	g_autofree gchar *filter = NULL;

	input = make_strv("master", NULL, NULL);
	filter = gctl_cmd_normalize_branch_filter(input);

	g_assert_cmpstr(filter, ==, "master");
}

/* One flag carrying a comma-separated list, as in the Forgejo docs */
static void
test_normalize_comma_list(void)
{
	g_auto(GStrv) input = NULL;
	g_autofree gchar *filter = NULL;

	input = make_strv("master,fix/*", NULL, NULL);
	filter = gctl_cmd_normalize_branch_filter(input);

	g_assert_cmpstr(filter, ==, "master,fix/*");
}

/* Spaces around branch names are trimmed */
static void
test_normalize_trims_spaces(void)
{
	g_auto(GStrv) input = NULL;
	g_autofree gchar *filter = NULL;

	input = make_strv("  master ,  fix/*  ", NULL, NULL);
	filter = gctl_cmd_normalize_branch_filter(input);

	g_assert_cmpstr(filter, ==, "master,fix/*");
}

/* A repeated flag is flattened into one filter */
static void
test_normalize_repeated_flag(void)
{
	g_auto(GStrv) input = NULL;
	g_autofree gchar *filter = NULL;

	input = make_strv("master", "fix/*,dev", NULL);
	filter = gctl_cmd_normalize_branch_filter(input);

	g_assert_cmpstr(filter, ==, "master,fix/*,dev");
}

/* Empty entries are dropped rather than producing stray commas */
static void
test_normalize_drops_empty(void)
{
	g_auto(GStrv) input = NULL;
	g_autofree gchar *filter = NULL;

	input = make_strv("master,,  ,dev", NULL, NULL);
	filter = gctl_cmd_normalize_branch_filter(input);

	g_assert_cmpstr(filter, ==, "master,dev");
}

/* No flag, an empty vector, or nothing but separators means "all branches" */
static void
test_normalize_none(void)
{
	g_auto(GStrv) empty = NULL;
	g_auto(GStrv) blank = NULL;
	g_autofree gchar *from_blank = NULL;

	g_assert_null(gctl_cmd_normalize_branch_filter(NULL));

	empty = make_strv(NULL, NULL, NULL);
	g_assert_null(gctl_cmd_normalize_branch_filter(empty));

	blank = make_strv("  ,  ", NULL, NULL);
	from_blank = gctl_cmd_normalize_branch_filter(blank);
	g_assert_null(from_blank);
}

/* ── glob to regex ───────────────────────────────────────────────────── */

/* A plain branch name is anchored, not turned into a substring match */
static void
test_regex_single(void)
{
	g_autofree gchar *regex = NULL;

	regex = gctl_cmd_branch_filter_to_regex("master");

	g_assert_cmpstr(regex, ==, "^(master)$");
}

/* The documented example, "master,fix/" then "*": matches fix/add-foo, not other trees */
static void
test_regex_glob(void)
{
	g_autofree gchar *regex = NULL;

	regex = gctl_cmd_branch_filter_to_regex("master,fix/*");

	g_assert_cmpstr(regex, ==, "^(master|fix/.*)$");
}

/* "?" is a single-character wildcard */
static void
test_regex_single_char_wildcard(void)
{
	g_autofree gchar *regex = NULL;

	regex = gctl_cmd_branch_filter_to_regex("v?");

	g_assert_cmpstr(regex, ==, "^(v.)$");
}

/* Regex metacharacters in branch names must match literally */
static void
test_regex_escapes_metacharacters(void)
{
	g_autofree gchar *regex = NULL;

	regex = gctl_cmd_branch_filter_to_regex("release-1.0,a+b");

	g_assert_cmpstr(regex, ==, "^(release-1\\.0|a\\+b)$");
}

/* Nothing to filter on yields no regex at all */
static void
test_regex_none(void)
{
	g_assert_null(gctl_cmd_branch_filter_to_regex(NULL));
	g_assert_null(gctl_cmd_branch_filter_to_regex(""));
	g_assert_null(gctl_cmd_branch_filter_to_regex(",,"));
}

/*
 * The generated regex must actually behave: the Forgejo doc's example
 * pushes main and feature/add-foo but not security/fix-alpha.
 */
static void
test_regex_matches_expected_branches(void)
{
	g_autofree gchar *pattern = NULL;
	g_autoptr(GRegex) regex = NULL;
	g_autoptr(GError) error = NULL;

	pattern = gctl_cmd_branch_filter_to_regex("main,feature/*");
	g_assert_nonnull(pattern);

	regex = g_regex_new(pattern, 0, 0, &error);
	g_assert_no_error(error);
	g_assert_nonnull(regex);

	g_assert_true(g_regex_match(regex, "main", 0, NULL));
	g_assert_true(g_regex_match(regex, "feature/add-foo", 0, NULL));
	g_assert_false(g_regex_match(regex, "security/fix-alpha", 0, NULL));

	/* Anchoring: a branch that merely contains "main" must not match */
	g_assert_false(g_regex_match(regex, "not-main-either", 0, NULL));
}

/* ── main ────────────────────────────────────────────────────────────── */

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/branch-filter/normalize/single",
		test_normalize_single);
	g_test_add_func("/branch-filter/normalize/comma-list",
		test_normalize_comma_list);
	g_test_add_func("/branch-filter/normalize/trims-spaces",
		test_normalize_trims_spaces);
	g_test_add_func("/branch-filter/normalize/repeated-flag",
		test_normalize_repeated_flag);
	g_test_add_func("/branch-filter/normalize/drops-empty",
		test_normalize_drops_empty);
	g_test_add_func("/branch-filter/normalize/none",
		test_normalize_none);

	g_test_add_func("/branch-filter/regex/single",
		test_regex_single);
	g_test_add_func("/branch-filter/regex/glob",
		test_regex_glob);
	g_test_add_func("/branch-filter/regex/single-char-wildcard",
		test_regex_single_char_wildcard);
	g_test_add_func("/branch-filter/regex/escapes-metacharacters",
		test_regex_escapes_metacharacters);
	g_test_add_func("/branch-filter/regex/none",
		test_regex_none);
	g_test_add_func("/branch-filter/regex/matches-expected-branches",
		test_regex_matches_expected_branches);

	return g_test_run();
}
