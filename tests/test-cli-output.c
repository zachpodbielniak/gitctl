/*
 * test-cli-output.c - What the program does with its stdout
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs the built gitctl in a local repository, with a small fake forge on
 * the loopback, and with stdout on a pipe, a full disk, a pipe that nobody
 * reads, or a terminal with a pager (VENTURE #1010).
 */

#define _GNU_SOURCE
#define GCTL_COMPILATION
#include <gitctl.h>

#include <fcntl.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define GITCTL_BINARY GCTL_DEV_MODULE_DIR "/../gitctl"

/* A run that hangs is killed after this many seconds */
#define RUN_LIMIT (30)

typedef struct {
	SoupServer  *server;
	const gchar *answer;		/* to every request */
	gchar       *dir;		/* everything of the test */
	gchar       *repo;		/* the working directory */
	const gchar *pager;		/* $PAGER */
	gint         out_fd;		/* stdout of the next run, or -1 */
	gboolean     merge;		/* stderr goes to out_fd too */
	gchar       *out;		/* stdout, if out_fd was -1 */
	gchar       *err;
	gint         status;
} Fixture;

static void
answer_request(
	SoupServer        *server,
	SoupServerMessage *msg,
	const gchar       *path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *fx = (Fixture *)user_data;

	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_COPY, fx->answer, strlen(fx->answer));
}

/* Runs git in the repository; the arguments end with NULL. */
static void
run_git(Fixture *fx, ...)
{
	g_autoptr(GPtrArray) argv = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *arg;
	va_list args;

	argv = g_ptr_array_new();
	g_ptr_array_add(argv, (gpointer)"git");
	va_start(args, fx);
	while ((arg = va_arg(args, const gchar *)) != NULL)
		g_ptr_array_add(argv, (gpointer)arg);
	va_end(args);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDOUT_SILENCE);
	g_subprocess_launcher_set_cwd(launcher, fx->repo);
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_GLOBAL",
		"/dev/null", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_COMMITTER_NAME", "c", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_COMMITTER_EMAIL",
		"c@fake.test", TRUE);
	proc = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv->pdata, &error);
	g_assert_no_error(error);
	g_subprocess_wait_check(proc, NULL, &error);
	g_assert_no_error(error);
}

/* Adds an empty commit. */
static void
add_commit(Fixture *fx, const gchar *author, const gchar *message)
{
	g_autofree gchar *who = NULL;

	who = g_strdup_printf("%s <a@fake.test>", author);
	run_git(fx, "commit", "-q", "--allow-empty", "--author", who,
	        "--date", "2026-01-02T03:04:05Z", "-m", message, NULL);
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *config_dir = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	GSList *uris;

	fx->out_fd = -1;
	fx->answer = "[]";
	fx->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fx->server, NULL, answer_request, fx, NULL);
	soup_server_listen_local(fx->server, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &error);
	g_assert_no_error(error);
	uris = soup_server_get_uris(fx->server);

	fx->dir = g_dir_make_tmp("gitctl-output-XXXXXX", &error);
	g_assert_no_error(error);
	config_dir = g_build_filename(fx->dir, "xdg", "gitctl", NULL);
	g_assert_cmpint(g_mkdir_with_parents(config_dir, 0700), ==, 0);
	config_path = g_build_filename(config_dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts: [git.fake.test]\n"
		"    default_host: git.fake.test\n"
		"    api_url: http://127.0.0.1:%d/api/v1\n",
		g_uri_get_port((GUri *)uris->data));
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	g_file_set_contents(config_path, config, -1, &error);
	g_assert_no_error(error);

	fx->repo = g_build_filename(fx->dir, "repo", NULL);
	g_assert_cmpint(g_mkdir(fx->repo, 0700), ==, 0);
	run_git(fx, "init", "-q", NULL);
	run_git(fx, "remote", "add", "origin",
	        "https://git.fake.test/me/thing.git", NULL);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
	g_autoptr(GSubprocess) rm = NULL;

	rm = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, NULL,
		"rm", "-rf", fx->dir, NULL);
	g_subprocess_wait(rm, NULL, NULL);
	g_clear_object(&fx->server);
	g_free(fx->dir);
	g_free(fx->repo);
	g_free(fx->out);
	g_free(fx->err);
}

static void
on_communicated(GObject *source, GAsyncResult *res, gpointer user_data)
{
	*(GAsyncResult **)user_data = (GAsyncResult *)g_object_ref(res);
}

static gboolean
on_limit(gpointer user_data)
{
	g_error("gitctl did not end in time");
	return G_SOURCE_REMOVE;
}

/* Runs gitctl with @line, words separated by a space. */
static void
run_gitctl(Fixture *fx, const gchar *line)
{
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GAsyncResult) res = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *xdg = NULL;
	g_autofree gchar *command = NULL;
	g_auto(GStrv) argv = NULL;
	g_auto(GStrv) env = NULL;
	guint limit;

	command = g_strconcat(GITCTL_BINARY, " ", line, NULL);
	argv = g_strsplit(command, " ", -1);

	/* nothing of the user's: no token, no GITCTL_OUTPUT */
	xdg = g_build_filename(fx->dir, "xdg", NULL);
	env = g_environ_setenv(NULL, "PATH", g_getenv("PATH"), TRUE);
	env = g_environ_setenv(env, "HOME", fx->dir, TRUE);
	env = g_environ_setenv(env, "XDG_CONFIG_HOME", xdg, TRUE);
	env = g_environ_setenv(env, "GIT_CONFIG_GLOBAL", "/dev/null", TRUE);
	env = g_environ_setenv(env, "LC_ALL", "C.UTF-8", TRUE);
	env = g_environ_setenv(env, "TERM", "dumb", TRUE);
	if (g_getenv("LD_LIBRARY_PATH") != NULL)
		env = g_environ_setenv(env, "LD_LIBRARY_PATH",
			g_getenv("LD_LIBRARY_PATH"), TRUE);
	if (g_getenv("ASAN_OPTIONS") != NULL)
		env = g_environ_setenv(env, "ASAN_OPTIONS",
			g_getenv("ASAN_OPTIONS"), TRUE);
	if (fx->pager != NULL)
		env = g_environ_setenv(env, "PAGER", fx->pager, TRUE);

	launcher = g_subprocess_launcher_new(
		(fx->merge ? G_SUBPROCESS_FLAGS_STDERR_MERGE
		           : G_SUBPROCESS_FLAGS_STDERR_PIPE) |
		(fx->out_fd < 0 ? G_SUBPROCESS_FLAGS_STDOUT_PIPE : 0));
	g_subprocess_launcher_set_environ(launcher, env);
	g_subprocess_launcher_set_cwd(launcher, fx->repo);
	if (fx->out_fd >= 0)
		g_subprocess_launcher_take_stdout_fd(launcher, fx->out_fd);
	fx->out_fd = -1;

	g_clear_pointer(&fx->out, g_free);
	g_clear_pointer(&fx->err, g_free);
	proc = g_subprocess_launcher_spawnv(launcher,
		(const gchar * const *)argv, &error);
	g_assert_no_error(error);
	/* the last copy of a terminal's or a pipe's end must be gitctl's */
	g_clear_object(&launcher);

	limit = g_timeout_add_seconds(RUN_LIMIT, on_limit, NULL);
	g_subprocess_communicate_utf8_async(proc, NULL, NULL,
		on_communicated, &res);
	while (res == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(limit);
	g_subprocess_communicate_utf8_finish(proc, res, &fx->out, &fx->err,
		&error);
	g_assert_no_error(error);
	/* a signal, such as SIGPIPE, is not a clean end */
	g_assert_true(g_subprocess_get_if_exited(proc));
	fx->status = g_subprocess_get_exit_status(proc);
}

/*
 * Runs gitctl with stdout on a terminal, and puts what the terminal got
 * in fx->out.  It is read after gitctl has ended, so what a pager writes
 * later than that is missing.  The output must fit the terminal's buffer.
 */
static void
run_on_terminal(Fixture *fx, const gchar *line)
{
	struct termios mode;
	GString *seen;
	gchar buffer[4096];
	gint master;
	gint slave;
	gssize n;

	master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	g_assert_cmpint(master, >=, 0);
	g_assert_cmpint(grantpt(master), ==, 0);
	g_assert_cmpint(unlockpt(master), ==, 0);
	slave = open(ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC);
	g_assert_cmpint(slave, >=, 0);
	/* no CR before each LF */
	g_assert_cmpint(tcgetattr(slave, &mode), ==, 0);
	cfmakeraw(&mode);
	g_assert_cmpint(tcsetattr(slave, TCSANOW, &mode), ==, 0);

	fx->out_fd = dup(slave);
	run_gitctl(fx, line);

	g_assert_cmpint(fcntl(master, F_SETFL, O_NONBLOCK), ==, 0);
	seen = g_string_new(NULL);
	while ((n = read(master, buffer, sizeof buffer)) > 0)
		g_string_append_len(seen, buffer, n);
	close(slave);
	close(master);
	g_free(fx->out);
	fx->out = g_string_free(seen, FALSE);
}

/* ── Pager ────────────────────────────────────────────────────────── */

/* gitctl ends after the pager, so the terminal has all of it */
static void
test_pager_waits(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "Ann", "one");
	/* closed, or the wait for the end of stderr would hide it */
	fx->pager = "exec 2>&-; sleep 0.5; sed 's/^/P:/'; echo END";
	run_on_terminal(fx, (const gchar *)data);
	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_true(g_str_has_prefix(fx->out, "P:"));
	g_assert_true(g_str_has_suffix(fx->out, "END\n"));
}

/* The user leaves the pager while there is more than a pipe can hold */
static void
test_pager_quits_early(Fixture *fx, gconstpointer data)
{
	g_autoptr(GString) answer = NULL;
	guint i;

	answer = g_string_new("[");
	for (i = 1; i <= 5000; i++)
		g_string_append_printf(answer,
			"%s{\"number\":%u,\"title\":\"a title of some length\","
			"\"state\":\"open\"}", i > 1 ? "," : "", i);
	g_string_append_c(answer, ']');
	fx->answer = answer->str;

	fx->pager = "head -n 1";
	run_on_terminal(fx, "-o csv issue list --limit 5000 --pager");
	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->out, ==, "#,TITLE,STATE,AUTHOR\n");
}

/* Without a pager the output comes on the terminal */
static void
test_pager_missing(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "Ann", "one");
	fx->pager = "/nonexistent/pager -x";
	run_on_terminal(fx, "-o csv commit list --pager");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->err, "cannot start the pager"));
	g_assert_true(g_str_has_prefix(fx->out, "SHA,MESSAGE,AUTHOR,DATE\n"));
	g_assert_nonnull(strstr(fx->out, ",one,Ann,"));
}

/* An error message does not wait in a pager */
static void
test_pager_not_for_nothing(Fixture *fx, gconstpointer data)
{
	fx->pager = "echo PAGER";
	run_on_terminal(fx, "commit list --pager --branch nope");
	g_assert_cmpint(fx->status, ==, 1);
	g_assert_cmpstr(fx->out, ==, "");
	g_assert_nonnull(strstr(fx->err, "nope"));
}

/* ── Errors of stdout ─────────────────────────────────────────────── */

static void
test_full_disk(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "Ann", "one");
	fx->out_fd = open("/dev/full", O_WRONLY | O_CLOEXEC);
	if (fx->out_fd < 0) {
		g_test_skip("no /dev/full");
		return;
	}
	run_gitctl(fx, (const gchar *)data);
	g_assert_cmpint(fx->status, ==, 1);
	g_assert_cmpstr(fx->err, ==,
		"error: cannot write the output: No space left on device\n");
}

static void
test_closed_pipe(Fixture *fx, gconstpointer data)
{
	gint fds[2];

	add_commit(fx, "Ann", "one");
	g_assert_cmpint(pipe2(fds, O_CLOEXEC), ==, 0);
	close(fds[0]);
	fx->out_fd = fds[1];
	run_gitctl(fx, (const gchar *)data);
	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
}

/* ── Answers as they are ──────────────────────────────────────────── */

/* A file gets every byte of the answer */
static void
test_api_bytes(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *got = NULL;
	gsize length;

	fx->answer = "a\xff\xfe\x1b[2J\n";
	path = g_build_filename(fx->dir, "answer", NULL);
	fx->out_fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
	g_assert_cmpint(fx->out_fd, >=, 0);
	run_gitctl(fx, "api GET /x");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_true(g_file_get_contents(path, &got, &length, NULL));
	g_assert_cmpmem(got, length, fx->answer, strlen(fx->answer));
}

/* The same for what a server sends with an error */
static void
test_error_terminal(Fixture *fx, gconstpointer data)
{
	fx->answer = "\x1b]0;t\a";
	fx->merge = TRUE;
	run_on_terminal(fx, "pr get 1");
	g_assert_null(strchr(fx->out, '\x1b'));
	g_assert_nonnull(strstr(fx->out, "\\x1b]0;t\\x07"));
}

/* A terminal gets the colors, and nothing else that it would obey */
static void
test_api_terminal(Fixture *fx, gconstpointer data)
{
	fx->answer = "\x1b[32mok\x1b[0m\x1b[2J\x1b]0;t\a\n";
	run_on_terminal(fx, "api GET /x");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->out, ==,
		"\x1b[32mok\x1b[0m\\x1b[2J\\x1b]0;t\\x07\n\x1b[0m");
}

/* ── commit ───────────────────────────────────────────────────────── */

/* Returns: (transfer full): the parser of fx->out, which must be JSON */
static JsonParser *
parse_output(Fixture *fx)
{
	g_autoptr(GError) error = NULL;
	JsonParser *parser;

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	parser = json_parser_new();
	json_parser_load_from_data(parser, fx->out, -1, &error);
	g_assert_no_error(error);
	return parser;
}

static void
test_commit_list_json(Fixture *fx, gconstpointer data)
{
	g_autoptr(JsonParser) parser = NULL;
	JsonArray *commits;
	JsonObject *commit;

	add_commit(fx, "A|B", "x|y|z \x1f \xc3\xa9");
	add_commit(fx, "Ann", "two");
	run_gitctl(fx, "commit list -o json");
	parser = parse_output(fx);
	commits = json_node_get_array(json_parser_get_root(parser));
	g_assert_cmpuint(json_array_get_length(commits), ==, 2);
	commit = json_array_get_object_element(commits, 1);
	g_assert_cmpstr(json_object_get_string_member(commit, "kind"), ==,
		"commit");
	g_assert_false(json_object_has_member(commit, "number"));
	g_assert_cmpstr(json_object_get_string_member(commit, "title"), ==,
		"x|y|z \x1f \xc3\xa9");
	g_assert_cmpstr(json_object_get_string_member(commit, "author"), ==,
		"A|B");
	g_assert_true(g_str_has_prefix(
		json_object_get_string_member(commit, "created_at"),
		"2026-01-02T03:04:05"));
	g_assert_cmpuint(strlen(json_object_get_string_member(
		json_object_get_object_member(commit, "extra"), "sha")), ==, 40);
}

static void
test_commit_list_table(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "A|B", "x|y \033[31mred");
	run_gitctl(fx, "commit list");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->out, "  x|y \\x1b[31mred  A|B     "));
	g_assert_nonnull(strstr(fx->out, " ago\n"));
}

/* The branch is a revision also if a file has the name */
static void
test_commit_list_branch(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *path = NULL;

	add_commit(fx, "Ann", "one");
	run_git(fx, "branch", "topic", NULL);
	add_commit(fx, "Ann", "two");
	path = g_build_filename(fx->repo, "topic", NULL);
	g_assert_true(g_file_set_contents(path, "", 0, NULL));
	run_gitctl(fx, "commit list --branch topic -o csv");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->out, ",one,"));
	g_assert_null(strstr(fx->out, ",two,"));
}

static void
test_commit_get_text(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "Ann", "one\n\nline \033]0;title\a\n\nlast");
	run_gitctl(fx, "commit get HEAD");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->out,
		"\n    line \\x1b]0;title\\x07\n    \n    last\n"));
}

/* ── status ───────────────────────────────────────────────────────── */

#define TWO_ITEMS \
	"[{\"number\":1,\"title\":\"a\",\"state\":\"open\"}," \
	"{\"number\":2,\"title\":\"b\",\"state\":\"open\"}]"

static void
check_status_object(JsonObject *status)
{
	JsonObject *commit;

	g_assert_cmpstr(json_object_get_string_member(status, "forge"), ==,
		"forgejo");
	g_assert_cmpstr(json_object_get_string_member(status, "host"), ==,
		"git.fake.test");
	g_assert_cmpstr(json_object_get_string_member(status, "repository"),
		==, "me/thing");
	g_assert_cmpint(json_object_get_int_member(status, "open_prs"), ==, 2);
	g_assert_cmpint(json_object_get_int_member(status, "open_issues"),
		==, 2);
	commit = json_array_get_object_element(
		json_object_get_array_member(status, "recent_commits"), 0);
	g_assert_cmpstr(json_object_get_string_member(commit, "title"), ==,
		"no");
	g_assert_cmpstr(json_object_get_string_member(commit, "author"), ==,
		"Ann");
	g_assert_cmpuint(strlen(json_object_get_string_member(commit, "sha")),
		==, 40);
	g_assert_true(json_object_has_member(commit, "created_at"));
}

static void
test_status_json(Fixture *fx, gconstpointer data)
{
	g_autoptr(JsonParser) parser = NULL;

	add_commit(fx, "Ann", "no");
	fx->answer = TWO_ITEMS;
	run_gitctl(fx, "status -o json");
	parser = parse_output(fx);
	check_status_object(
		json_node_get_object(json_parser_get_root(parser)));
}

static void
test_status_yaml(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "Ann", "no");
	fx->answer = TWO_ITEMS;
	run_gitctl(fx, "status -o yaml");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_true(g_str_has_prefix(fx->out,
		"forge: forgejo\n"
		"host: git.fake.test\n"
		"repository: me/thing\n"
		"open_prs: 2\n"
		"open_issues: 2\n"
		"recent_commits:\n"
		"  - sha: "));
	g_assert_nonnull(strstr(fx->out, "\n    title: 'no'\n"
		"    author: Ann\n    created_at: '2026-01-02T03:04:05"));
}

static void
test_status_csv(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "Ann", "no");
	fx->answer = TWO_ITEMS;
	run_gitctl(fx, "status -o csv");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->out, ==,
		"FORGE,HOST,REPOSITORY,OPEN_PRS,OPEN_ISSUES\n"
		"forgejo,git.fake.test,me/thing,2,2\n");
}

/* No commit yet: the key is there, and null as it cannot be read */
static void
test_status_no_commit(Fixture *fx, gconstpointer data)
{
	g_autoptr(JsonParser) parser = NULL;

	run_gitctl(fx, "status -o json");
	parser = parse_output(fx);
	g_assert_true(json_object_get_null_member(
		json_node_get_object(json_parser_get_root(parser)),
		"recent_commits"));
}

static void
test_status_table(Fixture *fx, gconstpointer data)
{
	add_commit(fx, "Ann", "a \033[2Jb");
	fx->answer = TWO_ITEMS;
	run_gitctl(fx, "status");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->out, "  Open PRs:   2\n"
		"  Open Issues: 2\n"));
	g_assert_nonnull(strstr(fx->out, " a \\x1b[2Jb ("));
}

/* ── Lists ────────────────────────────────────────────────────────── */

static void
test_empty_list_csv(Fixture *fx, gconstpointer data)
{
	run_gitctl(fx, "-o csv label list");
	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->out, ==, "NAME,COLOR,DESCRIPTION\n");
}

#define ADD(path, data, func) \
	g_test_add("/cli-output/" path, Fixture, data, \
		fixture_setup, func, fixture_teardown)

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);

	ADD("pager/waits-commit", "commit list --pager", test_pager_waits);
	ADD("pager/waits-forge", "label list --pager", test_pager_waits);
	ADD("pager/quits-early", NULL, test_pager_quits_early);
	ADD("pager/missing", NULL, test_pager_missing);
	ADD("pager/not-for-nothing", NULL, test_pager_not_for_nothing);

	ADD("full-disk/list", "label list", test_full_disk);
	ADD("full-disk/commit-list", "commit list", test_full_disk);
	ADD("full-disk/commit-get", "commit get HEAD", test_full_disk);
	ADD("full-disk/status", "status", test_full_disk);
	ADD("full-disk/version", "--version", test_full_disk);
	ADD("full-disk/help", "--help", test_full_disk);
	ADD("full-disk/verb-help", "pr list --help", test_full_disk);
	ADD("full-disk/completion", "completion bash", test_full_disk);
	ADD("full-disk/config", "config list", test_full_disk);
	ADD("full-disk/dry-run", "-n commit list", test_full_disk);

	ADD("closed-pipe/list", "label list", test_closed_pipe);
	ADD("closed-pipe/commit-list", "commit list", test_closed_pipe);
	ADD("closed-pipe/version", "--version", test_closed_pipe);
	ADD("closed-pipe/verb-help", "pr list --help", test_closed_pipe);

	ADD("commit/list-json", NULL, test_commit_list_json);
	ADD("commit/list-table", NULL, test_commit_list_table);
	ADD("commit/list-branch", NULL, test_commit_list_branch);
	ADD("commit/get-text", NULL, test_commit_get_text);

	ADD("status/json", NULL, test_status_json);
	ADD("status/yaml", NULL, test_status_yaml);
	ADD("status/csv", NULL, test_status_csv);
	ADD("status/no-commit", NULL, test_status_no_commit);
	ADD("status/table", NULL, test_status_table);

	ADD("answer/bytes", NULL, test_api_bytes);
	ADD("answer/terminal", NULL, test_api_terminal);
	ADD("answer/error-terminal", NULL, test_error_terminal);

	ADD("list/empty-csv", NULL, test_empty_list_csv);

	return g_test_run();
}
