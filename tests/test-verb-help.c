/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

#define STUB_HOST "git.stub.example"

#define STUB_RESPONSE \
	"HTTP/1.1 200 OK\r\n" \
	"Content-Type: application/json\r\n" \
	"Content-Length: 2\r\n" \
	"Connection: close\r\n" \
	"\r\n" \
	"{}"

static const gchar *nouns[] = {
	"pr", "issue", "repo", "release", "mirror", "ci", "commit",
	"label", "notification", "key", "webhook", "config", NULL
};

static const gchar *verbless[] = { "api", "status", "completion", NULL };

typedef struct {
	GSocketListener *listener;
	GCancellable *stop;
	GThread *server;
	guint16 port;
	gint requests;
	gchar *tmpdir;
	gchar *gitctl;
	gchar **envp;
} Fixture;

static gpointer
serve(gpointer user_data)
{
	Fixture *fx = user_data;

	for (;;) {
		g_autoptr(GSocketConnection) connection = NULL;
		GInputStream *in;
		GOutputStream *out;
		gchar buf[4096];

		connection = g_socket_listener_accept(fx->listener, NULL,
			fx->stop, NULL);
		if (connection == NULL)
			return NULL;

		g_atomic_int_inc(&fx->requests);
		in = g_io_stream_get_input_stream(G_IO_STREAM(connection));
		out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
		g_input_stream_read(in, buf, sizeof(buf), NULL, NULL);
		g_output_stream_write_all(out, STUB_RESPONSE,
			strlen(STUB_RESPONSE), NULL, NULL, NULL);
		g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
	}
}

static void
run_git(const gchar *dir, const gchar * const *args)
{
	g_autoptr(GPtrArray) argv = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) err = NULL;
	gsize i;

	argv = g_ptr_array_new();
	g_ptr_array_add(argv, (gpointer)"git");
	g_ptr_array_add(argv, (gpointer)"-C");
	g_ptr_array_add(argv, (gpointer)dir);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	proc = g_subprocess_newv((const gchar * const *)argv->pdata,
		G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
		G_SUBPROCESS_FLAGS_STDERR_SILENCE, &err);
	g_assert_no_error(err);
	g_assert_true(g_subprocess_wait_check(proc, NULL, &err));
	g_assert_no_error(err);
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
	g_autoptr(GError) err = NULL;
	g_autoptr(GInetAddress) loopback = NULL;
	g_autoptr(GSocketAddress) want = NULL;
	g_autoptr(GSocketAddress) got = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config_yaml = NULL;
	g_autofree gchar *module_dir = NULL;
	const gchar *init[] = { "init", "-q", NULL };
	const gchar *remote[] = { "remote", "add", "origin",
		"https://" STUB_HOST "/acme/widget.git", NULL };

	(void)data;

	fx->listener = g_socket_listener_new();
	fx->stop = g_cancellable_new();
	loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	want = g_inet_socket_address_new(loopback, 0);
	g_socket_listener_add_address(fx->listener, want,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, &got, &err);
	g_assert_no_error(err);
	fx->port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(got));
	fx->server = g_thread_new("http-stub", serve, fx);

	fx->tmpdir = g_dir_make_tmp("gitctl-verb-help-XXXXXX", &err);
	g_assert_no_error(err);
	run_git(fx->tmpdir, init);
	run_git(fx->tmpdir, remote);

	config_path = g_build_filename(fx->tmpdir, "config.yaml", NULL);
	config_yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - host: " STUB_HOST "\n"
		"        api_url: http://127.0.0.1:%u/api/v1\n"
		"        token: dummy-token\n"
		"    default_host: " STUB_HOST "\n"
		"    token: dummy-token\n",
		(guint)fx->port);
	g_file_set_contents(config_path, config_yaml, -1, &err);
	g_assert_no_error(err);

	/* gitctl sits one level above the module directory */
	module_dir = g_path_get_dirname(GCTL_DEV_MODULE_DIR);
	fx->gitctl = g_build_filename(module_dir, "gitctl", NULL);
	g_assert_true(g_file_test(fx->gitctl, G_FILE_TEST_IS_EXECUTABLE));

	fx->envp = g_get_environ();
	fx->envp = g_environ_setenv(fx->envp, "HOME", fx->tmpdir, TRUE);
	fx->envp = g_environ_setenv(fx->envp, "XDG_CONFIG_HOME", fx->tmpdir, TRUE);
	fx->envp = g_environ_setenv(fx->envp, "XDG_RUNTIME_DIR", fx->tmpdir, TRUE);
	fx->envp = g_environ_setenv(fx->envp, "GITCTL_CONFIG", config_path, TRUE);
	fx->envp = g_environ_setenv(fx->envp, "FORGEJO_TOKEN", "dummy-token", TRUE);
	fx->envp = g_environ_setenv(fx->envp, "GIT_TERMINAL_PROMPT", "0", TRUE);
	fx->envp = g_environ_setenv(fx->envp, "BROWSER", "true", TRUE);
	fx->envp = g_environ_setenv(fx->envp, "DBUS_SESSION_BUS_ADDRESS",
		"disabled:", TRUE);
	fx->envp = g_environ_unsetenv(fx->envp, "DISPLAY");
	fx->envp = g_environ_unsetenv(fx->envp, "WAYLAND_DISPLAY");
	fx->envp = g_environ_unsetenv(fx->envp, "PAGER");
	fx->envp = g_environ_unsetenv(fx->envp, "GITCTL_FORGE");
	fx->envp = g_environ_unsetenv(fx->envp, "GITCTL_REPO");
	fx->envp = g_environ_unsetenv(fx->envp, "GITCTL_REMOTE");
	fx->envp = g_environ_unsetenv(fx->envp, "GITCTL_OUTPUT");
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
	g_autoptr(GSubprocess) rm = NULL;

	(void)data;

	g_cancellable_cancel(fx->stop);
	g_thread_join(fx->server);
	g_socket_listener_close(fx->listener);
	g_object_unref(fx->listener);
	g_object_unref(fx->stop);

	rm = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, NULL,
		"rm", "-rf", fx->tmpdir, NULL);
	if (rm != NULL)
		g_subprocess_wait(rm, NULL, NULL);

	g_free(fx->tmpdir);
	g_free(fx->gitctl);
	g_strfreev(fx->envp);
}

static gint
run_gitctl(
	Fixture             *fx,
	const gchar * const *args,
	gchar              **out,
	gchar              **err
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	g_autoptr(GError) error = NULL;
	gsize i;

	argv = g_ptr_array_new();
	g_ptr_array_add(argv, fx->gitctl);
	for (i = 0; args[i] != NULL; i++)
		g_ptr_array_add(argv, (gpointer)args[i]);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDIN_PIPE |
		G_SUBPROCESS_FLAGS_STDOUT_PIPE |
		G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_set_cwd(launcher, fx->tmpdir);
	g_subprocess_launcher_set_environ(launcher, fx->envp);

	proc = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv->pdata, &error);
	g_assert_no_error(error);
	g_subprocess_communicate_utf8(proc, "", NULL, out, err, &error);
	g_assert_no_error(error);

	if (!g_subprocess_get_if_exited(proc))
		return -1;
	return g_subprocess_get_exit_status(proc);
}

static GPtrArray *
list_verbs(Fixture *fx, const gchar *noun)
{
	const gchar *args[3];
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	g_auto(GStrv) lines = NULL;
	GPtrArray *verbs;
	gboolean in_table = FALSE;
	gsize i;

	args[0] = noun;
	args[1] = "--help";
	args[2] = NULL;
	g_assert_cmpint(run_gitctl(fx, args, &out, &err), ==, 0);

	verbs = g_ptr_array_new_with_free_func(g_free);
	lines = g_strsplit(err, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_auto(GStrv) words = NULL;

		if (g_str_has_prefix(lines[i], "Available verbs:")) {
			in_table = TRUE;
			continue;
		}
		if (!in_table)
			continue;
		if (lines[i][0] == '\0')
			break;
		words = g_strsplit_set(g_strstrip(lines[i]), " ", 2);
		g_ptr_array_add(verbs, g_strdup(words[0]));
	}

	g_assert_cmpuint(verbs->len, >, 0);
	return verbs;
}

static void
check_help(
	Fixture             *fx,
	const gchar * const *args,
	gboolean             usage_on_stderr,
	GString             *failures
){
	g_autofree gchar *joined = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	gint sent;
	gint status;
	gboolean usage;

	joined = g_strjoinv(" ", (gchar **)args);
	sent = g_atomic_int_get(&fx->requests);
	status = run_gitctl(fx, args, &out, &err);
	sent = g_atomic_int_get(&fx->requests) - sent;
	usage = strstr(usage_on_stderr ? err : out, "Usage") != NULL;
	g_test_message("gitctl %s -> %d\nstdout: %s\nstderr: %s",
		joined, status, out, err);

	if (sent != 0 || status != 0 || !usage)
		g_string_append_printf(failures,
			"\n  gitctl %s: %d request(s), exit %d, usage %s",
			joined, sent, status,
			usage ? "printed" : "missing");
}

static void
test_stub_sees_requests(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "issue", "list", NULL };
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;

	(void)data;

	run_gitctl(fx, args, &out, &err);
	g_test_message("stdout: %s\nstderr: %s", out, err);
	g_assert_cmpint(g_atomic_int_get(&fx->requests), >, 0);
}

static void
test_every_verb_help(Fixture *fx, gconstpointer data)
{
	g_autoptr(GString) failures = g_string_new(NULL);
	const gchar *flags[] = { "--help", "-h", NULL };
	gsize n;
	gsize f;

	(void)data;

	for (n = 0; nouns[n] != NULL; n++) {
		g_autoptr(GPtrArray) verbs = NULL;
		gsize v;

		verbs = list_verbs(fx, nouns[n]);
		for (v = 0; v < verbs->len; v++) {
			for (f = 0; flags[f] != NULL; f++) {
				const gchar *args[4];

				args[0] = nouns[n];
				args[1] = g_ptr_array_index(verbs, v);
				args[2] = flags[f];
				args[3] = NULL;
				check_help(fx, args, FALSE, failures);
			}
		}
	}

	g_assert_cmpstr(failures->str, ==, "");
}

static void
test_help_after_arguments(Fixture *fx, gconstpointer data)
{
	g_autoptr(GString) failures = g_string_new(NULL);
	const gchar *close_args[] = { "pr", "close", "7", "--help", NULL };
	const gchar *merge_args[] = { "pr", "merge", "7", "-h", NULL };
	const gchar *comment_args[] = { "issue", "comment", "7",
		"--body", "x", "--help", NULL };

	(void)data;

	check_help(fx, close_args, FALSE, failures);
	check_help(fx, merge_args, FALSE, failures);
	check_help(fx, comment_args, FALSE, failures);

	g_assert_cmpstr(failures->str, ==, "");
}

static void
test_verbless_help(Fixture *fx, gconstpointer data)
{
	g_autoptr(GString) failures = g_string_new(NULL);
	const gchar *flags[] = { "--help", "-h", NULL };
	gsize c;
	gsize f;

	(void)data;

	for (c = 0; verbless[c] != NULL; c++) {
		for (f = 0; flags[f] != NULL; f++) {
			const gchar *args[3];

			args[0] = verbless[c];
			args[1] = flags[f];
			args[2] = NULL;
			check_help(fx, args, TRUE, failures);
		}
	}

	g_assert_cmpstr(failures->str, ==, "");
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add("/verb-help/stub-sees-requests", Fixture, NULL,
		fixture_setup, test_stub_sees_requests, fixture_teardown);
	g_test_add("/verb-help/every-verb", Fixture, NULL,
		fixture_setup, test_every_verb_help, fixture_teardown);
	g_test_add("/verb-help/after-arguments", Fixture, NULL,
		fixture_setup, test_help_after_arguments, fixture_teardown);
	g_test_add("/verb-help/verbless", Fixture, NULL,
		fixture_setup, test_verbless_help, fixture_teardown);

	return g_test_run();
}
