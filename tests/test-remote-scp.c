/*
 * test-remote-scp.c - Tests for scp-style remotes without a user
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * git accepts "host:path" as an scp-style ssh remote when no '/'
 * comes before the first ':'.  Each test writes a config.yaml, makes
 * a temporary git repo whose origin is the given string and resolves
 * the forge context from it.
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

/* The ssh alias is our forge's ssh_host and is listed in its hosts. */
#define ALIAS_CONFIG \
	"forges:\n" \
	"  forgejo:\n" \
	"    hosts:\n" \
	"      - git.ours.example\n" \
	"      - ours-alias\n" \
	"    default_host: git.ours.example\n" \
	"    ssh_host: ours-alias\n" \
	"    api_url: https://git.ours.example/api/v1\n"

/*
 * The ssh alias is set only as ssh_host, not listed in hosts, as in a
 * typical self-hosted config (VENTURE #163).  Only the default host
 * carries an API origin, so a request that reaches it proves the
 * alias was mapped to the default host.
 */
#define SSH_HOST_ONLY_CONFIG \
	"forges:\n" \
	"  forgejo:\n" \
	"    hosts:\n" \
	"      - host: git.ours.example\n" \
	"        api_url: https://api.ours.example/api/v1\n" \
	"    default_host: git.ours.example\n" \
	"    ssh_host: git-ssh.ours.example\n"

typedef struct {
	gchar *tmpdir;
	gchar *config_path;
	gchar *git_dir;
} Fixture;

static void
run_git(const gchar *dir, const gchar *a, const gchar *b,
        const gchar *c, const gchar *d)
{
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) err = NULL;

	proc = g_subprocess_new(
		G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
		G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		&err, "git", "-C", dir, a, b, c, d, NULL);
	g_assert_no_error(err);
	g_assert_true(g_subprocess_wait_check(proc, NULL, NULL));
}

static void
fixture_setup(Fixture *fx, const gchar *config_yaml, const gchar *remote)
{
	g_autoptr(GError) err = NULL;

	fx->tmpdir = g_dir_make_tmp("gitctl-remote-scp-XXXXXX", &err);
	g_assert_no_error(err);

	fx->config_path = g_build_filename(fx->tmpdir, "config.yaml", NULL);
	g_file_set_contents(fx->config_path, config_yaml, -1, &err);
	g_assert_no_error(err);

	run_git(fx->tmpdir, "init", "-q", NULL, NULL);
	run_git(fx->tmpdir, "remote", "add", "origin", remote);
	fx->git_dir = g_build_filename(fx->tmpdir, ".git", NULL);
}

static void
fixture_teardown(Fixture *fx)
{
	g_autofree gchar *cmd = NULL;

	cmd = g_strdup_printf("rm -rf '%s'", fx->tmpdir);
	g_spawn_command_line_sync(cmd, NULL, NULL, NULL, NULL);
	g_free(fx->tmpdir);
	g_free(fx->config_path);
	g_free(fx->git_dir);
}

/*
 * resolve_remote:
 * @config_yaml: the config.yaml text
 * @remote: the origin URL
 * @forced: forge to force, or %GCTL_FORGE_TYPE_UNKNOWN
 * @out_config: (out) (transfer full): the loaded config
 * @error: return location for the resolver's error
 *
 * Returns: (transfer full) (nullable): the resolved context
 */
static GctlForgeContext *
resolve_remote(
	const gchar    *config_yaml,
	const gchar    *remote,
	GctlForgeType   forced,
	GctlConfig    **out_config,
	GError        **error
){
	Fixture fx;
	g_autoptr(GctlContextResolver) resolver = NULL;
	g_autoptr(GError) load_err = NULL;
	GctlConfig *config;
	GctlForgeContext *ctx;

	fixture_setup(&fx, config_yaml, remote);

	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, fx.config_path, &load_err));
	g_assert_no_error(load_err);

	resolver = gctl_context_resolver_new(config);
	if (forced != GCTL_FORGE_TYPE_UNKNOWN)
		gctl_context_resolver_set_forced_forge(resolver, forced);

	g_setenv("GIT_DIR", fx.git_dir, TRUE);
	ctx = gctl_context_resolver_resolve(resolver, "origin", error);
	g_unsetenv("GIT_DIR");

	fixture_teardown(&fx);
	*out_config = config;
	return ctx;
}

static gchar *
pr_list_url(GctlForgeContext *ctx)
{
	g_autoptr(GctlHttpRequest) req = NULL;

	req = gctl_api_make_request(GCTL_FORGE_TYPE_FORGEJO, ctx, "GET",
	                            "/repos/{owner}/{repo}/pulls", NULL, NULL);
	return g_strdup(gctl_http_request_get_url(req));
}

/*
 * "alias:owner/repo[.git]" parses like "git@alias:owner/repo", maps to
 * the forge whose ssh_host is the alias and talks to its default host,
 * with or without --forge.
 */
static void
check_bare_alias(const gchar *remote, GctlForgeType forced)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *url = NULL;

	ctx = resolve_remote(ALIAS_CONFIG, remote, forced, &config, &err);
	g_assert_no_error(err);
	g_assert_nonnull(ctx);

	g_assert_cmpstr(ctx->owner, ==, "acme");
	g_assert_cmpstr(ctx->repo_name, ==, "widget");
	g_assert_cmpint(ctx->forge_type, ==, GCTL_FORGE_TYPE_FORGEJO);

	/* The host is the alias, which is this forge's ssh_host. */
	g_assert_cmpstr(gctl_config_get_ssh_host(config,
	                GCTL_FORGE_TYPE_FORGEJO), ==, "ours-alias");
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "ours-alias"),
	                ==, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(ctx->host, ==, "git.ours.example");

	url = pr_list_url(ctx);
	g_assert_cmpstr(url, ==,
	                "https://git.ours.example/api/v1/repos/acme/widget/pulls");
}

static void
test_bare_alias_with_git_suffix(void)
{
	check_bare_alias("ours-alias:acme/widget.git", GCTL_FORGE_TYPE_UNKNOWN);
	check_bare_alias("ours-alias:acme/widget.git", GCTL_FORGE_TYPE_FORGEJO);
}

static void
test_bare_alias_without_git_suffix(void)
{
	check_bare_alias("ours-alias:acme/widget", GCTL_FORGE_TYPE_UNKNOWN);
	check_bare_alias("ours-alias:acme/widget", GCTL_FORGE_TYPE_FORGEJO);
}

/* The user part stays optional; with one the result is the same. */
static void
test_alias_with_user(void)
{
	check_bare_alias("git@ours-alias:acme/widget.git",
	                 GCTL_FORGE_TYPE_UNKNOWN);
}

/*
 * A host set only as ssh_host is detected as its forge, and the API
 * goes to the default host's origin, with or without --forge.
 */
static void
check_ssh_host_only(const gchar *remote, GctlForgeType forced)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *url = NULL;

	ctx = resolve_remote(SSH_HOST_ONLY_CONFIG, remote, forced,
	                     &config, &err);
	g_assert_no_error(err);
	g_assert_nonnull(ctx);

	g_assert_cmpint(gctl_config_get_forge_for_host(config,
	                "git-ssh.ours.example"), ==, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpint(ctx->forge_type, ==, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(ctx->owner, ==, "acme");
	g_assert_cmpstr(ctx->repo_name, ==, "widget");
	g_assert_cmpstr(ctx->host, ==, "git.ours.example");

	url = pr_list_url(ctx);
	g_assert_cmpstr(url, ==,
	                "https://api.ours.example/api/v1/repos/acme/widget/pulls");
}

static void
test_ssh_host_only_detected(void)
{
	check_ssh_host_only("git@git-ssh.ours.example:acme/widget.git",
	                    GCTL_FORGE_TYPE_UNKNOWN);
	check_ssh_host_only("git@git-ssh.ours.example:acme/widget.git",
	                    GCTL_FORGE_TYPE_FORGEJO);
}

/* An unrelated host is still not detected. */
static void
test_unknown_host_not_detected(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) err = NULL;

	ctx = resolve_remote(SSH_HOST_ONLY_CONFIG,
	                     "git@elsewhere.example:acme/widget.git",
	                     GCTL_FORGE_TYPE_UNKNOWN, &config, &err);
	g_assert_null(ctx);
	g_assert_error(err, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT);
}

/* Strings git treats as local paths or that have no host. */
static void
check_rejected(const gchar *remote)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) err = NULL;

	ctx = resolve_remote(ALIAS_CONFIG, remote, GCTL_FORGE_TYPE_UNKNOWN, &config, &err);
	g_assert_null(ctx);
	g_assert_error(err, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT);
	g_test_message("%s -> %s", remote, err->message);

	/* with --forge it counts as no remote: nothing is read from it */
	g_clear_error(&err);
	g_clear_object(&config);
	ctx = resolve_remote(ALIAS_CONFIG, remote, GCTL_FORGE_TYPE_FORGEJO, &config, &err);
	g_assert_no_error(err);
	g_assert_nonnull(ctx);
	g_assert_cmpstr(gctl_forge_context_get_host(ctx), ==,
	                "git.ours.example");
	g_assert_null(gctl_forge_context_get_remote_url(ctx));
	g_assert_null(gctl_forge_context_get_owner(ctx));
	g_assert_null(gctl_forge_context_get_repo_name(ctx));
}

static void
test_file_url(void)
{
	check_rejected("file:///srv/owner/repo.git");
	check_rejected("file://git.ours.example/owner/repo.git");
	check_rejected("ftp://git.ours.example/owner/repo.git");
}

/* git's other schemes have the host where ssh:// has it */
static void
test_git_schemes(void)
{
	static const gchar * const remotes[] = {
		"git://git.ours.example/acme/widget.git",
		"git://git.ours.example:9418/acme/widget",
		"git+ssh://git@git.ours.example/acme/widget.git",
		"ssh+git://git@ours-alias:2222/acme/widget.git"
	};
	guint i;

	for (i = 0; i < 2 * G_N_ELEMENTS(remotes); i++) {
		g_autoptr(GctlConfig) config = NULL;
		g_autoptr(GctlForgeContext) ctx = NULL;
		g_autoptr(GError) err = NULL;

		ctx = resolve_remote(ALIAS_CONFIG, remotes[i / 2],
			i % 2 == 0 ? GCTL_FORGE_TYPE_UNKNOWN
			           : GCTL_FORGE_TYPE_FORGEJO, &config, &err);
		g_assert_no_error(err);
		g_assert_cmpstr(gctl_forge_context_get_host(ctx), ==,
		                "git.ours.example");
		g_assert_cmpstr(gctl_forge_context_get_owner(ctx), ==, "acme");
		g_assert_cmpstr(gctl_forge_context_get_repo_name(ctx), ==,
		                "widget");
	}
}

/*
 * With --forge, a URL without a repository still says which server the
 * checkout is from: another one must not take its place.
 */
static void
test_forced_keeps_host(void)
{
	static const gchar * const remotes[] = {
		"https://git.theirs.example/onlyone",
		"git@git.theirs.example:onlyone.git",
		"https://git.theirs.example/a/../b/c.git"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(remotes); i++) {
		g_autoptr(GctlConfig) config = NULL;
		g_autoptr(GctlForgeContext) ctx = NULL;
		g_autoptr(GError) err = NULL;

		ctx = resolve_remote(ALIAS_CONFIG, remotes[i],
			GCTL_FORGE_TYPE_FORGEJO, &config, &err);
		g_assert_no_error(err);
		g_assert_cmpstr(gctl_forge_context_get_host(ctx), ==,
		                "git.theirs.example");
		g_assert_null(gctl_forge_context_get_owner(ctx));
		g_assert_null(gctl_forge_context_get_repo_name(ctx));
	}
}

static void
test_local_relative_path(void)
{
	check_rejected("./x:y");
	check_rejected("./dir:owner/repo");
	check_rejected("sub/dir:owner/repo");
}

static void
test_local_absolute_path(void)
{
	check_rejected("/abs/path");
	check_rejected("/abs/path:owner/repo");
}

static void
test_windows_drive(void)
{
	check_rejected("C:\\x\\owner\\repo");
	check_rejected("C:/x/owner/repo");
}

static void
test_empty_host(void)
{
	check_rejected(":owner/repo");
	check_rejected("git@:owner/repo");
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	/* Keep the user's environment out of the resolver. */
	g_unsetenv("GITCTL_HOST_FORGEJO");

	g_test_add_func("/remote-scp/bare-alias-with-git-suffix",
	                test_bare_alias_with_git_suffix);
	g_test_add_func("/remote-scp/bare-alias-without-git-suffix",
	                test_bare_alias_without_git_suffix);
	g_test_add_func("/remote-scp/alias-with-user",
	                test_alias_with_user);
	g_test_add_func("/remote-scp/ssh-host-only-detected",
	                test_ssh_host_only_detected);
	g_test_add_func("/remote-scp/unknown-host-not-detected",
	                test_unknown_host_not_detected);
	g_test_add_func("/remote-scp/rejects-local-relative-path",
	                test_local_relative_path);
	g_test_add_func("/remote-scp/rejects-local-absolute-path",
	                test_local_absolute_path);
	g_test_add_func("/remote-scp/rejects-windows-drive",
	                test_windows_drive);
	g_test_add_func("/remote-scp/rejects-file-url", test_file_url);
	g_test_add_func("/remote-scp/git-schemes", test_git_schemes);
	g_test_add_func("/remote-scp/forced-keeps-host",
	                test_forced_keeps_host);
	g_test_add_func("/remote-scp/rejects-empty-host",
	                test_empty_host);

	return g_test_run();
}
