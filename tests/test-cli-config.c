/*
 * test-cli-config.c - "gitctl config", aliases and shell completion
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs the built program with a configuration directory of its own, and
 * with a server on the loopback for the few commands that ask a forge
 * (VENTURE #1011).
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SERVER_CONFIG \
	"forges: { forgejo: { hosts: [git.fake.test], " \
	"api_url: \"http://127.0.0.1:%u/api/v1\" } }\n"

typedef struct {
	SoupServer *server;
	guint port;
	gchar *dir;		/* everything is in here */
	gchar *config;		/* the default configuration file */
	gchar *gitctl;
	gchar **envp;
	GString *requests;	/* "METHOD path?query body", one a line */
	gchar *out;
	gchar *err;
	gint status;
} Fixture;

static void
handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	static const gchar body[] =
		"{\"number\":5,\"title\":\"One\",\"state\":\"open\"}";
	Fixture *fx = user_data;
	SoupMessageBody *sent;
	g_autofree gchar *text = NULL;

	sent = soup_server_message_get_request_body(msg);
	text = g_strndup(sent->data, sent->length);
	g_string_append_printf(fx->requests, "%s %s %s\n",
		soup_server_message_get_method(msg), path, text);
	soup_server_message_set_status(msg, SOUP_STATUS_OK, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_STATIC, body, strlen(body));
}

static void
setup(Fixture *fx, gconstpointer data)
{
	static const gchar * const unset[] = {
		"GITCTL_CONFIG", "GITCTL_FORGE", "GITCTL_REMOTE",
		"GITCTL_OUTPUT", "GITCTL_REPO", "GITCTL_HOST_FORGEJO",
		"GITCTL_HOST_GITLAB", "GITCTL_GITLAB_TOKEN", "GITLAB_TOKEN",
		"GLAB_TOKEN",
		"GITCTL_FORGEJO_TOKEN", "FORGEJO_TOKEN", "PAGER", NULL
	};
	g_autoptr(GError) error = NULL;
	g_autofree gchar *config_dir = NULL;
	g_autofree gchar *build = NULL;
	GSList *uris;
	guint i;

	fx->requests = g_string_new(NULL);
	fx->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fx->server, NULL, handle, fx, NULL);
	soup_server_listen_local(fx->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY,
		&error);
	g_assert_no_error(error);
	uris = soup_server_get_uris(fx->server);
	fx->port = (guint)g_uri_get_port(uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	fx->dir = g_dir_make_tmp("gitctl-config-XXXXXX", &error);
	g_assert_no_error(error);
	config_dir = g_build_filename(fx->dir, "gitctl", NULL);
	g_assert_cmpint(g_mkdir(config_dir, 0700), ==, 0);
	fx->config = g_build_filename(config_dir, "config.yaml", NULL);

	build = g_path_get_dirname(GCTL_DEV_MODULE_DIR);
	fx->gitctl = g_build_filename(build, "gitctl", NULL);

	fx->envp = g_get_environ();
	for (i = 0; unset[i] != NULL; i++)
		fx->envp = g_environ_unsetenv(fx->envp, unset[i]);
	fx->envp = g_environ_setenv(fx->envp, "HOME", fx->dir, TRUE);
	fx->envp = g_environ_setenv(fx->envp, "XDG_CONFIG_HOME", fx->dir, TRUE);
	fx->envp = g_environ_setenv(fx->envp, "XDG_CURRENT_DESKTOP", "", TRUE);
	fx->envp = g_environ_setenv(fx->envp, "no_proxy", "127.0.0.1", TRUE);
	fx->envp = g_environ_setenv(fx->envp, "LC_ALL", "C.UTF-8", TRUE);
}

static void
teardown(Fixture *fx, gconstpointer data)
{
	g_autoptr(GSubprocess) rm = NULL;

	rm = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, NULL, "rm", "-rf",
		fx->dir, NULL);
	g_subprocess_wait(rm, NULL, NULL);
	g_clear_object(&fx->server);
	g_string_free(fx->requests, TRUE);
	g_strfreev(fx->envp);
	g_free(fx->dir);
	g_free(fx->config);
	g_free(fx->gitctl);
	g_free(fx->out);
	g_free(fx->err);
}

static void
on_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GAsyncResult **where = user_data;

	*where = g_object_ref(result);
}

/* runs @argv and keeps what it printed; @input is its stdin */
static void
run_argv(Fixture *fx, const gchar * const *argv, const gchar *input)
{
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	launcher = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_set_cwd(launcher, fx->dir);
	g_subprocess_launcher_set_environ(launcher, fx->envp);
	proc = g_subprocess_launcher_spawnv(launcher, argv, &error);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8_async(proc, input, NULL, on_done,
		&result);
	while (result == NULL)
		g_main_context_iteration(NULL, TRUE);

	g_clear_pointer(&fx->out, g_free);
	g_clear_pointer(&fx->err, g_free);
	g_subprocess_communicate_utf8_finish(proc, result, &fx->out, &fx->err,
		&error);
	g_assert_no_error(error);
	g_assert_true(g_subprocess_get_if_exited(proc));
	fx->status = g_subprocess_get_exit_status(proc);
}

/* runs gitctl with a command line in shell syntax */
static void
run(Fixture *fx, const gchar *line)
{
	g_autofree gchar *whole = NULL;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) error = NULL;

	whole = g_strdup_printf("%s %s", fx->gitctl, line);
	g_shell_parse_argv(whole, NULL, &argv, &error);
	g_assert_no_error(error);
	run_argv(fx, (const gchar * const *)argv, "");
	g_test_message("gitctl %s -> %d\n%s%s", line, fx->status, fx->out,
		fx->err);
}

static void
put(const gchar *path, const gchar *text)
{
	g_autoptr(GError) error = NULL;

	g_file_set_contents(path, text, -1, &error);
	g_assert_no_error(error);
}

static void
assert_file(const gchar *path, const gchar *want)
{
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	g_file_get_contents(path, &text, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(text, ==, want);
}

static void
assert_has(const gchar *text, const gchar *part)
{
	if (strstr(text, part) == NULL)
		g_error("not found: %s\nin: %s", part, text);
}

/* the default file, with a forge on the loopback and @more */
static void
put_server_config(Fixture *fx, const gchar *more)
{
	g_autofree gchar *forge = NULL;
	g_autofree gchar *text = NULL;

	forge = g_strdup_printf(SERVER_CONFIG, fx->port);
	text = g_strconcat(forge, more, NULL);
	put(fx->config, text);
}

/* ── config set: where it writes ─────────────────────────────────────── */

static void
assert_link(const gchar *path, const gchar *target)
{
	g_autofree gchar *seen = NULL;

	seen = g_file_read_link(path, NULL);
	g_assert_cmpstr(seen, ==, target);
}

/* a chain with a relative and an absolute link, as GNU Stow makes them */
static void
test_set_symlink(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *files = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *middle = NULL;
	GDir *dir;
	GStatBuf info;
	guint n;

	files = g_build_filename(fx->dir, "dotfiles", NULL);
	real = g_build_filename(files, "real.yaml", NULL);
	middle = g_build_filename(files, "middle.yaml", NULL);
	g_assert_cmpint(g_mkdir(files, 0700), ==, 0);
	put(real, "output: table\n");
	g_assert_cmpint(g_chmod(real, 0664), ==, 0);
	g_assert_cmpint(symlink(real, middle), ==, 0);
	g_assert_cmpint(symlink("../dotfiles/middle.yaml", fx->config), ==, 0);

	run(fx, "config set output.format json");
	g_assert_cmpint(fx->status, ==, 0);
	assert_link(fx->config, "../dotfiles/middle.yaml");
	assert_link(middle, real);
	assert_file(real, "output: json\n");
	g_assert_cmpint(g_stat(real, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 07777, ==, 0664);

	/* no temporary file is left */
	dir = g_dir_open(files, 0, NULL);
	for (n = 0; g_dir_read_name(dir) != NULL; n++)
		;
	g_dir_close(dir);
	g_assert_cmpuint(n, ==, 2);

	/* the file behind the link need not be there */
	g_assert_cmpint(g_unlink(real), ==, 0);
	run(fx, "config set default.forge gitlab");
	g_assert_cmpint(fx->status, ==, 0);
	assert_link(fx->config, "../dotfiles/middle.yaml");
	assert_file(real, "# gitctl configuration\ndefault_forge: gitlab\n");
}

static void
test_set_dry_run(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *dir = NULL;

	put(fx->config, "output: table\n");
	run(fx, "--dry-run config set output.format json");
	g_assert_cmpint(fx->status, ==, 0);
	assert_has(fx->out, "[dry-run] would set 'output: json' in '");
	assert_file(fx->config, "output: table\n");
	run(fx, "config set output.format json -n");
	g_assert_cmpint(fx->status, ==, 0);
	assert_file(fx->config, "output: table\n");

	/* and it makes neither a file nor a directory */
	dir = g_path_get_dirname(fx->config);
	g_assert_cmpint(g_unlink(fx->config), ==, 0);
	g_assert_cmpint(g_rmdir(dir), ==, 0);
	run(fx, "--dry-run config set output.format json");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_false(g_file_test(dir, G_FILE_TEST_EXISTS));

	run(fx, "config set output.format json");
	g_assert_cmpint(fx->status, ==, 0);
	assert_file(fx->config, "# gitctl configuration\noutput: json\n");
}

/* two that make the directory at the same time do not lose a setting */
static void
test_set_together(Fixture *fx, gconstpointer data)
{
	static const gchar * const settings[][2] = {
		{ "output", "json" }, { "remote", "up" },
		{ "default_branch", "main" }, { "default_forge", "gitlab" }
	};
	g_autofree gchar *dir = NULL;
	guint round;

	dir = g_path_get_dirname(fx->config);
	for (round = 0; round < 10; round++) {
		GSubprocess *procs[G_N_ELEMENTS(settings)];
		g_autofree gchar *text = NULL;
		guint i;

		g_unlink(fx->config);
		g_assert_cmpint(g_rmdir(dir), ==, 0);
		for (i = 0; i < G_N_ELEMENTS(settings); i++) {
			g_autoptr(GSubprocessLauncher) launcher = NULL;
			g_autoptr(GError) error = NULL;

			launcher = g_subprocess_launcher_new(
				G_SUBPROCESS_FLAGS_STDOUT_SILENCE);
			g_subprocess_launcher_set_environ(launcher, fx->envp);
			procs[i] = g_subprocess_launcher_spawn(launcher, &error,
				fx->gitctl, "config", "set", settings[i][0],
				settings[i][1], NULL);
			g_assert_no_error(error);
		}
		for (i = 0; i < G_N_ELEMENTS(settings); i++) {
			g_assert_true(g_subprocess_wait_check(procs[i], NULL,
				NULL));
			g_object_unref(procs[i]);
		}
		g_assert_true(g_file_get_contents(fx->config, &text, NULL,
			NULL));
		for (i = 0; i < G_N_ELEMENTS(settings); i++) {
			g_autofree gchar *line = NULL;

			line = g_strdup_printf("\n%s: %s\n", settings[i][0],
				settings[i][1]);
			assert_has(text, line);
		}
	}
}

/* ── config set: what it writes ──────────────────────────────────────── */

typedef struct {
	const gchar *name;
	const gchar *before;
	const gchar *args;	/* behind "config set" */
	const gchar *after;	/* NULL: refused, and nothing is written */
} SetCase;

static const SetCase set_cases[] = {
	/* a key of the same name elsewhere is another key */
	{ "alias-name", "aliases:\n  remote: \"repo list\"\n  output: x\n",
	  "default.remote upstream",
	  "aliases:\n  remote: \"repo list\"\n  output: x\nremote: upstream\n" },
	{ "alias-name-first",
	  "aliases:\n  output: \"repo list\"\noutput: table\n", "output.format json",
	  "aliases:\n  output: \"repo list\"\noutput: json\n" },
	{ "in-text", "aliases:\n  a: |\n    output: x\n# output: y\n",
	  "output.format json",
	  "aliases:\n  a: |\n    output: x\n# output: y\noutput: json\n" },

	/* only the value changes */
	{ "comment", "output: table  # mine\nremote: origin\n", "output.format json",
	  "output: json  # mine\nremote: origin\n" },
	{ "quoted", "\"remote\" : 'a # b' # c\n", "default.remote up",
	  "\"remote\" : up # c\n" },
	{ "no-value", "output: # none\nremote:\n", "default.remote up",
	  "output: # none\nremote: up\n" },
	{ "no-value-comment", "output: # none\n", "output.format csv",
	  "output: csv # none\n" },
	{ "non-ascii", "# \303\251\342\206\222\nremote: \303\251 # \303\251\n",
	  "default.remote up", "# \303\251\342\206\222\nremote: up # \303\251\n" },
	{ "crlf", "output: table\r\nremote: a\r\n", "output.format json",
	  "output: json\r\nremote: a\r\n" },
	{ "no-newline", "output: table", "default.remote up",
	  "output: table\nremote: up\n" },
	{ "document-end", "output: table\n...\n", "default.remote up",
	  "output: table\nremote: up\n...\n" },
	{ "indented", "  output: table\n", "default.remote up",
	  "  output: table\n  remote: up\n" },
	{ "twice", "output: csv\noutput: table\n", "output.format json",
	  "output: csv\noutput: json\n" },
	{ "braces", "{}\n", "output.format json", "{output: json}\n" },
	{ "braces-other", "{ remote: a }\n", "output.format json",
	  "{output: json,  remote: a }\n" },
	{ "literal", "remote: |-\n  a\noutput: csv\n", "default.remote b",
	  "remote: b\noutput: csv\n" },

	/* what YAML would read as something else is quoted */
	{ "colon", "output: csv\n", "default.remote 'a: b'",
	  "output: csv\nremote: \"a: b\"\n" },
	{ "hash", "output: csv\n", "default.remote 'a # b'",
	  "output: csv\nremote: \"a # b\"\n" },
	{ "quotes", "output: csv\n", "default.remote '\"a\\b'",
	  "output: csv\nremote: \"\\\"a\\\\b\"\n" },
	{ "bracket", "output: csv\n", "default.remote '[a]'",
	  "output: csv\nremote: \"[a]\"\n" },
	{ "yes", "output: csv\n", "default_branch yes",
	  "output: csv\ndefault_branch: \"yes\"\n" },
	{ "spaces", "output: csv\n", "default.remote ' a '",
	  "output: csv\nremote: \" a \"\n" },

	/* refused */
	{ "empty", "output: csv\n", "default.remote ''", NULL },
	{ "blank", "output: csv\n", "default_branch ' '", NULL },
	{ "empty-output", "output: csv\n", "output.format ''", NULL },
	/* gitctl reads it as no value, also in quotes */
	{ "null", "output: csv\n", "default.remote null", NULL },
	{ "anchor", "output: &a csv\naliases: { b: *a }\n", "output.format json",
	  NULL },
	{ "reference", "aliases: { b: &a csv }\noutput: *a\n", "output.format json",
	  NULL },
	{ "unknown-key", "output: csv\n", "forges x", NULL },
	{ "two-values", "output: csv\n", "default.remote a b", NULL }
};

static void
test_set(Fixture *fx, gconstpointer data)
{
	const SetCase *c = data;
	g_autofree gchar *line = NULL;

	put(fx->config, c->before);
	line = g_strdup_printf("config set %s", c->args);
	run(fx, line);
	if (c->after == NULL) {
		g_assert_cmpint(fx->status, ==, 1);
		assert_has(fx->err, "error: ");
		g_assert_cmpstr(fx->out, ==, "");
		assert_file(fx->config, c->before);
		return;
	}
	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	assert_file(fx->config, c->after);
}

/* what was set is what is read, whatever is in it */
static void
test_set_reads_back(Fixture *fx, gconstpointer data)
{
	static const gchar * const values[] = {
		"a: b # c", "- x", "'q' \"r\" \\ %", "true", "12", "&a", "*b",
		"\303\251 \342\206\222", "{x}", "@at", "a\tb", NULL
	};
	guint i;

	put(fx->config, "aliases:\n  remote: pr list\n");
	for (i = 0; values[i] != NULL; i++) {
		const gchar *set[] = { fx->gitctl, "config", "set", "remote",
			"--", values[i], NULL };
		g_autofree gchar *want = NULL;

		run_argv(fx, set, "");
		g_assert_cmpstr(fx->err, ==, "");
		g_assert_cmpint(fx->status, ==, 0);
		run(fx, "config get remote");
		want = g_strdup_printf("remote = %s\n", values[i]);
		g_assert_cmpstr(fx->out, ==, want);
	}
}

/* ── the names of the settings ───────────────────────────────────────── */

static void
test_names(Fixture *fx, gconstpointer data)
{
	static const struct {
		const gchar *name;
		const gchar *yaml_key;
		const gchar *value;
	} keys[] = {
		{ "output.format", "output", "json" },
		{ "default.remote", "remote", "upstream" },
		{ "default.branch", "default_branch", "trunk" },
		{ "default.forge", "default_forge", "gitlab" }
	};
	guint i;

	run(fx, "config list");
	g_assert_cmpstr(fx->out, ==,
		"output.format = table\n"
		"default.remote = origin\n"
		"default.branch = (unset)\n"
		"default.forge = github\n");
	for (i = 0; i < G_N_ELEMENTS(keys); i++) {
		g_autofree gchar *set = NULL;
		g_autofree gchar *get = NULL;
		g_autofree gchar *want = NULL;

		/* set by one name, read by the other */
		set = g_strdup_printf("config set %s %s",
			i % 2 ? keys[i].name : keys[i].yaml_key, keys[i].value);
		run(fx, set);
		g_assert_cmpint(fx->status, ==, 0);
		get = g_strdup_printf("config get %s",
			i % 2 ? keys[i].yaml_key : keys[i].name);
		want = g_strdup_printf("%s = %s\n",
			i % 2 ? keys[i].yaml_key : keys[i].name, keys[i].value);
		run(fx, get);
		g_assert_cmpstr(fx->out, ==, want);
	}
	run(fx, "config list");
	g_assert_cmpstr(fx->out, ==,
		"output.format = json\n"
		"default.remote = upstream\n"
		"default.branch = trunk\n"
		"default.forge = gitlab\n");
	assert_file(fx->config,
		"# gitctl configuration\n"
		"output: json\nremote: upstream\ndefault_branch: trunk\n"
		"default_forge: gitlab\n");
}

/* ── which value counts ──────────────────────────────────────────────── */

#define AS_JSON "["
#define AS_YAML "kind:"

/* "output" of a file, and what is over it */
static void
test_output(Fixture *fx, gconstpointer data)
{
	static const struct {
		const gchar *in_file;
		const gchar *in_second;
		const gchar *variable;
		const gchar *line;
		const gchar *start;	/* of stdout, or NULL for a table */
	} cases[] = {
		{ "", "", NULL, "%s", NULL },
		{ "output: json\n", "", NULL, "%s", AS_JSON },
		{ "output: JSON\n", "", NULL, "%s", AS_JSON },
		{ "output: json\n", "", NULL, "%s -o yaml", AS_YAML },
		{ "output: json\n", "", NULL, "-o yaml %s", AS_YAML },
		{ "output: json\n", "", NULL, "-o table %s", NULL },
		{ "output: json\n", "", "yaml", "%s", AS_YAML },
		{ "output: csv\n", "output: json\n", NULL, "%s -c second.yaml",
		  AS_JSON },
		{ "output: csv\n", "output: json\n", NULL, "-c second.yaml %s",
		  AS_JSON },
		{ "output: csv\n", "output: json\n", NULL,
		  "-o yaml %s -c second.yaml", AS_YAML },
		{ "output: csv\n", "output: json\n", "yaml",
		  "%s -c second.yaml", AS_YAML }
	};
	g_autofree gchar *second = NULL;
	guint i;

	second = g_build_filename(fx->dir, "second.yaml", NULL);
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *line = NULL;
		g_auto(GStrv) parts = NULL;

		put_server_config(fx, cases[i].in_file);
		put(second, *cases[i].in_second != '\0' ? cases[i].in_second
		                                        : "{}\n");
		fx->envp = cases[i].variable != NULL
			? g_environ_setenv(fx->envp, "GITCTL_OUTPUT",
				cases[i].variable, TRUE)
			: g_environ_unsetenv(fx->envp, "GITCTL_OUTPUT");
		parts = g_strsplit(cases[i].line, "%s", 2);
		line = g_strjoinv("-f forgejo -R a/b pr get 5", parts);
		run(fx, line);
		g_assert_cmpint(fx->status, ==, 0);
		assert_has(fx->out, "One");
		if (cases[i].start != NULL)
			g_assert_true(g_str_has_prefix(fx->out, cases[i].start));
		else
			g_assert_false(g_str_has_prefix(fx->out, AS_JSON) ||
				g_str_has_prefix(fx->out, AS_YAML));
	}
}

/* a format that is not one: a warning, and the earlier value stays */
static void
test_output_invalid(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *second = NULL;

	second = g_build_filename(fx->dir, "second.yaml", NULL);
	put(fx->config, "output: json\n");
	put(second, "output: xml\n");
	run(fx, "-c second.yaml config get output");
	g_assert_cmpstr(fx->out, ==, "output = json\n");
	assert_has(fx->err, "unknown output format 'xml'");
	put(second, "output: [csv]\n");
	run(fx, "-c second.yaml config get output");
	g_assert_cmpstr(fx->out, ==, "output = json\n");
	assert_has(fx->err, "'output' is not a string");
}

static void
test_remote_precedence(Fixture *fx, gconstpointer data)
{
	static const struct {
		const gchar *variable;
		const gchar *line;
		const gchar *want;
	} cases[] = {
		{ NULL, "config get remote -c second.yaml", "second" },
		{ NULL, "-r cli config get remote -c second.yaml", "cli" },
		{ NULL, "-r cli -c second.yaml config get remote", "cli" },
		{ NULL, "config get remote -c second.yaml -r cli", "cli" },
		{ NULL, "-r old config get remote -c second.yaml -r cli",
		  "cli" },
		{ "env", "config get remote -c second.yaml", "env" },
		{ "env", "-c second.yaml config get remote", "env" },
		{ "env", "-r cli config get remote -c second.yaml", "cli" }
	};
	g_autofree gchar *second = NULL;
	guint i;

	second = g_build_filename(fx->dir, "second.yaml", NULL);
	put(fx->config, "remote: first\n");
	put(second, "remote: second\n");
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autofree gchar *want = NULL;

		fx->envp = cases[i].variable != NULL
			? g_environ_setenv(fx->envp, "GITCTL_REMOTE",
				cases[i].variable, TRUE)
			: g_environ_unsetenv(fx->envp, "GITCTL_REMOTE");
		run(fx, cases[i].line);
		want = g_strdup_printf("remote = %s\n", cases[i].want);
		g_assert_cmpstr(fx->out, ==, want);
	}
}

/* ── aliases ─────────────────────────────────────────────────────────── */

static void
test_alias(Fixture *fx, gconstpointer data)
{
	put_server_config(fx,
		"remote: first\n"
		"aliases:\n"
		"  say: >-\n"
		"    -f forgejo -R a/b issue comment 5   --body \"two  words\"\n"
		"  hash: '-f forgejo -R a/b issue comment 5 -b #12'\n"
		"  up: --remote=alias config get remote\n"
		"  my-list: config list\n"
		"  open: \"config get 'remote SECRET\"\n"
		"  blank: \" \"\n"
		"  bare: --verbose\n"
		"  bad: --nope pr list\n");

	/* quotes keep the spaces, and several between words are one */
	run(fx, "say");
	g_assert_cmpint(fx->status, ==, 0);
	assert_has(fx->requests->str,
		"POST /api/v1/repos/a/b/issues/5/comments "
		"{\"body\":\"two  words\"}\n");
	g_string_truncate(fx->requests, 0);
	run(fx, "hash");
	g_assert_cmpint(fx->status, ==, 0);
	assert_has(fx->requests->str, "{\"body\":\"#12\"}\n");

	/* global options in front; the last one of two counts */
	run(fx, "up");
	g_assert_cmpstr(fx->out, ==, "remote = alias\n");
	run(fx, "up --remote cli");
	g_assert_cmpstr(fx->out, ==, "remote = cli\n");
	run(fx, "my-list");
	g_assert_cmpint(fx->status, ==, 0);

	/* an error names the alias and does not show its text */
	run(fx, "open");
	g_assert_cmpint(fx->status, ==, 1);
	assert_has(fx->err, "Error: alias 'open' has a quote");
	g_assert_null(strstr(fx->err, "SECRET"));
	run(fx, "blank");
	g_assert_cmpint(fx->status, ==, 1);
	assert_has(fx->err, "Error: alias 'blank' has no command");
	run(fx, "bare");
	g_assert_cmpint(fx->status, ==, 1);
	assert_has(fx->err, "Error: alias 'bare' has no command");
	run(fx, "bad");
	g_assert_cmpint(fx->status, ==, 1);
	assert_has(fx->err, "Error: alias 'bad': Unknown option --nope");
}

/* ── completion ──────────────────────────────────────────────────────── */

/*
 * Completes each line of stdin at its end, splitting it into words as
 * readline does, and prints "LINE => WORDS".
 */
static const gchar driver[] =
	"source ./completion.sh || exit 1\n"
	"while IFS= read -r line; do\n"
	"  COMP_LINE=\"$line\" COMP_POINT=${#line} COMP_WORDS=() rest=\"$line\"\n"
	"  while [[ $rest =~ ^[[:space:]]*([=:]+|[^=:[:space:]]+) ]]; do\n"
	"    COMP_WORDS+=(\"${BASH_REMATCH[1]}\")\n"
	"    rest=\"${rest:${#BASH_REMATCH[0]}}\"\n"
	"  done\n"
	"  [[ $line == *' ' ]] && COMP_WORDS+=('')\n"
	"  COMP_CWORD=$((${#COMP_WORDS[@]} - 1))\n"
	"  _gitctl gitctl\n"
	"  printf '%s => %s\\n' \"$line\" \"${COMPREPLY[*]}\"\n"
	"done\n";

/* completes @lines; fx->out has the answers */
static void
complete(Fixture *fx, const gchar *lines)
{
	const gchar *argv[] = {
		"bash", "--norc", "--noprofile", "-c", driver, NULL
	};
	g_autofree gchar *script = NULL;

	run(fx, "completion bash");
	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	script = g_build_filename(fx->dir, "completion.sh", NULL);
	put(script, fx->out);
	run_argv(fx, argv, lines);
	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
}

static void
test_completion(Fixture *fx, gconstpointer data)
{
	static const gchar * const cases[][2] = {
		{ "gitctl web", "webhook" },
		{ "gitctl -o ", "table json yaml csv" },
		{ "gitctl -o js", "json" },
		{ "gitctl --output=js", "json" },
		{ "gitctl --output=", "table json yaml csv" },
		{ "gitctl --output js", "json" },
		{ "gitctl -o json pr che", "checkout" },
		{ "gitctl --output=json pr che", "checkout" },
		{ "gitctl -nojson pr che", "checkout" },
		{ "gitctl -no json pr che", "checkout" },
		{ "gitctl --verbose pr che", "checkout" },
		{ "gitctl pr list --state=clo", "closed" },
		{ "gitctl pr list --state clo", "closed" },
		{ "gitctl pr list -s ", "open closed merged all" },
		{ "gitctl issue list -s ", "open closed all" },
		{ "gitctl pr list --sta", "--state" },
		{ "gitctl pr merge 5 --method=re", "rebase" },
		{ "gitctl pr merge --body", "" },
		{ "gitctl pr edit 5 --ti", "--title" },
		{ "gitctl pr create --title x --bas", "--base" },
		{ "gitctl issue list --head=", "" },
		{ "gitctl issue create --body list --lab", "--label" },
		/* a URL is one word, though readline splits it */
		{ "gitctl mirror add --url https://h.test/a --dir",
		  "--direction" },
		{ "gitctl repo migrate https://h.test/a --to g",
		  "github gitlab gitea" },
		/* the verb's letter is not the global one */
		{ "gitctl repo migrate x -o ", "" },
		{ "gitctl repo create x -c --desc", "--description" },
		{ "gitctl api P", "POST PUT PATCH" },
		{ "gitctl api GET /x --bo", "--body" },
		{ "gitctl status --verb", "--verbose" },
		{ "gitctl completion b", "bash" },
		{ "gitctl config s", "set" },
		{ "gitctl nothing ", "" },
		{ "gitctl pr nothing ", "" },
		{ "gitctl pr get -- --ver", "" },
		/* aliases */
		{ "gitctl my-", "my-pr my-prs" },
		{ "gitctl my-prs --state=m", "merged" },
		{ "gitctl my-prs --sta", "--state" },
		{ "gitctl my-pr che", "checkout" },
		{ "gitctl evil", "" }
	};
	g_autoptr(GString) lines = NULL;
	g_autoptr(GString) want = NULL;
	guint i;

	put(fx->config,
		"aliases:\n"
		"  my-prs: -o json --remote=x pr list --author SECRET\n"
		"  my-pr: pr\n"
		"  \"evil$(touch hacked)\": pr list\n"
		"  \"evil'\": pr list\n"
		"  evil-verb: \"nope '$(touch hacked)'\"\n");
	lines = g_string_new(NULL);
	want = g_string_new(NULL);
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_string_append_printf(lines, "%s\n", cases[i][0]);
		g_string_append_printf(want, "%s => %s\n", cases[i][0],
			cases[i][1]);
	}
	complete(fx, lines->str);
	g_assert_cmpstr(fx->out, ==, want->str);

	/* only the noun and the verb of an alias are in the script */
	run(fx, "completion bash");
	g_assert_null(strstr(fx->out, "SECRET"));
	g_assert_null(strstr(fx->out, "touch"));
}

/* the first words of the table under @title */
static GPtrArray *
table_words(const gchar *text, const gchar *title)
{
	g_auto(GStrv) lines = NULL;
	GPtrArray *words;
	gboolean inside = FALSE;
	guint i;

	words = g_ptr_array_new_with_free_func(g_free);
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (g_str_equal(lines[i], title)) {
			inside = TRUE;
			continue;
		}
		if (inside && lines[i][0] == '\0')
			break;
		if (inside)
			g_ptr_array_add(words, g_strndup(lines[i] + 2,
				strcspn(lines[i] + 2, " ")));
	}
	g_assert_cmpuint(words->len, >, 0);
	return words;
}

static gint
compare(gconstpointer a, gconstpointer b)
{
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* @words sorted, with a space between them */
static gchar *
sorted(gchar **words)
{
	g_autoptr(GPtrArray) all = NULL;
	guint i;

	all = g_ptr_array_new();
	for (i = 0; words[i] != NULL; i++)
		if (words[i][0] != '\0')
			g_ptr_array_add(all, words[i]);
	g_ptr_array_sort(all, compare);
	g_ptr_array_add(all, NULL);
	return g_strjoinv(" ", (gchar **)all->pdata);
}

/* the options in the text of --help-all, sorted */
static gchar *
help_options(const gchar *help)
{
	g_autoptr(GRegex) regex = NULL;
	g_autoptr(GMatchInfo) match = NULL;
	g_autoptr(GString) all = NULL;
	g_auto(GStrv) words = NULL;

	all = g_string_new(NULL);
	regex = g_regex_new("^  (?:(-.), )?(--[a-z-]+)", G_REGEX_MULTILINE, 0,
		NULL);
	for (g_regex_match(regex, help, 0, &match); g_match_info_matches(match);
	     g_match_info_next(match, NULL)) {
		g_autofree gchar *letter = g_match_info_fetch(match, 1);
		g_autofree gchar *name = g_match_info_fetch(match, 2);

		/* only ask for more help */
		if (g_str_has_prefix(name, "--help-"))
			continue;
		g_string_append_printf(all, "%s %s ", letter, name);
	}
	words = g_strsplit(all->str, " ", -1);
	return sorted(words);
}

/*
 * What is offered for every noun and verb is what its --help has.  The
 * message names each verb that differs.
 */
static void
test_completion_is_help(Fixture *fx, gconstpointer data)
{
	g_autoptr(GPtrArray) nouns = NULL;
	g_autoptr(GPtrArray) wanted = NULL;
	g_autoptr(GString) lines = NULL;
	g_autoptr(GString) differ = NULL;
	g_auto(GStrv) answers = NULL;
	guint i;
	guint j;

	wanted = g_ptr_array_new_with_free_func(g_free);
	lines = g_string_new(NULL);
	run(fx, "--help");
	nouns = table_words(fx->out, "Commands:");
	for (i = 0; i < nouns->len; i++) {
		const gchar *noun = g_ptr_array_index(nouns, i);
		g_autofree gchar *ask = g_strdup_printf("%s --help", noun);
		g_autoptr(GPtrArray) verbs = NULL;

		if (g_str_equal(noun, "completion"))
			continue;
		if (g_str_equal(noun, "api") || g_str_equal(noun, "status")) {
			/* --help-all behind the first word is not their own text */
			g_autofree gchar *all = NULL;

			all = g_strdup_printf("%s --verbose --help-all", noun);
			run(fx, all);
			g_ptr_array_add(wanted, help_options(fx->out));
			g_string_append_printf(lines, "gitctl %s x -\n", noun);
			continue;
		}
		run(fx, ask);
		verbs = table_words(fx->err, "Available verbs:");
		for (j = 0; j < verbs->len; j++) {
			const gchar *verb = g_ptr_array_index(verbs, j);
			g_autofree gchar *all = NULL;

			all = g_strdup_printf("%s %s --help-all", noun, verb);
			run(fx, all);
			g_ptr_array_add(wanted, help_options(fx->out));
			g_string_append_printf(lines, "gitctl %s %s -\n", noun,
				verb);
		}
		/* and the verbs themselves */
		g_ptr_array_add(verbs, g_strdup("--help"));
		g_ptr_array_add(verbs, g_strdup("-h"));
		g_ptr_array_add(verbs, NULL);
		g_ptr_array_add(wanted, sorted((gchar **)verbs->pdata));
		g_string_append_printf(lines, "gitctl %s \n", noun);
	}

	complete(fx, lines->str);
	answers = g_strsplit(fx->out, "\n", -1);
	differ = g_string_new(NULL);
	for (i = 0; i < wanted->len; i++) {
		const gchar *want = g_ptr_array_index(wanted, i);
		g_auto(GStrv) words = NULL;
		g_autofree gchar *offered = NULL;
		gchar *arrow;

		g_assert_nonnull(answers[i]);
		arrow = strstr(answers[i], " => ");
		g_assert_nonnull(arrow);
		words = g_strsplit(arrow + strlen(" => "), " ", -1);
		offered = sorted(words);
		*arrow = '\0';
		g_assert_cmpstr(want, !=, "");
		if (!g_str_equal(offered, want))
			g_string_append_printf(differ,
				"\n%s\n  completion: %s\n  --help:     %s",
				answers[i], offered, want);
	}
	g_assert_cmpstr(differ->str, ==, "");
}

/* ── config list and get in other formats ────────────────────────────── */

static void
test_list_formats(Fixture *fx, gconstpointer data)
{
	static const gchar plain[] =
		"output.format = csv\ndefault.remote = a, \"b\"\n"
		"default.branch = (unset)\ndefault.forge = github\n";
	static const gchar json[] =
		"{\n  \"output.format\": \"csv\",\n"
		"  \"default.remote\": \"a, \\\"b\\\"\",\n"
		"  \"default.branch\": null,\n"
		"  \"default.forge\": \"github\"\n}\n";
	static const gchar * const rows[][2] = {
		{ "config list", plain },
		{ "config list -o table", plain },
		{ "config list -o json", json },
		{ "-o json config list", json },
		{ "cl", json },
		{ "-o yaml config list",
		  "output.format: csv\ndefault.remote: \"a, \\\"b\\\"\"\n"
		  "default.branch: null\ndefault.forge: github\n" },
		{ "config list -o csv",
		  "KEY,VALUE\noutput.format,csv\n"
		  "default.remote,\"a, \"\"b\"\"\"\ndefault.branch,\n"
		  "default.forge,github\n" },
		{ "config get output", "output = csv\n" },
		{ "config get output -o json", "{\n  \"output\": \"csv\"\n}\n" },
		{ "-o yaml config get default.branch", "default.branch: null\n" },
		{ "config get output -o csv", "KEY,VALUE\noutput,csv\n" }
	};
	guint i;

	/* neither the file's format nor the variable's changes it */
	put(fx->config, "output: csv\nremote: 'a, \"b\"'\n"
		"aliases: { cl: \"-o json config list\" }\n");
	fx->envp = g_environ_setenv(fx->envp, "GITCTL_OUTPUT", "json", TRUE);
	for (i = 0; i < G_N_ELEMENTS(rows); i++) {
		run(fx, rows[i][0]);
		g_assert_cmpint(fx->status, ==, 0);
		g_assert_cmpstr(fx->err, ==, "");
		g_assert_cmpstr(fx->out, ==, rows[i][1]);
	}
}

/* ── the remote of the checkout ──────────────────────────────────────── */

static void
set_origin(Fixture *fx, const gchar *url)
{
	const gchar *init[] = { "git", "init", "-q", ".", NULL };
	const gchar *set[] = { "git", "config", "remote.origin.url", url,
		NULL };

	run_argv(fx, init, "");
	g_assert_cmpint(fx->status, ==, 0);
	run_argv(fx, set, "");
	g_assert_cmpint(fx->status, ==, 0);
}

/* with --forge a local remote does not stop a command, without it does */
static void
test_local_remote(Fixture *fx, gconstpointer data)
{
	put_server_config(fx, "");
	set_origin(fx, "/srv/mirrors/r.git");

	run(fx, "pr get 5");
	g_assert_cmpint(fx->status, ==, 1);
	assert_has(fx->err, "is a local path");
	run(fx, "-f forgejo pr get 5");
	g_assert_cmpint(fx->status, ==, 1);
	assert_has(fx->err, "note: the remote 'origin' names no repository");
	assert_has(fx->err, "--repo owner/repo");
	g_assert_cmpstr(fx->requests->str, ==, "");

	run(fx, "-f forgejo -R o/r pr get 5");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_null(strstr(fx->err, "the remote"));
	run(fx, "-f forgejo api GET /user");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->requests->str, ==,
		"GET /api/v1/repos/o/r/pulls/5 \nGET /api/v1/user \n");
}

/* a forge below a path: the path is in the URLs, and not in the owner */
static void
test_web_prefix(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *text = NULL;

	text = g_strdup_printf("forges: { gitlab: { hosts: [127.0.0.1], "
		"api_url: \"http://127.0.0.1:%u/lab/api/v4\" } }\n", fx->port);
	put(fx->config, text);
	set_origin(fx, "https://127.0.0.1/lab/g/r.git");

	run(fx, "repo list https://127.0.0.1/lab/g/s -n");
	g_assert_cmpint(fx->status, ==, 0);
	assert_has(fx->err, "/lab/api/v4/groups/g%2Fs/projects");
	run(fx, "pr get 5 -n");
	assert_has(fx->err, "/lab/api/v4/projects/g%2Fr/merge_requests/5");
	run(fx, "repo clone g/r -n");
	assert_has(fx->out, "https://127.0.0.1/lab/g/r.git");
	run(fx, "pr browse 5 -n");
	assert_has(fx->err, "https://127.0.0.1/lab/g/r/-/merge_requests/5");
	/* the checkout's own repository is fetched from its remote */
	run(fx, "pr checkout 5 -R g/r -n");
	assert_has(fx->out, "'fetch' 'origin'");
}

int
main(int argc, char *argv[])
{
	guint i;

	g_test_init(&argc, &argv, NULL);

#define ADD(path, func) \
	g_test_add(path, Fixture, NULL, setup, func, teardown)
	ADD("/cli-config/set-symlink", test_set_symlink);
	ADD("/cli-config/set-dry-run", test_set_dry_run);
	ADD("/cli-config/set-together", test_set_together);
	ADD("/cli-config/list-formats", test_list_formats);
	ADD("/cli-config/local-remote", test_local_remote);
	ADD("/cli-config/web-prefix", test_web_prefix);
	ADD("/cli-config/set-reads-back", test_set_reads_back);
	ADD("/cli-config/names", test_names);
	ADD("/cli-config/output", test_output);
	ADD("/cli-config/output-invalid", test_output_invalid);
	ADD("/cli-config/remote-precedence", test_remote_precedence);
	ADD("/cli-config/alias", test_alias);
	ADD("/cli-config/completion", test_completion);
	ADD("/cli-config/completion-is-help", test_completion_is_help);
	for (i = 0; i < G_N_ELEMENTS(set_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strdup_printf("/cli-config/set/%s", set_cases[i].name);
		g_test_add(path, Fixture, &set_cases[i], setup, test_set,
			teardown);
	}
	return g_test_run();
}
