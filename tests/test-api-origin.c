/*
 * test-api-origin.c - Tests for per-host REST API origin resolution
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Each test writes a config.yaml, creates a temporary git repo whose
 * origin is a given URL, resolves the forge context and checks the
 * URL of the request a forge module would send for "pr list".
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

/*
 * Old style: one forge-level api_url, hosts as plain strings.  Our own
 * server is reached over an ssh alias that has no https origin.
 */
#define LEGACY_CONFIG \
	"forges:\n" \
	"  forgejo:\n" \
	"    hosts:\n" \
	"      - git.ours.example\n" \
	"      - ours-ssh\n" \
	"    default_host: git.ours.example\n" \
	"    ssh_host: ours-ssh\n" \
	"    api_url: https://git.ours.example/api/v1\n"

/* New style: one host entry is a mapping with its own api_url. */
#define PER_HOST_CONFIG \
	"forges:\n" \
	"  forgejo:\n" \
	"    hosts:\n" \
	"      - git.ours.example\n" \
	"      - ours-ssh\n" \
	"      - host: git.theirs.example\n" \
	"        api_url: https://api.theirs.example/v1\n" \
	"    default_host: git.ours.example\n" \
	"    ssh_host: ours-ssh\n" \
	"    api_url: https://git.ours.example/api/v1\n"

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
	g_subprocess_wait(proc, NULL, NULL);
}

static void
fixture_setup(Fixture *fx, const gchar *config_yaml, const gchar *remote)
{
	g_autoptr(GError) err = NULL;

	fx->tmpdir = g_dir_make_tmp("gitctl-api-origin-XXXXXX", &err);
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
 * pr_list_url:
 *
 * Returns: (transfer full) (nullable): the URL "pr list" would GET,
 *     or %NULL when the context cannot be resolved
 */
static gchar *
pr_list_url(
	const gchar   *config_yaml,
	const gchar   *remote,
	GctlForgeType  forced
){
	Fixture fx;
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlContextResolver) resolver = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GError) err = NULL;
	gchar *url = NULL;

	fixture_setup(&fx, config_yaml, remote);

	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, fx.config_path, &err));
	g_assert_no_error(err);

	resolver = gctl_context_resolver_new(config);
	if (forced != GCTL_FORGE_TYPE_UNKNOWN)
		gctl_context_resolver_set_forced_forge(resolver, forced);

	g_setenv("GIT_DIR", fx.git_dir, TRUE);
	ctx = gctl_context_resolver_resolve(resolver, "origin", &err);
	g_unsetenv("GIT_DIR");

	if (ctx != NULL) {
		req = gctl_api_make_request(GCTL_FORGE_TYPE_FORGEJO, ctx, "GET",
		                            "/repos/{owner}/{repo}/pulls",
		                            NULL, NULL);
		url = g_strdup(gctl_http_request_get_url(req));
	} else if (err != NULL) {
		g_test_message("resolve failed: %s", err->message);
	}

	fixture_teardown(&fx);
	return url;
}

/* A host entry that carries its own api_url wins over the forge one. */
static void
test_per_host_api_url_wins(void)
{
	g_autofree gchar *url = NULL;

	url = pr_list_url(PER_HOST_CONFIG,
	                  "https://git.theirs.example/upstream/widget.git",
	                  GCTL_FORGE_TYPE_UNKNOWN);
	g_assert_cmpstr(url, ==,
	                "https://api.theirs.example/v1/repos/upstream/widget/pulls");
}

/* A mapping host entry still maps the host to its forge. */
static void
test_per_host_entry_maps_forge(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) err = NULL;
	Fixture fx;

	fixture_setup(&fx, PER_HOST_CONFIG, "https://unused.example/a/b.git");
	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, fx.config_path, &err));
	fixture_teardown(&fx);

	g_assert_cmpint(gctl_config_get_forge_for_host(config,
	                "git.theirs.example"), ==, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpint(gctl_config_get_forge_for_host(config,
	                "ours-ssh"), ==, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(gctl_config_get_default_host(config,
	                GCTL_FORGE_TYPE_FORGEJO), ==, "git.ours.example");
}

/*
 * An https remote on a host the config does not list, with --forge,
 * talks to that host's own origin, not the forge-level api_url.
 */
static void
test_unlisted_https_host_uses_own_origin(void)
{
	g_autofree gchar *url = NULL;

	url = pr_list_url(LEGACY_CONFIG,
	                  "https://git.theirs.example/upstream/widget.git",
	                  GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(url, ==,
	                "https://git.theirs.example/api/v1/repos/upstream/widget/pulls");
}

/* The old single forge-level api_url still serves the ssh alias. */
static void
test_legacy_api_url_serves_ssh_alias(void)
{
	g_autofree gchar *url = NULL;
	g_autofree gchar *forced_url = NULL;

	url = pr_list_url(LEGACY_CONFIG, "git@ours-ssh:acme/widget.git",
	                  GCTL_FORGE_TYPE_UNKNOWN);
	g_assert_cmpstr(url, ==,
	                "https://git.ours.example/api/v1/repos/acme/widget/pulls");

	forced_url = pr_list_url(LEGACY_CONFIG, "git@ours-ssh:acme/widget.git",
	                         GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(forced_url, ==,
	                "https://git.ours.example/api/v1/repos/acme/widget/pulls");
}

/* The old config still parses and reports its forge-level api_url. */
static void
test_legacy_config_parses(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) err = NULL;
	Fixture fx;

	fixture_setup(&fx, LEGACY_CONFIG, "https://unused.example/a/b.git");
	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, fx.config_path, &err));
	g_assert_no_error(err);
	fixture_teardown(&fx);

	g_assert_cmpstr(gctl_config_get_api_url(config,
	                GCTL_FORGE_TYPE_FORGEJO), ==,
	                "https://git.ours.example/api/v1");
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "ours-ssh"),
	                ==, GCTL_FORGE_TYPE_FORGEJO);
}

/*
 * --forge on a remote whose host the config maps to another forge
 * still switches to that forge's default host (unchanged behaviour).
 */
static void
test_forced_forge_other_forge_host(void)
{
	g_autofree gchar *url = NULL;

	url = pr_list_url(LEGACY_CONFIG,
	                  "https://github.com/someone/thing.git",
	                  GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(url, ==,
	                "https://git.ours.example/api/v1/repos/someone/thing/pulls");
}

/*
 * codeberg.org is a built-in Forgejo host.  A hosts list that does
 * not mention it must not send that remote to the forge-level api_url.
 */
static void
test_builtin_codeberg_keeps_own_origin(void)
{
	g_autofree gchar *url = NULL;

	url = pr_list_url(LEGACY_CONFIG,
	                  "https://codeberg.org/someone/thing.git",
	                  GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(url, ==,
	                "https://codeberg.org/api/v1/repos/someone/thing/pulls");
}

/* A default_host that is not repeated under hosts is the forge's too. */
static void
test_default_host_only(void)
{
	g_autofree gchar *url = NULL;

	url = pr_list_url("forges: { forgejo: { default_host: git.a.test, "
	                  "api_url: \"https://api.a.test/api/v1\" } }\n",
	                  "https://git.a.test/acme/widget.git",
	                  GCTL_FORGE_TYPE_UNKNOWN);
	g_assert_cmpstr(url, ==,
	                "https://api.a.test/api/v1/repos/acme/widget/pulls");
}

/*
 * HOST:PORT under hosts is the server of a remote with that port, and of
 * no other: HOST is another entry.
 */
static void
test_host_with_port(void)
{
	static const gchar yaml[] =
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.a.test\n"
		"      - \"git.a.test:3000\"\n"
		"      - { host: \"git.b.test:3000\", "
		"api_url: \"http://git.b.test:3000/api/v1\" }\n";
	static const struct {
		const gchar *remote;
		GctlForgeType forced;
		const gchar *want;
	} rows[] = {
		{ "https://git.a.test:3000/o/r.git", GCTL_FORGE_TYPE_UNKNOWN,
		  "https://git.a.test:3000/api/v1/repos/o/r/pulls" },
		{ "https://git.a.test:3000/o/r.git", GCTL_FORGE_TYPE_FORGEJO,
		  "https://git.a.test:3000/api/v1/repos/o/r/pulls" },
		{ "http://git.b.test:3000/o/r.git", GCTL_FORGE_TYPE_UNKNOWN,
		  "http://git.b.test:3000/api/v1/repos/o/r/pulls" },
		{ "https://git.a.test/o/r.git", GCTL_FORGE_TYPE_UNKNOWN,
		  "https://git.a.test/api/v1/repos/o/r/pulls" },
		{ "https://git.a.test:8443/o/r.git", GCTL_FORGE_TYPE_UNKNOWN,
		  "https://git.a.test/api/v1/repos/o/r/pulls" },
		/* the port of ssh is not the one of the API */
		{ "ssh://git@git.a.test:3000/o/r.git", GCTL_FORGE_TYPE_UNKNOWN,
		  "https://git.a.test/api/v1/repos/o/r/pulls" },
		{ "https://git.b.test/o/r.git", GCTL_FORGE_TYPE_UNKNOWN, NULL }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *url = NULL;

		url = pr_list_url(yaml, rows[i].remote, rows[i].forced);
		g_assert_cmpstr(url, ==, rows[i].want);
	}
}

/*
 * A forge below a path of its server: the path is in its http remotes,
 * but it is no part of the owner.
 */
static void
test_web_prefix(void)
{
	static const gchar yaml[] =
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.a.test\n"
		"      - { host: git.b.test, "
		"api_url: \"https://gw.test/forge/api/v1\" }\n"
		"    default_host: git.a.test\n"
		"    api_url: https://git.a.test/x/forge/api/v1/\n";
#define BELOW "https://git.a.test/x/forge/api/v1/repos/"
	static const gchar * const rows[][2] = {
		{ "https://git.a.test/x/forge/o/r.git", BELOW "o/r/pulls" },
		{ "http://u@git.a.test/x/forge/g/s/r", BELOW "g%2Fs/r/pulls" },
		/* whole components only */
		{ "https://git.a.test/x/forged/r.git",
		  BELOW "x%2Fforged/r/pulls" },
		/* not without an owner behind it, and never over ssh */
		{ "https://git.a.test/x/forge/r.git",
		  BELOW "x%2Fforge/r/pulls" },
		{ "git@git.a.test:x/forge/o/r.git",
		  BELOW "x%2Fforge%2Fo/r/pulls" },
		/* a gateway on another host does not say it of this one */
		{ "https://git.b.test/forge/o/r.git",
		  "https://gw.test/forge/api/v1/repos/forge%2Fo/r/pulls" }
	};
#undef BELOW
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autofree gchar *url = NULL;

		url = pr_list_url(yaml, rows[i][0], GCTL_FORGE_TYPE_UNKNOWN);
		g_assert_cmpstr(url, ==, rows[i][1]);
	}
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	/* Keep the user's environment out of the resolver. */
	g_unsetenv("GITCTL_HOST_FORGEJO");

	g_test_add_func("/api-origin/per-host-api-url-wins",
	                test_per_host_api_url_wins);
	g_test_add_func("/api-origin/per-host-entry-maps-forge",
	                test_per_host_entry_maps_forge);
	g_test_add_func("/api-origin/unlisted-https-host-uses-own-origin",
	                test_unlisted_https_host_uses_own_origin);
	g_test_add_func("/api-origin/legacy-api-url-serves-ssh-alias",
	                test_legacy_api_url_serves_ssh_alias);
	g_test_add_func("/api-origin/legacy-config-parses",
	                test_legacy_config_parses);
	g_test_add_func("/api-origin/forced-forge-other-forge-host",
	                test_forced_forge_other_forge_host);
	g_test_add_func("/api-origin/builtin-codeberg-keeps-own-origin",
	                test_builtin_codeberg_keeps_own_origin);
	g_test_add_func("/api-origin/default-host-only",
	                test_default_host_only);
	g_test_add_func("/api-origin/host-with-port", test_host_with_port);
	g_test_add_func("/api-origin/web-prefix", test_web_prefix);

	return g_test_run();
}
