/*
 * test-forge-build-argv.c - Tests for forge REST request builders
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <string.h>

static GctlModuleManager *shared_mgr = NULL;
static gboolean modules_available = FALSE;

static void
init_shared_modules(void)
{
	g_autoptr(GError) error = NULL;
	gboolean ok;

	shared_mgr = gctl_module_manager_new();
	ok = gctl_module_manager_load_from_directory(
		shared_mgr, GCTL_DEV_MODULE_DIR, &error);
	modules_available = ok;
}

static GctlForge *
get_forge(GctlForgeType forge_type)
{
	GctlForge *forge;

	if (!modules_available) {
		g_test_skip("Module directory not available");
		return NULL;
	}

	forge = gctl_module_manager_find_forge(shared_mgr, forge_type);
	if (forge == NULL) {
		g_test_skip("Forge module not loaded");
		return NULL;
	}

	return forge;
}

static GctlHttpRequest *
build_repo(
	GctlForgeType  type,
	GctlVerb       verb,
	const gchar   *owner,
	const gchar   *repo,
	GHashTable    *params
){
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	GctlHttpRequest *req;

	forge = get_forge(type);
	if (forge == NULL)
		return NULL;

	ctx = gctl_forge_context_new(
		type, NULL, owner, repo,
		(type == GCTL_FORGE_TYPE_GITHUB) ? "github.com" :
		(type == GCTL_FORGE_TYPE_GITLAB) ? "gitlab.com" :
		(type == GCTL_FORGE_TYPE_FORGEJO) ? "codeberg.org" :
		"gitea.com",
		NULL);

	req = gctl_forge_build_request(
		forge, GCTL_RESOURCE_KIND_REPO, verb, ctx, params, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	return req;
}

/*
 * build_release_create:
 * @type: the forge
 *
 * Builds "release create" with the params the CLI sends for
 * `release create -T v1 -t Title -n NOTES -d -p` (VENTURE #335).
 *
 * Returns: (transfer full) (nullable): the request, %NULL when skipped
 */
static GctlHttpRequest *
build_release_create(GctlForgeType type)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;
	GctlHttpRequest *req;

	forge = get_forge(type);
	if (forge == NULL)
		return NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("tag"), g_strdup("v1"));
	g_hash_table_insert(params, g_strdup("title"), g_strdup("Title"));
	g_hash_table_insert(params, g_strdup("notes"),
		g_strdup("line one\nline two"));
	g_hash_table_insert(params, g_strdup("draft"), g_strdup("true"));
	g_hash_table_insert(params, g_strdup("prerelease"), g_strdup("true"));

	ctx = gctl_forge_context_new(type, NULL, "me", "tools",
		(type == GCTL_FORGE_TYPE_GITHUB) ? "github.com" :
		(type == GCTL_FORGE_TYPE_GITLAB) ? "gitlab.com" :
		(type == GCTL_FORGE_TYPE_FORGEJO) ? "codeberg.org" :
		"gitea.com",
		NULL);

	req = gctl_forge_build_request(forge, GCTL_RESOURCE_KIND_RELEASE,
		GCTL_VERB_CREATE, ctx, params, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	return req;
}

/* notes, draft and prerelease reach a GitHub-style release body */
static void
check_release_create_github_style(GctlForgeType type)
{
	g_autoptr(GctlHttpRequest) req = NULL;
	const gchar *body;

	req = build_release_create(type);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	body = gctl_http_request_get_body(req);
	g_assert_nonnull(strstr(body, "\"tag_name\":\"v1\""));
	g_assert_nonnull(strstr(body, "\"name\":\"Title\""));
	g_assert_nonnull(strstr(body, "\"body\":\"line one\\nline two\""));
	g_assert_nonnull(strstr(body, "\"draft\":true"));
	g_assert_nonnull(strstr(body, "\"prerelease\":true"));
}

static void
test_github_release_create(void)
{
	check_release_create_github_style(GCTL_FORGE_TYPE_GITHUB);
}

static void
test_forgejo_release_create(void)
{
	check_release_create_github_style(GCTL_FORGE_TYPE_FORGEJO);
}

static void
test_gitea_release_create(void)
{
	check_release_create_github_style(GCTL_FORGE_TYPE_GITEA);
}

/* GitLab keeps the notes in "description"; it has no draft flag */
static void
test_gitlab_release_create(void)
{
	g_autoptr(GctlHttpRequest) req = NULL;
	const gchar *body;

	req = build_release_create(GCTL_FORGE_TYPE_GITLAB);
	if (req == NULL)
		return;

	body = gctl_http_request_get_body(req);
	g_assert_nonnull(strstr(body, "\"tag_name\":\"v1\""));
	g_assert_nonnull(strstr(body, "\"name\":\"Title\""));
	g_assert_nonnull(strstr(body,
		"\"description\":\"line one\\nline two\""));
}

static void
test_github_create_with_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_CREATE,
		"myorg", "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/orgs/myorg/repos") != NULL);
	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"name\":\"myrepo\"") != NULL);
}

static void
test_github_create_without_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_CREATE,
		NULL, "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/user/repos") != NULL);
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/orgs/") == NULL);
}

static void
test_github_create_private(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_CREATE,
		"myorg", "myrepo", params);
	if (req == NULL)
		return;

	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"private\":true") != NULL);
}

static void
test_github_edit_visibility(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("visibility"), g_strdup("public"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_EDIT,
		"myorg", "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "PATCH");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/repos/myorg/myrepo") != NULL);
	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"visibility\":\"public\"") != NULL);
}

static void
test_gitlab_create_with_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("mygroup"));

	req = build_repo(GCTL_FORGE_TYPE_GITLAB, GCTL_VERB_CREATE,
		"mygroup", "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/groups/mygroup/projects") != NULL);
	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"name\":\"myrepo\"") != NULL);
}

static void
test_gitlab_create_without_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	req = build_repo(GCTL_FORGE_TYPE_GITLAB, GCTL_VERB_CREATE,
		NULL, "myrepo", params);
	if (req == NULL)
		return;

	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/projects") != NULL);
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/groups/") == NULL);
}

static void
test_forgejo_edit_uses_private_bool(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	req = build_repo(GCTL_FORGE_TYPE_FORGEJO, GCTL_VERB_EDIT,
		"me", "tools", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "PATCH");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/repos/me/tools") != NULL);
	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"private\":true") != NULL);
}

static void
test_github_api_passthrough(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL)
		return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"alice", "tools", "github.com", NULL);

	req = gctl_forge_build_api_request(
		forge, "GET", "/repos/{owner}/{repo}", NULL, ctx, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "GET");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/repos/alice/tools") != NULL);
}

static void
test_parse_github_pr_rest_json(void)
{
	GctlForge *forge;
	g_autoptr(GctlResource) res = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *json;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL)
		return;

	json = "{"
		"\"number\": 7,"
		"\"title\": \"Fix parser\","
		"\"state\": \"open\","
		"\"html_url\": \"https://github.com/a/b/pull/7\","
		"\"user\": {\"login\": \"alice\"},"
		"\"created_at\": \"2026-01-01T00:00:00Z\","
		"\"body\": \"details\""
		"}";

	res = gctl_forge_parse_get_output(
		forge, GCTL_RESOURCE_KIND_PR, json, &error);
	g_assert_no_error(error);
	g_assert_nonnull(res);
	g_assert_cmpint(gctl_resource_get_number(res), ==, 7);
	g_assert_cmpstr(gctl_resource_get_title(res), ==, "Fix parser");
	g_assert_cmpstr(gctl_resource_get_author(res), ==, "alice");
	g_assert_cmpstr(gctl_resource_get_url(res), ==,
		"https://github.com/a/b/pull/7");
}

static void
test_parse_skips_pull_requests_in_issue_list(void)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) list = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *json;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL)
		return;

	json = "["
		"{\"number\":1,\"title\":\"bug\",\"user\":{\"login\":\"a\"}},"
		"{\"number\":2,\"title\":\"pr\",\"user\":{\"login\":\"b\"},"
		"\"pull_request\":{}}"
		"]";

	list = gctl_forge_parse_list_output(
		forge, GCTL_RESOURCE_KIND_ISSUE, json, &error);
	g_assert_no_error(error);
	g_assert_nonnull(list);
	g_assert_cmpuint(list->len, ==, 1);
	g_assert_cmpint(gctl_resource_get_number(list->pdata[0]), ==, 1);
}

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);
	init_shared_modules();

	g_test_add_func("/forge-request/github/release-create",
		test_github_release_create);
	g_test_add_func("/forge-request/forgejo/release-create",
		test_forgejo_release_create);
	g_test_add_func("/forge-request/gitea/release-create",
		test_gitea_release_create);
	g_test_add_func("/forge-request/gitlab/release-create",
		test_gitlab_release_create);
	g_test_add_func("/forge-request/github/create-with-owner",
		test_github_create_with_owner);
	g_test_add_func("/forge-request/github/create-without-owner",
		test_github_create_without_owner);
	g_test_add_func("/forge-request/github/create-private",
		test_github_create_private);
	g_test_add_func("/forge-request/github/edit-visibility",
		test_github_edit_visibility);
	g_test_add_func("/forge-request/gitlab/create-with-owner",
		test_gitlab_create_with_owner);
	g_test_add_func("/forge-request/gitlab/create-without-owner",
		test_gitlab_create_without_owner);
	g_test_add_func("/forge-request/forgejo/edit-private",
		test_forgejo_edit_uses_private_bool);
	g_test_add_func("/forge-request/github/api-passthrough",
		test_github_api_passthrough);
	g_test_add_func("/forge-request/github/parse-pr-rest",
		test_parse_github_pr_rest_json);
	g_test_add_func("/forge-request/github/issue-list-skips-prs",
		test_parse_skips_pull_requests_in_issue_list);

	return g_test_run();
}
