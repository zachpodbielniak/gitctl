/*
 * test-forge-build-argv.c - Tests for forge module build_argv (repo CREATE/EDIT)
 *
 * Verifies that the "owner" param produces correct CLI arguments for
 * repo creation, and that visibility params produce correct EDIT commands.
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
	gboolean ok;

	shared_mgr = gctl_module_manager_new();
	ok = gctl_module_manager_load_from_directory(
		shared_mgr, GCTL_DEV_MODULE_DIR, &error);
	modules_available = ok;
}

/* ── Helpers ─────────────────────────────────────────────────────────── */

/*
 * get_forge:
 *
 * Returns the forge for @forge_type from the shared module manager.
 * Skips the test if modules are not available.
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

/*
 * argv_contains:
 *
 * Returns TRUE if the NULL-terminated @argv contains @needle at any
 * position.
 */
static gboolean
argv_contains(gchar **argv, const gchar *needle)
{
	gint i;
	for (i = 0; argv[i] != NULL; i++) {
		if (g_strcmp0(argv[i], needle) == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * argv_index:
 *
 * Returns the index of @needle in @argv, or -1 if not found.
 */
static gint
argv_index(gchar **argv, const gchar *needle)
{
	gint i;
	for (i = 0; argv[i] != NULL; i++) {
		if (g_strcmp0(argv[i], needle) == 0)
			return i;
	}
	return -1;
}

/* ── GitHub: repo CREATE ─────────────────────────────────────────────── */

static void
test_github_create_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* Should produce: gh repo create myorg/myrepo */
	g_assert_cmpstr(argv[0], ==, "gh");
	g_assert_cmpstr(argv[1], ==, "repo");
	g_assert_cmpstr(argv[2], ==, "create");
	g_assert_true(argv_contains(argv, "myorg/myrepo"));

	g_strfreev(argv);
}

static void
test_github_create_without_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		NULL, "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* Without owner, bare name only */
	g_assert_true(argv_contains(argv, "myrepo"));
	g_assert_false(argv_contains(argv, "myorg/myrepo"));

	g_strfreev(argv);
}

static void
test_github_create_private_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "myorg/myrepo"));
	g_assert_true(argv_contains(argv, "--private"));

	g_strfreev(argv);
}

static void
test_github_create_public_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("public"), g_strdup("true"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "myorg/myrepo"));
	g_assert_true(argv_contains(argv, "--public"));
	g_assert_false(argv_contains(argv, "--private"));

	g_strfreev(argv);
}

/* ── GitHub: repo EDIT visibility ─────────────────────────────────── */

static void
test_github_edit_visibility_public(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;
	gint idx;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params,
		g_strdup("visibility"), g_strdup("public"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_EDIT, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* gh repo edit myorg/myrepo --visibility public --accept-... */
	g_assert_cmpstr(argv[0], ==, "gh");
	g_assert_cmpstr(argv[1], ==, "repo");
	g_assert_cmpstr(argv[2], ==, "edit");
	g_assert_true(argv_contains(argv, "myorg/myrepo"));
	idx = argv_index(argv, "--visibility");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "public");
	g_assert_true(argv_contains(argv,
		"--accept-visibility-change-consequences"));

	g_strfreev(argv);
}

static void
test_github_edit_visibility_private(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;
	gint idx;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params,
		g_strdup("visibility"), g_strdup("private"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_EDIT, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	idx = argv_index(argv, "--visibility");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "private");

	g_strfreev(argv);
}

/* ── GitLab: repo CREATE ─────────────────────────────────────────── */

static void
test_gitlab_create_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;
	gint idx;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("mygroup"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* glab repo create --name myrepo --group mygroup */
	g_assert_cmpstr(argv[0], ==, "glab");
	g_assert_cmpstr(argv[1], ==, "repo");
	g_assert_cmpstr(argv[2], ==, "create");

	idx = argv_index(argv, "--name");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "myrepo");

	idx = argv_index(argv, "--group");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "mygroup");

	g_strfreev(argv);
}

static void
test_gitlab_create_without_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		NULL, "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* Should NOT have --group */
	g_assert_false(argv_contains(argv, "--group"));

	g_strfreev(argv);
}

static void
test_gitlab_create_private_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("mygroup"));
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "--group"));
	g_assert_true(argv_contains(argv, "--private"));

	g_strfreev(argv);
}

static void
test_gitlab_create_public_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("mygroup"));
	g_hash_table_insert(params, g_strdup("public"), g_strdup("true"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "--group"));
	g_assert_true(argv_contains(argv, "--public"));
	g_assert_false(argv_contains(argv, "--private"));

	g_strfreev(argv);
}

/* ── GitLab: repo EDIT visibility ─────────────────────────────────── */

static void
test_gitlab_edit_visibility(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params,
		g_strdup("visibility"), g_strdup("public"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_EDIT, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/*
	 * glab api /projects/mygroup%2Fmyrepo -X PUT -f visibility=public
	 */
	g_assert_cmpstr(argv[0], ==, "glab");
	g_assert_cmpstr(argv[1], ==, "api");
	g_assert_true(argv_contains(argv, "-X"));
	g_assert_true(argv_contains(argv, "PUT"));
	g_assert_true(argv_contains(argv, "-f"));
	g_assert_true(argv_contains(argv, "visibility=public"));

	g_strfreev(argv);
}

/* ── GitLab: mirror CREATE branch filter ──────────────────── */

/*
 * test_gitlab_mirror_create_no_branch_filter:
 *
 * Without a branch filter the mirror is created through the
 * `glab repo mirror` subcommand.
 */
static void
test_gitlab_mirror_create_no_branch_filter(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;
	gint idx;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("url"),
		g_strdup("https://example.com/o/r.git"));
	g_hash_table_insert(params, g_strdup("direction"), g_strdup("push"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_MIRROR,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_cmpstr(argv[0], ==, "glab");
	g_assert_cmpstr(argv[1], ==, "repo");
	g_assert_cmpstr(argv[2], ==, "mirror");

	idx = argv_index(argv, "--url");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "https://example.com/o/r.git");

	g_assert_false(argv_contains(argv, "api"));

	g_strfreev(argv);
}

/*
 * test_gitlab_mirror_create_branch_filter:
 *
 * `glab repo mirror` has no branch-filter flag, so a filtered mirror
 * must go through the remote-mirrors REST API carrying
 * mirror_branch_regex.
 */
static void
test_gitlab_mirror_create_branch_filter(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;
	gint idx;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("url"),
		g_strdup("https://example.com/o/r.git"));
	g_hash_table_insert(params, g_strdup("branch_filter"),
		g_strdup("master,fix/*"));
	g_hash_table_insert(params, g_strdup("branch_regex"),
		g_strdup("^(master|fix/.*)$"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_MIRROR,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_cmpstr(argv[0], ==, "glab");
	g_assert_cmpstr(argv[1], ==, "api");
	g_assert_cmpstr(argv[2], ==, "/projects/:id/remote_mirrors");

	idx = argv_index(argv, "-X");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "POST");

	g_assert_true(argv_contains(argv,
		"url=https://example.com/o/r.git"));
	g_assert_true(argv_contains(argv, "enabled=true"));
	g_assert_true(argv_contains(argv, "only_protected_branches=false"));
	g_assert_true(argv_contains(argv,
		"mirror_branch_regex=^(master|fix/.*)$"));

	g_strfreev(argv);
}

/*
 * test_gitlab_mirror_create_branch_filter_no_url:
 *
 * The REST path cannot POST without a target URL.
 */
static void
test_gitlab_mirror_create_branch_filter_no_url(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("branch_regex"),
		g_strdup("^(master)$"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_MIRROR,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_null(argv);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_UNSUPPORTED);
}

/* ── Forgejo: repo CREATE ────────────────────────────────────────── */

static void
test_forgejo_create_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		"myorg", "myrepo", "forgejo.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* fj [-H forgejo.example.com] repo create myorg/myrepo */
	g_assert_cmpstr(argv[0], ==, "fj");
	g_assert_true(argv_contains(argv, "create"));
	g_assert_true(argv_contains(argv, "myorg/myrepo"));

	g_strfreev(argv);
}

static void
test_forgejo_create_without_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		NULL, "myrepo", "forgejo.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* Without owner: bare name */
	g_assert_true(argv_contains(argv, "myrepo"));
	g_assert_false(argv_contains(argv, "myorg/myrepo"));

	g_strfreev(argv);
}

static void
test_forgejo_create_private_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		"myorg", "myrepo", "forgejo.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "myorg/myrepo"));
	g_assert_true(argv_contains(argv, "--private"));

	g_strfreev(argv);
}

static void
test_forgejo_create_public_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		"myorg", "myrepo", "forgejo.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("public"), g_strdup("true"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "myorg/myrepo"));
	g_assert_true(argv_contains(argv, "--public"));
	g_assert_false(argv_contains(argv, "--private"));

	g_strfreev(argv);
}

static void
test_forgejo_create_host_flag(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		"myorg", "myrepo", "code.example.org", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* fj -H code.example.org repo create myorg/myrepo */
	g_assert_true(argv_contains(argv, "-H"));
	g_assert_true(argv_contains(argv, "code.example.org"));

	g_strfreev(argv);
}

/* ── Forgejo: repo EDIT returns UNSUPPORTED ──────────────────────── */

static void
test_forgejo_edit_unsupported(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		"myorg", "myrepo", "forgejo.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params,
		g_strdup("private"), g_strdup("false"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_EDIT, ctx, params, &error);

	/*
	 * Forgejo EDIT returns UNSUPPORTED (callers fall back to API).
	 * This is the expected behavior tested by the helper function
	 * gctl_cmd_ensure_repo_visibility().
	 */
	g_assert_null(argv);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_UNSUPPORTED);
}

/* ── Forgejo: API fallback for EDIT ──────────────────────────────── */

static void
test_forgejo_api_argv_patch(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		"myorg", "myrepo", "forgejo.example.com", NULL);

	argv = gctl_forge_build_api_argv(
		forge, "PATCH", "/repos/myorg/myrepo",
		"{\"private\":false}", ctx, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* Should produce a curl command with the PATCH method and body */
	g_assert_cmpstr(argv[0], ==, "curl");
	g_assert_true(argv_contains(argv, "-X"));
	g_assert_true(argv_contains(argv, "PATCH"));

	g_strfreev(argv);
}

/* ── Gitea: repo CREATE ──────────────────────────────────────────── */

static void
test_gitea_create_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;
	gint idx;

	forge = get_forge(GCTL_FORGE_TYPE_GITEA);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITEA, NULL,
		"myorg", "myrepo", "gitea.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* tea repos create --name myrepo --owner myorg */
	g_assert_true(argv_contains(argv, "tea"));
	g_assert_true(argv_contains(argv, "repos"));
	g_assert_true(argv_contains(argv, "create"));

	idx = argv_index(argv, "--name");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "myrepo");

	idx = argv_index(argv, "--owner");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "myorg");

	g_strfreev(argv);
}

static void
test_gitea_create_without_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITEA);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITEA, NULL,
		NULL, "myrepo", "gitea.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* Without owner: no --owner flag */
	g_assert_false(argv_contains(argv, "--owner"));

	g_strfreev(argv);
}

static void
test_gitea_create_private_with_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITEA);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITEA, NULL,
		"myorg", "myrepo", "gitea.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "--owner"));
	g_assert_true(argv_contains(argv, "--private"));

	g_strfreev(argv);
}

/* ── Gitea: repo EDIT returns UNSUPPORTED ────────────────────────── */

static void
test_gitea_edit_unsupported(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITEA);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITEA, NULL,
		"myorg", "myrepo", "gitea.example.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params,
		g_strdup("private"), g_strdup("false"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_EDIT, ctx, params, &error);

	g_assert_null(argv);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_UNSUPPORTED);
}

/* ── Edge cases ──────────────────────────────────────────────────── */

static void
test_create_null_params(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	/* NULL params should not crash */
	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, NULL, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	/* Should still produce gh repo create with no extra flags */
	g_assert_cmpstr(argv[0], ==, "gh");
	g_assert_cmpstr(argv[1], ==, "repo");
	g_assert_cmpstr(argv[2], ==, "create");

	g_strfreev(argv);
}

static void
test_create_empty_params(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_cmpstr(argv[0], ==, "gh");

	g_strfreev(argv);
}

static void
test_create_name_only_no_owner(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;

	forge = get_forge(GCTL_FORGE_TYPE_FORGEJO);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_FORGEJO, NULL,
		NULL, "myrepo", NULL, NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	/* No "owner" param — name should be used bare */

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "myrepo"));
	/* Must NOT contain owner/myrepo pattern */
	g_assert_false(argv_contains(argv, "/myrepo"));

	g_strfreev(argv);
}

static void
test_create_owner_with_description(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar **argv;
	gint idx;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL) return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"myorg", "myrepo", "github.com", NULL);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("description"),
		g_strdup("My cool project"));

	argv = gctl_forge_build_argv(
		forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);

	g_assert_no_error(error);
	g_assert_nonnull(argv);

	g_assert_true(argv_contains(argv, "myorg/myrepo"));
	idx = argv_index(argv, "--description");
	g_assert_cmpint(idx, !=, -1);
	g_assert_cmpstr(argv[idx + 1], ==, "My cool project");

	g_strfreev(argv);
}

/* ── main ────────────────────────────────────────────────────────── */

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);
	init_shared_modules();

	/* GitHub CREATE */
	g_test_add_func("/forge-build-argv/github/create-with-owner",
		test_github_create_with_owner);
	g_test_add_func("/forge-build-argv/github/create-without-owner",
		test_github_create_without_owner);
	g_test_add_func("/forge-build-argv/github/create-private-with-owner",
		test_github_create_private_with_owner);
	g_test_add_func("/forge-build-argv/github/create-public-with-owner",
		test_github_create_public_with_owner);

	/* GitHub EDIT */
	g_test_add_func("/forge-build-argv/github/edit-visibility-public",
		test_github_edit_visibility_public);
	g_test_add_func("/forge-build-argv/github/edit-visibility-private",
		test_github_edit_visibility_private);

	/* GitLab CREATE */
	g_test_add_func("/forge-build-argv/gitlab/create-with-owner",
		test_gitlab_create_with_owner);
	g_test_add_func("/forge-build-argv/gitlab/create-without-owner",
		test_gitlab_create_without_owner);
	g_test_add_func("/forge-build-argv/gitlab/create-private-with-owner",
		test_gitlab_create_private_with_owner);
	g_test_add_func("/forge-build-argv/gitlab/create-public-with-owner",
		test_gitlab_create_public_with_owner);

	/* GitLab EDIT */
	g_test_add_func("/forge-build-argv/gitlab/edit-visibility",
		test_gitlab_edit_visibility);

	/* GitLab mirror CREATE */
	g_test_add_func("/forge-build-argv/gitlab/mirror-create-plain",
		test_gitlab_mirror_create_no_branch_filter);
	g_test_add_func("/forge-build-argv/gitlab/mirror-create-branch-filter",
		test_gitlab_mirror_create_branch_filter);
	g_test_add_func("/forge-build-argv/gitlab/mirror-create-branch-filter-no-url",
		test_gitlab_mirror_create_branch_filter_no_url);

	/* Forgejo CREATE */
	g_test_add_func("/forge-build-argv/forgejo/create-with-owner",
		test_forgejo_create_with_owner);
	g_test_add_func("/forge-build-argv/forgejo/create-without-owner",
		test_forgejo_create_without_owner);
	g_test_add_func("/forge-build-argv/forgejo/create-private-with-owner",
		test_forgejo_create_private_with_owner);
	g_test_add_func("/forge-build-argv/forgejo/create-public-with-owner",
		test_forgejo_create_public_with_owner);
	g_test_add_func("/forge-build-argv/forgejo/create-host-flag",
		test_forgejo_create_host_flag);

	/* Forgejo EDIT */
	g_test_add_func("/forge-build-argv/forgejo/edit-unsupported",
		test_forgejo_edit_unsupported);
	g_test_add_func("/forge-build-argv/forgejo/api-argv-patch",
		test_forgejo_api_argv_patch);

	/* Gitea CREATE */
	g_test_add_func("/forge-build-argv/gitea/create-with-owner",
		test_gitea_create_with_owner);
	g_test_add_func("/forge-build-argv/gitea/create-without-owner",
		test_gitea_create_without_owner);
	g_test_add_func("/forge-build-argv/gitea/create-private-with-owner",
		test_gitea_create_private_with_owner);

	/* Gitea EDIT */
	g_test_add_func("/forge-build-argv/gitea/edit-unsupported",
		test_gitea_edit_unsupported);

	/* Edge cases */
	g_test_add_func("/forge-build-argv/edge/null-params",
		test_create_null_params);
	g_test_add_func("/forge-build-argv/edge/empty-params",
		test_create_empty_params);
	g_test_add_func("/forge-build-argv/edge/name-only-no-owner",
		test_create_name_only_no_owner);
	g_test_add_func("/forge-build-argv/edge/owner-with-description",
		test_create_owner_with_description);

	return g_test_run();
}
