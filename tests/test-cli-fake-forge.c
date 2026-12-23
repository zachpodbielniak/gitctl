/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <string.h>

#define GITCTL_BINARY GCTL_DEV_MODULE_DIR "/../gitctl"

#define ALIAS_REMOTE "git@fake-ssh-alias:lightsite/journeys.git"

typedef struct {
	SoupServer *server;
	gchar *tmpdir;
	gchar *git_dir;
	gchar *seen_path;
	gchar *seen_auth;
	gchar *seen_method;
	gchar *seen_body;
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
	Fixture *fx = user_data;
	SoupMessageBody *request_body;
	const gchar *method;
	const gchar *body;
	guint status;

	g_free(fx->seen_path);
	fx->seen_path = g_strdup(path);
	g_free(fx->seen_auth);
	fx->seen_auth = g_strdup(soup_message_headers_get_one(
		soup_server_message_get_request_headers(msg),
		"Authorization"));

	/* keep the method and the request body for the tests to read */
	method = soup_server_message_get_method(msg);
	g_free(fx->seen_method);
	fx->seen_method = g_strdup(method);
	request_body = soup_server_message_get_request_body(msg);
	g_free(fx->seen_body);
	fx->seen_body = g_strndup(request_body->data, request_body->length);

	status = SOUP_STATUS_OK;
	if (g_strcmp0(method, "POST") == 0 &&
	    g_str_has_suffix(path, "/comments")) {
		/* any issue or PR comment is accepted */
		status = SOUP_STATUS_CREATED;
		body = "{\"id\":1,\"body\":\"fake\"}";
	} else if (g_strcmp0(method, "POST") == 0 &&
	           g_str_has_suffix(path, "/releases")) {
		status = SOUP_STATUS_CREATED;
		body = "{\"id\":1,\"tag_name\":\"v1\"}";
	} else if (g_strcmp0(path, "/api/v1/version") == 0) {
		body = "{\"version\":\"16.0.6+fake\"}";
	} else if (g_strcmp0(path,
	           "/api/v1/repos/lightsite/journeys/pulls/805") == 0) {
		body = "{\"number\":805,\"title\":\"fix(gate): fake\","
		       "\"state\":\"open\",\"user\":{\"login\":\"ben\"}}";
	} else if (g_strcmp0(path,
	           "/api/v1/repos/lightsite/journeys/actions/runs/14202") == 0) {
		body = "{\"id\":14202,\"status\":\"success\"}";
	} else if (g_strcmp0(path, "/api/v1/repos/other/thing") == 0 ||
	           g_strcmp0(path, "/api/v1/repos/other/thing/forks") == 0 ||
	           g_strcmp0(path, "/api/v1/user/starred/other/thing") == 0 ||
	           g_strcmp0(path, "/api/v1/repos/lightsite/journeys") == 0) {
		/* the named repository and the checkout's both exist */
		body = "{\"id\":9,\"name\":\"fake\",\"private\":false}";
	} else {
		status = SOUP_STATUS_NOT_FOUND;
		body = "{\"message\":\"The target couldn't be found.\"}";
	}

	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(
		msg, "application/json", SOUP_MEMORY_STATIC, body, strlen(body));
}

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
	g_assert_true(g_subprocess_wait_check(proc, NULL, &err));
	g_assert_no_error(err);
}

static void
fixture_setup(Fixture *fx, gconstpointer data)
{
	g_autoptr(GError) err = NULL;
	g_autoptr(GSList) uris = NULL;
	g_autofree gchar *config_dir = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config_yaml = NULL;
	const gchar *forge_key;

	/* @data names the forge to configure; NULL is forgejo */
	forge_key = data != NULL ? (const gchar *)data : "forgejo";

	fx->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(fx->server, NULL, handle, fx, NULL);
	g_assert_true(soup_server_listen_local(
		fx->server, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &err));
	g_assert_no_error(err);
	uris = soup_server_get_uris(fx->server);
	g_assert_nonnull(uris);

	fx->tmpdir = g_dir_make_tmp("gitctl-cli-XXXXXX", &err);
	g_assert_no_error(err);

	config_dir = g_build_filename(fx->tmpdir, "xdg", "gitctl", NULL);
	g_assert_cmpint(g_mkdir_with_parents(config_dir, 0700), ==, 0);
	config_path = g_build_filename(config_dir, "config.yaml", NULL);
	config_yaml = g_strdup_printf(
		"forges:\n"
		"  %s:\n"
		"    hosts:\n"
		"      - git.fake.test\n"
		"      - fake-ssh-alias\n"
		"      - second.fake.test\n"
		"    default_host: git.fake.test\n"
		"    ssh_host: fake-ssh-alias\n"
		"    api_url: http://127.0.0.1:%u/api/v1\n",
		forge_key, g_uri_get_port(uris->data));
	g_slist_free_full(g_steal_pointer(&uris), (GDestroyNotify)g_uri_unref);
	g_file_set_contents(config_path, config_yaml, -1, &err);
	g_assert_no_error(err);

	fx->git_dir = g_build_filename(fx->tmpdir, "repo", NULL);
	g_assert_cmpint(g_mkdir(fx->git_dir, 0700), ==, 0);
	run_git(fx->git_dir, "init", "-q", NULL, NULL);
	run_git(fx->git_dir, "remote", "add", "origin", ALIAS_REMOTE);
}

/* For table-driven tests, whose @data is the row and not a forge. */
static void
fixture_setup_forgejo(Fixture *fx, gconstpointer data)
{
	fixture_setup(fx, NULL);
}

static void
fixture_teardown(Fixture *fx, gconstpointer data)
{
	g_autoptr(GSubprocess) rm = NULL;

	rm = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, NULL,
		"rm", "-rf", fx->tmpdir, NULL);
	if (rm != NULL)
		g_subprocess_wait(rm, NULL, NULL);

	g_clear_object(&fx->server);
	g_free(fx->tmpdir);
	g_free(fx->git_dir);
	g_free(fx->seen_path);
	g_free(fx->seen_auth);
	g_free(fx->seen_method);
	g_free(fx->seen_body);
	g_free(fx->out);
	g_free(fx->err);
}

static void
on_communicated(GObject *source, GAsyncResult *res, gpointer user_data)
{
	GAsyncResult **out = user_data;

	*out = g_object_ref(res);
}

static void
run_gitctl_without_token(Fixture *fx, const gchar * const *args)
{
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GAsyncResult) res = NULL;
	g_autoptr(GError) err = NULL;
	g_autoptr(GPtrArray) argv = NULL;
	g_autofree gchar *xdg = NULL;
	const gchar * const *a;
	static const gchar *token_vars[] = {
		"GITCTL_FORGEJO_TOKEN", "FORGEJO_TOKEN", "GITEA_TOKEN",
		"GITCTL_GITHUB_TOKEN", "GITHUB_TOKEN", "GH_TOKEN",
		"GITCTL_GITLAB_TOKEN", "GITLAB_TOKEN",
		"GITCTL_CONFIG", "GITCTL_FORGE", "GITCTL_REMOTE",
		"GITCTL_OUTPUT", "GITCTL_REPO", NULL
	};
	guint i;

	argv = g_ptr_array_new();
	g_ptr_array_add(argv, (gpointer)GITCTL_BINARY);
	for (a = args; *a != NULL; a++)
		g_ptr_array_add(argv, (gpointer)*a);
	g_ptr_array_add(argv, NULL);

	launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_set_cwd(launcher, fx->git_dir);
	xdg = g_build_filename(fx->tmpdir, "xdg", NULL);
	g_subprocess_launcher_setenv(launcher, "XDG_CONFIG_HOME", xdg, TRUE);
	for (i = 0; token_vars[i] != NULL; i++)
		g_subprocess_launcher_unsetenv(launcher, token_vars[i]);

	/* a UTF-8 locale, as a user's terminal has */
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C.UTF-8", TRUE);

	proc = g_subprocess_launcher_spawnv(
		launcher, (const gchar * const *)argv->pdata, &err);
	g_assert_no_error(err);

	g_subprocess_communicate_utf8_async(
		proc, NULL, NULL, on_communicated, &res);
	while (res == NULL)
		g_main_context_iteration(NULL, TRUE);

	g_assert_true(g_subprocess_communicate_utf8_finish(
		proc, res, &fx->out, &fx->err, &err));
	g_assert_no_error(err);
	fx->status = g_subprocess_get_exit_status(proc);
}

static void
test_api_get_prints_body(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "api", "GET", "/version", NULL };

	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_path, ==, "/api/v1/version");
	g_assert_cmpstr(fx->out, ==, "{\"version\":\"16.0.6+fake\"}");
}

static void
test_api_body_option_before_method(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"api", "--body", "{}", "GET", "/version", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_path, ==, "/api/v1/version");
}

static void
test_pr_get_over_ssh_alias(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "-o", "json", "pr", "get", "805", NULL };

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/pulls/805");
	g_assert_nonnull(strstr(fx->out, "805"));
}

static void
test_ci_get_over_ssh_alias(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "-o", "json", "ci", "get", "14202", NULL };

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/actions/runs/14202");
	g_assert_nonnull(strstr(fx->out, "14202"));
}

static void
test_not_found_without_token_says_so(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "pr", "get", "999", NULL };

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, !=, 0);
	g_assert_null(fx->seen_auth);
	g_assert_nonnull(strstr(fx->err, "no token was sent"));
	g_assert_nonnull(strstr(fx->err, "FORGEJO_TOKEN"));
}

/*
 * A UTF-8 option value reaches the forge unchanged.  Without
 * setlocale() GOption converts it from the "C" charset and refuses
 * every multibyte sequence (VENTURE #162).
 */
static void
test_utf8_comment_body(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"issue", "comment", "3", "-b",
		"em dash \xe2\x80\x94 \xe2\x89\xa5 \xe2\x86\x92 caf\xc3\xa9", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_method, ==, "POST");
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/issues/3/comments");
	g_assert_nonnull(strstr(fx->seen_body,
		"em dash \xe2\x80\x94 \xe2\x89\xa5 \xe2\x86\x92 caf\xc3\xa9"));
}

/*
 * seen_body_member:
 * @fx: the fixture
 * @member: a string member of the JSON object the server received
 *
 * Returns: (transfer full) (nullable): the member's value
 */
static gchar *
seen_body_member(Fixture *fx, const gchar *member)
{
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) err = NULL;
	JsonNode *root;

	parser = json_parser_new();
	json_parser_load_from_data(parser, fx->seen_body, -1, &err);
	g_assert_no_error(err);
	root = json_parser_get_root(parser);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(root));
	return g_strdup(json_object_get_string_member_with_default(
		json_node_get_object(root), member, NULL));
}

/*
 * A comment is a POST to the REST API with a JSON body, not an fj/tea
 * argv (VENTURE #164): a multi-line body with quotes, backslashes and
 * a leading dash reaches the forge exactly as typed.
 */
#define AWKWARD_BODY \
	"-starts with a dash\nline \"two\"\n\tback\\slash\n"

static void
test_issue_comment_rest_body(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *got = NULL;
	const gchar *args[] = {
		"issue", "comment", "3", "--body=" AWKWARD_BODY, NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_method, ==, "POST");
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/issues/3/comments");
	got = seen_body_member(fx, "body");
	g_assert_cmpstr(got, ==, AWKWARD_BODY);
}

static void
test_pr_comment_rest_body(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *got = NULL;
	const gchar *args[] = {
		"pr", "comment", "805", "--body=" AWKWARD_BODY, NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_method, ==, "POST");
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/issues/805/comments");
	got = seen_body_member(fx, "body");
	g_assert_cmpstr(got, ==, AWKWARD_BODY);
}

/* -R names the repository in the path; no owner/repo#N argv form. */
static void
test_issue_comment_other_repo(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *got = NULL;
	const gchar *args[] = {
		"-R", "zach/cmacs", "issue", "comment", "3", "-b", "hi", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/zach/cmacs/issues/3/comments");
	got = seen_body_member(fx, "body");
	g_assert_cmpstr(got, ==, "hi");
}

/* issue edit sends the new body as JSON in a PATCH. */
static void
test_issue_edit_rest_body(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *got = NULL;
	const gchar *args[] = {
		"issue", "edit", "3", "--body=" AWKWARD_BODY, NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->seen_method, ==, "PATCH");
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/issues/3");
	got = seen_body_member(fx, "body");
	g_assert_cmpstr(got, ==, AWKWARD_BODY);
}

/*
 * Option values that start with '-' belong to the verb option before
 * them, and verb options win over global ones with the same short
 * letter (VENTURE #334).  Global options still work after the noun.
 */
static void
test_dash_body_with_short_option(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *got = NULL;
	const gchar *args[] = {
		"issue", "comment", "3", "-b", "-dash body", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_method, ==, "POST");
	got = seen_body_member(fx, "body");
	g_assert_cmpstr(got, ==, "-dash body");
}

/* "-v..." was read as --version and nothing was posted. */
static void
test_dash_v_body_is_not_version(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *got = NULL;
	const gchar *args[] = {
		"issue", "comment", "3", "-b", "-very important", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_null(strstr(fx->out, "gitctl "));
	g_assert_cmpstr(fx->seen_method, ==, "POST");
	got = seen_body_member(fx, "body");
	g_assert_cmpstr(got, ==, "-very important");
}

/* A global option after the noun and verb still applies. */
static void
test_global_option_after_verb(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "pr", "get", "805", "-o", "json", NULL };

	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	/* JSON output is an array of resources, not the table */
	g_assert_true(g_str_has_prefix(g_strstrip(fx->out), "["));
	g_assert_nonnull(strstr(fx->out, "\"number\" : 805"));
}

/* --dry-run after the verb applies: nothing reaches the forge. */
static void
test_dry_run_after_verb(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"issue", "comment", "3", "-b", "x", "--dry-run", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_null(fx->seen_method);
	g_assert_nonnull(strstr(fx->err, "[dry-run] POST"));
}

/* release create -n is --notes, not the global --dry-run. */
static void
test_verb_short_option_wins(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"release", "create", "-T", "v1", "-n", "-the notes", NULL
	};

	run_gitctl_without_token(fx, args);

	/* the request was sent: -n did not turn on dry-run */
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_null(strstr(fx->err, "[dry-run]"));
	g_assert_cmpstr(fx->seen_method, ==, "POST");
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/releases");
}

/*
 * seen_body_bool:
 * @fx: the fixture
 * @member: a boolean member of the JSON object the server received
 *
 * Returns: the member's value; asserts that it is present
 */
static gboolean
seen_body_bool(Fixture *fx, const gchar *member)
{
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) err = NULL;
	JsonObject *obj;

	parser = json_parser_new();
	json_parser_load_from_data(parser, fx->seen_body, -1, &err);
	g_assert_no_error(err);
	obj = json_node_get_object(json_parser_get_root(parser));
	g_assert_true(json_object_has_member(obj, member));
	return json_object_get_boolean_member(obj, member);
}

/* release create sends its notes, draft and prerelease (VENTURE #335) */
static void
test_release_create_body(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *notes = NULL;
	g_autofree gchar *name = NULL;
	const gchar *args[] = {
		"release", "create", "-T", "v1", "-t", "Title",
		"-n", "the notes", "--draft", "--prerelease", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_path, ==,
		"/api/v1/repos/lightsite/journeys/releases");
	notes = seen_body_member(fx, "body");
	g_assert_cmpstr(notes, ==, "the notes");
	name = seen_body_member(fx, "name");
	g_assert_cmpstr(name, ==, "Title");
	g_assert_true(seen_body_bool(fx, "draft"));
	g_assert_true(seen_body_bool(fx, "prerelease"));
}

/* the tag may be given as the first argument */
static void
test_release_create_positional_tag(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *tag = NULL;
	const gchar *args[] = { "release", "create", "v2.0.0", NULL };

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	tag = seen_body_member(fx, "tag_name");
	g_assert_cmpstr(tag, ==, "v2.0.0");
}

/*
 * repo create --default-branch escapes the branch in its JSON body
 * (VENTURE #339).  Dry run: the PATCH body is printed by --verbose.
 */
static void
test_repo_create_default_branch_escaped(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"-n", "--verbose", "-f", "forgejo", "repo", "create", "tools",
		"--default-branch", "ma\"in", NULL
	};

	/* the branch PATCH needs an owner; the launcher copies this */
	g_setenv("GITCTL_USER", "me", TRUE);
	run_gitctl_without_token(fx, args);
	g_unsetenv("GITCTL_USER");

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->err,
		"[http] body: {\"default_branch\":\"ma\\\"in\"}"));
}

/* --verbose prints the webhook body with its secret masked (#343) */
static void
test_webhook_secret_masked_in_verbose(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"-n", "--verbose", "webhook", "create", "--url", "https://h/x",
		"--secret", "hunter2-do-not-print", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->err, "[http] body:"));
	g_assert_nonnull(strstr(fx->err, "\"secret\":\"***\""));
	g_assert_null(strstr(fx->err, "hunter2"));
	g_assert_null(strstr(fx->out, "hunter2"));
}

/*
 * The repo verbs act on their OWNER/REPO argument, not on the checkout
 * they run in (lightsite/journeys) -- VENTURE #941.
 */
typedef struct {
	const gchar *name;
	const gchar *args[8];
	const gchar *method;
	const gchar *path;
} RepoVerbCase;

static const RepoVerbCase repo_verb_cases[] = {
	{ "get", { "repo", "get", "other/thing", NULL },
	  "GET", "/api/v1/repos/other/thing" },
	{ "delete", { "repo", "delete", "--yes", "other/thing", NULL },
	  "DELETE", "/api/v1/repos/other/thing" },
	{ "fork", { "repo", "fork", "other/thing", NULL },
	  "POST", "/api/v1/repos/other/thing/forks" },
	{ "star", { "repo", "star", "other/thing", NULL },
	  "PUT", "/api/v1/user/starred/other/thing" },
	{ "unstar", { "repo", "unstar", "other/thing", NULL },
	  "DELETE", "/api/v1/user/starred/other/thing" },
	{ "edit", { "repo", "edit", "other/thing", "-d", "text", NULL },
	  "PATCH", "/api/v1/repos/other/thing" },

	/* an argument that agrees with -R, on either side of the noun */
	{ "agrees-with-early-R",
	  { "-R", "other/thing", "repo", "get", "other/thing", NULL },
	  "GET", "/api/v1/repos/other/thing" },
	{ "agrees-with-late-R",
	  { "repo", "get", "other/thing", "-R", "other/thing", NULL },
	  "GET", "/api/v1/repos/other/thing" },
	{ "git-suffix", { "repo", "get", "other/thing.git", NULL },
	  "GET", "/api/v1/repos/other/thing" },

	/* no argument: -R, else the checkout */
	{ "get-R-only", { "repo", "get", "-R", "other/thing", NULL },
	  "GET", "/api/v1/repos/other/thing" },
	{ "get-checkout", { "repo", "get", NULL },
	  "GET", "/api/v1/repos/lightsite/journeys" },
	{ "edit-checkout", { "repo", "edit", "-d", "text", NULL },
	  "PATCH", "/api/v1/repos/lightsite/journeys" }
};

static void
test_repo_verb_target(Fixture *fx, gconstpointer data)
{
	const RepoVerbCase *c = data;

	run_gitctl_without_token(fx, c->args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_method, ==, c->method);
	g_assert_cmpstr(fx->seen_path, ==, c->path);
}

/*
 * Refused arguments: @err_part is in the message, the exit status is 1
 * and the server sees no request at all.
 */
typedef struct {
	const gchar *name;
	const gchar *args[8];
	const gchar *err_part;
} RepoRefusalCase;

static const RepoRefusalCase repo_refusal_cases[] = {
	{ "get-no-slash", { "repo", "get", "thing", NULL },
	  "owner/repo format" },
	{ "delete-no-slash", { "repo", "delete", "--yes", "thing", NULL },
	  "owner/repo format" },
	{ "fork-no-slash", { "repo", "fork", "thing", NULL },
	  "owner/repo format" },
	{ "clone-no-slash", { "repo", "clone", "thing", NULL },
	  "owner/repo format" },
	{ "star-no-slash", { "repo", "star", "thing", NULL },
	  "owner/repo format" },
	{ "unstar-no-slash", { "repo", "unstar", "thing", NULL },
	  "owner/repo format" },
	{ "edit-no-slash", { "repo", "edit", "thing", "-d", "x", NULL },
	  "owner/repo format" },
	{ "empty", { "repo", "get", "", NULL }, "owner/repo format" },
	{ "empty-owner", { "repo", "delete", "--yes", "/thing", NULL },
	  "owner/repo format" },
	{ "empty-repo", { "repo", "delete", "--yes", "other/", NULL },
	  "owner/repo format" },
	{ "empty-middle", { "repo", "delete", "--yes", "a//thing", NULL },
	  "owner/repo format" },
	{ "only-git-suffix", { "repo", "delete", "--yes", "other/.git", NULL },
	  "owner/repo format" },
	{ "local-path", { "repo", "delete", "--yes", "../thing", NULL },
	  "owner/repo format" },
	{ "https-url",
	  { "repo", "delete", "--yes", "https://git.fake.test/a/b", NULL },
	  "is a URL" },
	{ "scp-remote",
	  { "repo", "delete", "--yes", "git@git.fake.test:a/b.git", NULL },
	  "is a URL" },
	{ "two-arguments",
	  { "repo", "delete", "--yes", "other/thing", "a/b", NULL },
	  "only one repository" },
	{ "early-R-differs",
	  { "-R", "x/y", "repo", "delete", "--yes", "other/thing", NULL },
	  "different repositories" },
	{ "late-R-differs",
	  { "repo", "delete", "--yes", "other/thing", "-R", "x/y", NULL },
	  "different repositories" },
	{ "delete-needs-argument", { "repo", "delete", "--yes", NULL },
	  "identifier required" },
	{ "fork-needs-argument", { "repo", "fork", NULL },
	  "identifier required" },
	{ "edit-internal-visibility",
	  { "repo", "edit", "other/thing", "--visibility=internal", NULL },
	  "no internal visibility" },
	{ "clone-needs-argument", { "repo", "clone", NULL },
	  "identifier required" },
	/* without --yes the warning names the repository, not the checkout */
	{ "delete-warning", { "repo", "delete", "other/thing.git", NULL },
	  "delete repository 'other/thing'" }
};

static void
test_repo_verb_refusal(Fixture *fx, gconstpointer data)
{
	const RepoRefusalCase *c = data;

	run_gitctl_without_token(fx, c->args);

	g_assert_cmpint(fx->status, ==, 1);
	g_assert_null(fx->seen_method);
	g_assert_null(fx->seen_path);
	g_assert_nonnull(strstr(fx->err, c->err_part));
}

/* outside a checkout there is no repository to fall back to */
static void
test_repo_get_outside_checkout(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "-f", "forgejo", "repo", "get", NULL };

	run_git(fx->git_dir, "remote", "remove", "origin", NULL);
	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 1);
	g_assert_null(fx->seen_method);
	g_assert_nonnull(strstr(fx->err, "no repository given"));
}

/* a nested GitLab namespace is one URL-encoded project path */
static void
test_repo_get_nested_namespace(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"-n", "repo", "get", "group/sub/repo", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_null(fx->seen_method);
	g_assert_nonnull(strstr(fx->err,
		"/projects/group%2Fsub%2Frepo"));
}

/*
 * repo clone builds its URL from the named repository.  The checkout's
 * remote only decides between SSH and HTTPS (VENTURE #941).
 */
typedef struct {
	const gchar *name;
	const gchar *remote;	/* origin, or NULL for no remote */
	const gchar *args[8];
	const gchar *url;
} RepoCloneCase;

static const RepoCloneCase repo_clone_cases[] = {
	{ "ssh-alias", ALIAS_REMOTE,
	  { "-n", "repo", "clone", "other/thing", NULL },
	  "git@fake-ssh-alias:other/thing.git" },
	{ "ssh-default-host", "ssh://git@git.fake.test/a/b.git",
	  { "-n", "repo", "clone", "other/thing", NULL },
	  "git@fake-ssh-alias:other/thing.git" },
	/* ssh_host belongs to default_host, not to every host */
	{ "ssh-second-host", "git@second.fake.test:a/b.git",
	  { "-n", "repo", "clone", "other/thing", NULL },
	  "git@second.fake.test:other/thing.git" },
	{ "https", "https://git.fake.test/a/b.git",
	  { "-n", "repo", "clone", "other/thing", NULL },
	  "https://git.fake.test/other/thing.git" },
	{ "no-remote", NULL,
	  { "-n", "-f", "forgejo", "repo", "clone", "other/thing", NULL },
	  "https://git.fake.test/other/thing.git" },
	{ "nested", ALIAS_REMOTE,
	  { "-n", "repo", "clone", "group/sub/repo", NULL },
	  "git@fake-ssh-alias:group/sub/repo.git" },
	{ "with-R", ALIAS_REMOTE,
	  { "-n", "-R", "other/thing", "repo", "clone", "other/thing", NULL },
	  "git@fake-ssh-alias:other/thing.git" }
};

static void
test_repo_clone_url(Fixture *fx, gconstpointer data)
{
	const RepoCloneCase *c = data;
	g_autofree gchar *shown = NULL;

	if (c->remote != NULL)
		run_git(fx->git_dir, "remote", "set-url", "origin", c->remote);
	else
		run_git(fx->git_dir, "remote", "remove", "origin", NULL);

	run_gitctl_without_token(fx, c->args);

	g_assert_cmpint(fx->status, ==, 0);
	shown = g_strconcat(fx->out, fx->err, NULL);
	g_assert_nonnull(strstr(shown, "clone"));
	g_assert_nonnull(strstr(shown, c->url));
	g_assert_null(strstr(shown, "journeys"));
}

/* Forgejo has a "private" boolean and no visibility (VENTURE #939) */
static void
test_repo_edit_visibility_private(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"repo", "edit", "other/thing", "--visibility=private", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->seen_method, ==, "PATCH");
	g_assert_cmpstr(fx->seen_path, ==, "/api/v1/repos/other/thing");
	g_assert_cmpstr(fx->seen_body, ==, "{\"private\":true}");
}

/* a setting the forge cannot take: exit 1 and the server hears nothing */
static void
test_repo_edit_refused_unsent(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "repo", "edit", "other/thing", NULL, NULL };

	args[3] = g_strcmp0(data, "gitlab") == 0 ?
		"--homepage=https://x.example/" : "--visibility=secret";

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 1);
	g_assert_null(fx->seen_method);
	g_assert_null(fx->seen_path);
	g_assert_nonnull(strstr(fx->err,
		g_strcmp0(data, "gitlab") == 0 ?
		"--homepage" : "unknown visibility"));
}

/*
 * add_repo_target_tests:
 *
 * Registers one test per row of the tables above, so that a failure
 * names the verb or refusal it is about.
 */
static void
add_repo_target_tests(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(repo_verb_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-target/",
			repo_verb_cases[i].name, NULL);
		g_test_add(path, Fixture, &repo_verb_cases[i],
			fixture_setup_forgejo, test_repo_verb_target,
			fixture_teardown);
	}
	for (i = 0; i < G_N_ELEMENTS(repo_refusal_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-refusal/",
			repo_refusal_cases[i].name, NULL);
		g_test_add(path, Fixture, &repo_refusal_cases[i],
			fixture_setup_forgejo, test_repo_verb_refusal,
			fixture_teardown);
	}
	for (i = 0; i < G_N_ELEMENTS(repo_clone_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-clone/",
			repo_clone_cases[i].name, NULL);
		g_test_add(path, Fixture, &repo_clone_cases[i],
			fixture_setup_forgejo, test_repo_clone_url,
			fixture_teardown);
	}
	g_test_add("/cli/repo-refusal/get-outside-checkout", Fixture, NULL,
		fixture_setup, test_repo_get_outside_checkout,
		fixture_teardown);
	g_test_add("/cli/forgejo/repo-edit-visibility-private", Fixture, NULL,
		fixture_setup, test_repo_edit_visibility_private,
		fixture_teardown);
	g_test_add("/cli/gitea/repo-edit-visibility-private", Fixture, "gitea",
		fixture_setup, test_repo_edit_visibility_private,
		fixture_teardown);
	g_test_add("/cli/github/repo-edit-refused-unsent", Fixture, "github",
		fixture_setup, test_repo_edit_refused_unsent,
		fixture_teardown);
	g_test_add("/cli/gitlab/repo-edit-refused-unsent", Fixture, "gitlab",
		fixture_setup, test_repo_edit_refused_unsent,
		fixture_teardown);
	g_test_add("/cli/repo-target/gitlab-nested", Fixture, "gitlab",
		fixture_setup, test_repo_get_nested_namespace,
		fixture_teardown);
}

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add("/cli/api/get-prints-body", Fixture, NULL,
		fixture_setup, test_api_get_prints_body, fixture_teardown);
	g_test_add("/cli/api/body-before-method", Fixture, NULL,
		fixture_setup, test_api_body_option_before_method,
		fixture_teardown);
	g_test_add("/cli/ssh-alias/pr-get", Fixture, NULL,
		fixture_setup, test_pr_get_over_ssh_alias, fixture_teardown);
	g_test_add("/cli/ssh-alias/ci-get", Fixture, NULL,
		fixture_setup, test_ci_get_over_ssh_alias, fixture_teardown);
	g_test_add("/cli/not-found-without-token", Fixture, NULL,
		fixture_setup, test_not_found_without_token_says_so,
		fixture_teardown);
	g_test_add("/cli/locale/utf8-comment-body", Fixture, NULL,
		fixture_setup, test_utf8_comment_body, fixture_teardown);
	g_test_add("/cli/forgejo/issue-comment-rest-body", Fixture, NULL,
		fixture_setup, test_issue_comment_rest_body, fixture_teardown);
	g_test_add("/cli/forgejo/pr-comment-rest-body", Fixture, NULL,
		fixture_setup, test_pr_comment_rest_body, fixture_teardown);
	g_test_add("/cli/forgejo/issue-comment-other-repo", Fixture, NULL,
		fixture_setup, test_issue_comment_other_repo, fixture_teardown);
	g_test_add("/cli/forgejo/issue-edit-rest-body", Fixture, NULL,
		fixture_setup, test_issue_edit_rest_body, fixture_teardown);
	g_test_add("/cli/gitea/issue-comment-rest-body", Fixture, "gitea",
		fixture_setup, test_issue_comment_rest_body, fixture_teardown);
	g_test_add("/cli/gitea/pr-comment-rest-body", Fixture, "gitea",
		fixture_setup, test_pr_comment_rest_body, fixture_teardown);
	g_test_add("/cli/gitea/issue-edit-rest-body", Fixture, "gitea",
		fixture_setup, test_issue_edit_rest_body, fixture_teardown);
	g_test_add("/cli/forgejo/release-create-body", Fixture, NULL,
		fixture_setup, test_release_create_body, fixture_teardown);
	g_test_add("/cli/gitea/release-create-body", Fixture, "gitea",
		fixture_setup, test_release_create_body, fixture_teardown);
	g_test_add("/cli/forgejo/release-create-positional-tag", Fixture,
		NULL, fixture_setup, test_release_create_positional_tag,
		fixture_teardown);
	g_test_add("/cli/forgejo/repo-create-default-branch-escaped", Fixture,
		NULL, fixture_setup, test_repo_create_default_branch_escaped,
		fixture_teardown);
	g_test_add("/cli/webhook/secret-masked-in-verbose", Fixture, NULL,
		fixture_setup, test_webhook_secret_masked_in_verbose,
		fixture_teardown);
	g_test_add("/cli/options/dash-body-short-option", Fixture, NULL,
		fixture_setup, test_dash_body_with_short_option,
		fixture_teardown);
	g_test_add("/cli/options/dash-v-body-not-version", Fixture, NULL,
		fixture_setup, test_dash_v_body_is_not_version,
		fixture_teardown);
	g_test_add("/cli/options/global-after-verb", Fixture, NULL,
		fixture_setup, test_global_option_after_verb, fixture_teardown);
	g_test_add("/cli/options/dry-run-after-verb", Fixture, NULL,
		fixture_setup, test_dry_run_after_verb, fixture_teardown);
	g_test_add("/cli/options/verb-short-option-wins", Fixture, NULL,
		fixture_setup, test_verb_short_option_wins, fixture_teardown);

	add_repo_target_tests();

	return g_test_run();
}
