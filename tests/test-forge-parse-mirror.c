/*
 * test-forge-parse-mirror.c - Tests for forge mirror list/get parsing
 *
 * Feeds each forge module the JSON its API actually returns for push
 * mirrors and checks that the resulting #GctlResource carries the
 * fields "gitctl mirror list" and "gitctl mirror get" print, above all
 * the mirror identifier and the branch filter.
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <string.h>

/* ── Shared state ────────────────────────────────────────────────────── */

/*
 * Module manager loaded once at startup, shared across all tests.
 * GObject types can only be registered once per process, so we must
 * not call load_from_directory more than once.
 */
static GctlModuleManager *shared_mgr = NULL;
static gboolean modules_available = FALSE;

static void
init_shared_modules(void)
{
	g_autoptr(GError) error = NULL;

	shared_mgr = gctl_module_manager_new();
	modules_available = gctl_module_manager_load_from_directory(
		shared_mgr, GCTL_DEV_MODULE_DIR, &error);
}

/*
 * get_forge:
 *
 * Returns the forge for @forge_type, skipping the test when the
 * module directory has not been built.
 */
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

/* ── Sample payloads ─────────────────────────────────────────────────── */

/*
 * A Forgejo GET /repos/{owner}/{repo}/push_mirrors response: one
 * healthy mirror with a branch filter, one failing mirror with none.
 */
static const gchar *FORGEJO_MIRRORS =
	"["
	" {\"branch_filter\":\"master,fix/*\","
	"  \"created\":\"2026-08-01T10:00:00Z\","
	"  \"interval\":\"8h0m0s\","
	"  \"last_error\":\"\","
	"  \"last_update\":\"2026-08-25T09:00:00Z\","
	"  \"remote_address\":\"https://github.com/me/repo.git\","
	"  \"remote_name\":\"remote_mirror_ab12\","
	"  \"repo_name\":\"repo\","
	"  \"sync_on_commit\":true},"
	" {\"branch_filter\":\"\","
	"  \"created\":\"2026-08-02T10:00:00Z\","
	"  \"interval\":\"8h0m0s\","
	"  \"last_error\":\"auth failed\","
	"  \"last_update\":\"2026-08-25T09:00:00Z\","
	"  \"remote_address\":\"https://codeberg.org/me/repo.git\","
	"  \"remote_name\":\"remote_mirror_cd34\","
	"  \"repo_name\":\"repo\","
	"  \"sync_on_commit\":false}"
	"]";

/*
 * A GitLab GET /projects/:id/remote_mirrors response: one mirror
 * restricted by regex, one restricted to protected branches.
 */
static const gchar *GITLAB_MIRRORS =
	"["
	" {\"enabled\":true,"
	"  \"id\":101486,"
	"  \"auth_method\":\"password\","
	"  \"last_error\":null,"
	"  \"last_update_at\":\"2026-08-25T08:00:00.000Z\","
	"  \"only_protected_branches\":false,"
	"  \"keep_divergent_refs\":false,"
	"  \"update_status\":\"finished\","
	"  \"url\":\"https://*****:*****@example.com/g/repo.git\","
	"  \"mirror_branch_regex\":\"^(master|fix/.*)$\"},"
	" {\"enabled\":false,"
	"  \"id\":101487,"
	"  \"last_error\":\"fatal: could not read\","
	"  \"only_protected_branches\":true,"
	"  \"keep_divergent_refs\":false,"
	"  \"update_status\":\"failed\","
	"  \"url\":\"https://*****:*****@example.com/g/other.git\"}"
	"]";

/* ── Forgejo ─────────────────────────────────────────────────────────── */

/*
 * Forgejo keys push mirrors by remote_name, so that is what must land
 * in "mirror_id" -- it is the value "mirror get" and "mirror remove"
 * take as their argument.
 */
static void
test_forgejo_mirror_list(void)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;
	GctlResource *first;
	GctlResource *second;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	resources = gctl_forge_parse_list_output(
		forge, GCTL_RESOURCE_KIND_MIRROR, FORGEJO_MIRRORS, &error);

	g_assert_no_error(error);
	g_assert_nonnull(resources);
	g_assert_cmpuint(resources->len, ==, 2);

	first = (GctlResource *)g_ptr_array_index(resources, 0);

	g_assert_cmpstr(gctl_resource_get_extra(first, "mirror_id"),
		==, "remote_mirror_ab12");
	g_assert_cmpstr(gctl_resource_get_url(first),
		==, "https://github.com/me/repo.git");
	g_assert_cmpstr(gctl_resource_get_extra(first, "direction"),
		==, "push");
	g_assert_cmpstr(gctl_resource_get_extra(first, "interval"),
		==, "8h0m0s");
	g_assert_cmpstr(gctl_resource_get_extra(first, "branch_filter"),
		==, "master,fix/*");
	g_assert_cmpstr(gctl_resource_get_extra(first, "sync_on_commit"),
		==, "true");
	g_assert_cmpstr(gctl_resource_get_state(first), ==, "ok");
	g_assert_cmpstr(gctl_resource_get_created_at(first),
		==, "2026-08-01T10:00:00Z");
	g_assert_cmpstr(gctl_resource_get_updated_at(first),
		==, "2026-08-25T09:00:00Z");

	second = (GctlResource *)g_ptr_array_index(resources, 1);

	/* An empty filter means "every branch", not "no branches" */
	g_assert_cmpstr(gctl_resource_get_extra(second, "branch_filter"),
		==, "(all)");
	g_assert_cmpstr(gctl_resource_get_state(second), ==, "error");
	g_assert_cmpstr(gctl_resource_get_extra(second, "last_error"),
		==, "auth failed");
}

/* A single-object response is parsed the same way */
static void
test_forgejo_mirror_get(void)
{
	GctlForge *forge;
	g_autoptr(GctlResource) mirror = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *payload =
		"{\"branch_filter\":\"master\","
		" \"interval\":\"1h0m0s\","
		" \"remote_address\":\"https://github.com/me/repo.git\","
		" \"remote_name\":\"remote_mirror_ab12\","
		" \"sync_on_commit\":true}";

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	mirror = gctl_forge_parse_get_output(
		forge, GCTL_RESOURCE_KIND_MIRROR, payload, &error);

	g_assert_no_error(error);
	g_assert_nonnull(mirror);

	g_assert_cmpstr(gctl_resource_get_extra(mirror, "mirror_id"),
		==, "remote_mirror_ab12");
	g_assert_cmpstr(gctl_resource_get_extra(mirror, "branch_filter"),
		==, "master");
	g_assert_cmpstr(gctl_resource_get_extra(mirror, "interval"),
		==, "1h0m0s");
}

/* ── Gitea ───────────────────────────────────────────────────────────── */

/*
 * Gitea's API has no branch_filter field, so its mirrors always carry
 * every branch even when the JSON happens to contain one.
 */
static void
test_gitea_mirror_list(void)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;
	GctlResource *first;

	forge = get_forge(GCTL_FORGE_TYPE_GITEA);
	if (forge == NULL) return;

	resources = gctl_forge_parse_list_output(
		forge, GCTL_RESOURCE_KIND_MIRROR, FORGEJO_MIRRORS, &error);

	g_assert_no_error(error);
	g_assert_nonnull(resources);
	g_assert_cmpuint(resources->len, ==, 2);

	first = (GctlResource *)g_ptr_array_index(resources, 0);

	g_assert_cmpstr(gctl_resource_get_extra(first, "mirror_id"),
		==, "remote_mirror_ab12");
	g_assert_cmpstr(gctl_resource_get_extra(first, "interval"),
		==, "8h0m0s");
	g_assert_cmpstr(gctl_resource_get_extra(first, "branch_filter"),
		==, "(all)");
}

/* ── GitLab ──────────────────────────────────────────────────────────── */

static void
test_gitlab_mirror_list(void)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;
	GctlResource *first;
	GctlResource *second;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	resources = gctl_forge_parse_list_output(
		forge, GCTL_RESOURCE_KIND_MIRROR, GITLAB_MIRRORS, &error);

	g_assert_no_error(error);
	g_assert_nonnull(resources);
	g_assert_cmpuint(resources->len, ==, 2);

	first = (GctlResource *)g_ptr_array_index(resources, 0);

	g_assert_cmpstr(gctl_resource_get_extra(first, "mirror_id"),
		==, "101486");
	g_assert_cmpstr(gctl_resource_get_url(first),
		==, "https://*****:*****@example.com/g/repo.git");
	g_assert_cmpstr(gctl_resource_get_extra(first, "branch_filter"),
		==, "^(master|fix/.*)$");
	g_assert_cmpstr(gctl_resource_get_extra(first, "enabled"),
		==, "true");
	g_assert_cmpstr(gctl_resource_get_state(first), ==, "finished");

	second = (GctlResource *)g_ptr_array_index(resources, 1);

	/* No regex, but restricted to protected branches */
	g_assert_cmpstr(gctl_resource_get_extra(second, "branch_filter"),
		==, "(protected)");
	g_assert_cmpstr(gctl_resource_get_extra(second, "enabled"),
		==, "false");
	g_assert_cmpstr(gctl_resource_get_state(second), ==, "failed");
	g_assert_cmpstr(gctl_resource_get_extra(second, "last_error"),
		==, "fatal: could not read");
}

/* A mirror with neither a regex nor the protected switch carries all branches */
static void
test_gitlab_mirror_unfiltered(void)
{
	GctlForge *forge;
	g_autoptr(GctlResource) mirror = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *payload =
		"{\"enabled\":true,\"id\":5,"
		" \"only_protected_branches\":false,"
		" \"url\":\"https://example.com/g/repo.git\"}";

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	mirror = gctl_forge_parse_get_output(
		forge, GCTL_RESOURCE_KIND_MIRROR, payload, &error);

	g_assert_no_error(error);
	g_assert_nonnull(mirror);

	g_assert_cmpstr(gctl_resource_get_extra(mirror, "mirror_id"), ==, "5");
	g_assert_cmpstr(gctl_resource_get_extra(mirror, "branch_filter"),
		==, "(all)");
}

/* ── Formatting ──────────────────────────────────────────────────────── */

/*
 * The parsed mirror must survive the formatter: the branch filter is
 * only useful if "mirror list" actually prints it.
 */
static void
test_mirror_table_shows_branches(void)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GctlOutputFormatter) fmt = NULL;
	g_autofree gchar *output = NULL;
	g_autoptr(GError) error = NULL;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	resources = gctl_forge_parse_list_output(
		forge, GCTL_RESOURCE_KIND_MIRROR, FORGEJO_MIRRORS, &error);
	g_assert_no_error(error);
	g_assert_nonnull(resources);

	fmt = gctl_output_formatter_new(GCTL_OUTPUT_FORMAT_TABLE);
	output = gctl_output_formatter_format_resources(fmt, resources);

	g_assert_nonnull(output);
	g_assert_nonnull(strstr(output, "BRANCHES"));
	g_assert_nonnull(strstr(output, "remote_mirror_ab12"));
	g_assert_nonnull(strstr(output, "master,fix/*"));
	g_assert_nonnull(strstr(output, "(all)"));
	g_assert_nonnull(strstr(output, "8h0m0s"));
}

/*
 * JSON output nests the forge-specific fields under "extra" so a
 * scripted "mirror list -o json" can read the branch filter.
 */
static void
test_mirror_json_carries_extras(void)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GctlOutputFormatter) fmt = NULL;
	g_autofree gchar *output = NULL;
	g_autoptr(GError) error = NULL;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	resources = gctl_forge_parse_list_output(
		forge, GCTL_RESOURCE_KIND_MIRROR, FORGEJO_MIRRORS, &error);
	g_assert_no_error(error);
	g_assert_nonnull(resources);

	fmt = gctl_output_formatter_new(GCTL_OUTPUT_FORMAT_JSON);
	output = gctl_output_formatter_format_resources(fmt, resources);

	g_assert_nonnull(output);
	g_assert_nonnull(strstr(output, "\"extra\""));
	g_assert_nonnull(strstr(output, "\"branch_filter\""));
	g_assert_nonnull(strstr(output, "\"interval\""));
	g_assert_nonnull(strstr(output, "\"mirror_id\""));

	/* The pre-existing top-level fields are untouched */
	g_assert_nonnull(strstr(output, "\"kind\""));
	g_assert_nonnull(strstr(output, "\"mirror\""));
	g_assert_nonnull(strstr(output, "\"url\""));
}

/* ── main ────────────────────────────────────────────────────────────── */

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);
	init_shared_modules();

	g_test_add_func("/forge-parse-mirror/forgejo/list",
		test_forgejo_mirror_list);
	g_test_add_func("/forge-parse-mirror/forgejo/get",
		test_forgejo_mirror_get);
	g_test_add_func("/forge-parse-mirror/gitea/list",
		test_gitea_mirror_list);
	g_test_add_func("/forge-parse-mirror/gitlab/list",
		test_gitlab_mirror_list);
	g_test_add_func("/forge-parse-mirror/gitlab/unfiltered",
		test_gitlab_mirror_unfiltered);
	g_test_add_func("/forge-parse-mirror/format/table-shows-branches",
		test_mirror_table_shows_branches);
	g_test_add_func("/forge-parse-mirror/format/json-carries-extras",
		test_mirror_json_carries_extras);

	return g_test_run();
}
