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
	GString *requests;		/* every "METHOD path", one a line */
	const gchar *create_reply;	/* body answering a repo create */
	const gchar *env_repo;		/* GITCTL_REPO, or NULL */
	GString *log;			/* "METHOD path body", one a line */
	const gchar *namespace_reply;	/* GitLab namespace, NULL is a 404 */
	const gchar *refuse;		/* path suffix answered with a 403 */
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
	g_string_append_printf(fx->requests, "%s %s\n", method, path);

	g_string_append_printf(fx->log, "%s %s %s\n", method, path,
		fx->seen_body);

	status = SOUP_STATUS_OK;
	if (fx->refuse != NULL && g_str_has_suffix(path, fx->refuse)) {
		status = SOUP_STATUS_FORBIDDEN;
		body = "{\"message\":\"refused by the test\"}";
	} else if (fx->namespace_reply != NULL &&
	           g_str_has_prefix(path, "/api/v1/namespaces/")) {
		body = fx->namespace_reply;
	} else if (g_strcmp0(method, "POST") == 0 &&
	    g_str_has_suffix(path, "/comments")) {
		/* any issue or PR comment is accepted */
		status = SOUP_STATUS_CREATED;
		body = "{\"id\":1,\"body\":\"fake\"}";
	} else if (g_strcmp0(method, "POST") == 0 &&
	           g_str_has_suffix(path, "/releases")) {
		status = SOUP_STATUS_CREATED;
		body = "{\"id\":1,\"tag_name\":\"v1\"}";
	} else if (g_strcmp0(method, "POST") == 0 &&
	           fx->create_reply != NULL &&
	           (g_strcmp0(path, "/api/v1/user/repos") == 0 ||
	            g_strcmp0(path, "/api/v1/orgs/acme/repos") == 0 ||
	            g_strcmp0(path, "/api/v1/orgs/src/repos") == 0 ||
	            g_strcmp0(path, "/api/v1/projects") == 0)) {
		status = SOUP_STATUS_CREATED;
		body = fx->create_reply;
	} else if (fx->create_reply != NULL && strstr(path, "tools") != NULL) {
		/* whatever is done next to the created repository */
		body = "{}";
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
	fx->requests = g_string_new(NULL);
	fx->log = g_string_new(NULL);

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
		"      - 127.0.0.1\n"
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
	g_string_free(fx->requests, TRUE);
	g_string_free(fx->log, TRUE);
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
	static const struct {
		const gchar *owner;
		const gchar *url;
	} local_owners[] = {
		{ "me", "https://git.fake.test/me/" },
		{ "group", "https://git.fake.test/group/" },
		{ "x", "git@fake-ssh-alias:x/" }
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
	if (fx->env_repo != NULL)
		g_subprocess_launcher_setenv(launcher, "GITCTL_REPO",
			fx->env_repo, TRUE);

	/*
	 * git reads the fake forge's repositories from TMPDIR/forge, so a
	 * real clone or fetch stays local.  Only these owners: `git
	 * remote get-url` applies insteadOf too, and origin must keep its
	 * URL for the resolver.
	 */
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_GLOBAL",
		"/dev/null", TRUE);
	g_subprocess_launcher_setenv(launcher, "GIT_CONFIG_COUNT", "3", TRUE);
	for (i = 0; i < G_N_ELEMENTS(local_owners); i++) {
		g_autofree gchar *key_var = NULL;
		g_autofree gchar *key = NULL;
		g_autofree gchar *value_var = NULL;

		key_var = g_strdup_printf("GIT_CONFIG_KEY_%u", i);
		value_var = g_strdup_printf("GIT_CONFIG_VALUE_%u", i);
		key = g_strdup_printf("url.%s/forge/%s/.insteadOf",
			fx->tmpdir, local_owners[i].owner);
		g_subprocess_launcher_setenv(launcher, key_var, key, TRUE);
		g_subprocess_launcher_setenv(launcher, value_var,
			local_owners[i].url, TRUE);
	}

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
	/* repo browse takes the same argument (VENTURE #942) */
	{ "browse-no-slash", { "-n", "repo", "browse", "thing", NULL },
	  "owner/repo format" },
	{ "browse-R-differs",
	  { "-n", "-R", "x/y", "repo", "browse", "other/thing", NULL },
	  "different repositories" },
	/* no repo verb ignores an argument */
	{ "list-two-arguments", { "repo", "list", "a", "b", NULL },
	  "extra argument 'b'" },
	{ "list-owner-twice",
	  { "repo", "list", "--owner", "a", "b", NULL },
	  "extra argument 'b'" },
	{ "create-two-arguments", { "repo", "create", "a", "b", NULL },
	  "extra argument 'b'" },
	{ "migrate-two-arguments",
	  { "repo", "migrate", "https://git.fake.test/a/b", "c/d",
	    "--to", "forgejo", NULL },
	  "extra argument 'c/d'" },
	/* --repo is checked like the argument, on either side of the noun */
	{ "early-R-url",
	  { "-R", "https://git.fake.test/a/b", "pr", "get", "3", NULL },
	  "--repo: 'https://git.fake.test/a/b' is a URL" },
	{ "late-R-url",
	  { "pr", "get", "3", "-R", "https://git.fake.test/a/b", NULL },
	  "--repo: 'https://git.fake.test/a/b' is a URL" },
	{ "R-scp-remote",
	  { "-R", "git@git.fake.test:a/b.git", "pr", "get", "3", NULL },
	  "--repo: 'git@git.fake.test:a/b.git' is a URL" },
	{ "R-local-path", { "-R", "../thing", "pr", "get", "3", NULL },
	  "--repo: '../thing' is not a repository" },
	{ "R-empty-middle", { "pr", "get", "3", "-R", "a//b", NULL },
	  "--repo: 'a//b' is not a repository" },
	/* repo create: -R and the argument name one repository */
	{ "create-R-differs",
	  { "-R", "acme/other", "repo", "create", "tools", NULL },
	  "different repositories" },
	{ "create-url",
	  { "repo", "create", "https://git.fake.test/a/b", NULL },
	  "is a URL" },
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

/* GITCTL_REPO gets the checks of --repo and is named in the message */
static void
test_env_repo_url_refused(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = { "pr", "get", "3", NULL };

	fx->env_repo = "https://git.fake.test/a/b";
	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 1);
	g_assert_null(fx->seen_method);
	g_assert_nonnull(strstr(fx->err,
		"GITCTL_REPO: 'https://git.fake.test/a/b' is a URL"));
}

/* repo browse opens the named repository, else the checkout's */
typedef struct {
	const gchar *name;
	const gchar *args[8];
	const gchar *url;
} RepoBrowseCase;

static const RepoBrowseCase repo_browse_cases[] = {
	{ "argument", { "-n", "repo", "browse", "other/thing", NULL },
	  "open https://git.fake.test/other/thing\n" },
	{ "R", { "-n", "-R", "other/thing", "repo", "browse", NULL },
	  "open https://git.fake.test/other/thing\n" },
	{ "checkout", { "-n", "repo", "browse", NULL },
	  "open https://git.fake.test/lightsite/journeys\n" }
};

static void
test_repo_browse_url(Fixture *fx, gconstpointer data)
{
	const RepoBrowseCase *c = data;

	run_gitctl_without_token(fx, c->args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_nonnull(strstr(fx->err, c->url));
}

/*
 * pr checkout fetches from the configured remote, or from the URL of
 * the repository -R names (VENTURE #942).  The checkout has origin and
 * "up", a second remote on another repository.
 */
typedef struct {
	const gchar *name;
	const gchar *forge;	/* NULL is forgejo */
	const gchar *origin;	/* NULL for no origin */
	const gchar *args[10];
	const gchar *fetch;	/* the fetch's arguments, as printed */
} PrCheckoutCase;

static const PrCheckoutCase pr_checkout_cases[] = {
	{ "origin", NULL, ALIAS_REMOTE,
	  { "-n", "pr", "checkout", "5", NULL },
	  "'origin' 'pull/5/head:pr-5'" },
	{ "remote", NULL, ALIAS_REMOTE,
	  { "-n", "--remote", "up", "pr", "checkout", "5", NULL },
	  "'up' 'pull/5/head:pr-5'" },
	{ "other-repo-ssh", NULL, ALIAS_REMOTE,
	  { "-n", "-R", "x/y", "pr", "checkout", "5", NULL },
	  "'git@fake-ssh-alias:x/y.git' 'pull/5/head:pr-5'" },
	{ "other-repo-late-R", NULL, ALIAS_REMOTE,
	  { "-n", "pr", "checkout", "5", "-R", "x/y", NULL },
	  "'git@fake-ssh-alias:x/y.git' 'pull/5/head:pr-5'" },
	{ "other-repo-https", NULL, "https://git.fake.test/a/b.git",
	  { "-n", "-R", "x/y", "pr", "checkout", "5", NULL },
	  "'https://git.fake.test/x/y.git' 'pull/5/head:pr-5'" },
	{ "other-repo-no-remote", NULL, NULL,
	  { "-n", "-f", "forgejo", "-R", "x/y", "pr", "checkout", "5", NULL },
	  "'https://git.fake.test/x/y.git' 'pull/5/head:pr-5'" },
	/* the same repository: keep the remote, with its port and user */
	{ "same-repo", NULL, ALIAS_REMOTE,
	  { "-n", "-R", "lightsite/journeys", "pr", "checkout", "5", NULL },
	  "'origin' 'pull/5/head:pr-5'" },
	{ "same-repo-case", NULL, ALIAS_REMOTE,
	  { "-n", "-R", "LightSite/Journeys", "pr", "checkout", "5", NULL },
	  "'origin' 'pull/5/head:pr-5'" },
	{ "same-as-other-remote", NULL, ALIAS_REMOTE,
	  { "-n", "--remote", "up", "-R", "up/stream", "pr", "checkout",
	    "5", NULL },
	  "'up' 'pull/5/head:pr-5'" },
	/* origin's repository is not the one of the remote selected */
	{ "origin-repo-with-other-remote", NULL, ALIAS_REMOTE,
	  { "-n", "--remote", "up", "-R", "lightsite/journeys", "pr",
	    "checkout", "5", NULL },
	  "'git@fake-ssh-alias:lightsite/journeys.git' 'pull/5/head:pr-5'" },
	/* same owner/repo on a host of another forge is another repository */
	{ "same-name-other-host", NULL, "git@github.com:x/y.git",
	  { "-n", "-f", "forgejo", "-R", "x/y", "pr", "checkout", "5", NULL },
	  "'git@fake-ssh-alias:x/y.git' 'pull/5/head:pr-5'" },
	{ "gitlab-nested", "gitlab", ALIAS_REMOTE,
	  { "-n", "-R", "group/sub/repo", "pr", "checkout", "5", NULL },
	  "'git@fake-ssh-alias:group/sub/repo.git' "
	  "'merge-requests/5/head:mr-5'" }
};

static void
pr_checkout_setup(Fixture *fx, gconstpointer data)
{
	const PrCheckoutCase *c = data;

	fixture_setup(fx, c->forge);
	run_git(fx->git_dir, "remote", "add", "up",
		"git@fake-ssh-alias:up/stream.git");
	if (c->origin != NULL)
		run_git(fx->git_dir, "remote", "set-url", "origin", c->origin);
	else
		run_git(fx->git_dir, "remote", "remove", "origin", NULL);
}

static void
test_pr_checkout_source(Fixture *fx, gconstpointer data)
{
	const PrCheckoutCase *c = data;
	g_autofree gchar *want = NULL;

	run_gitctl_without_token(fx, c->args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	want = g_strdup_printf("[dry-run] 'git' 'fetch' %s\n", c->fetch);
	g_assert_nonnull(strstr(fx->out, want));
}

/*
 * git_output:
 * @dir: a repository
 * @rev: a revision
 *
 * Returns: (transfer full): the commit @rev names in @dir
 */
static gchar *
git_output(const gchar *dir, const gchar *rev)
{
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GError) err = NULL;
	gchar *out = NULL;

	proc = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE, &err,
		"git", "-C", dir, "rev-parse", "--verify", rev, NULL);
	g_assert_no_error(err);
	g_assert_true(g_subprocess_communicate_utf8(
		proc, NULL, NULL, &out, NULL, &err));
	g_assert_no_error(err);
	return g_strstrip(out);
}

/*
 * make_forge_repo:
 * @fx: the fixture
 * @path: OWNER/REPO.git below the fake forge
 *
 * Creates a repository with one commit, which pull request 5 has too.
 *
 * Returns: (transfer full): its directory
 */
static gchar *
make_forge_repo(Fixture *fx, const gchar *path)
{
	gchar *dir;
	g_autofree gchar *message = NULL;

	dir = g_build_filename(fx->tmpdir, "forge", path, NULL);
	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	message = g_strdup_printf("-m%s", path);
	run_git(dir, "init", "-q", NULL, NULL);
	run_git(dir, "config", "user.name", "t", NULL);
	run_git(dir, "config", "user.email", "t@fake.test", NULL);
	run_git(dir, "commit", "-q", "--allow-empty", message);
	run_git(dir, "update-ref", "refs/pull/5/head", "HEAD", NULL);
	return dir;
}

/* a real fetch: HEAD becomes x/y's pull request 5 */
static void
test_pr_checkout_other_repo_fetches(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *forge = NULL;
	g_autofree gchar *want = NULL;
	g_autofree gchar *got = NULL;
	const gchar *args[] = { "-R", "x/y", "pr", "checkout", "5", NULL };

	forge = make_forge_repo(fx, "x/y.git");
	run_gitctl_without_token(fx, args);

	g_assert_cmpstr(fx->err, ==, "");
	g_assert_cmpint(fx->status, ==, 0);
	want = git_output(forge, "HEAD");
	got = git_output(fx->git_dir, "HEAD");
	g_assert_cmpstr(got, ==, want);
}

/* a pr-5 with other commits is refused by git and stays as it was */
static void
test_pr_checkout_keeps_existing_branch(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *forge = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	const gchar *args[] = { "-R", "x/y", "pr", "checkout", "5", NULL };

	forge = make_forge_repo(fx, "x/y.git");
	run_git(fx->git_dir, "config", "user.name", "t", NULL);
	run_git(fx->git_dir, "config", "user.email", "t@fake.test", NULL);
	run_git(fx->git_dir, "commit", "-q", "--allow-empty", "-mmine");
	run_git(fx->git_dir, "branch", "pr-5", NULL, NULL);
	before = git_output(fx->git_dir, "pr-5");

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 1);
	g_assert_nonnull(strstr(fx->err, "rejected"));
	after = git_output(fx->git_dir, "pr-5");
	g_assert_cmpstr(after, ==, before);
}

/*
 * What follows a repo create acts on the repository the response names,
 * run from a checkout of lightsite/journeys (VENTURE #942).
 */
typedef struct {
	const gchar *name;
	const gchar *forge;	/* NULL is forgejo */
	const gchar *user;	/* GITCTL_USER, or NULL */
	const gchar *reply;
	const gchar *args[12];
	const gchar *requests;	/* exactly what the server must see */
	const gchar *err_part;
	gint status;
} RepoCreateCase;

#define MIRROR_TO "--mirror-to=https://127.0.0.1/dst/copy.git"

static const RepoCreateCase repo_create_cases[] = {
	{ "clone-response-owner", NULL, NULL,
	  "{\"full_name\":\"me/tools\",\"owner\":{\"login\":\"me\"}}",
	  { "repo", "create", "tools", "--clone", NULL },
	  "POST /api/v1/user/repos\n",
	  "Cloning https://git.fake.test/me/tools.git...", 0 },
	/* the response beats GITCTL_USER */
	{ "visibility-and-branch", NULL, "someone",
	  "{\"full_name\":\"me/tools\"}",
	  { "repo", "create", "tools", "--private", "--default-branch=trunk",
	    NULL },
	  "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/me/tools\n"
	  "PATCH /api/v1/repos/me/tools\n", "", 0 },
	{ "mirror", NULL, NULL,
	  "{\"full_name\":\"me/tools\"}",
	  { "repo", "create", "tools", "--default-branch=trunk", MIRROR_TO,
	    NULL },
	  "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/me/tools\n"
	  "POST /api/v1/orgs/dst/repos\n"
	  "POST /api/v1/repos/me/tools/push_mirrors\n", "", 0 },
	{ "login-only", NULL, NULL,
	  "{\"id\":1,\"owner\":{\"login\":\"me\"}}",
	  { "repo", "create", "tools", "--private", NULL },
	  "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/me/tools\n", "", 0 },
	/* the forge may change the name as well */
	{ "renamed", NULL, NULL,
	  "{\"full_name\":\"me/my-tools\"}",
	  { "repo", "create", "my tools", "--private", NULL },
	  "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/me/my-tools\n", "", 0 },
	{ "gitlab-nested", "gitlab", NULL,
	  "{\"path_with_namespace\":\"group/sub/tools\"}",
	  { "repo", "create", "tools", "--private", "--clone",
	    "--default-branch=trunk", MIRROR_TO, NULL },
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/tools\n"
	  "PUT /api/v1/projects/group/sub/tools\n"
	  "GET /api/v1/namespaces/dst\n"
	  "PUT /api/v1/projects/dst/copy\n"
	  "POST /api/v1/projects/group/sub/tools/remote_mirrors\n",
	  "Cloning https://git.fake.test/group/sub/tools.git...", 0 },
	{ "gitlab-namespace-only", "gitlab", NULL,
	  "{\"namespace\":{\"full_path\":\"group/sub\"}}",
	  { "repo", "create", "tools", "--private", NULL },
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/tools\n", "", 0 },

	/* an owner on the command line is the one the request uses */
	{ "owner-argument", NULL, NULL,
	  "{\"full_name\":\"acme/tools\"}",
	  { "repo", "create", "acme/tools", "--private", NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "PATCH /api/v1/repos/acme/tools\n", "", 0 },
	{ "owner-R", NULL, NULL,
	  "{\"full_name\":\"acme/tools\"}",
	  { "-R", "acme/tools", "repo", "create", "tools", "--private", NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "PATCH /api/v1/repos/acme/tools\n", "", 0 },
	{ "owner-is-user", NULL, "me",
	  "{\"full_name\":\"me/tools\"}",
	  { "repo", "create", "me/tools", "--private", NULL },
	  "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/me/tools\n", "", 0 },
	{ "owner-argument-no-response-owner", NULL, NULL, "{\"id\":1}",
	  { "repo", "create", "acme/tools", "--private", NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "PATCH /api/v1/repos/acme/tools\n", "", 0 },
	{ "owner-differs", NULL, "acme",
	  "{\"full_name\":\"me/tools\"}",
	  { "repo", "create", "acme/tools", "--private", "--clone", NULL },
	  "POST /api/v1/user/repos\n",
	  "WAS created, but as 'me/tools' and not under 'acme'. "
	  "Not done: visibility, clone", 1 },

	/* no owner: nothing is guessed, not even from GITCTL_USER */
	{ "no-owner", NULL, "someone", "{\"id\":1}",
	  { "repo", "create", "tools", "--private", "--clone",
	    "--default-branch=trunk", MIRROR_TO, NULL },
	  "POST /api/v1/user/repos\n",
	  "repository 'tools' WAS created, but the response does not say "
	  "under which owner. Not done: default branch, visibility, push "
	  "mirrors, clone", 1 },
	{ "not-json", NULL, NULL, "<html>",
	  { "repo", "create", "tools", "--clone", NULL },
	  "POST /api/v1/user/repos\n", "WAS created", 1 },
	/* with nothing left to do the owner does not matter */
	{ "no-owner-plain", NULL, NULL, "{\"id\":1}",
	  { "repo", "create", "tools", NULL },
	  "POST /api/v1/user/repos\n", "", 0 }
};

static void
repo_create_setup(Fixture *fx, gconstpointer data)
{
	const RepoCreateCase *c = data;

	fixture_setup(fx, c->forge);
	fx->create_reply = c->reply;
}

static void
test_repo_create_steps(Fixture *fx, gconstpointer data)
{
	const RepoCreateCase *c = data;

	if (c->user != NULL)
		g_setenv("GITCTL_USER", c->user, TRUE);
	run_gitctl_without_token(fx, c->args);
	g_unsetenv("GITCTL_USER");

	g_assert_cmpstr(fx->requests->str, ==, c->requests);
	g_assert_nonnull(strstr(fx->err, c->err_part));
	g_assert_cmpint(fx->status, ==, c->status);
	g_assert_null(strstr(fx->err, "lightsite"));
	if (c->status != 0)
		g_assert_null(strstr(fx->err, "Cloning"));
}

/* the clone is me/tools, and its HEAD the default branch asked for */
static void
test_repo_create_clones_created(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *forge = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *head_text = NULL;
	const gchar *args[] = {
		"repo", "create", "tools", "--clone",
		"--default-branch=trunk", NULL
	};

	fx->create_reply = "{\"full_name\":\"me/tools\"}";
	forge = make_forge_repo(fx, "me/tools.git");
	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	head = g_build_filename(fx->git_dir, "tools", ".git", "HEAD", NULL);
	g_assert_true(g_file_get_contents(head, &head_text, NULL, NULL));
	g_assert_cmpstr(head_text, ==, "ref: refs/heads/trunk\n");
}

/*
 * A failed clone into a directory of the checkout that already exists
 * must not move a HEAD: git -C there means the checkout itself.
 */
static void
test_repo_create_failed_clone_keeps_head(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *head = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	const gchar *args[] = {
		"repo", "create", "tools", "--clone",
		"--default-branch=trunk", NULL
	};

	fx->create_reply = "{\"full_name\":\"me/tools\"}";
	dir = g_build_filename(fx->git_dir, "tools", NULL);
	file = g_build_filename(dir, "file", NULL);
	head = g_build_filename(fx->git_dir, ".git", "HEAD", NULL);
	g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
	g_assert_true(g_file_set_contents(file, "x", -1, NULL));
	g_assert_true(g_file_get_contents(head, &before, NULL, NULL));

	run_gitctl_without_token(fx, args);

	g_assert_nonnull(strstr(fx->err, "warning: clone failed"));
	g_assert_true(g_file_get_contents(head, &after, NULL, NULL));
	g_assert_cmpstr(after, ==, before);
}

/* a dry run shows the request's owner, GITCTL_USER or a placeholder */
typedef struct {
	const gchar *name;
	const gchar *user;
	const gchar *arg;
	const gchar *slug;
} RepoCreateDryCase;

static const RepoCreateDryCase repo_create_dry_cases[] = {
	{ "request-owner", "me", "acme/tools", "acme/tools" },
	{ "user", "me", "tools", "me/tools" },
	{ "placeholder", NULL, "tools", "OWNER/tools" }
};

static void
test_repo_create_dry_run(Fixture *fx, gconstpointer data)
{
	const RepoCreateDryCase *c = data;
	g_autofree gchar *clone = NULL;
	g_autofree gchar *mirror = NULL;
	g_autofree gchar *patch = NULL;
	const gchar *args[] = {
		"-n", "repo", "create", NULL, "--clone", "--private",
		MIRROR_TO, NULL
	};

	args[3] = c->arg;
	if (c->user != NULL)
		g_setenv("GITCTL_USER", c->user, TRUE);
	run_gitctl_without_token(fx, args);
	g_unsetenv("GITCTL_USER");

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->requests->str, ==, "");
	clone = g_strdup_printf("'https://git.fake.test/%s.git'", c->slug);
	g_assert_nonnull(strstr(fx->out, clone));
	mirror = g_strdup_printf("/repos/%s/push_mirrors\n", c->slug);
	g_assert_nonnull(strstr(fx->err, mirror));
	patch = g_strdup_printf("/repos/%s\n", c->slug);
	g_assert_nonnull(strstr(fx->err, patch));
	g_assert_null(strstr(fx->err, "lightsite"));
	g_assert_cmpint(strstr(fx->err, "note: OWNER stands for") != NULL,
		==, c->user == NULL);
}

/* ── creating in another namespace (VENTURE #945, #946) ──────────────── */

/*
 * One gitctl run against the fake forge.  The server must see exactly
 * @requests; @logged are parts of its log ("METHOD path body"), and
 * @err the parts of stderr, both ending at the first NULL.  The server
 * decodes paths, so %2F is checked in the URL that --verbose prints.
 */
typedef struct {
	const gchar *name;
	const gchar *forge;		/* NULL is forgejo */
	const gchar *user;		/* GITCTL_USER, or NULL */
	const gchar *create_reply;
	const gchar *namespace_reply;	/* NULL: no such namespace */
	const gchar *refuse;		/* path suffix the forge refuses */
	const gchar *args[14];
	const gchar *requests;
	const gchar *logged[4];
	const gchar *err[4];
	gint status;
} NamespaceCase;

#define GROUP_SUB "{\"id\":42,\"full_path\":\"group/sub\"}"
#define MIRROR_TO_GROUP "--mirror-to=https://127.0.0.1/group/sub/copy.git"

static const NamespaceCase gitlab_create_cases[] = {
	{ "nested-group", "gitlab", NULL,
	  "{\"path_with_namespace\":\"group/sub/tools\"}", GROUP_SUB, NULL,
	  { "--verbose", "repo", "create", "group/sub/tools", "--private", NULL },
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/tools\n",
	  { "POST /api/v1/projects {\"name\":\"tools\",\"namespace_id\":42,"
	    "\"visibility\":\"private\"}\n", NULL },
	  { "/api/v1/namespaces/group%2Fsub\n", NULL }, 0 },
	{ "unknown-group", "gitlab", NULL,
	  "{\"path_with_namespace\":\"nogroup/tools\"}", NULL, NULL,
	  { "repo", "create", "nogroup/tools", "--clone", NULL },
	  "GET /api/v1/namespaces/nogroup\n", { NULL },
	  { "error: could not look up the GitLab namespace 'nogroup'",
	    NULL }, 1 },
	{ "no-id", "gitlab", NULL,
	  "{\"path_with_namespace\":\"group/tools\"}",
	  "{\"full_path\":\"group\"}", NULL,
	  { "repo", "create", "group/tools", NULL },
	  "GET /api/v1/namespaces/group\n", { NULL },
	  { "the namespace 'group' has no usable id", NULL }, 1 },
	{ "id-not-a-number", "gitlab", NULL,
	  "{\"path_with_namespace\":\"group/tools\"}",
	  "{\"id\":\"42\",\"full_path\":\"group\"}", NULL,
	  { "repo", "create", "group/tools", NULL },
	  "GET /api/v1/namespaces/group\n", { NULL },
	  { "the namespace 'group' has no usable id", NULL }, 1 },
	{ "not-json", "gitlab", NULL,
	  "{\"path_with_namespace\":\"group/tools\"}", "<html>", NULL,
	  { "repo", "create", "group/tools", NULL },
	  "GET /api/v1/namespaces/group\n", { NULL },
	  { "the namespace 'group' has no usable id", NULL }, 1 },
	/* GitLab takes a path of digits for an id */
	{ "digits-are-an-id", "gitlab", NULL,
	  "{\"path_with_namespace\":\"other/tools\"}",
	  "{\"id\":123,\"full_path\":\"other\"}", NULL,
	  { "repo", "create", "123/tools", NULL },
	  "GET /api/v1/namespaces/123\n", { NULL },
	  { "answered with the namespace 'other' for '123'", NULL }, 1 },
	{ "no-owner", "gitlab", NULL,
	  "{\"path_with_namespace\":\"me/tools\"}", NULL, NULL,
	  { "repo", "create", "tools", NULL },
	  "POST /api/v1/projects\n",
	  { "POST /api/v1/projects {\"name\":\"tools\"}\n", NULL },
	  { NULL }, 0 },
	{ "owner-is-user", "gitlab", "me",
	  "{\"path_with_namespace\":\"me/tools\"}", NULL, NULL,
	  { "repo", "create", "me/tools", NULL },
	  "POST /api/v1/projects\n",
	  { "POST /api/v1/projects {\"name\":\"tools\"}\n", NULL },
	  { NULL }, 0 },
	{ "mirror-to", "gitlab", NULL,
	  "{\"path_with_namespace\":\"me/tools\"}", GROUP_SUB, NULL,
	  { "repo", "create", "tools", MIRROR_TO_GROUP, NULL },
	  "POST /api/v1/projects\n"
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects\n"
	  "POST /api/v1/projects/me/tools/remote_mirrors\n",
	  { "POST /api/v1/projects {\"name\":\"copy\","
	    "\"namespace_id\":42}\n", NULL },
	  { NULL }, 0 },
	/* only a warning: the repository may exist already */
	{ "mirror-to-unknown-group", "gitlab", NULL,
	  "{\"path_with_namespace\":\"me/tools\"}", NULL, NULL,
	  { "repo", "create", "tools", MIRROR_TO_GROUP, NULL },
	  "POST /api/v1/projects\n"
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects/me/tools/remote_mirrors\n", { NULL },
	  { "warning: repo creation on gitlab failed: could not look up the "
	    "GitLab namespace 'group/sub'", NULL }, 0 },
	{ "dry-run", "gitlab", NULL, NULL, NULL, NULL,
	  { "-n", "--verbose", "repo", "create", "group/sub/tools", NULL },
	  "", { NULL },
	  { "/api/v1/namespaces/group%2Fsub\n",
	    "sends namespace_id NAMESPACE_ID, which stands for the id of "
	    "'group/sub'",
	    "/api/v1/projects\n", NULL }, 0 }
};

#define SRC_URL "https://git.fake.test/src/tools"

/* with every step after the create: visibility, back and to */
#define MIGRATE_ALL(forge) \
	"--verbose", "repo", "migrate", SRC_URL, "--to=" forge, "--private", \
	"--mirror-back", "--mirror-to=https://127.0.0.1/dst/copy.git"

static const NamespaceCase repo_migrate_cases[] = {
	{ "owner", NULL, NULL, "{\"full_name\":\"acme/tools\"}", NULL, NULL,
	  { MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "PATCH /api/v1/repos/acme/tools\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n"
	  "POST /api/v1/orgs/dst/repos\n"
	  "PATCH /api/v1/repos/dst/copy\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n",
	  /* the mirror back is still the source's URL and user */
	  { "push_mirrors {\"remote_address\":\"" SRC_URL "\","
	    "\"remote_username\":\"src\",", NULL },
	  { NULL }, 0 },
	{ "source-owner", NULL, NULL, "{\"full_name\":\"src/tools\"}",
	  NULL, NULL,
	  { MIGRATE_ALL("forgejo"), NULL },
	  "POST /api/v1/orgs/src/repos\n"
	  "PATCH /api/v1/repos/src/tools\n"
	  "POST /api/v1/repos/src/tools/push_mirrors\n"
	  "POST /api/v1/orgs/dst/repos\n"
	  "PATCH /api/v1/repos/dst/copy\n"
	  "POST /api/v1/repos/src/tools/push_mirrors\n", { NULL },
	  { NULL }, 0 },
	{ "owner-is-user", NULL, "me", "{\"full_name\":\"me/tools\"}",
	  NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=forgejo", "--owner=me",
	    "--private", "--mirror-back", NULL },
	  "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/me/tools\n"
	  "POST /api/v1/repos/me/tools/push_mirrors\n", { NULL },
	  { NULL }, 0 },
	{ "source-owner-is-user", NULL, "src",
	  "{\"full_name\":\"src/tools\"}", NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=forgejo", "--private", NULL },
	  "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/src/tools\n", { NULL },
	  { NULL }, 0 },
	/* the forge may change the name */
	{ "renamed", NULL, NULL, "{\"full_name\":\"acme/my-tools\"}",
	  NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=forgejo", "--owner=acme",
	    "--name=my tools", "--private", NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "PATCH /api/v1/repos/acme/my-tools\n", { NULL },
	  { NULL }, 0 },
	{ "response-other-owner", NULL, "acme",
	  "{\"full_name\":\"me/tools\"}", NULL, NULL,
	  { MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "POST /api/v1/user/repos\n", { NULL },
	  { "WAS created, but as 'me/tools' and not under 'acme'. Not done: "
	    "visibility, mirror back, push mirrors, clone and push", NULL },
	  1 },
	{ "response-no-owner", NULL, "me", "{\"id\":1}", NULL, NULL,
	  { MIGRATE_ALL("forgejo"), "--owner=me", NULL },
	  "POST /api/v1/user/repos\n", { NULL },
	  { "repository 'tools' WAS created, but the response does not say "
	    "under which owner. Not done: visibility, ", NULL }, 1 },
	/* the request itself was addressed to acme */
	{ "response-no-owner-organization", NULL, NULL, "{\"id\":1}",
	  NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=forgejo", "--owner=acme",
	    "--private", NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "PATCH /api/v1/repos/acme/tools\n", { NULL },
	  { NULL }, 0 },
	{ "create-refused", NULL, NULL, NULL, NULL, NULL,
	  { MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "POST /api/v1/orgs/acme/repos\n", { NULL },
	  { "error: ", "note: 'acme' was taken as an organization or group. "
	    "For your own account set GITCTL_USER to it", NULL }, 1 },
	{ "mirror-back-refused", NULL, NULL,
	  "{\"full_name\":\"acme/tools\"}", NULL, "/push_mirrors",
	  { "--verbose", "repo", "migrate", SRC_URL, "--to=forgejo",
	    "--owner=acme", "--mirror-back", NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n", { NULL },
	  { "warning: push mirror setup failed for " SRC_URL
	    ": {\"message\":\"refused by the test\"}", NULL }, 0 },
	{ "gitlab-owner", "gitlab", NULL,
	  "{\"path_with_namespace\":\"group/sub/tools\"}", GROUP_SUB, NULL,
	  { "--verbose", "repo", "migrate", SRC_URL, "--to=gitlab",
	    "--owner=group/sub", "--private", "--mirror-back",
	    MIRROR_TO_GROUP, NULL },
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/tools\n"
	  "POST /api/v1/projects/group/sub/tools/remote_mirrors\n"
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/copy\n"
	  "POST /api/v1/projects/group/sub/tools/remote_mirrors\n",
	  { "POST /api/v1/projects {\"name\":\"tools\",\"namespace_id\":42,",
	    "POST /api/v1/projects {\"name\":\"copy\",\"namespace_id\":42,",
	    "remote_mirrors {\"url\":\"" SRC_URL "\",", NULL },
	  { NULL }, 0 },
	{ "gitlab-source-owner", "gitlab", NULL,
	  "{\"path_with_namespace\":\"src/tools\"}",
	  "{\"id\":7,\"full_path\":\"src\"}", NULL,
	  { "repo", "migrate", SRC_URL, "--to=gitlab", "--private",
	    "--mirror-back", NULL },
	  "GET /api/v1/namespaces/src\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/src/tools\n"
	  "POST /api/v1/projects/src/tools/remote_mirrors\n",
	  { "\"namespace_id\":7,", NULL }, { NULL }, 0 },
	{ "gitlab-unknown-group", "gitlab", NULL,
	  "{\"path_with_namespace\":\"nogroup/tools\"}", NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=gitlab", "--owner=nogroup",
	    "--private", "--mirror-back", NULL },
	  "GET /api/v1/namespaces/nogroup\n", { NULL },
	  { "error: could not look up the GitLab namespace 'nogroup'",
	    NULL }, 1 },
	{ "dry-run", NULL, NULL, NULL, NULL, NULL,
	  { "-n", MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "", { NULL },
	  { "/orgs/acme/repos\n", "/repos/acme/tools\n",
	    "/repos/acme/tools/push_mirrors\n", NULL }, 0 }
};

static void
namespace_setup(Fixture *fx, gconstpointer data)
{
	const NamespaceCase *c = data;

	fixture_setup(fx, c->forge);
	fx->create_reply = c->create_reply;
	fx->namespace_reply = c->namespace_reply;
	fx->refuse = c->refuse;
}

static void
test_namespace_case(Fixture *fx, gconstpointer data)
{
	const NamespaceCase *c = data;
	guint i;

	if (c->user != NULL)
		g_setenv("GITCTL_USER", c->user, TRUE);
	run_gitctl_without_token(fx, c->args);
	g_unsetenv("GITCTL_USER");

	g_assert_cmpstr(fx->requests->str, ==, c->requests);
	for (i = 0; c->logged[i] != NULL; i++) {
		if (strstr(fx->log->str, c->logged[i]) == NULL)
			g_error("not in the log: %s\n%s", c->logged[i],
				fx->log->str);
	}
	for (i = 0; c->err[i] != NULL; i++) {
		if (strstr(fx->err, c->err[i]) == NULL)
			g_error("not in stderr: %s\n%s", c->err[i], fx->err);
	}
	g_assert_cmpint(fx->status, ==, c->status);
	g_assert_null(strstr(fx->err, "lightsite"));

	/* neither a refused request nor a dry run configures anything */
	if (c->refuse != NULL || c->requests[0] == '\0')
		g_assert_null(strstr(fx->err, "configured"));
}

static void
add_namespace_tests(
	const gchar         *prefix,
	const NamespaceCase *cases,
	gsize                n_cases
){
	gsize i;

	for (i = 0; i < n_cases; i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat(prefix, cases[i].name, NULL);
		g_test_add(path, Fixture, &cases[i], namespace_setup,
			test_namespace_case, fixture_teardown);
	}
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
	for (i = 0; i < G_N_ELEMENTS(repo_browse_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-browse/", repo_browse_cases[i].name, NULL);
		g_test_add(path, Fixture, &repo_browse_cases[i],
			fixture_setup_forgejo, test_repo_browse_url, fixture_teardown);
	}
	for (i = 0; i < G_N_ELEMENTS(pr_checkout_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/pr-checkout/", pr_checkout_cases[i].name, NULL);
		g_test_add(path, Fixture, &pr_checkout_cases[i],
			pr_checkout_setup, test_pr_checkout_source, fixture_teardown);
	}
	for (i = 0; i < G_N_ELEMENTS(repo_create_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-create/", repo_create_cases[i].name, NULL);
		g_test_add(path, Fixture, &repo_create_cases[i],
			repo_create_setup, test_repo_create_steps, fixture_teardown);
	}
	for (i = 0; i < G_N_ELEMENTS(repo_create_dry_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-create-dry/", repo_create_dry_cases[i].name, NULL);
		g_test_add(path, Fixture, &repo_create_dry_cases[i],
			fixture_setup_forgejo, test_repo_create_dry_run, fixture_teardown);
	}
	g_test_add("/cli/pr-checkout/other-repo-fetches", Fixture, NULL,
		fixture_setup, test_pr_checkout_other_repo_fetches,
		fixture_teardown);
	g_test_add("/cli/pr-checkout/keeps-existing-branch", Fixture, NULL,
		fixture_setup, test_pr_checkout_keeps_existing_branch,
		fixture_teardown);
	g_test_add("/cli/repo-create/clones-created", Fixture, NULL,
		fixture_setup, test_repo_create_clones_created,
		fixture_teardown);
	g_test_add("/cli/repo-create/failed-clone-keeps-head", Fixture, NULL,
		fixture_setup, test_repo_create_failed_clone_keeps_head,
		fixture_teardown);
	g_test_add("/cli/repo-refusal/env-repo-url", Fixture, NULL,
		fixture_setup, test_env_repo_url_refused,
		fixture_teardown);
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

	/* tests that need it set it for one run */
	g_unsetenv("GITCTL_USER");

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
	add_namespace_tests("/cli/gitlab-create/", gitlab_create_cases,
		G_N_ELEMENTS(gitlab_create_cases));
	add_namespace_tests("/cli/repo-migrate/", repo_migrate_cases,
		G_N_ELEMENTS(repo_migrate_cases));

	return g_test_run();
}
