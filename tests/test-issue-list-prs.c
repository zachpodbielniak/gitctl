/*
 * test-issue-list-prs.c - Tests for dropping PRs from issue lists
 *
 * The issues endpoints of GitHub, Forgejo and Gitea also return pull
 * requests.  GitHub marks a PR with a "pull_request" member and leaves
 * it out of plain issues; Forgejo and Gitea send "pull_request": null
 * on every plain issue and an object on a PR.  "issue list" must keep
 * the plain issues and drop only the PRs.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <string.h>

/* Shape of GET /api/v1/repos/{owner}/{repo}/issues on Forgejo/Gitea. */
#define FORGEJO_ISSUES \
	"[" \
	"{\"id\":101,\"url\":\"https://git.example/api/v1/repos/acme/widget/issues/3\"," \
	" \"html_url\":\"https://git.example/acme/widget/issues/3\",\"number\":3," \
	" \"user\":{\"id\":1,\"login\":\"acme\"},\"title\":\"Third issue\"," \
	" \"body\":\"\",\"labels\":[],\"milestone\":null,\"assignee\":null," \
	" \"assignees\":null,\"state\":\"open\",\"is_locked\":false,\"comments\":0," \
	" \"created_at\":\"2026-12-01T10:00:00Z\",\"updated_at\":\"2026-12-01T10:00:00Z\"," \
	" \"closed_at\":null,\"due_date\":null,\"pull_request\":null," \
	" \"repository\":{\"id\":7,\"name\":\"widget\",\"owner\":\"acme\",\"full_name\":\"acme/widget\"}}," \
	"{\"id\":100,\"url\":\"https://git.example/api/v1/repos/acme/widget/issues/2\"," \
	" \"html_url\":\"https://git.example/acme/widget/pulls/2\",\"number\":2," \
	" \"user\":{\"id\":1,\"login\":\"acme\"},\"title\":\"A pull request\"," \
	" \"body\":\"\",\"labels\":[],\"milestone\":null,\"assignee\":null," \
	" \"assignees\":null,\"state\":\"open\",\"is_locked\":false,\"comments\":0," \
	" \"created_at\":\"2026-11-30T10:00:00Z\",\"updated_at\":\"2026-11-30T10:00:00Z\"," \
	" \"closed_at\":null,\"due_date\":null," \
	" \"pull_request\":{\"merged\":false,\"merged_at\":null,\"draft\":false," \
	"  \"html_url\":\"https://git.example/acme/widget/pulls/2\"}," \
	" \"repository\":{\"id\":7,\"name\":\"widget\",\"owner\":\"acme\",\"full_name\":\"acme/widget\"}}," \
	"{\"id\":99,\"url\":\"https://git.example/api/v1/repos/acme/widget/issues/1\"," \
	" \"html_url\":\"https://git.example/acme/widget/issues/1\",\"number\":1," \
	" \"user\":{\"id\":2,\"login\":\"alice\"},\"title\":\"First issue\"," \
	" \"body\":\"text\",\"labels\":[],\"milestone\":null,\"assignee\":null," \
	" \"assignees\":null,\"state\":\"open\",\"is_locked\":false,\"comments\":1," \
	" \"created_at\":\"2026-11-29T10:00:00Z\",\"updated_at\":\"2026-11-29T10:00:00Z\"," \
	" \"closed_at\":null,\"due_date\":null,\"pull_request\":null," \
	" \"repository\":{\"id\":7,\"name\":\"widget\",\"owner\":\"acme\",\"full_name\":\"acme/widget\"}}" \
	"]"

/* GitHub: no "pull_request" member on a plain issue, an object on a PR. */
#define GITHUB_ISSUES \
	"[" \
	"{\"id\":11,\"number\":5,\"title\":\"Plain issue\",\"state\":\"open\"," \
	" \"user\":{\"login\":\"alice\"}," \
	" \"html_url\":\"https://github.com/a/b/issues/5\"}," \
	"{\"id\":10,\"number\":4,\"title\":\"A PR\",\"state\":\"open\"," \
	" \"user\":{\"login\":\"alice\"}," \
	" \"html_url\":\"https://github.com/a/b/pull/4\"," \
	" \"pull_request\":{\"url\":\"https://api.github.com/repos/a/b/pulls/4\"," \
	"  \"html_url\":\"https://github.com/a/b/pull/4\"}}" \
	"]"

static GctlModuleManager *shared_mgr = NULL;
static gboolean modules_available = FALSE;

static GctlForge *
get_forge(GctlForgeType forge_type)
{
	GctlForge *forge;

	if (!modules_available) {
		g_test_skip("Module directory not available");
		return NULL;
	}

	forge = gctl_module_manager_find_forge(shared_mgr, forge_type);
	if (forge == NULL)
		g_test_skip("Forge module not loaded");
	return forge;
}

static void
assert_issue_numbers(GPtrArray *resources, gint first, gint second)
{
	g_assert_nonnull(resources);
	g_assert_cmpuint(resources->len, ==, 2);
	g_assert_cmpint(gctl_resource_get_number(
		(GctlResource *)g_ptr_array_index(resources, 0)), ==, first);
	g_assert_cmpint(gctl_resource_get_number(
		(GctlResource *)g_ptr_array_index(resources, 1)), ==, second);
}

/* Forgejo/Gitea dialect: null pull_request is a plain issue. */
static void
test_gitea_dialect_null_pull_request(void)
{
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;

	resources = gctl_api_parse_list(GCTL_API_DIALECT_GITEA,
		GCTL_RESOURCE_KIND_ISSUE, FORGEJO_ISSUES, &error);
	g_assert_no_error(error);
	assert_issue_numbers(resources, 3, 1);
	g_assert_cmpstr(gctl_resource_get_title(
		(GctlResource *)g_ptr_array_index(resources, 0)), ==,
		"Third issue");
}

/* GitHub shape keeps working: no member is an issue, member is a PR. */
static void
test_github_dialect_member_marks_pr(void)
{
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;

	resources = gctl_api_parse_list(GCTL_API_DIALECT_GITHUB,
		GCTL_RESOURCE_KIND_ISSUE, GITHUB_ISSUES, &error);
	g_assert_no_error(error);
	g_assert_nonnull(resources);
	g_assert_cmpuint(resources->len, ==, 1);
	g_assert_cmpint(gctl_resource_get_number(
		(GctlResource *)g_ptr_array_index(resources, 0)), ==, 5);
}

/* "pull_request": null on GitHub is not a PR either. */
static void
test_github_dialect_null_pull_request(void)
{
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;

	resources = gctl_api_parse_list(GCTL_API_DIALECT_GITHUB,
		GCTL_RESOURCE_KIND_ISSUE, FORGEJO_ISSUES, &error);
	g_assert_no_error(error);
	assert_issue_numbers(resources, 3, 1);
}

/* The forge modules "issue list" goes through. */
static void
check_module_issue_list(GctlForgeType type)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;

	forge = get_forge(type);
	if (forge == NULL)
		return;

	resources = gctl_forge_parse_list_output(forge,
		GCTL_RESOURCE_KIND_ISSUE, FORGEJO_ISSUES, &error);
	g_assert_no_error(error);
	assert_issue_numbers(resources, 3, 1);
}

static void
test_forgejo_module_issue_list(void)
{
	check_module_issue_list(GCTL_FORGE_TYPE_FORGEJO);
}

static void
test_gitea_module_issue_list(void)
{
	check_module_issue_list(GCTL_FORGE_TYPE_GITEA);
}

/* Forgejo/Gitea issue list asks the server for issues only. */
static void
check_issue_list_request(GctlForgeType type)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *url;

	forge = get_forge(type);
	if (forge == NULL)
		return;

	ctx = gctl_forge_context_new(type, NULL, "acme", "widget",
		"git.example", NULL);
	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("state"), g_strdup("open"));

	req = gctl_forge_build_request(forge, GCTL_RESOURCE_KIND_ISSUE,
		GCTL_VERB_LIST, ctx, params, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);

	url = gctl_http_request_get_url(req);
	g_test_message("issue list URL: %s", url);
	g_assert_nonnull(strstr(url, "/repos/acme/widget/issues?"));
	g_assert_nonnull(strstr(url, "type=issues"));
	g_assert_nonnull(strstr(url, "state=open"));
}

static void
test_forgejo_request_type_issues(void)
{
	check_issue_list_request(GCTL_FORGE_TYPE_FORGEJO);
}

static void
test_gitea_request_type_issues(void)
{
	check_issue_list_request(GCTL_FORGE_TYPE_GITEA);
}

int
main(int argc, char *argv[])
{
	g_autoptr(GError) error = NULL;

	g_test_init(&argc, &argv, NULL);

	shared_mgr = gctl_module_manager_new();
	modules_available = gctl_module_manager_load_from_directory(
		shared_mgr, GCTL_DEV_MODULE_DIR, &error);

	g_test_add_func("/issue-list-prs/gitea-dialect/null-pull-request",
		test_gitea_dialect_null_pull_request);
	g_test_add_func("/issue-list-prs/github-dialect/member-marks-pr",
		test_github_dialect_member_marks_pr);
	g_test_add_func("/issue-list-prs/github-dialect/null-pull-request",
		test_github_dialect_null_pull_request);
	g_test_add_func("/issue-list-prs/forgejo/module-issue-list",
		test_forgejo_module_issue_list);
	g_test_add_func("/issue-list-prs/gitea/module-issue-list",
		test_gitea_module_issue_list);
	g_test_add_func("/issue-list-prs/forgejo/request-type-issues",
		test_forgejo_request_type_issues);
	g_test_add_func("/issue-list-prs/gitea/request-type-issues",
		test_gitea_request_type_issues);

	return g_test_run();
}
