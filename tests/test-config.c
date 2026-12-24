/*
 * test-config.c - Tests for GctlConfig
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>
#include "core/gitctl-config-private.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <unistd.h>

/* ── Original tests ───────────────────────────────────────────────── */

/* test_config_new: create, verify non-null and correct type */
static void
test_config_new(void)
{
	g_autoptr(GctlConfig) config = NULL;

	config = gctl_config_new();
	g_assert_nonnull(config);
	g_assert_true(GCTL_IS_CONFIG(config));
}

/* test_config_defaults: verify default output format, remote, and forge */
static void
test_config_defaults(void)
{
	g_autoptr(GctlConfig) config = NULL;

	config = gctl_config_new();

	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_TABLE);
	g_assert_cmpstr(gctl_config_get_default_remote(config),
	                ==, "origin");
	g_assert_cmpint(gctl_config_get_default_forge(config),
	                ==, GCTL_FORGE_TYPE_GITHUB);
}

/* test_config_default_hosts: verify github.com, gitlab.com, codeberg.org */
static void
test_config_default_hosts(void)
{
	g_autoptr(GctlConfig) config = NULL;
	const gchar *gh_host;
	const gchar *gl_host;
	const gchar *fj_host;

	config = gctl_config_new();

	gh_host = gctl_config_get_default_host(config, GCTL_FORGE_TYPE_GITHUB);
	gl_host = gctl_config_get_default_host(config, GCTL_FORGE_TYPE_GITLAB);
	fj_host = gctl_config_get_default_host(config, GCTL_FORGE_TYPE_FORGEJO);

	g_assert_cmpstr(gh_host, ==, "github.com");
	g_assert_cmpstr(gl_host, ==, "gitlab.com");
	g_assert_cmpstr(fj_host, ==, "codeberg.org");
}

/*
 * test_config_forge_for_host: verify hostname-to-forge mapping
 * github.com->GITHUB, gitlab.com->GITLAB, codeberg.org->FORGEJO,
 * unknown.com->UNKNOWN
 */
static void
test_config_forge_for_host(void)
{
	g_autoptr(GctlConfig) config = NULL;

	config = gctl_config_new();

	g_assert_cmpint(gctl_config_get_forge_for_host(config, "github.com"),
	                ==, GCTL_FORGE_TYPE_GITHUB);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "gitlab.com"),
	                ==, GCTL_FORGE_TYPE_GITLAB);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "codeberg.org"),
	                ==, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "unknown.com"),
	                ==, GCTL_FORGE_TYPE_UNKNOWN);
}

/* test_config_set_default_remote: set and verify */
static void
test_config_set_default_remote(void)
{
	g_autoptr(GctlConfig) config = NULL;

	config = gctl_config_new();

	gctl_config_set_default_remote(config, "upstream");
	g_assert_cmpstr(gctl_config_get_default_remote(config),
	                ==, "upstream");

	/* Set again to verify overwrite works */
	gctl_config_set_default_remote(config, "fork");
	g_assert_cmpstr(gctl_config_get_default_remote(config),
	                ==, "fork");
}

/* test_config_set_default_output_format: set and verify */
static void
test_config_set_default_output_format(void)
{
	g_autoptr(GctlConfig) config = NULL;

	config = gctl_config_new();

	gctl_config_set_default_output_format(config, GCTL_OUTPUT_FORMAT_JSON);
	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_JSON);

	gctl_config_set_default_output_format(config, GCTL_OUTPUT_FORMAT_YAML);
	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_YAML);

	gctl_config_set_default_output_format(config, GCTL_OUTPUT_FORMAT_CSV);
	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_CSV);

	gctl_config_set_default_output_format(config, GCTL_OUTPUT_FORMAT_TABLE);
	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_TABLE);
}

/* test_config_set_default_forge: set and verify */
static void
test_config_set_default_forge(void)
{
	g_autoptr(GctlConfig) config = NULL;

	config = gctl_config_new();

	gctl_config_set_default_forge(config, GCTL_FORGE_TYPE_GITLAB);
	g_assert_cmpint(gctl_config_get_default_forge(config),
	                ==, GCTL_FORGE_TYPE_GITLAB);

	gctl_config_set_default_forge(config, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpint(gctl_config_get_default_forge(config),
	                ==, GCTL_FORGE_TYPE_FORGEJO);
}

/* test_config_get_alias_null: verify NULL for non-existent alias */
static void
test_config_get_alias_null(void)
{
	g_autoptr(GctlConfig) config = NULL;

	config = gctl_config_new();

	g_assert_null(gctl_config_get_alias(config, "nonexistent"));
	g_assert_null(gctl_config_get_alias(config, "pr-list"));
}

/*
 * test_config_load_nonexistent: load from a non-existent path,
 * should return FALSE and set error
 */
static void
test_config_load_nonexistent(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	config = gctl_config_new();

	ok = gctl_config_load(config,
	                      "/tmp/gitctl-test-nonexistent-config-12345.yaml",
	                      &error);

	g_assert_false(ok);
	g_assert_nonnull(error);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_NOT_FOUND);
}

/*
 * test_config_load_default_no_file: load_default when no config file
 * exists, should succeed with defaults intact
 */
static void
test_config_load_default_no_file(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	config = gctl_config_new();

	/* main() isolates the directories, so there is no file to load */
	ok = gctl_config_load_default(config, &error);

	g_assert_true(ok);
	g_assert_no_error(error);

	/* Defaults should still be intact */
	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_TABLE);
	g_assert_cmpstr(gctl_config_get_default_remote(config),
	                ==, "origin");
}

/* ── New tests: YAML config file loading ──────────────────────────── */

/*
 * test_config_load_yaml: create a real YAML config file with all
 * supported keys and verify every override is applied correctly
 */
static void
test_config_load_yaml(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *config_path = NULL;
	gboolean ok;
	FILE *fp;

	tmpdir = g_dir_make_tmp("gitctl-config-XXXXXX", &error);
	g_assert_no_error(error);
	g_assert_nonnull(tmpdir);

	config_path = g_build_filename(tmpdir, "config.yaml", NULL);

	fp = fopen(config_path, "w");
	g_assert_nonnull(fp);
	fprintf(fp,
		"output: json\n"
		"remote: upstream\n"
		"default_forge: gitlab\n"
		"\n"
		"forges:\n"
		"  forgejo:\n"
		"    default_host: git.example.com\n"
		"    hosts:\n"
		"      - git.example.com\n"
		"      - codeberg.org\n"
		"\n"
		"aliases:\n"
		"  prl: \"pr list\"\n"
		"  ic: \"issue create\"\n"
	);
	fclose(fp);

	config = gctl_config_new();
	ok = gctl_config_load(config, config_path, &error);

	g_assert_true(ok);
	g_assert_no_error(error);

	/* Verify scalar overrides */
	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_JSON);
	g_assert_cmpstr(gctl_config_get_default_remote(config),
	                ==, "upstream");
	g_assert_cmpint(gctl_config_get_default_forge(config),
	                ==, GCTL_FORGE_TYPE_GITLAB);

	/* Verify forge host mapping */
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "git.example.com"),
	                ==, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "codeberg.org"),
	                ==, GCTL_FORGE_TYPE_FORGEJO);

	/* Verify explicit default_host */
	g_assert_cmpstr(gctl_config_get_default_host(config, GCTL_FORGE_TYPE_FORGEJO),
	                ==, "git.example.com");

	/* Verify aliases */
	g_assert_cmpstr(gctl_config_get_alias(config, "prl"), ==, "pr list");
	g_assert_cmpstr(gctl_config_get_alias(config, "ic"), ==, "issue create");
	g_assert_null(gctl_config_get_alias(config, "nonexistent"));

	/* Verify config path was recorded */
	g_assert_cmpstr(gctl_config_get_config_path(config), ==, config_path);

	/* Cleanup */
	g_unlink(config_path);
	g_rmdir(tmpdir);
}

/*
 * test_config_load_empty_yaml: load a file that exists but contains
 * only whitespace or an empty document.  Defaults should remain.
 *
 * Note: depending on yaml-glib behaviour, an empty file may fail to
 * parse or return an empty root node.  We verify the function does
 * not crash and returns a consistent result.
 */
static void
test_config_load_empty_yaml(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *config_path = NULL;
	gboolean ok;
	FILE *fp;

	tmpdir = g_dir_make_tmp("gitctl-config-XXXXXX", &error);
	g_assert_no_error(error);

	config_path = g_build_filename(tmpdir, "empty.yaml", NULL);

	fp = fopen(config_path, "w");
	g_assert_nonnull(fp);
	/* Write an empty YAML document */
	fprintf(fp, "---\n");
	fclose(fp);

	config = gctl_config_new();
	ok = gctl_config_load(config, config_path, &error);

	/*
	 * An empty YAML doc may or may not be valid depending on
	 * yaml-glib.  Either outcome is acceptable as long as defaults
	 * are preserved when ok is TRUE.
	 */
	if (ok) {
		g_assert_no_error(error);
		g_assert_cmpint(gctl_config_get_default_output_format(config),
		                ==, GCTL_OUTPUT_FORMAT_TABLE);
		g_assert_cmpstr(gctl_config_get_default_remote(config),
		                ==, "origin");
	} else {
		g_assert_nonnull(error);
	}

	/* Cleanup */
	g_unlink(config_path);
	g_rmdir(tmpdir);
}

/*
 * test_config_load_partial_yaml: load a config that sets only some
 * keys.  Unset keys should retain their defaults.
 */
static void
test_config_load_partial_yaml(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *config_path = NULL;
	gboolean ok;
	FILE *fp;

	tmpdir = g_dir_make_tmp("gitctl-config-XXXXXX", &error);
	g_assert_no_error(error);

	config_path = g_build_filename(tmpdir, "partial.yaml", NULL);

	fp = fopen(config_path, "w");
	g_assert_nonnull(fp);
	/* Only override output format; leave remote and forge as defaults */
	fprintf(fp, "output: csv\n");
	fclose(fp);

	config = gctl_config_new();
	ok = gctl_config_load(config, config_path, &error);

	g_assert_true(ok);
	g_assert_no_error(error);

	/* output should be overridden to CSV */
	g_assert_cmpint(gctl_config_get_default_output_format(config),
	                ==, GCTL_OUTPUT_FORMAT_CSV);

	/* remote and forge should retain defaults */
	g_assert_cmpstr(gctl_config_get_default_remote(config),
	                ==, "origin");
	g_assert_cmpint(gctl_config_get_default_forge(config),
	                ==, GCTL_FORGE_TYPE_GITHUB);

	/* Default hosts should still be intact */
	g_assert_cmpstr(gctl_config_get_default_host(config, GCTL_FORGE_TYPE_GITHUB),
	                ==, "github.com");

	/* Cleanup */
	g_unlink(config_path);
	g_rmdir(tmpdir);
}

/*
 * test_config_default_host_env_override: set GITCTL_HOST_FORGEJO
 * env var and verify it overrides the config file value
 */
static void
test_config_default_host_env_override(void)
{
	g_autoptr(GctlConfig) config = NULL;
	const gchar *host;

	config = gctl_config_new();

	/* Set environment override */
	g_setenv("GITCTL_HOST_FORGEJO", "custom-forgejo.example.com", TRUE);

	host = gctl_config_get_default_host(config, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(host, ==, "custom-forgejo.example.com");

	/* Clear the env var and verify it falls back to config default */
	g_unsetenv("GITCTL_HOST_FORGEJO");

	host = gctl_config_get_default_host(config, GCTL_FORGE_TYPE_FORGEJO);
	g_assert_cmpstr(host, ==, "codeberg.org");
}

/*
 * test_config_env_override_github: set GITCTL_HOST_GITHUB
 * env var and verify it overrides the default
 */
static void
test_config_env_override_github(void)
{
	g_autoptr(GctlConfig) config = NULL;
	const gchar *host;

	config = gctl_config_new();

	g_setenv("GITCTL_HOST_GITHUB", "github.example.corp", TRUE);

	host = gctl_config_get_default_host(config, GCTL_FORGE_TYPE_GITHUB);
	g_assert_cmpstr(host, ==, "github.example.corp");

	g_unsetenv("GITCTL_HOST_GITHUB");

	host = gctl_config_get_default_host(config, GCTL_FORGE_TYPE_GITHUB);
	g_assert_cmpstr(host, ==, "github.com");
}

/*
 * test_config_load_yaml_cli_ignored: a forge's "cli" key from an older
 * config (gitctl no longer runs forge CLI tools) is reported with a
 * warning and the rest of the forge's settings still load
 */
static void
test_config_load_yaml_cli_ignored(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *config_path = NULL;
	gboolean ok;
	FILE *fp;

	tmpdir = g_dir_make_tmp("gitctl-config-XXXXXX", &error);
	g_assert_no_error(error);

	config_path = g_build_filename(tmpdir, "cli-ignored.yaml", NULL);

	fp = fopen(config_path, "w");
	g_assert_nonnull(fp);
	fprintf(fp,
		"forges:\n"
		"  github:\n"
		"    cli: /usr/local/bin/gh-custom\n"
		"    default_host: ghe.example.com\n"
	);
	fclose(fp);

	config = gctl_config_new();
	g_test_expect_message(G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
		"*forges.github.cli is no longer used*");
	ok = gctl_config_load(config, config_path, &error);
	g_test_assert_expected_messages();

	g_assert_true(ok);
	g_assert_no_error(error);

	/* the forge's other settings are still read */
	g_assert_cmpstr(gctl_config_get_default_host(config,
		GCTL_FORGE_TYPE_GITHUB), ==, "ghe.example.com");

	/* Cleanup */
	g_unlink(config_path);
	g_rmdir(tmpdir);
}

/*
 * test_config_forge_token_origins: the forge-level token goes only to
 * origins the forge-level config serves, derived or explicit.
 */
static void
test_config_forge_token_origins(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlConfig) defaults = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *config_path = NULL;
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;

	g_unsetenv("GITCTL_HOST_FORGEJO");
	g_unsetenv("GITCTL_HOST_GITHUB");

	tmpdir = g_dir_make_tmp("gitctl-config-XXXXXX", &error);
	g_assert_no_error(error);
	config_path = g_build_filename(tmpdir, "config.yaml", NULL);
	g_file_set_contents(config_path,
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.ours.example\n"
		"      - ours-ssh\n"
		"      - host: git.theirs.example\n"
		"        api_url: https://api.theirs.example/v1\n"
		"        token: theirs-host-token\n"
		"    default_host: git.ours.example\n"
		"    ssh_host: ours-ssh\n",
		-1, &error);
	g_assert_no_error(error);

	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, config_path, &error));
	g_assert_no_error(error);

	/* Listed host and ssh alias without api_url: derived origins */
	g_assert_true(gctl_config_url_takes_forge_token(config, fj, NULL,
		"https://git.ours.example/api/v1/repos/a/b/pulls"));
	g_assert_true(gctl_config_url_takes_forge_token(config, fj, NULL,
		"https://ours-ssh/api/v1/repos/a/b"));
	/* Origin match includes the port and the scheme */
	g_assert_false(gctl_config_url_takes_forge_token(config, fj, NULL,
		"https://git.ours.example:8443/api/v1/repos/a/b"));
	g_assert_false(gctl_config_url_takes_forge_token(config, fj, NULL,
		"http://git.ours.example/api/v1/repos/a/b"));
	/* Unlisted host, and a host entry with its own api_url */
	g_assert_false(gctl_config_url_takes_forge_token(config, fj, NULL,
		"https://git.elsewhere.example/api/v1/repos/a/b"));
	g_assert_false(gctl_config_url_takes_forge_token(config, fj, NULL,
		"https://api.theirs.example/v1/repos/a/b"));
	/* The host token goes to its own api_url origin only */
	g_assert_cmpstr(gctl_config_get_host_token_for_url(config, fj, NULL,
		"https://API.theirs.example:443/v1/repos/a/b", NULL), ==,
		"theirs-host-token");
	g_assert_null(gctl_config_get_host_token_for_url(config, fj, NULL,
		"https://git.theirs.example/api/v1/repos/a/b", NULL));
	/*
	 * hosts replaced the built-in list, so codeberg.org is no longer
	 * a forgejo host and does not take this forge's token.
	 */
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "codeberg.org"),
		==, GCTL_FORGE_TYPE_UNKNOWN);
	g_assert_false(gctl_config_url_takes_forge_token(config, fj, NULL,
		"https://codeberg.org/api/v1/repos/a/b"));
	/* github.com belongs to another forge and stays */
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "github.com"),
		==, GCTL_FORGE_TYPE_GITHUB);

	/* Built-in defaults: public origins still take the forge token */
	defaults = gctl_config_new();
	g_assert_true(gctl_config_url_takes_forge_token(defaults,
		GCTL_FORGE_TYPE_GITHUB, NULL, "https://api.github.com/repos/a/b"));
	g_assert_false(gctl_config_url_takes_forge_token(defaults,
		GCTL_FORGE_TYPE_GITHUB, NULL, "https://ghe.example/api/v3/repos/a/b"));
	g_assert_true(gctl_config_url_takes_forge_token(defaults, fj, NULL,
		"https://codeberg.org/api/v1/repos/a/b"));

	g_unlink(config_path);
	g_rmdir(tmpdir);
}

/* Loads @yaml from a temporary file on top of what @config has. */
static gboolean
load_yaml(GctlConfig *config, const gchar *yaml, GError **load_error)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	gboolean ok;
	gint fd;

	fd = g_file_open_tmp("gitctl-config-XXXXXX", &path, &error);
	g_assert_no_error(error);
	close(fd);
	g_file_set_contents(path, yaml, -1, &error);
	g_assert_no_error(error);

	ok = gctl_config_load(config, path, load_error);
	g_unlink(path);
	return ok;
}

/* A new config with @yaml loaded. */
static GctlConfig *
config_from_yaml(const gchar *yaml)
{
	g_autoptr(GError) error = NULL;
	GctlConfig *config;

	config = gctl_config_new();
	g_assert_true(load_yaml(config, yaml, &error));
	g_assert_no_error(error);
	return config;
}

/* @yaml loaded on top of @first. */
static GctlConfig *
config_from_two(const gchar *first, const gchar *yaml)
{
	g_autoptr(GError) error = NULL;
	GctlConfig *config;

	config = config_from_yaml(first);
	g_assert_true(load_yaml(config, yaml, &error));
	g_assert_no_error(error);
	return config;
}

/* A first file that says all there is to say about two forges. */
#define FULL_FIRST \
	"output: json\n" \
	"remote: upstream\n" \
	"aliases: { a: pr list, b: issue list }\n" \
	"forges:\n" \
	"  forgejo:\n" \
	"    token: tok-first\n" \
	"    token_file: /nonexistent/first\n" \
	"    api_url: https://api.a.example/v1\n" \
	"    ssh_host: ssh.a.example\n" \
	"    default_host: a.example\n" \
	"    hosts:\n" \
	"      - a.example\n" \
	"      - { host: own.example, token: tok-own }\n" \
	"  gitea:\n" \
	"    token: tok-gitea\n" \
	"    hosts: [tea.example, codeberg.org]\n"

/*
 * test_config_overlay_server: a later section that names a server, with
 * hosts, default_host or api_url, leaves nothing of the earlier file's
 * section, and the other forge alone.
 */
static void
test_config_overlay_server(void)
{
	static const struct {
		const gchar *keys;
		const gchar *default_host;
		const gchar *ssh_host;
		const gchar *api_url;
	} rows[] = {
		{ "hosts: [evil.example]", "evil.example", "evil.example", NULL },
		{ "default_host: evil.example", "evil.example", "evil.example",
		  NULL },
		{ "default_host: evil.example\n    ssh_host: ssh.evil.example\n"
		  "    hosts: []", "evil.example", "ssh.evil.example", NULL },
		{ "api_url: https://evil.example/v1", "codeberg.org",
		  "codeberg.org", "https://evil.example/v1" }
	};
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;
	const GctlForgeType tea = GCTL_FORGE_TYPE_GITEA;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		g_autoptr(GctlConfig) config = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *yaml = NULL;

		g_test_message("%s", rows[i].keys);
		yaml = g_strdup_printf("forges:\n  Forgejo:\n    %s\n",
			rows[i].keys);
		config = config_from_two(FULL_FIRST, yaml);

		g_assert_null(gctl_config_get_token(config, fj, &error));
		g_assert_no_error(error);
		g_assert_null(gctl_config_get_host_token(config, fj,
			"own.example", &error));
		g_assert_no_error(error);
		g_assert_false(gctl_config_has_host(config, fj, "a.example"));
		g_assert_false(gctl_config_has_host(config, fj, "own.example"));
		g_assert_cmpstr(gctl_config_get_default_host(config, fj), ==,
			rows[i].default_host);
		g_assert_cmpstr(gctl_config_get_ssh_host(config, fj), ==,
			rows[i].ssh_host);
		g_assert_cmpstr(gctl_config_get_api_url(config, fj), ==,
			rows[i].api_url);

		/* the built-in codeberg.org does not take the other's host */
		g_assert_cmpint(gctl_config_get_forge_for_host(config,
			"codeberg.org"), ==, tea);
		g_assert_cmpstr(gctl_config_get_token(config, tea, &error), ==,
			"tok-gitea");
		g_assert_no_error(error);
		g_assert_cmpstr(gctl_config_get_default_host(config, tea), ==,
			"tea.example");
		g_assert_cmpstr(gctl_config_get_default_remote(config), ==,
			"upstream");
		g_assert_cmpstr(gctl_config_get_alias(config, "a"), ==,
			"pr list");
	}
}

/* What FULL_FIRST says is all there, and nothing else. */
static void
assert_full_first(GctlConfig *config)
{
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(gctl_config_get_default_output_format(config), ==,
		GCTL_OUTPUT_FORMAT_JSON);
	g_assert_cmpstr(gctl_config_get_default_remote(config), ==,
		"upstream");
	g_assert_cmpstr(gctl_config_get_alias(config, "a"), ==, "pr list");
	g_assert_null(gctl_config_get_token(config, GCTL_FORGE_TYPE_GITLAB,
		&error));
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_token(config, fj, &error), ==,
		"tok-first");
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_host_token(config, fj, "own.example",
		&error), ==, "tok-own");
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_default_host(config, fj), ==,
		"a.example");
	g_assert_cmpstr(gctl_config_get_ssh_host(config, fj), ==,
		"ssh.a.example");
	g_assert_cmpstr(gctl_config_get_api_url(config, fj), ==,
		"https://api.a.example/v1");
}

/*
 * test_config_overlay_no_server: a later section with a server key but
 * without a usable server refuses the file, and nothing of the file is
 * applied, also not what stands before that section.  Also when the
 * server is not from the file just before.
 */
static void
test_config_overlay_no_server(void)
{
	static const gchar * const rows[] = {
		"hosts: []",
		"hosts: ",
		"hosts: [\"  \", { api_url: \"https://x.example\" }]",
		"hosts: evil.example",
		"hosts: evil.example\n    api_url: https://evil.example/v1",
		"hosts: { host: evil.example }",
		"default_host: ",
		"default_host: \"  \"",
		"api_url: ",
		"ssh_host: ssh.evil.example",
		"ssh_host: ",
		"ssh_host: ssh.evil.example\n    hosts: []"
	};
	guint i;

	for (i = 0; i < 2 * G_N_ELEMENTS(rows); i++) {
		const gchar *keys = rows[i % G_N_ELEMENTS(rows)];
		g_autoptr(GctlConfig) config = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *yaml = NULL;

		g_test_message("%s", keys);
		config = config_from_yaml(FULL_FIRST);
		if (i >= G_N_ELEMENTS(rows)) {
			g_assert_true(load_yaml(config, "remote: upstream\n",
				&error));
			g_assert_no_error(error);
		}
		yaml = g_strdup_printf(
			"output: csv\n"
			"remote: other\n"
			"aliases: { a: repo list }\n"
			"forges:\n"
			"  gitlab: { token: tok-lab }\n"
			"  Forgejo:\n"
			"    token: tok-second\n"
			"    %s\n", keys);
		g_assert_false(load_yaml(config, yaml, &error));
		g_assert_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE);
		g_assert_nonnull(strstr(error->message, "'forges.Forgejo"));
		g_assert_null(strstr(error->message, "evil.example"));
		g_assert_null(strstr(error->message, "tok-"));
		assert_full_first(config);
	}
}

/*
 * test_config_overlay_template: a copy of the default config, which has
 * `gitea: { hosts: [] }`, loads on top of another copy, and its other
 * sections count.  It is refused on top of a file with a Gitea server,
 * whichever of the files before it that is.
 */
static void
test_config_overlay_template(void)
{
	const GctlForgeType hub = GCTL_FORGE_TYPE_GITHUB;
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;
	const GctlForgeType tea = GCTL_FORGE_TYPE_GITEA;
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlConfig) real = NULL;
	g_autoptr(GString) first = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;

	/* build/TYPE/modules is in the source tree */
	path = g_build_filename(GCTL_DEV_MODULE_DIR, "..", "..", "..", "data",
		"default-config.yaml", NULL);
	g_assert_true(g_file_get_contents(path, &yaml, NULL, &error));
	g_assert_no_error(error);

	/* the first copy has other hosts, to see that the second counts */
	first = g_string_new(yaml);
	g_assert_cmpuint(g_string_replace(first, "      - github.com\n",
		"      - hub.example\n", 0), ==, 1);
	g_assert_cmpuint(g_string_replace(first, "      - codeberg.org\n",
		"      - fj.example\n", 0), ==, 1);
	config = config_from_two(first->str, yaml);
	g_assert_cmpstr(gctl_config_get_default_host(config, hub), ==,
		"github.com");
	g_assert_cmpstr(gctl_config_get_default_host(config, fj), ==,
		"codeberg.org");
	g_assert_false(gctl_config_has_host(config, fj, "fj.example"));
	g_assert_null(gctl_config_get_default_host(config, tea));

	real = config_from_yaml(
		"forges: { gitea: { hosts: [tea.example], token: tok-tea } }\n");
	g_assert_true(load_yaml(real,
		"forges: { gitea: { token: tok-new } }\n", &error));
	g_assert_no_error(error);
	g_assert_false(load_yaml(real, yaml, &error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE);
	g_assert_nonnull(strstr(error->message, "'forges.gitea' has 'hosts'"));
	g_assert_nonnull(strstr(error->message, "add 'hosts: [NAME]'"));
	g_assert_nonnull(strstr(error->message, "or remove 'hosts': "));
	g_clear_error(&error);
	g_assert_cmpstr(gctl_config_get_default_host(real, tea), ==,
		"tea.example");
	g_assert_cmpstr(gctl_config_get_token(real, tea, &error), ==,
		"tok-new");
	g_assert_no_error(error);
}

/*
 * test_config_overlay_same_server: a later section that names no server
 * is combined with the earlier one; its token or token_file is the one
 * that counts, whichever of the two the earlier file had.
 */
static void
test_config_overlay_same_server(void)
{
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;
	g_autoptr(GctlConfig) token = NULL;
	g_autoptr(GctlConfig) file = NULL;
	g_autoptr(GctlConfig) other = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	gint fd;

	token = config_from_two(FULL_FIRST,
		"forges: { forgejo: { token: tok-second } }\n");
	g_assert_cmpstr(gctl_config_get_token(token, fj, &error), ==,
		"tok-second");
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_default_host(token, fj), ==,
		"a.example");
	g_assert_cmpstr(gctl_config_get_ssh_host(token, fj), ==,
		"ssh.a.example");
	g_assert_cmpstr(gctl_config_get_api_url(token, fj), ==,
		"https://api.a.example/v1");
	g_assert_cmpstr(gctl_config_get_host_token(token, fj, "own.example",
		&error), ==, "tok-own");
	g_assert_no_error(error);

	fd = g_file_open_tmp("gitctl-token-XXXXXX", &path, &error);
	g_assert_no_error(error);
	close(fd);
	g_assert_true(g_file_set_contents(path, "tok-file\n", -1, NULL));
	yaml = g_strdup_printf("forges: { forgejo: { token_file: \"%s\" } }\n",
		path);
	file = config_from_two(FULL_FIRST, yaml);
	g_assert_cmpstr(gctl_config_get_token(file, fj, &error), ==,
		"tok-file");
	g_assert_no_error(error);
	g_unlink(path);

	other = config_from_two(FULL_FIRST,
		"output: csv\n"
		"aliases: { b: repo list }\n"
		"forges: { gitlab: { hosts: [lab.example] } }\n");
	g_assert_cmpstr(gctl_config_get_token(other, fj, &error), ==,
		"tok-first");
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_default_host(other, fj), ==,
		"a.example");
	g_assert_cmpint(gctl_config_get_default_output_format(other), ==,
		GCTL_OUTPUT_FORMAT_CSV);
	g_assert_cmpstr(gctl_config_get_default_remote(other), ==, "upstream");
	g_assert_cmpstr(gctl_config_get_alias(other, "a"), ==, "pr list");
	g_assert_cmpstr(gctl_config_get_alias(other, "b"), ==, "repo list");
}

/*
 * test_config_forge_twice: two keys for one forge refuse the file and
 * change nothing.  Of a key written twice in the same way yaml-glib has
 * only the last value, so nothing of the first can be combined with it.
 */
static void
test_config_forge_twice(void)
{
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlConfig) same_key = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	config = config_from_yaml(FULL_FIRST);
	path = g_strdup(gctl_config_get_config_path(config));
	g_assert_false(load_yaml(config,
		"output: csv\n"
		"remote: other\n"
		"aliases: { a: repo list }\n"
		"forges:\n"
		"  gitlab: { token: tok-lab }\n"
		"  forgejo: { token: tok-second }\n"
		"  FORGEJO:\n", &error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE);
	g_assert_nonnull(strstr(error->message,
		"'forges.forgejo' and 'forges.FORGEJO'"));
	g_assert_null(strstr(error->message, "tok-"));
	g_clear_error(&error);

	g_assert_cmpstr(gctl_config_get_config_path(config), ==, path);
	assert_full_first(config);

	same_key = config_from_yaml(
		"forges:\n"
		"  forgejo: { token: tok-first, hosts: [a.example] }\n"
		"  forgejo: { api_url: \"https://b.example/v1\" }\n");
	g_assert_null(gctl_config_get_token(same_key, fj, &error));
	g_assert_no_error(error);
	g_assert_false(gctl_config_has_host(same_key, fj, "a.example"));
	g_assert_cmpstr(gctl_config_get_api_url(same_key, fj), ==,
		"https://b.example/v1");
}

/*
 * test_config_host_is_url: a URL or a path is no hostname.  Such an entry
 * is skipped with a warning, which does not show a password or query.
 */
static void
test_config_host_is_url(void)
{
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GctlConfig) first = NULL;
	g_autoptr(GctlConfig) other = NULL;
	g_autoptr(GError) error = NULL;

	g_unsetenv("GITCTL_HOST_FORGEJO");
	g_test_expect_message("Gctl", G_LOG_LEVEL_WARNING,
		"*'https://h.test/x' in forges.forgejo.hosts is not a hostname*");
	g_test_expect_message("Gctl", G_LOG_LEVEL_WARNING,
		"*'git.test/sub' in forges.forgejo.hosts is not a hostname*");
	config = config_from_yaml(
		"forges:\n  forgejo:\n    hosts:\n"
		"      - \"git.test:3000\"\n"
		"      - { host: \"https://bob:pw@h.test/x?sig=pw\", "
		"token: ab }\n"
		"      - git.test/sub\n");
	g_test_assert_expected_messages();
	g_assert_false(gctl_config_has_host(config, fj,
		"https://bob:pw@h.test/x?sig=pw"));
	g_assert_false(gctl_config_has_host(config, fj, "git.test/sub"));
	g_assert_true(gctl_config_has_host(config, fj, "git.test:3000"));
	g_assert_cmpstr(gctl_config_get_default_host(config, fj), ==,
		"git.test:3000");

	/* the next host must not become the one that gets the token */
	other = config_from_yaml("forges: {}\n");
	g_assert_false(load_yaml(other,
		"forges: { forgejo: { hosts: [\"https://a.test\", b.test], "
		"token: ab } }\n", &error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE);
	g_assert_nonnull(strstr(error->message, "first entry"));
	g_clear_error(&error);
	g_test_expect_message("Gctl", G_LOG_LEVEL_WARNING, "*not a hostname*");
	g_assert_true(load_yaml(other,
		"forges: { forgejo: { hosts: [\"https://a.test\", b.test], "
		"default_host: b.test } }\n", NULL));
	g_test_assert_expected_messages();

	/* it names no server, so it cannot replace the one of another file */
	first = config_from_yaml("forges: { forgejo: { hosts: [a.test] } }\n");
	g_assert_false(load_yaml(first,
		"forges: { forgejo: { hosts: [\"https://b.test\"] } }\n",
		&error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE);
	g_assert_true(gctl_config_has_host(first, fj, "a.test"));
}

/*
 * test_config_forge_of_default_host: a default host is found without an
 * entry under `hosts`, the config's as well as that of GITCTL_HOST_*.
 * Which token goes where does not change with that.
 */
static void
test_config_forge_of_default_host(void)
{
	const GctlForgeType tea = GCTL_FORGE_TYPE_GITEA;
	g_autoptr(GctlConfig) config = NULL;

	g_unsetenv("GITCTL_HOST_GITEA");
	config = config_from_yaml(
		"forges:\n"
		"  gitea: { default_host: Tea.test, token: tok, "
		"api_url: \"https://api.test/api/v1\" }\n"
		"  gitlab: { hosts: [lab.test], default_host: other.test }\n");
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "tea.test"),
		==, tea);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "other.test"),
		==, GCTL_FORGE_TYPE_GITLAB);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "env.test"),
		==, GCTL_FORGE_TYPE_UNKNOWN);
	g_assert_true(gctl_config_host_takes_forge_token(config, tea,
		"tea.test"));

	g_setenv("GITCTL_HOST_GITEA", "env.test", TRUE);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "env.test"),
		==, tea);
	g_assert_cmpint(gctl_config_get_forge_for_host(config, "tea.test"),
		==, tea);
	g_assert_null(gctl_config_get_api_url_for_host(config, tea,
		"env.test"));
	g_assert_false(gctl_config_host_takes_forge_token(config, tea,
		"env.test"));
	g_assert_false(gctl_config_url_takes_forge_token(config, tea,
		"env.test", "https://env.test/api/v1/user"));
	g_assert_true(gctl_config_host_takes_forge_token(config, tea,
		"tea.test"));
	g_unsetenv("GITCTL_HOST_GITEA");
}

/*
 * test_config_host_credentials: a host has its own token, takes the
 * forge-level one, or neither; an unusable own token is an error.
 */
static void
test_config_host_credentials(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;

	g_unsetenv("GITCTL_HOST_FORGEJO");
	config = config_from_yaml(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.ours.example\n"
		"      - second.example\n"
		"      - { host: Own.example, token: own }\n"
		"      - { host: broken.example, token_file: /nonexistent/tok }\n"
		"    ssh_host: ours-ssh\n");

	/* the default host and its alias, in any case, and nobody else */
	g_assert_true(gctl_config_host_takes_forge_token(config, fj,
		"Git.Ours.example"));
	g_assert_true(gctl_config_host_takes_forge_token(config, fj,
		"ours-ssh"));
	g_assert_false(gctl_config_host_takes_forge_token(config, fj,
		"second.example"));
	g_assert_false(gctl_config_host_takes_forge_token(config, fj,
		"own.example"));
	g_assert_false(gctl_config_host_takes_forge_token(config, fj, NULL));
	g_assert_false(gctl_config_host_takes_forge_token(config,
		GCTL_FORGE_TYPE_GITEA, "gitea.com"));

	/* no token, a token, a token that cannot be read */
	g_assert_null(gctl_config_get_host_token(config, fj,
		"second.example", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_host_token(config, fj,
		"own.EXAMPLE", &error), ==, "own");
	g_assert_no_error(error);
	g_assert_null(gctl_config_get_host_token(config, fj,
		"broken.example", &error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_AUTH);
	g_assert_nonnull(strstr(error->message, "broken.example"));
	g_assert_nonnull(strstr(error->message, "/nonexistent/tok"));
	g_clear_error(&error);
	g_assert_null(gctl_config_get_host_token_for_url(config, fj, NULL,
		"https://broken.example/api/v1/version", &error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_AUTH);
	g_assert_false(gctl_config_url_takes_forge_token(config, fj, NULL,
		"https://broken.example/api/v1/version"));

	/*
	 * An override makes another host the default; ssh_host is still
	 * the alias of the configured one.
	 */
	g_setenv("GITCTL_HOST_FORGEJO", "second.example", TRUE);
	g_assert_true(gctl_config_host_takes_env_token(config, fj,
		"second.example"));
	g_assert_false(gctl_config_host_takes_env_token(config, fj,
		"git.ours.example"));
	g_assert_false(gctl_config_host_takes_env_token(config, fj,
		"ours-ssh"));
	/* the token in the config stays where it is */
	g_assert_false(gctl_config_host_takes_forge_token(config, fj,
		"second.example"));
	g_assert_true(gctl_config_host_takes_forge_token(config, fj,
		"git.ours.example"));
	g_assert_true(gctl_config_host_takes_forge_token(config, fj,
		"ours-ssh"));
	g_assert_cmpstr(gctl_config_get_server_name(config, fj, "ours-ssh"),
		==, "git.ours.example");
	g_assert_cmpstr(gctl_config_get_ssh_name(config, fj,
		"git.ours.example"), ==, "ours-ssh");
	g_assert_cmpstr(gctl_config_get_ssh_name(config, fj,
		"second.example"), ==, "second.example");

	/* a default host with a token of its own takes no other */
	g_setenv("GITCTL_HOST_FORGEJO", "own.example", TRUE);
	g_assert_false(gctl_config_host_takes_env_token(config, fj,
		"own.example"));
	g_assert_false(gctl_config_url_takes_env_token(config, fj, NULL,
		"https://own.example/api/v1/version"));
	g_unsetenv("GITCTL_HOST_FORGEJO");
}

/*
 * test_config_host_records: one record for each forge and host, whose
 * fields never mix with another's.
 */
static void
test_config_host_records(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	const GctlForgeType fj = GCTL_FORGE_TYPE_FORGEJO;
	const GctlForgeType gt = GCTL_FORGE_TYPE_GITEA;

	g_unsetenv("GITCTL_HOST_FORGEJO");
	g_unsetenv("GITCTL_HOST_GITEA");
	g_test_expect_message("Gctl", G_LOG_LEVEL_WARNING,
		"*forges.forgejo.hosts lists 'TWICE.example' more than once*");
	g_test_expect_message("Gctl", G_LOG_LEVEL_WARNING,
		"*'both.example' is listed under forges.forgejo and "
		"forges.gitea; without --forge it is a gitea host*");
	config = config_from_yaml(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - first.example\n"
		"      - { host: twice.example, token: old }\n"
		"      - { host: TWICE.example, api_url: https://api.example/x }\n"
		"      - { host: both.example, token: fj, "
		"api_url: https://fj.example/api/v1 }\n"
		"  gitea:\n"
		"    hosts:\n"
		"      - { host: both.example, token: gt }\n");
	g_test_assert_expected_messages();

	/* the later entry of one forge replaces the whole earlier one */
	g_assert_null(gctl_config_get_host_token(config, fj,
		"twice.example", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_api_url_for_host(config, fj,
		"twice.example"), ==, "https://api.example/x");

	/* two forges keep a record each; detection takes the last */
	g_assert_cmpint(gctl_config_get_forge_for_host(config,
		"Both.example"), ==, gt);
	g_assert_true(gctl_config_has_host(config, fj, "both.example"));
	g_assert_true(gctl_config_has_host(config, gt, "both.example"));
	g_assert_false(gctl_config_has_host(config, gt, "first.example"));
	g_assert_false(gctl_config_has_host(config, gt, NULL));
	g_assert_cmpstr(gctl_config_get_host_token(config, fj,
		"both.example", &error), ==, "fj");
	g_assert_cmpstr(gctl_config_get_host_token(config, gt,
		"both.example", &error), ==, "gt");
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_config_get_api_url_for_host(config, fj,
		"both.example"), ==, "https://fj.example/api/v1");
	g_assert_null(gctl_config_get_api_url_for_host(config, gt,
		"both.example"));

	/* a token only goes below its own address, not beside it */
	g_assert_cmpstr(gctl_config_get_host_token_for_url(config, fj,
		"both.example", "https://FJ.example:443/api/v1/version",
		&error), ==, "fj");
	g_assert_null(gctl_config_get_host_token_for_url(config, fj,
		"both.example", "https://fj.example/api/v10/version", &error));
	g_assert_null(gctl_config_get_host_token_for_url(config, fj,
		"first.example", "https://fj.example/api/v1/version", &error));
	g_assert_no_error(error);
	/* a request that names no host is matched by its address */
	g_assert_cmpstr(gctl_config_get_host_token_for_url(config, fj,
		NULL, "https://fj.example/api/v1/version", &error), ==, "fj");
	g_assert_no_error(error);
}

/*
 * test_config_nul_in_token_file: a NUL does not hide the rest of the
 * file, for a host's own token and the forge-level one.
 */
static void
test_config_nul_in_token_file(void)
{
	static const gchar bytes[] = "tok\0rest";
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	gint fd;

	fd = g_file_open_tmp("gitctl-nul-XXXXXX", &path, &error);
	g_assert_no_error(error);
	close(fd);
	g_file_set_contents(path, bytes, sizeof (bytes) - 1, &error);
	g_assert_no_error(error);

	yaml = g_strdup_printf(
		"forges:\n  forgejo:\n    token_file: \"%s\"\n    hosts:\n"
		"      - first.example\n"
		"      - { host: own.example, token_file: \"%s\" }\n",
		path, path);
	config = config_from_yaml(yaml);

	g_assert_null(gctl_config_get_token(config, GCTL_FORGE_TYPE_FORGEJO,
		&error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_AUTH);
	g_clear_error(&error);
	g_assert_null(gctl_config_get_host_token(config,
		GCTL_FORGE_TYPE_FORGEJO, "own.example", &error));
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_AUTH);
	g_assert_null(strstr(error->message, "rest"));

	g_unlink(path);
}

/*
 * test_config_default_host_choice: once hosts replaces the built-in
 * list, the default host is an explicit one or the first usable entry,
 * never the built-in host.
 */
static void
test_config_default_host_choice(void)
{
	static const struct {
		const gchar *yaml;
		const gchar *expected;
	} cases[] = {
		{ "hosts: [a.example, b.example]", "a.example" },
		{ "hosts: [a.example, b.example]\n    default_host: b.example",
		  "b.example" },
		{ "hosts: [a.example]\n    default_host:", "a.example" },
		{ "hosts: [\"\", a.example]", "a.example" },
		{ "hosts: [\"\"]", NULL },
		{ "hosts: []", NULL },
		{ "default_host: \"\"", "codeberg.org" }
	};
	gsize i;

	g_unsetenv("GITCTL_HOST_FORGEJO");
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(GctlConfig) config = NULL;
		g_autofree gchar *yaml = NULL;

		yaml = g_strdup_printf("forges:\n  forgejo:\n    %s\n",
			cases[i].yaml);
		config = config_from_yaml(yaml);
		g_assert_cmpstr(gctl_config_get_default_host(config,
			GCTL_FORGE_TYPE_FORGEJO), ==, cases[i].expected);
	}
}

/*
 * test_config_tilde_token_file: "~/file" is the home directory, not
 * a path of "/file" (g_build_filename drops earlier components when
 * one of them is absolute).
 */
static void
test_config_tilde_token_file(void)
{
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *tmpdir = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *token_name = NULL;
	g_autofree gchar *token_path = NULL;
	g_autofree gchar *yaml = NULL;
	const gchar *token;

	token_name = g_strdup_printf(".gitctl-token-test-%d", (int)getpid());
	/* the isolated home directory is not created for us */
	g_assert_cmpint(g_mkdir_with_parents(g_get_home_dir(), 0700), ==, 0);
	token_path = g_build_filename(g_get_home_dir(), token_name, NULL);
	g_file_set_contents(token_path, "  tilde-token\n", -1, &error);
	g_assert_no_error(error);

	tmpdir = g_dir_make_tmp("gitctl-config-XXXXXX", &error);
	g_assert_no_error(error);
	config_path = g_build_filename(tmpdir, "config.yaml", NULL);
	yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    token_file: ~/%s\n",
		token_name);
	g_file_set_contents(config_path, yaml, -1, &error);
	g_assert_no_error(error);

	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, config_path, &error));
	g_assert_no_error(error);

	token = gctl_config_get_token(config, GCTL_FORGE_TYPE_FORGEJO,
		&error);
	g_assert_no_error(error);
	g_assert_cmpstr(token, ==, "tilde-token");

	g_unlink(token_path);
	g_unlink(config_path);
	g_rmdir(tmpdir);
}

/* ── Aliases and the output format (VENTURE #1011) ───────────────────── */

/* the text of an alias is split as a shell does it */
static void
test_config_split_alias(void)
{
	static const struct {
		const gchar *name;
		const gchar *words;	/* each with a '|' behind it, or NULL */
	} cases[] = {
		{ "plain", "pr|list|" },
		{ "spaces", "pr|list|" },
		{ "quotes", "a|b  c|d e|f\"g|" },
		{ "hash", "#1|a#b|# c|#|" },
		{ "empty-word", "a||" },
		{ "glob", "a|*|$HOME|" },
		{ "open", NULL },
		{ "blank", NULL }
	};
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) names = NULL;
	g_autofree gchar *all = NULL;
	guint i;

	config = config_from_yaml(
		"aliases:\n"
		"  plain: pr list\n"
		"  spaces: \"  pr   list \"\n"
		"  quotes: |-\n    a \"b  c\" 'd e' f\\\"g\n"
		"  hash: \"#1 a#b '# c' #\"\n"
		"  empty-word: \"a ''\"\n"
		"  glob: \"a * $HOME\"\n"
		"  open: \"a 'SECRET\"\n"
		"  blank: \"  \"\n");
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_auto(GStrv) words = NULL;
		g_autoptr(GString) seen = NULL;
		gboolean ok;
		guint n;

		ok = gctl_config_split_alias(config, cases[i].name, &words,
			&error);
		if (cases[i].words == NULL) {
			g_assert_false(ok);
			g_assert_error(error, GCTL_ERROR,
				GCTL_ERROR_CONFIG_PARSE);
			g_assert_nonnull(strstr(error->message, cases[i].name));
			g_assert_null(strstr(error->message, "SECRET"));
			g_clear_error(&error);
			continue;
		}
		g_assert_no_error(error);
		g_assert_true(ok);
		seen = g_string_new(NULL);
		for (n = 0; words[n] != NULL; n++)
			g_string_append_printf(seen, "%s|", words[n]);
		g_assert_cmpstr(seen->str, ==, cases[i].words);
	}

	names = gctl_config_list_aliases(config);
	all = g_strjoinv(" ", names);
	g_assert_cmpstr(all, ==,
		"blank empty-word glob hash open plain quotes spaces");
}

/* the default file's "output" is the app's, unless the caller chose */
static void
test_config_app_output(gconstpointer data)
{
	const gboolean chosen = GPOINTER_TO_INT(data);
	g_autoptr(GctlApp) app = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;

	/* the modules can be loaded only once in a process */
	if (!g_test_subprocess()) {
		g_test_trap_subprocess(NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
		g_test_trap_assert_passed();
		return;
	}

	/* G_TEST_OPTION_ISOLATE_DIRS gives this test a directory of its own */
	dir = g_build_filename(g_get_user_config_dir(), "gitctl", NULL);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	path = g_build_filename(dir, "config.yaml", NULL);
	g_file_set_contents(path, "output: json\n", -1, &error);
	g_assert_no_error(error);

	app = gctl_app_new();
	if (chosen)
		gctl_app_set_output_format(app, GCTL_OUTPUT_FORMAT_TABLE);
	g_assert_true(gctl_app_initialize(app, &error));
	g_assert_no_error(error);
	g_assert_cmpint(gctl_app_get_output_format(app), ==,
		chosen ? GCTL_OUTPUT_FORMAT_TABLE : GCTL_OUTPUT_FORMAT_JSON);
}

int
main(
	int     argc,
	char  **argv
){
	/*
	 * The default config file is that of a temporary HOME and
	 * XDG_CONFIG_HOME, never that of whoever runs the tests.
	 */
	g_test_init(&argc, &argv, G_TEST_OPTION_ISOLATE_DIRS, NULL);

	/* Original tests */
	g_test_add_func("/config/new", test_config_new);
	g_test_add_func("/config/defaults", test_config_defaults);
	g_test_add_func("/config/default-hosts", test_config_default_hosts);
	g_test_add_func("/config/forge-for-host", test_config_forge_for_host);
	g_test_add_func("/config/set-default-remote", test_config_set_default_remote);
	g_test_add_func("/config/set-default-output-format", test_config_set_default_output_format);
	g_test_add_func("/config/set-default-forge", test_config_set_default_forge);
	g_test_add_func("/config/get-alias-null", test_config_get_alias_null);
	g_test_add_func("/config/load-nonexistent", test_config_load_nonexistent);
	g_test_add_func("/config/load-default-no-file", test_config_load_default_no_file);

	/* New YAML loading tests */
	g_test_add_func("/config/load-yaml", test_config_load_yaml);
	g_test_add_func("/config/load-empty-yaml", test_config_load_empty_yaml);
	g_test_add_func("/config/load-partial-yaml", test_config_load_partial_yaml);
	g_test_add_func("/config/default-host-env-override", test_config_default_host_env_override);
	g_test_add_func("/config/env-override-github", test_config_env_override_github);
	g_test_add_func("/config/load-yaml-cli-ignored",
		test_config_load_yaml_cli_ignored);
	g_test_add_func("/config/forge-token-origins", test_config_forge_token_origins);
	g_test_add_func("/config/host-credentials", test_config_host_credentials);
	g_test_add_func("/config/host-records", test_config_host_records);
	g_test_add_func("/config/host-is-url", test_config_host_is_url);
	g_test_add_func("/config/forge-of-default-host",
	                test_config_forge_of_default_host);
	g_test_add_func("/config/nul-in-token-file",
		test_config_nul_in_token_file);
	g_test_add_func("/config/default-host-choice", test_config_default_host_choice);
	g_test_add_func("/config/tilde-token-file", test_config_tilde_token_file);
	g_test_add_func("/config/overlay/server", test_config_overlay_server);
	g_test_add_func("/config/overlay/no-server",
		test_config_overlay_no_server);
	g_test_add_func("/config/overlay/template",
		test_config_overlay_template);
	g_test_add_func("/config/overlay/same-server",
		test_config_overlay_same_server);
	g_test_add_func("/config/forge-twice", test_config_forge_twice);

	g_test_add_func("/config/split-alias", test_config_split_alias);
	g_test_add_data_func("/config/app-output/of-file",
		GINT_TO_POINTER(FALSE), test_config_app_output);
	g_test_add_data_func("/config/app-output/chosen",
		GINT_TO_POINTER(TRUE), test_config_app_output);

	return g_test_run();
}
