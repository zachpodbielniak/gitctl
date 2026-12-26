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
#include <locale.h>
#include <signal.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>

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
	gchar *seen_host;		/* Host header, 127.0.0.1:PORT */
	gchar *seen_raw_path;		/* path as sent, still encoded */
	gchar *seen_gitlab_token;	/* PRIVATE-TOKEN header */
	guint list_ports[3];		/* the servers of the repo list tests */
	GString *requests;		/* every "METHOD path", one a line */
	const gchar *create_reply;	/* body answering a repo create */
	guint n_created;		/* how often it was given */
	const gchar *env_repo;		/* GITCTL_REPO, or NULL */
	GString *log;			/* "METHOD path body", one a line */
	const gchar *namespace_reply;	/* GitLab namespace, NULL is a 404 */
	const gchar *refuse;		/* path suffix answered with a 403 */
	guint refuse_status;		/* or with this one */
	const gchar *refuse_body;	/* the answer then, or NULL */
	GString *raw;			/* all requests: line, headers, body */
	const gchar * const *env;	/* "NAME=value" for gitctl, or NULL */
	const gchar *locale;		/* LC_ALL, or NULL for C.UTF-8 */
	guint limit;			/* seconds gitctl may take, 0 is any */
	gconstpointer redirect;		/* the RedirectRun of a redirect test */
	gconstpointer visibility;	/* the VisCase of a visibility test */
	gchar *out;
	gchar *err;
	gint status;
	GSubprocess *proc;		/* gitctl, while it runs */
	gint         signal;		/* that may end it, or 0 */
} Fixture;

static void
append_header(const char *name, const char *value, gpointer user_data)
{
	g_string_append_printf(user_data, "%s: %s\n", name, value);
}

static void
handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *raw_path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *fx = user_data;
	SoupMessageBody *request_body;
	const gchar *method;
	const gchar *body;
	g_autofree gchar *path = NULL;
	guint status;

	/* the server hands over the path as sent; most tests want it decoded */
	path = g_uri_unescape_string(raw_path, NULL);
	g_assert_nonnull(path);

	g_free(fx->seen_path);
	fx->seen_path = g_strdup(path);
	g_free(fx->seen_auth);
	fx->seen_auth = g_strdup(soup_message_headers_get_one(
		soup_server_message_get_request_headers(msg),
		"Authorization"));

	/* which server was asked, and with which GitLab token */
	g_free(fx->seen_host);
	fx->seen_host = g_strdup(soup_message_headers_get_one(
		soup_server_message_get_request_headers(msg), "Host"));
	g_free(fx->seen_gitlab_token);
	fx->seen_gitlab_token = g_strdup(soup_message_headers_get_one(
		soup_server_message_get_request_headers(msg),
		"PRIVATE-TOKEN"));
	g_free(fx->seen_raw_path);
	fx->seen_raw_path = g_strdup(raw_path);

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
	{
		g_autofree gchar *uri = NULL;

		uri = g_uri_to_string(soup_server_message_get_uri(msg));
		g_string_append_printf(fx->raw, "%s %s\n", method, uri);
		soup_message_headers_foreach(
			soup_server_message_get_request_headers(msg),
			append_header, fx->raw);
		g_string_append_printf(fx->raw, "%s\n", fx->seen_body);
	}

	status = SOUP_STATUS_OK;
	if (fx->refuse != NULL && g_str_has_suffix(path, fx->refuse)) {
		status = fx->refuse_status != 0 ? fx->refuse_status
			: SOUP_STATUS_FORBIDDEN;
		body = fx->refuse_body != NULL ? fx->refuse_body
			: "{\"message\":\"refused by the test\"}";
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
	            g_strcmp0(path, "/api/v1/repos/migrate") == 0 ||
	            g_strcmp0(path, "/api/v1/orgs/acme/repos") == 0 ||
	            g_strcmp0(path, "/api/v1/orgs/src/repos") == 0 ||
	            (fx->n_created > 0 &&
	             g_str_has_suffix(path, "/api/v1/orgs/dst/repos")) ||
	            g_strcmp0(path, "/api/v1/projects") == 0)) {
		status = SOUP_STATUS_CREATED;
		/* what is created next, for a mirror, is another repository */
		body = fx->n_created++ > 0 ? "{}" : fx->create_reply;
	} else if (fx->create_reply != NULL &&
	           (g_strcmp0(method, "PATCH") == 0 ||
	            g_strcmp0(method, "PUT") == 0)) {
		/* the forge does what it is asked, and says so */
		body = "{\"private\":true,\"visibility\":\"private\"}";
	} else if (fx->create_reply != NULL && strstr(path, "tools") != NULL) {
		/* whatever is done next to the created repository */
		body = "{}";
	} else if (g_strcmp0(method, "GET") == 0 &&
	           (strstr(path, "/api/v1/users/") != NULL ||
	            g_strcmp0(path, "/api/v1/user/repos") == 0 ||
	            g_str_has_prefix(path, "/api/v4/groups/"))) {
		/* repo list */
		body = "[]";
	} else if (g_strcmp0(method, "GET") == 0 &&
	           (g_str_has_suffix(path, "/tools") ||
	            g_str_has_suffix(path, "/copy"))) {
		/* a new repository, and the one it is mirrored to */
		body = "{\"private\":true,\"visibility\":\"private\"}";
	} else if (g_str_has_suffix(path, "/api/v1/version")) {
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

	/* only a 201 says that a repository is new */
	if (status == SOUP_STATUS_OK && g_strcmp0(method, "POST") == 0 &&
	    (g_str_has_suffix(path, "/repos") ||
	     g_str_has_suffix(path, "/projects")))
		status = SOUP_STATUS_CREATED;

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
	fx->raw = g_string_new(NULL);

	fx->server = soup_server_new("raw-paths", TRUE, NULL);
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
		"      - { host: 127.0.0.1,\n"
		"          api_url: \"http://127.0.0.1:%u/api/v1\" }\n"
		"    default_host: git.fake.test\n"
		"    ssh_host: fake-ssh-alias\n"
		"    api_url: http://127.0.0.1:%u/api/v1\n",
		forge_key, g_uri_get_port(uris->data),
		g_uri_get_port(uris->data));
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
fixture_setup_gitlab(Fixture *fx, gconstpointer data)
{
	fixture_setup(fx, "gitlab");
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
	g_free(fx->seen_host);
	g_free(fx->seen_raw_path);
	g_free(fx->seen_gitlab_token);
	g_string_free(fx->requests, TRUE);
	g_string_free(fx->log, TRUE);
	g_string_free(fx->raw, TRUE);
	g_free(fx->out);
	g_free(fx->err);
}

static void
on_communicated(GObject *source, GAsyncResult *res, gpointer user_data)
{
	GAsyncResult **out = user_data;

	*out = g_object_ref(res);
}

/* Ends a run that takes too long. */
static gboolean
on_limit(gpointer user_data)
{
	g_subprocess_force_exit(G_SUBPROCESS(user_data));
	return G_SOURCE_REMOVE;
}

static void
run_gitctl_without_token(Fixture *fx, const gchar * const *args)
{
	guint limit_id;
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
		"GITCTL_GITLAB_TOKEN", "GITLAB_TOKEN", "GLAB_TOKEN",
		"GITCTL_GITEA_TOKEN", "GITCTL_HOST_GITHUB",
		"GITCTL_HOST_GITLAB", "GITCTL_HOST_FORGEJO",
		"GITCTL_HOST_GITEA", "GITCTL_CONFIG", "GITCTL_FORGE", "GITCTL_REMOTE",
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
	for (a = fx->env; a != NULL && *a != NULL; a++) {
		g_auto(GStrv) pair = NULL;

		pair = g_strsplit(*a, "=", 2);
		g_subprocess_launcher_setenv(launcher, pair[0], pair[1], TRUE);
	}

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
	g_subprocess_launcher_setenv(launcher, "LC_ALL",
		fx->locale != NULL ? fx->locale : "C.UTF-8", TRUE);

	proc = g_subprocess_launcher_spawnv(
		launcher, (const gchar * const *)argv->pdata, &err);
	g_assert_no_error(err);
	fx->proc = proc;

	limit_id = fx->limit != 0
		? g_timeout_add_seconds_full(G_PRIORITY_HIGH, fx->limit,
			on_limit, g_object_ref(proc), g_object_unref) : 0;
	g_subprocess_communicate_utf8_async(
		proc, NULL, NULL, on_communicated, &res);
	while (res == NULL)
		g_main_context_iteration(NULL, TRUE);
	if (g_subprocess_get_if_exited(proc) && limit_id != 0)
		g_source_remove(limit_id);

	g_assert_true(g_subprocess_communicate_utf8_finish(
		proc, res, &fx->out, &fx->err, &err));
	g_assert_no_error(err);
	fx->proc = NULL;
	if (fx->signal != 0 && g_subprocess_get_if_signaled(proc) &&
	    g_subprocess_get_term_sig(proc) == fx->signal) {
		fx->status = 128 + fx->signal;
		return;
	}
	/* a crash is not an exit status, whatever the test expects */
	if (!g_subprocess_get_if_exited(proc))
		g_error("gitctl was killed by signal %d:\n%s",
			g_subprocess_get_term_sig(proc), fx->err);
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

/* no password from an argument, and nothing a terminal would obey */
static void
assert_output_is_clean(Fixture *fx)
{
	const gchar *texts[2];
	const gchar *p;
	guint i;

	texts[0] = fx->out;
	texts[1] = fx->err;
	for (i = 0; i < G_N_ELEMENTS(texts); i++) {
		g_assert_null(strstr(texts[i], "SECRET"));
		for (p = texts[i]; *p != '\0'; p++)
			g_assert_true(*p == '\n' || *p == '\t' ||
				!g_ascii_iscntrl(*p));
	}
}

static void
test_repo_verb_refusal(Fixture *fx, gconstpointer data)
{
	const RepoRefusalCase *c = data;

	run_gitctl_without_token(fx, c->args);

	g_assert_cmpint(fx->status, ==, 1);
	g_assert_null(fx->seen_method);
	g_assert_null(fx->seen_path);
	g_assert_nonnull(strstr(fx->err, c->err_part));
	assert_output_is_clean(fx);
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
	/* hostnames have no case: this is still the ssh_host */
	{ "same-repo-host-case", NULL,
	  "git@Fake-SSH-Alias:lightsite/journeys.git",
	  { "-n", "-R", "lightsite/journeys", "pr", "checkout", "5", NULL },
	  "'origin' 'pull/5/head:pr-5'" },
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
	/* --forge says that another server is meant */
	{ "forge-other-host", NULL, "https://github.com/x/y.git",
	  { "-n", "-f", "forgejo", "pr", "checkout", "5", NULL },
	  "'https://git.fake.test/x/y.git' 'pull/5/head:pr-5'" },
	{ "forge-same-host", NULL, ALIAS_REMOTE,
	  { "-n", "-f", "forgejo", "pr", "checkout", "5", NULL },
	  "'origin' 'pull/5/head:pr-5'" },
	{ "forge-unlisted-host", NULL, "ssh://git@own.fake.test:2222/x/y.git",
	  { "-n", "-f", "forgejo", "pr", "checkout", "5", NULL },
	  "'origin' 'pull/5/head:pr-5'" },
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
	  "Cloning https://git.fake.test/me/tools.git...", 1 },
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
	  "GET /api/v1/repos/me/tools\n"
	  "POST /api/v1/orgs/dst/repos\n"
	  "PATCH /api/v1/repos/dst/copy\n"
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
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/dst/copy\n"
	  "POST /api/v1/projects/group/sub/tools/remote_mirrors\n",
	  "Cloning https://git.fake.test/group/sub/tools.git...", 1 },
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
	  "POST /api/v1/user/repos\n", "the answer is not JSON", 1 },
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
	if (strstr(c->requests, "/namespaces/dst\n") != NULL)
		fx->namespace_reply = "{\"id\":5,\"full_path\":\"dst\"}";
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
	if (c->status != 0 && !g_str_has_prefix(c->err_part, "Cloning"))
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

	g_assert_nonnull(strstr(fx->err, "error: clone failed"));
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
	    "\"path\":\"tools\",\"visibility\":\"private\"}\n", NULL },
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
	  { "POST /api/v1/projects {\"name\":\"tools\",\"path\":\"tools\"}\n", NULL },
	  { NULL }, 0 },
	{ "owner-is-user", "gitlab", "me",
	  "{\"path_with_namespace\":\"me/tools\"}", NULL, NULL,
	  { "repo", "create", "me/tools", NULL },
	  "POST /api/v1/projects\n",
	  { "POST /api/v1/projects {\"name\":\"tools\",\"path\":\"tools\"}\n", NULL },
	  { NULL }, 0 },
	{ "mirror-to", "gitlab", NULL,
	  "{\"path_with_namespace\":\"me/tools\"}", GROUP_SUB, NULL,
	  { "repo", "create", "tools", MIRROR_TO_GROUP, NULL },
	  "POST /api/v1/projects\n"
	  "GET /api/v1/projects/me/tools\n"
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/copy\n"
	  "POST /api/v1/projects/me/tools/remote_mirrors\n",
	  { "POST /api/v1/projects {\"name\":\"copy\","
	    "\"namespace_id\":42,\"path\":\"copy\",\"visibility\":\"private\"}\n",
	    NULL },
	  { NULL }, 0 },
	/* it may be there already, and have code */
	{ "mirror-to-unknown-group", "gitlab", NULL,
	  "{\"path_with_namespace\":\"me/tools\"}", NULL, NULL,
	  { "repo", "create", "tools", MIRROR_TO_GROUP, NULL },
	  "POST /api/v1/projects\n"
	  "GET /api/v1/projects/me/tools\n"
	  "GET /api/v1/namespaces/group/sub\n", { NULL },
	  { "warning: repo creation on gitlab failed: could not look up the "
	    "GitLab namespace 'group/sub'", "was not created now", NULL }, 1 },
	{ "dry-run", "gitlab", NULL, NULL, NULL, NULL,
	  { "-n", "--verbose", "repo", "create", "group/sub/tools", NULL },
	  "", { NULL },
	  { "/api/v1/namespaces/group%2Fsub\n",
	    "sends namespace_id NAMESPACE_ID, which stands for the id of "
	    "'group/sub'",
	    "/api/v1/projects\n", NULL }, 0 }
};

/* the owner of a mirror's destination (VENTURE #969) */
#define DST_URL "https://127.0.0.1/dst/copy.git"
#define ADD_MIRROR { "-R", "acme/tools", "mirror", "add", "--private", "--url", DST_URL, NULL }
#define TO_DST "POST /api/v1/repos/acme/tools/push_mirrors\n"

static const NamespaceCase mirror_owner_cases[] = {
	{ "user", NULL, "dst", "{\"full_name\":\"dst/copy\"}", NULL, NULL,
	  ADD_MIRROR, "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/dst/copy\n" TO_DST, { NULL }, { NULL }, 0 },
	/* another name on each forge */
	{ "one-of-several", NULL, "me, Dst", "{\"full_name\":\"dst/copy\"}",
	  NULL, NULL, ADD_MIRROR, "POST /api/v1/user/repos\n"
	  "PATCH /api/v1/repos/dst/copy\n" TO_DST, { NULL }, { NULL }, 0 },
	{ "organization", NULL, "me", "{\"full_name\":\"dst/copy\"}", NULL,
	  NULL, ADD_MIRROR, "POST /api/v1/orgs/dst/repos\n"
	  "GET /api/v1/repos/acme/tools\n"
	  "PATCH /api/v1/repos/dst/copy\n" TO_DST, { NULL },
	  { "note: 'dst' was taken as an organization. If it is your own "
	    "account, add it to GITCTL_USER.\n", NULL }, 0 },
	/* the token is another account's */
	{ "not-that-user", NULL, "dst", "{\"full_name\":\"bot/copy\"}",
	  NULL, NULL, ADD_MIRROR, "POST /api/v1/user/repos\n", { NULL },
	  { "error: GITCTL_USER has dst, but the token for 127.0.0.1 is of "
	    "another account", NULL }, 1 },
	{ "gitlab-user", "gitlab", "dst",
	  "{\"path_with_namespace\":\"dst/copy\"}",
	  "{\"id\":7,\"full_path\":\"dst\"}", NULL,
	  ADD_MIRROR, "GET /api/v1/namespaces/dst\nPOST /api/v1/projects\n"
	  "PUT /api/v1/projects/dst/copy\n"
	  "POST /api/v1/projects/acme/tools/remote_mirrors\n",
	  { NULL }, { NULL }, 0 }
};

#define SRC_URL "https://git.fake.test/src/tools"

/* with every step after the create: visibility, back and to */
#define MIGRATE_ALL(forge) \
	"--verbose", "repo", "migrate", SRC_URL, "--to=" forge, "--private", \
	"--mirror-back", "--mirror-to=https://127.0.0.1/dst/copy.git"

static const NamespaceCase repo_migrate_cases[] = {
	{ "owner", NULL, NULL, "{\"full_name\":\"acme/tools\"}", NULL, NULL,
	  { MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "POST /api/v1/repos/migrate\n"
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
	  "POST /api/v1/repos/migrate\n"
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
	  "POST /api/v1/repos/migrate\n"
	  "PATCH /api/v1/repos/me/tools\n"
	  "POST /api/v1/repos/me/tools/push_mirrors\n", { NULL },
	  { NULL }, 0 },
	{ "source-owner-is-user", NULL, "src",
	  "{\"full_name\":\"src/tools\"}", NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=forgejo", "--private", NULL },
	  "POST /api/v1/repos/migrate\n"
	  "PATCH /api/v1/repos/src/tools\n", { NULL },
	  { NULL }, 0 },
	/* the forge may change the name */
	{ "renamed", NULL, NULL, "{\"full_name\":\"acme/my-tools\"}",
	  NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=forgejo", "--owner=acme",
	    "--name=my tools", "--private", NULL },
	  "POST /api/v1/repos/migrate\n"
	  "PATCH /api/v1/repos/acme/my-tools\n", { NULL },
	  { NULL }, 0 },
	{ "response-other-owner", NULL, "acme",
	  "{\"full_name\":\"me/tools\"}", NULL, NULL,
	  { MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "POST /api/v1/repos/migrate\n", { NULL },
	  { "WAS created, but as 'me/tools' and not under 'acme'. Not done: "
	    "visibility, mirror back, push mirrors\n", NULL },
	  1 },
	/* the request always names the owner */
	{ "response-no-owner-organization", NULL, NULL, "{\"id\":1}",
	  NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=forgejo", "--owner=acme",
	    "--private", NULL },
	  "POST /api/v1/repos/migrate\n"
	  "PATCH /api/v1/repos/acme/tools\n", { NULL },
	  { NULL }, 0 },
	{ "create-refused", NULL, NULL, NULL, NULL, NULL,
	  { MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "POST /api/v1/repos/migrate\n", { NULL },
	  { "error: ", "note: 'acme/tools' was not migrated. The owner must "
	    "exist on git.fake.test", NULL }, 1 },
	{ "mirror-back-refused", NULL, NULL,
	  "{\"full_name\":\"acme/tools\"}", NULL, "/push_mirrors",
	  { "--verbose", "repo", "migrate", SRC_URL, "--to=forgejo",
	    "--owner=acme", "--mirror-back", NULL },
	  "GET /api/v1/repos/src/tools\n"
	  "POST /api/v1/repos/migrate\n"
	  "PATCH /api/v1/repos/acme/tools\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n", { NULL },
	  { "error: push mirror setup failed for " SRC_URL
	    ": {\"message\":\"refused by the test\"}", NULL }, 1 },
	/* everything the options say is sent (VENTURE #950) */
	{ "options", NULL, NULL,
	  "{\"full_name\":\"acme/tools\",\"private\":true}", NULL, NULL,
	  { "--verbose", "repo", "migrate", SRC_URL, "--to=forgejo",
	    "--owner=acme", "--private", "--mirror", "--service=gogs",
	    "--include=issues, prs", "--token=lightsite-src", NULL },
	  "POST /api/v1/repos/migrate\n",
	  { "{\"clone_addr\":\"" SRC_URL "\",\"repo_name\":\"tools\","
	    "\"repo_owner\":\"acme\",\"service\":\"gogs\","
	    "\"auth_token\":\"lightsite-src\",\"private\":true,"
	    "\"mirror\":true,\"lfs\":false,\"wiki\":false,"
	    "\"issues\":true,\"pull_requests\":true,"
	    "\"milestones\":false,\"labels\":false,\"releases\":false}",
	    NULL },
	  { "\"auth_token\":\"***\"", NULL }, 0 },
	/* a public source gives a public copy */
	{ "public-source", NULL, NULL,
	  "{\"full_name\":\"acme/thing\",\"private\":false}", NULL, NULL,
	  { "repo", "migrate", "https://git.fake.test/other/thing",
	    "--to=forgejo", "--owner=acme", NULL },
	  "GET /api/v1/repos/other/thing\n"
	  "POST /api/v1/repos/migrate\n",
	  { "\"private\":false,", NULL },
	  { "note: migrated to acme/thing on git.fake.test\n", NULL }, 0 },
	{ "ipv6-source", NULL, NULL,
	  "{\"full_name\":\"acme/x\",\"private\":true}", NULL, NULL,
	  { "repo", "migrate", "http://[::1]:8/o/x", "--to=forgejo",
	    "--owner=acme", "--private", NULL },
	  "POST /api/v1/repos/migrate\n",
	  { "{\"clone_addr\":\"http://[::1]:8/o/x\",", NULL }, { NULL }, 0 },
	/* a user name can be a token */
	{ "user-is-token", NULL, NULL,
	  "{\"full_name\":\"acme/tools\",\"private\":true}", NULL, NULL,
	  { "--verbose", "repo", "migrate",
	    "https://lightsite-tok@git.fake.test/src/tools", "--to=forgejo",
	    "--owner=acme", "--private", NULL },
	  "POST /api/v1/repos/migrate\n",
	  { "\"auth_username\":\"lightsite-tok\"", NULL },
	  { "\"auth_username\":\"***\"", NULL }, 0 },
	/* the destination has no ssh key */
	{ "ssh-source", NULL, NULL,
	  "{\"full_name\":\"acme/thing\",\"private\":true}", NULL, NULL,
	  { "repo", "migrate", "git@fake-ssh-alias:other/thing.git",
	    "--to=forgejo", "--owner=acme", "--private", NULL },
	  "POST /api/v1/repos/migrate\n",
	  { "{\"clone_addr\":\"https://git.fake.test/other/thing.git\",",
	    NULL }, { NULL }, 0 },
	{ "ssh-unknown-host", NULL, NULL, NULL, NULL, NULL,
	  { "repo", "migrate", "git@else.fake.test:other/thing.git",
	    "--to=forgejo", NULL }, "", { NULL },
	  { "the destination cannot use ssh", NULL }, 1 },
	{ "include-of-git", NULL, NULL, NULL, NULL, NULL,
	  { "repo", "migrate", "https://else.fake.test/other/thing",
	    "--to=forgejo", "--include=issues", NULL }, "", { NULL },
	  { "--include issues needs to know what software", NULL }, 1 },
	{ "options-to-gitlab", "gitlab", NULL, NULL, NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=gitlab", "--mirror", NULL },
	  "", { NULL },
	  { "error: --mirror needs a destination that copies", NULL }, 1 },
	{ "gitlab-owner", "gitlab", NULL,
	  "{\"path_with_namespace\":\"group/sub/tools\"}", GROUP_SUB, NULL,
	  { "--verbose", "repo", "migrate", SRC_URL, "--to=gitlab",
	    "--owner=group/sub", "--private", MIRROR_TO_GROUP, NULL },
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/tools\n"
	  "GET /api/v1/namespaces/group/sub\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/group/sub/copy\n"
	  "POST /api/v1/projects/group/sub/tools/remote_mirrors\n",
	  { "POST /api/v1/projects {\"name\":\"tools\",\"namespace_id\":42,",
	    "POST /api/v1/projects {\"name\":\"copy\",\"namespace_id\":42,",
	    NULL },
	  { NULL }, 0 },
	{ "gitlab-source-owner", "gitlab", NULL,
	  "{\"path_with_namespace\":\"src/tools\"}",
	  "{\"id\":7,\"full_path\":\"src\"}", NULL,
	  { "repo", "migrate", SRC_URL, "--to=gitlab", "--private",
	    NULL },
	  "GET /api/v1/namespaces/src\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/src/tools\n",
	  { "\"namespace_id\":7,", NULL }, { NULL }, 0 },
	{ "gitlab-unknown-group", "gitlab", NULL,
	  "{\"path_with_namespace\":\"nogroup/tools\"}", NULL, NULL,
	  { "repo", "migrate", SRC_URL, "--to=gitlab", "--owner=nogroup",
	    "--private", NULL },
	  "GET /api/v1/namespaces/nogroup\n", { NULL },
	  { "error: could not look up the GitLab namespace 'nogroup'",
	    NULL }, 1 },
	{ "dry-run", NULL, NULL, NULL, NULL, NULL,
	  { "-n", MIGRATE_ALL("forgejo"), "--owner=acme", NULL },
	  "", { NULL },
	  { "/repos/migrate\n",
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

/* ── which credential goes where (VENTURE #948, #949) ────────────────── */

/* the forge-level token of a case, and a host entry's own one */
#define SHARED "shared-tok"
#define OWN "own-tok"

/*
 * One gitctl run with a config of its own.  In @config, @API@ is the
 * fake forge's API address, @GW@ its origin and @DIR@ the fixture's
 * directory, which holds the token files good, empty, blank, unreadable
 * and lines.  SHARED must not show up anywhere in a request unless
 * @shared says so, nor OWN unless a part of @raw has it; no token may
 * ever be printed.
 */
typedef struct {
	const gchar *name;
	const gchar *config;
	const gchar *env[4];
	const gchar *remote;		/* origin's URL */
	const gchar *args[14];
	const gchar *requests;		/* exactly what the server must see, or NULL */
	const gchar *raw[3];		/* parts of the requests' text */
	gboolean shared;		/* a request carries SHARED */
	const gchar *err[4];
	gint status;
} CredentialCase;

#define GIT_REMOTE "https://git.fake.test/acme/tools.git"
#define SECOND_REMOTE "https://second.fake.test/acme/tools.git"
#define FORGEJO_ENV { "FORGEJO_TOKEN=" SHARED, NULL }
#define GITLAB_ENV { "GITLAB_TOKEN=" SHARED, NULL }
#define TWO_HOSTS \
	"forges:\n  forgejo:\n    hosts: [git.fake.test, second.fake.test]\n"
#define SECOND_DEFAULT \
	"forges:\n  forgejo:\n    hosts: [git.fake.test, second.fake.test]\n" \
	"    default_host: second.fake.test\n"

/* nothing is sent: a dry run says which credential it would have used */
#define DRY { "-n", "api", "GET", "/version", NULL }
#define DRY_SENT(remote, source) \
	remote, DRY, "", { NULL }, FALSE, \
	{ "[dry-run] GET https://", "auth: " source "\n", NULL }, 0
#define DRY_WITHHELD(remote) \
	remote, DRY, "", { NULL }, FALSE, \
	{ "[dry-run] GET https://", "auth: none (forge token withheld", \
	  NULL }, 0

#define DEFAULT_ENTRY(entry) \
	"forges:\n  forgejo:\n    hosts:\n" \
	"      - { host: git.fake.test, " entry " }\n" \
	"    api_url: \"@API@\"\n"
/* git.fake.test with an api_url, and more keys of the forge */
#define WITH_URL(keys) TWO_HOSTS "    api_url: \"@API@\"\n" keys
#define MOVED_ENV \
	{ "FORGEJO_TOKEN=" SHARED, "GITCTL_HOST_FORGEJO=second.fake.test", NULL }
#define MOVED_LIST \
	{ "-n", "repo", "list", "https://second.fake.test/acme", NULL }
#define LIST_NEW { "-n", "repo", "list", "https://new.fake.test/acme", NULL }
#define DRY_FORGEJO \
	{ "-n", "--forge", "forgejo", "api", "GET", "/version", NULL }
#define MOVED_TO(remote, args, url, source) \
	remote, args, "", { NULL }, FALSE, \
	{ "[dry-run] GET " url "\n", "auth: " source, NULL }, 0
/* the request goes out as it is, without a token */
#define DOTS_SENT \
	NULL, { NULL }, FALSE, { "note: sending no token to ", "'..' in it", \
	  NULL }, 1

static const CredentialCase shared_token_cases[] = {
	/* the default host is the first one, or the one named */
	{ "first-host", TWO_HOSTS, FORGEJO_ENV,
	  DRY_SENT(GIT_REMOTE, "FORGEJO_TOKEN") },
	{ "second-host", TWO_HOSTS, FORGEJO_ENV,
	  DRY_WITHHELD(SECOND_REMOTE) },
	{ "explicit-default", SECOND_DEFAULT, FORGEJO_ENV,
	  DRY_SENT(SECOND_REMOTE, "FORGEJO_TOKEN") },
	{ "first-host-not-default", SECOND_DEFAULT, FORGEJO_ENV,
	  DRY_WITHHELD(GIT_REMOTE) },
	{ "host-override", TWO_HOSTS,
	  { "FORGEJO_TOKEN=" SHARED, "GITCTL_HOST_FORGEJO=second.fake.test",
	    NULL },
	  DRY_SENT(SECOND_REMOTE, "FORGEJO_TOKEN") },
	{ "host-override-replaces", TWO_HOSTS,
	  { "FORGEJO_TOKEN=" SHARED, "GITCTL_HOST_FORGEJO=second.fake.test",
	    NULL },
	  DRY_WITHHELD(GIT_REMOTE) },

	/*
	 * With an api_url, which is of the config's default_host: the host
	 * in the variable has its own address and the variables' token
	 * (VENTURE #956).
	 */
	{ "moved/checkout", WITH_URL(""), MOVED_ENV,
	  MOVED_TO(SECOND_REMOTE, DRY, "https://second.fake.test/api/v1/version",
	           "FORGEJO_TOKEN") },
	{ "moved/url", WITH_URL(""), MOVED_ENV,
	  MOVED_TO(GIT_REMOTE, MOVED_LIST,
	           "https://second.fake.test/api/v1/users/acme/repos?limit=30",
	           "FORGEJO_TOKEN") },
	{ "moved/url-no-api-url", TWO_HOSTS, MOVED_ENV,
	  MOVED_TO(GIT_REMOTE, MOVED_LIST,
	           "https://second.fake.test/api/v1/users/acme/repos?limit=30",
	           "FORGEJO_TOKEN") },
	{ "moved/own-api-url",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: second.fake.test, api_url: \"https://api.fake.test/x"
	  "\" }\n    api_url: \"@API@\"\n", MOVED_ENV,
	  MOVED_TO(SECOND_REMOTE, DRY, "https://api.fake.test/x/version",
	           "FORGEJO_TOKEN") },
	{ "moved/not-in-config", WITH_URL(""),
	  { "FORGEJO_TOKEN=" SHARED, "GITCTL_HOST_FORGEJO=new.fake.test",
	    NULL },
	  MOVED_TO(GIT_REMOTE, LIST_NEW,
	           "https://new.fake.test/api/v1/users/acme/repos?limit=30",
	           "FORGEJO_TOKEN") },
	/* the config's own token does not follow */
	{ "moved/config-token", WITH_URL("    token: " SHARED "\n"),
	  { "GITCTL_HOST_FORGEJO=second.fake.test", NULL },
	  MOVED_TO(SECOND_REMOTE, DRY, "https://second.fake.test/api/v1/version",
	           "none (forge token withheld") },
	/* the config names its server only by ssh_host */
	{ "moved/config-token-ssh-host", "forges:\n  forgejo:\n    ssh_host: git.example.test\n    token: " SHARED "\n",
	  { "GITCTL_HOST_FORGEJO=second.fake.test", NULL },
	  MOVED_TO(SECOND_REMOTE, DRY_FORGEJO, "https://second.fake.test/api/v1/version",
	           "none (forge token withheld") },
	{ "moved/config-token-and-variable",
	  WITH_URL("    token: " OWN "\n"), MOVED_ENV,
	  MOVED_TO(SECOND_REMOTE, DRY, "https://second.fake.test/api/v1/version",
	           "FORGEJO_TOKEN") },
	{ "moved/config-token-stays", WITH_URL("    token: " SHARED "\n"),
	  { "GITCTL_HOST_FORGEJO=second.fake.test", NULL },
	  GIT_REMOTE, { "api", "GET", "/version", NULL },
	  "GET /api/v1/version\n", { "Authorization: token " SHARED "\n", NULL },
	  TRUE, { NULL }, 0 },
	{ "moved/variable-does-not-stay", WITH_URL(""), MOVED_ENV,
	  GIT_REMOTE, { "api", "GET", "/version", NULL },
	  "GET /api/v1/version\n", { NULL }, FALSE,
	  { "note: sending no token to git.fake.test: ", "GITCTL_HOST_*",
	    NULL }, 0 },
	/* the ssh_host is the config's server */
	{ "moved/alias", WITH_URL("    ssh_host: git-ssh\n    token: " SHARED "\n"),
	  { "GITCTL_HOST_FORGEJO=second.fake.test", NULL },
	  "git@git-ssh:acme/tools.git", { "api", "GET", "/version", NULL },
	  "GET /api/v1/version\n", { "Authorization: token " SHARED "\n", NULL },
	  TRUE, { NULL }, 0 },
	/* the variable names the config's server: nothing moves */
	{ "moved/same-host", WITH_URL("    token: " SHARED "\n"),
	  { "GITCTL_HOST_FORGEJO=Git.fake.test", NULL },
	  GIT_REMOTE, { "api", "GET", "/version", NULL },
	  "GET /api/v1/version\n", { "Authorization: token " SHARED "\n", NULL },
	  TRUE, { NULL }, 0 },
	{ "moved/host-of-api-url",
	  "forges:\n  forgejo:\n    api_url: \"https://git.fake.test/x/api/v1\"\n"
	  "    token: " SHARED "\n",
	  { "GITCTL_HOST_FORGEJO=git.fake.test", NULL },
	  MOVED_TO(GIT_REMOTE, DRY_FORGEJO, "https://git.fake.test/x/api/v1/version",
	           "forge config token") },

	/* a path that a gateway could read as another (VENTURE #955) */
	{ "dots/api-encoded", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "api", "GET", "/..%2f..%2F..%2fb/x", NULL }, DOTS_SENT },
	{ "dots/api-encoded-dots", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/%2e%2E/b/x", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/api-own-token", DEFAULT_ENTRY("token: " OWN), { NULL },
	  GIT_REMOTE, { "api", "GET", "/..%2f..%2fb/x", NULL }, NULL, { NULL },
	  FALSE, { NULL }, 1 },
	{ "dots/not-a-component", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/repos/o/r/compare/a...b%2F..c", NULL },
	  "", { NULL }, FALSE, { "auth: FORGEJO_TOKEN\n", NULL }, 0 },
	/* what only some gateways read as '..' (VENTURE #1003) */
	{ "dots/parameter", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/..;/b/x", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/parameter-value", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/..;v=1/b/x", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/encoded-twice", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/%252e%252E/b/x", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/encoded-often", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/%25252e./b%2525252fx", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/overlong-slash", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/..%c0%af..%C0%AFb/x", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/overlong-dot", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/%c0%ae%e0%80%ae/b/x", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/backslash", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/..%5cb/x", NULL }, "", { NULL }, FALSE,
	  { "auth: none (forge token withheld", NULL }, 0 },
	{ "dots/percent-in-name", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/repos/o/r/contents/100%2525;a..b", NULL }, "", { NULL }, FALSE,
	  { "auth: FORGEJO_TOKEN\n", NULL }, 0 },
	{ "dots/latin-1-name", WITH_URL(""), FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "api", "GET", "/repos/o/r/contents/caf%e9..txt", NULL }, "", { NULL }, FALSE,
	  { "auth: FORGEJO_TOKEN\n", NULL }, 0 },
	{ "dots/remote-scp", WITH_URL("    ssh_host: git-ssh\n"), FORGEJO_ENV,
	  "git@git-ssh:../../../../b/x/r.git", { "repo", "get", NULL },
	  "", { NULL }, FALSE, { "'.' and '..' cannot name an owner", NULL }, 1 },
	{ "dots/remote-name", WITH_URL("    ssh_host: git-ssh\n"), FORGEJO_ENV,
	  "git@git-ssh:acme/...git", { "repo", "get", NULL },
	  "", { NULL }, FALSE, { "'.' and '..' cannot name an owner", NULL }, 1 },
	{ "dots/remote-https", WITH_URL(""), FORGEJO_ENV,
	  "https://git.fake.test/a%2F..%2F..%2Fb/r.git", { "repo", "get", NULL },
	  "", { NULL }, FALSE, { "'.' and '..' cannot name an owner", NULL }, 1 },

	/* the token may also come from the config */
	{ "config-token",
	  TWO_HOSTS "    token: " SHARED "\n", { NULL },
	  DRY_SENT(GIT_REMOTE, "forge config token") },
	{ "config-token-second-host",
	  TWO_HOSTS "    token: " SHARED "\n", { NULL },
	  DRY_WITHHELD(SECOND_REMOTE) },
	{ "config-token-file-second-host",
	  TWO_HOSTS "    token_file: \"@DIR@/good\"\n", { NULL },
	  DRY_WITHHELD(SECOND_REMOTE) },

	/* a built-in host is only another host */
	{ "builtin-default", "output: table\n", FORGEJO_ENV,
	  DRY_SENT("https://codeberg.org/acme/tools.git", "FORGEJO_TOKEN") },
	{ "builtin-listed-second",
	  "forges:\n  forgejo:\n    hosts: [git.fake.test, codeberg.org]\n",
	  FORGEJO_ENV, DRY_WITHHELD("https://codeberg.org/acme/tools.git") },
	{ "builtin-not-default",
	  "forges:\n  forgejo:\n    default_host: git.fake.test\n",
	  FORGEJO_ENV, DRY_WITHHELD("https://codeberg.org/acme/tools.git") },

	/* the other forges */
	{ "github-second-host",
	  "forges:\n  github:\n    hosts: [ghe.fake.test, github.com]\n",
	  { "GITHUB_TOKEN=" SHARED, NULL },
	  DRY_WITHHELD("https://github.com/acme/tools.git") },
	{ "github-default",
	  "forges:\n  github:\n    hosts: [ghe.fake.test, github.com]\n",
	  { "GITHUB_TOKEN=" SHARED, NULL },
	  DRY_SENT("https://ghe.fake.test/acme/tools.git", "GITHUB_TOKEN") },
	{ "github-host-case",
	  "forges:\n  github:\n    hosts: [ghe.fake.test, github.com]\n",
	  { "GITHUB_TOKEN=" SHARED, NULL },
	  "https://GitHub.com/acme/tools.git", DRY, "", { NULL }, FALSE,
	  { "[dry-run] GET https://api.github.com/version", NULL }, 0 },
	{ "gitlab-second-host",
	  "forges:\n  gitlab:\n    hosts: [one.fake.test, gitlab.com]\n",
	  GITLAB_ENV, DRY_WITHHELD("https://gitlab.com/acme/tools.git") },
	{ "gitea-second-host",
	  "forges:\n  gitea:\n    hosts: [one.fake.test, two.fake.test]\n",
	  { "GITEA_TOKEN=" SHARED, NULL },
	  DRY_WITHHELD("https://two.fake.test/acme/tools.git") },

	/* the ssh alias of the default host, and the forge's api_url */
	{ "ssh-alias", TWO_HOSTS "    ssh_host: git-ssh\n", FORGEJO_ENV,
	  DRY_SENT("git@git-ssh:acme/tools.git", "FORGEJO_TOKEN") },
	{ "forge-api-url", TWO_HOSTS "    api_url: \"@API@\"\n", FORGEJO_ENV,
	  GIT_REMOTE, { "api", "GET", "/version", NULL },
	  "GET /api/v1/version\n", { "Authorization: token " SHARED "\n", NULL },
	  TRUE, { NULL }, 0 },
	{ "own-api-url",
	  "forges:\n  forgejo:\n    hosts:\n"
	  "      - { host: git.fake.test, api_url: \"@API@\" }\n", FORGEJO_ENV,
	  GIT_REMOTE, { "api", "GET", "/version", NULL },
	  "GET /api/v1/version\n", { NULL }, FALSE,
	  { "note: sending no token to git.fake.test: ", NULL }, 0 },

	/*
	 * default_host without a value, or a first entry without a host,
	 * must not leave codeberg.org as the default host.
	 */
	{ "blank-default-host",
	  TWO_HOSTS "    default_host:\n", FORGEJO_ENV,
	  DRY_SENT(GIT_REMOTE, "FORGEJO_TOKEN") },
	{ "first-entry-without-host",
	  "forges:\n  forgejo:\n    hosts:\n      - { token: x }\n"
	  "      - git.fake.test\n", FORGEJO_ENV,
	  DRY_SENT(GIT_REMOTE, "FORGEJO_TOKEN") }
};

/* second.fake.test with ENTRY's keys, and an api_url of its own */
#define SECOND_ENTRY(entry) \
	SECOND_NO_URL("api_url: \"@API@\", " entry)
/* the same without: the forge-level api_url is the default host's */
#define SECOND_NO_URL(entry) \
	"forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n" \
	"      - { host: second.fake.test, " entry " }\n" \
	"    api_url: \"@API@\"\n"
#define SENDS_OWN(remote) \
	remote, { "api", "GET", "/version", NULL }, \
	"GET /api/v1/version\n", { "Authorization: token " OWN "\n", NULL }, \
	FALSE, { NULL }, 0
#define REFUSED(remote, host, what) \
	remote, { "api", "GET", "/version", NULL }, "", { NULL }, FALSE, \
	{ "'" host "'", what, NULL }, 1

static const CredentialCase own_token_cases[] = {
	{ "token", SECOND_ENTRY("token: " OWN), FORGEJO_ENV,
	  SENDS_OWN(SECOND_REMOTE) },
	{ "token-file", SECOND_ENTRY("token_file: \"@DIR@/good\""),
	  FORGEJO_ENV, SENDS_OWN(SECOND_REMOTE) },
	{ "token-own-api-url",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: second.fake.test, api_url: \"@API@\", token: " OWN
	  " }\n", FORGEJO_ENV, SENDS_OWN(SECOND_REMOTE) },
	{ "default-host", DEFAULT_ENTRY("token: " OWN), FORGEJO_ENV,
	  SENDS_OWN(GIT_REMOTE) },
	{ "default-host-ssh-alias",
	  DEFAULT_ENTRY("token: " OWN) "    ssh_host: git-ssh\n",
	  FORGEJO_ENV, SENDS_OWN("git@git-ssh:acme/tools.git") },

	{ "missing", SECOND_ENTRY("token_file: \"@DIR@/missing\""),
	  FORGEJO_ENV,
	  REFUSED(SECOND_REMOTE, "second.fake.test", "@DIR@/missing") },
	{ "empty", SECOND_ENTRY("token_file: \"@DIR@/empty\""), FORGEJO_ENV,
	  REFUSED(SECOND_REMOTE, "second.fake.test", "@DIR@/empty") },
	{ "whitespace", SECOND_ENTRY("token_file: \"@DIR@/blank\""),
	  FORGEJO_ENV,
	  REFUSED(SECOND_REMOTE, "second.fake.test", "@DIR@/blank") },
	{ "unreadable", SECOND_ENTRY("token_file: \"@DIR@/unreadable\""),
	  FORGEJO_ENV,
	  REFUSED(SECOND_REMOTE, "second.fake.test", "@DIR@/unreadable") },
	{ "default-host-missing",
	  DEFAULT_ENTRY("token_file: \"@DIR@/missing\""), FORGEJO_ENV,
	  REFUSED(GIT_REMOTE, "git.fake.test", "@DIR@/missing") },
	{ "own-api-url-missing",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: second.fake.test, api_url: \"@API@\",\n"
	  "          token_file: \"@DIR@/missing\" }\n", FORGEJO_ENV,
	  REFUSED(SECOND_REMOTE, "second.fake.test", "@DIR@/missing") },
	{ "empty-token", SECOND_ENTRY("token: \"\""), FORGEJO_ENV,
	  REFUSED(SECOND_REMOTE, "second.fake.test", "is empty") },
	{ "empty-token-file-key", SECOND_ENTRY("token_file: "), FORGEJO_ENV,
	  REFUSED(SECOND_REMOTE, "second.fake.test", "no path is given") },
	/* a dry run must not claim a credential it would not send */
	{ "missing-dry-run", SECOND_ENTRY("token_file: \"@DIR@/missing\""),
	  FORGEJO_ENV, SECOND_REMOTE, DRY, "", { NULL }, FALSE,
	  { "error: ", "'second.fake.test'", "@DIR@/missing", NULL }, 1 }
};

/*
 * Mirrors and migrations hand a credential for one GitLab host to the
 * Forgejo at @API@, so GITLAB_TOKEN can only be there as that credential.
 * TWO is the YAML of the second GitLab host.
 */
#define MIRROR_CONFIG(two) \
	"forges:\n  forgejo:\n    hosts: [git.fake.test]\n" \
	"    api_url: \"@API@\"\n" \
	"  gitlab:\n    hosts:\n      - one.fake.test\n      - " two "\n" \
	"    ssh_host: one-ssh\n"
#define PLAIN_TWO MIRROR_CONFIG("two.fake.test")
#define BELOW_PATH \
	"forges:\n  forgejo:\n    hosts: [git.fake.test]\n" \
	"    api_url: \"@API@\"\n" \
	"  gitlab:\n    hosts:\n      - { host: lab.fake.test, token: " OWN ",\n" \
	"          api_url: \"https://lab.fake.test/gitlab/api/v4\" }\n"
#define ONE_API_TOKEN \
	"forges:\n  forgejo:\n    hosts: [git.fake.test]\n" \
	"    api_url: \"@API@\"\n" \
	"  gitlab:\n    hosts: [one.fake.test]\n    token: " SHARED "\n"
#define TWO_WITH(entry) MIRROR_CONFIG("{ host: two.fake.test, " entry " }")
#define MIRROR_ADD(url) \
	GIT_REMOTE, { "mirror", "add", "--no-create-repo", "--url", url, NULL }
#define MIRROR_POST "POST /api/v1/repos/acme/tools/push_mirrors\n"
#define PASSWORD(token) "\"remote_password\":\"" token "\""
#define ONE_URL "https://one.fake.test/dst/copy.git"
#define TWO_URL "https://two.fake.test/dst/copy.git"
#define NO_TOKEN_NOTE \
	{ "note: using no token for two.fake.test: GITLAB_TOKEN", NULL }
#define MIGRATE_FROM(url) \
	GIT_REMOTE, { "repo", "migrate", url, "--to=forgejo", \
	"--owner=acme", "--mirror-back", NULL }
#define MIGRATE_POSTS \
	"POST /api/v1/repos/migrate\n" \
	"PATCH /api/v1/repos/acme/tools\n" \
	"POST /api/v1/repos/acme/tools/push_mirrors\n"
#define CREATE_WITH_MIRROR \
	GIT_REMOTE, { "repo", "create", "acme/tools", \
	"--mirror-to=" TWO_URL, NULL }
#define BAD_FILE { "'two.fake.test'", "@DIR@/missing", NULL }

static const CredentialCase mirror_token_cases[] = {
	{ "add-default-host", PLAIN_TWO, GITLAB_ENV, MIRROR_ADD(ONE_URL),
	  MIRROR_POST, { PASSWORD(SHARED), NULL }, TRUE, { NULL }, 0 },
	{ "add-ssh-alias", PLAIN_TWO, GITLAB_ENV,
	  MIRROR_ADD("git@one-ssh:dst/copy.git"),
	  MIRROR_POST, { PASSWORD(SHARED), NULL }, TRUE, { NULL }, 0 },
	/* the config names its server only by api_url (VENTURE #990) */
	{ "add-builtin-host",
	  "forges:\n  gitea:\n    hosts: [git.fake.test]\n"
	  "    api_url: \"@API@\"\n  forgejo:\n"
	  "    api_url: \"https://private.fake.test/api/v1\"\n",
	  FORGEJO_ENV, MIRROR_ADD("https://codeberg.org/o/r.git"),
	  MIRROR_POST, { NULL }, FALSE,
	  { "note: using no token for codeberg.org: FORGEJO_TOKEN belongs to ",
	    "the server of its api_url", NULL }, 0 },
	/* the token of the API is given to no other server, and that is said */
	/* a forge below a path: it is in the pages' URLs and in no owner */
	{ "add-below-path", BELOW_PATH, { NULL }, GIT_REMOTE,
	  { "-n", "mirror", "add", "--private", "--url",
	    "https://lab.fake.test/gitlab/grp/dst.git", NULL }, "", { NULL },
	  FALSE, { "/gitlab/api/v4/namespaces/grp",
	  "/gitlab/api/v4/projects/grp%2Fdst", NULL }, 0 },
	{ "migrate-below-path-ssh", BELOW_PATH, { NULL }, GIT_REMOTE,
	  { "-n", "--verbose", "repo", "migrate",
	    "git@lab.fake.test:grp/dst.git", "--to=forgejo", "--owner=me",
	    NULL }, "", { NULL }, FALSE,
	  { "\"clone_addr\":\"https://lab.fake.test/gitlab/grp/dst.git\"",
	    NULL }, 0 },
	{ "add-api-token", ONE_API_TOKEN, { NULL }, MIRROR_ADD(ONE_URL),
	  MIRROR_POST, { "\"remote_username\":", NULL }, FALSE,
	  { "using no token for one.fake.test: the one of forges.gitlab is",
	    NULL }, 0 },
	{ "add-second-host", PLAIN_TWO, GITLAB_ENV, MIRROR_ADD(TWO_URL),
	  MIRROR_POST, { "\"remote_address\":\"" TWO_URL "\"", NULL }, FALSE,
	  NO_TOKEN_NOTE, 0 },
	{ "add-own-token", TWO_WITH("token: " OWN), GITLAB_ENV,
	  MIRROR_ADD(TWO_URL), MIRROR_POST, { PASSWORD(OWN), NULL }, FALSE,
	  { NULL }, 0 },
	{ "add-own-token-file", TWO_WITH("token_file: \"@DIR@/good\""),
	  GITLAB_ENV, MIRROR_ADD(TWO_URL), MIRROR_POST,
	  { PASSWORD(OWN), NULL }, FALSE, { NULL }, 0 },
	{ "add-missing-file", TWO_WITH("token_file: \"@DIR@/missing\""),
	  GITLAB_ENV, MIRROR_ADD(TWO_URL), "", { NULL }, FALSE, BAD_FILE, 1 },
	/* the first destination is good, and still nothing is sent */
	{ "add-second-url-missing-file",
	  TWO_WITH("token_file: \"@DIR@/missing\""), GITLAB_ENV,
	  GIT_REMOTE, { "mirror", "add", "--no-create-repo", "--url", ONE_URL,
	  "--url", TWO_URL, NULL }, "", { NULL }, FALSE, BAD_FILE, 1 },
	{ "add-source-missing-file",
	  "forges:\n  forgejo:\n    hosts:\n"
	  "      - { host: git.fake.test, token_file: \"@DIR@/missing\" }\n"
	  "    api_url: \"@API@\"\n"
	  "  gitlab:\n    hosts:\n"
	  "      - { host: two.fake.test, api_url: \"@API@\" }\n",
	  GITLAB_ENV, GIT_REMOTE, { "mirror", "add", "--url", TWO_URL, NULL },
	  "", { NULL }, FALSE,
	  { "'git.fake.test'", "@DIR@/missing", NULL }, 1 },
	/* --token wins; the file only matters if the host is asked */
	{ "add-token-option", TWO_WITH("token_file: \"@DIR@/missing\""),
	  GITLAB_ENV, GIT_REMOTE, { "mirror", "add", "--no-create-repo",
	  "--url", TWO_URL, "--token=" OWN, NULL }, MIRROR_POST,
	  { PASSWORD(OWN), NULL }, FALSE, { NULL }, 0 },
	{ "add-token-option-create",
	  TWO_WITH("token_file: \"@DIR@/missing\""), GITLAB_ENV,
	  GIT_REMOTE, { "mirror", "add", "--url", TWO_URL, "--token=" OWN,
	  NULL }, "", { NULL }, FALSE, BAD_FILE, 1 },

	{ "back-default-host", PLAIN_TWO, GITLAB_ENV,
	  MIGRATE_FROM("https://one.fake.test/src/tools"),
	  MIGRATE_POSTS, { PASSWORD(SHARED), NULL }, TRUE, { NULL }, 0 },
	{ "back-second-host", PLAIN_TWO, GITLAB_ENV,
	  MIGRATE_FROM("https://two.fake.test/src/tools"),
	  MIGRATE_POSTS, { "\"remote_username\":\"src\"", NULL }, FALSE,
	  NO_TOKEN_NOTE, 0 },
	{ "back-own-token", TWO_WITH("token: " OWN), GITLAB_ENV,
	  MIGRATE_FROM("https://two.fake.test/src/tools"),
	  MIGRATE_POSTS, { PASSWORD(OWN), NULL }, FALSE, { NULL }, 0 },
	{ "back-missing-file", TWO_WITH("token_file: \"@DIR@/missing\""),
	  GITLAB_ENV, MIGRATE_FROM("https://two.fake.test/src/tools"),
	  "", { NULL }, FALSE, BAD_FILE, 1 },

	/* --mirror-to creates the destination first, here at @API@ too */
	{ "to-second-host", TWO_WITH("api_url: \"@API@\""), GITLAB_ENV,
	  CREATE_WITH_MIRROR,
	  "POST /api/v1/orgs/acme/repos\n"
	  "GET /api/v1/repos/acme/tools\n"
	  "GET /api/v1/namespaces/dst\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/dst/copy\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n",
	  { "\"remote_address\":\"" TWO_URL "\"", NULL }, FALSE,
	  { "note: using no token for two.fake.test: GITLAB_TOKEN",
	    "note: sending no token to two.fake.test: ", NULL }, 0 },
	{ "to-own-token", TWO_WITH("api_url: \"@API@\", token: " OWN),
	  GITLAB_ENV, CREATE_WITH_MIRROR,
	  "POST /api/v1/orgs/acme/repos\n"
	  "GET /api/v1/repos/acme/tools\n"
	  "GET /api/v1/namespaces/dst\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/dst/copy\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n",
	  { "PRIVATE-TOKEN: " OWN "\n", PASSWORD(OWN), NULL }, FALSE,
	  { NULL }, 0 },
	{ "to-missing-file", TWO_WITH("token_file: \"@DIR@/missing\""),
	  GITLAB_ENV, CREATE_WITH_MIRROR, "", { NULL }, FALSE, BAD_FILE, 1 },
	{ "migrate-to-second-host", TWO_WITH("api_url: \"@API@\""),
	  GITLAB_ENV, GIT_REMOTE, { "repo", "migrate",
	  "https://git.fake.test/src/tools", "--to=forgejo", "--owner=acme",
	  "--private",
	  "--mirror-to=" TWO_URL, NULL },
	  "POST /api/v1/repos/migrate\n"
	  "PATCH /api/v1/repos/acme/tools\n"
	  "GET /api/v1/namespaces/dst\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/dst/copy\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n",
	  { NULL }, FALSE, { NULL }, 0 },
	{ "migrate-to-missing-file",
	  TWO_WITH("token_file: \"@DIR@/missing\""), GITLAB_ENV,
	  GIT_REMOTE, { "repo", "migrate", "https://git.fake.test/src/tools",
	  "--to=forgejo", "--owner=acme", "--mirror-to=" TWO_URL, NULL },
	  "", { NULL }, FALSE, BAD_FILE, 1 },
	/* the destination's own token, and one that cannot be read */
	{ "migrate-destination-own-token", DEFAULT_ENTRY("token: " OWN),
	  FORGEJO_ENV, GIT_REMOTE, { "repo", "migrate",
	  "https://elsewhere.fake.test/src/tools", "--to=forgejo",
	  "--owner=acme", NULL }, "POST /api/v1/repos/migrate\n"
	  "PATCH /api/v1/repos/acme/tools\n",
	  { "Authorization: token " OWN "\n", NULL }, FALSE, { NULL }, 0 },
	{ "migrate-destination-missing-file",
	  DEFAULT_ENTRY("token_file: \"@DIR@/missing\""), FORGEJO_ENV,
	  GIT_REMOTE, { "repo", "migrate",
	  "https://elsewhere.fake.test/src/tools", "--to=forgejo",
	  "--owner=acme", NULL }, "", { NULL }, FALSE,
	  { "'git.fake.test'", "@DIR@/missing", NULL }, 1 }
};

/* a token file or variable with a second line that is a header */
#define LINES OWN "\nX-Evil: 1"
#define BAD_TEXT "whitespace or a control character"
#define GET_VERSION { "api", "GET", "/version", NULL }
#define FORCED_VERSION { "--forge", "forgejo", "api", "GET", "/version", NULL }
#define NOTHING_SENT(...) "", { NULL }, FALSE, { __VA_ARGS__, NULL }, 1
#define SENT_BARE(path, ...) \
	"GET " path "/version\n", { NULL }, FALSE, { __VA_ARGS__, NULL }, 0
#define SENT_OWN(path, ...) \
	"GET " path "/version\n", { "Authorization: token " OWN "\n", NULL }, \
	FALSE, { __VA_ARGS__, NULL }, 0
#define SENT_SHARED \
	"GET /api/v1/version\n", { "Authorization: token " SHARED "\n", NULL }, \
	TRUE, { NULL }, 0
/* git.fake.test is the default host, and git-ssh its ssh_host */
#define ALIAS_ENTRY(entry) \
	"forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n" \
	"      - { host: git-ssh, " entry " }\n" \
	"    default_host: git.fake.test\n    ssh_host: git-ssh\n" \
	"    api_url: \"@API@\"\n"
#define ALIAS_REFUSED \
	NOTHING_SENT("error: ", "Set api_url on the entry of 'git-ssh'")
#define CREATE_TO_ALIAS(host) \
	GIT_REMOTE, { "repo", "create", "acme/tools", \
	"--mirror-to=https://" host "/dst/copy.git", NULL }
#define ALSO_GITEA(host) "  gitea:\n    hosts: [" host "]\n"

/* one record per forge and host, and what may leave it */
static const CredentialCase host_record_cases[] = {
	/* an earlier entry's token_file must not reach a later api_url */
	{ "other-forge-not-merged",
	  "forges:\n  github:\n    hosts:\n"
	  "      - { host: git.fake.test, token_file: \"@DIR@/good\" }\n"
	  "  forgejo:\n    hosts:\n"
	  "      - { host: git.fake.test, api_url: \"@API@\" }\n", { NULL },
	  GIT_REMOTE, GET_VERSION,
	  SENT_BARE("/api/v1", "'git.fake.test' is listed under forges.github "
	            "and forges.forgejo") },
	{ "same-forge-not-merged",
	  "forges:\n  forgejo:\n    hosts:\n"
	  "      - { host: git.fake.test, token_file: \"@DIR@/good\" }\n"
	  "      - { host: git.fake.test, api_url: \"@API@\" }\n", { NULL },
	  GIT_REMOTE, GET_VERSION,
	  SENT_BARE("/api/v1", "forges.forgejo.hosts lists 'git.fake.test' "
	            "more than once") },

	/* detection says gitea; --forge forgejo still finds its record */
	{ "forced-forge-default-host",
	  DEFAULT_ENTRY("token: " OWN) ALSO_GITEA("git.fake.test"),
	  FORGEJO_ENV, GIT_REMOTE, FORCED_VERSION,
	  SENT_OWN("/api/v1", "without --forge it is a gitea host") },
	{ "forced-forge-second-host",
	  SECOND_ENTRY("token: " OWN) ALSO_GITEA("second.fake.test"),
	  FORGEJO_ENV, SECOND_REMOTE, FORCED_VERSION,
	  SENT_OWN("/api/v1", "without --forge it is a gitea host") },
	{ "forced-forge-missing-file",
	  DEFAULT_ENTRY("token_file: \"@DIR@/missing\"")
	  ALSO_GITEA("git.fake.test"), FORGEJO_ENV, GIT_REMOTE,
	  FORCED_VERSION,
	  NOTHING_SENT("'git.fake.test'", "@DIR@/missing") },

	/* the forge-level api_url is not another host's address */
	{ "own-token-no-api-url", SECOND_NO_URL("token: " OWN), FORGEJO_ENV,
	  SECOND_REMOTE, GET_VERSION,
	  NOTHING_SENT("error: ", "Set api_url on the entry of "
	               "'second.fake.test'") },
	{ "own-token-file-no-api-url",
	  SECOND_NO_URL("token_file: \"@DIR@/good\""), FORGEJO_ENV,
	  SECOND_REMOTE, GET_VERSION,
	  NOTHING_SENT("Set api_url on the entry of 'second.fake.test'") },
	{ "own-token-no-api-url-dry-run", SECOND_NO_URL("token: " OWN),
	  FORGEJO_ENV, SECOND_REMOTE, DRY,
	  NOTHING_SENT("Set api_url on the entry of 'second.fake.test'") },
	{ "own-token-no-api-url-override", SECOND_NO_URL("token: " OWN),
	  { "GITCTL_HOST_FORGEJO=second.fake.test", NULL },
	  DRY_SENT(SECOND_REMOTE, "host entry token") },
	/* found before the source's repository is created */
	{ "own-token-no-api-url-mirror-to",
	  SECOND_NO_URL("token: " OWN), FORGEJO_ENV, GIT_REMOTE,
	  { "repo", "create", "acme/tools",
	    "--mirror-to=https://second.fake.test/dst/copy.git", NULL },
	  NOTHING_SENT("Set api_url on the entry of 'second.fake.test'") },
	/* as a password the token goes to its own host only */
	{ "own-token-no-api-url-password", SECOND_NO_URL("token: " OWN),
	  { NULL }, MIRROR_ADD("https://second.fake.test/dst/copy.git"),
	  MIRROR_POST, { PASSWORD(OWN), NULL }, FALSE, { NULL }, 0 },
	{ "no-token-no-api-url",
	  TWO_HOSTS "    api_url: \"@API@\"\n", FORGEJO_ENV,
	  SECOND_REMOTE, GET_VERSION, SENT_SHARED },

	/*
	 * An ssh_host with a token of its own is another host.  A remote
	 * on it still means the default host, in any letter case.
	 */
	{ "alias-own-token-remote", ALIAS_ENTRY("token: " OWN), FORGEJO_ENV,
	  "git@git-ssh:acme/tools.git", GET_VERSION, SENT_SHARED },
	{ "alias-own-token-remote-case", ALIAS_ENTRY("token: " OWN),
	  FORGEJO_ENV, "git@Git-SSH:acme/tools.git", GET_VERSION,
	  SENT_SHARED },
	{ "alias-own-token-forced-remote-case", ALIAS_ENTRY("token: " OWN),
	  FORGEJO_ENV, "git@Git-SSH:acme/tools.git", FORCED_VERSION,
	  SENT_SHARED },
	{ "alias-own-token-remote-case-dry-run",
	  ALIAS_ENTRY("token: " OWN), FORGEJO_ENV,
	  "git@Git-SSH:acme/tools.git",
	  { "-n", "--verbose", "repo", "get", NULL }, "", { NULL }, FALSE,
	  { "/api/v1/repos/acme/tools", "auth: FORGEJO_TOKEN", NULL }, 0 },
	{ "alias-own-token-mirror-to", ALIAS_ENTRY("token: " OWN),
	  FORGEJO_ENV, CREATE_TO_ALIAS("git-ssh"), ALIAS_REFUSED },
	{ "alias-own-token-mirror-to-case", ALIAS_ENTRY("token: " OWN),
	  FORGEJO_ENV, CREATE_TO_ALIAS("Git-SSH"), ALIAS_REFUSED },
	{ "alias-own-token-file-mirror-to",
	  ALIAS_ENTRY("token_file: \"@DIR@/good\""), FORGEJO_ENV,
	  CREATE_TO_ALIAS("git-ssh"), ALIAS_REFUSED },
	{ "alias-own-token-override", ALIAS_ENTRY("token: " OWN),
	  { "GITCTL_HOST_FORGEJO=git-ssh", NULL },
	  "git@git-ssh:acme/tools.git", GET_VERSION, ALIAS_REFUSED },
	{ "alias-own-api-url",
	  ALIAS_ENTRY("api_url: \"@GW@/b/api/v1\", token: " OWN), { NULL },
	  CREATE_TO_ALIAS("git-ssh"),
	  "POST /api/v1/orgs/acme/repos\n"
	  "GET /api/v1/repos/acme/tools\n"
	  "POST /b/api/v1/orgs/dst/repos\n"
	  "PATCH /b/api/v1/repos/dst/copy\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n",
	  { "Authorization: token " OWN "\n", PASSWORD(OWN), NULL }, FALSE,
	  { NULL }, 0 },
	{ "alias-is-default-host",
	  DEFAULT_ENTRY("token: " OWN)
	  "    default_host: git.fake.test\n    ssh_host: Git.fake.test\n",
	  FORGEJO_ENV, "git@git.fake.test:acme/tools.git", GET_VERSION,
	  SENT_OWN("/api/v1", "") },
	/* neither name is listed under hosts */
	{ "unlisted-alias-case",
	  "forges:\n  forgejo:\n    default_host: git.fake.test\n"
	  "    ssh_host: git-ssh\n    api_url: \"@API@\"\n", FORGEJO_ENV,
	  "git@Git-SSH:acme/tools.git", GET_VERSION, SENT_SHARED },
	{ "unlisted-default-host-case",
	  "forges:\n  forgejo:\n    default_host: git.fake.test\n"
	  "    ssh_host: git-ssh\n    api_url: \"@API@\"\n", FORGEJO_ENV,
	  "https://Git.fake.test/acme/tools.git", FORCED_VERSION,
	  SENT_SHARED },

	/* two hosts behind one gateway, and at the very same address */
	{ "gateway-other-token",
	  "forges:\n  forgejo:\n    hosts:\n"
	  "      - { host: git.fake.test, api_url: \"@GW@/a/api/v1\" }\n"
	  "      - { host: second.fake.test, api_url: \"@GW@/b/api/v1\",\n"
	  "          token: " OWN " }\n", { NULL }, GIT_REMOTE, GET_VERSION,
	  "GET /a/api/v1/version\n", { NULL }, FALSE, { NULL }, 0 },
	{ "gateway-own-token",
	  "forges:\n  forgejo:\n    hosts:\n"
	  "      - { host: git.fake.test, api_url: \"@GW@/a/api/v1\",\n"
	  "          token: " SHARED " }\n"
	  "      - { host: second.fake.test, api_url: \"@GW@/b/api/v1\",\n"
	  "          token: " OWN " }\n", { NULL }, SECOND_REMOTE,
	  { "--verbose", "api", "GET", "/version", NULL },
	  SENT_OWN("/b/api/v1", "auth: host entry token") },
	{ "gateway-shared-token",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: second.fake.test, api_url: \"@GW@/b/api/v1\" }\n"
	  "    api_url: \"@GW@/a/api/v1\"\n", FORGEJO_ENV,
	  SECOND_REMOTE, GET_VERSION,
	  SENT_BARE("/b/api/v1", "sending no token to second.fake.test") },
	{ "same-address-other-token",
	  "forges:\n  forgejo:\n    hosts:\n"
	  "      - { host: git.fake.test, api_url: \"@API@\" }\n"
	  "      - { host: second.fake.test, api_url: \"@API@\",\n"
	  "          token: " OWN " }\n", { NULL }, GIT_REMOTE, GET_VERSION,
	  "GET /api/v1/version\n", { NULL }, FALSE, { NULL }, 0 },
	{ "same-address-shared-token",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: second.fake.test, api_url: \"@API@/\" }\n"
	  "    api_url: \"@API@\"\n", FORGEJO_ENV,
	  SECOND_REMOTE, GET_VERSION, SENT_SHARED }
};

/* what is not a token is refused, not sent and not printed */
static const CredentialCase bad_token_cases[] = {
	{ "own-file", SECOND_ENTRY("token_file: \"@DIR@/lines\""),
	  FORGEJO_ENV, SECOND_REMOTE, GET_VERSION,
	  NOTHING_SENT("'second.fake.test'", "@DIR@/lines", BAD_TEXT) },
	{ "own-inline", SECOND_ENTRY("token: \"" OWN "\\nX-Evil: 1\""),
	  FORGEJO_ENV, SECOND_REMOTE, GET_VERSION,
	  NOTHING_SENT("'second.fake.test'", BAD_TEXT) },
	{ "own-inline-with-file",
	  SECOND_ENTRY("token: \"own tok\", token_file: \"@DIR@/good\""),
	  FORGEJO_ENV, SECOND_REMOTE, GET_VERSION,
	  NOTHING_SENT("'second.fake.test'", BAD_TEXT) },
	{ "own-file-dry-run", SECOND_ENTRY("token_file: \"@DIR@/lines\""),
	  FORGEJO_ENV, SECOND_REMOTE, DRY,
	  NOTHING_SENT("'second.fake.test'", "@DIR@/lines", BAD_TEXT) },
	{ "forge-file",
	  TWO_HOSTS "    api_url: \"@API@\"\n"
	  "    token_file: \"@DIR@/lines\"\n", FORGEJO_ENV,
	  GIT_REMOTE, GET_VERSION,
	  NOTHING_SENT("git.fake.test", "@DIR@/lines", BAD_TEXT) },
	{ "forge-inline",
	  TWO_HOSTS "    api_url: \"@API@\"\n    token: \"own tok\"\n",
	  FORGEJO_ENV, GIT_REMOTE, GET_VERSION,
	  NOTHING_SENT("git.fake.test", "forges.forgejo", BAD_TEXT) },
	{ "environment", TWO_HOSTS "    api_url: \"@API@\"\n",
	  { "GITCTL_FORGEJO_TOKEN=" LINES, "FORGEJO_TOKEN=" SHARED, NULL },
	  GIT_REMOTE, GET_VERSION,
	  NOTHING_SENT("git.fake.test", "GITCTL_FORGEJO_TOKEN", BAD_TEXT) },
	{ "environment-newline-at-end",
	  TWO_HOSTS "    api_url: \"@API@\"\n",
	  { "FORGEJO_TOKEN=" SHARED "\n", NULL }, GIT_REMOTE, GET_VERSION,
	  SENT_SHARED },
	/* another host never gets it, so it does not matter there */
	{ "environment-second-host",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: second.fake.test, api_url: \"@API@\" }\n",
	  { "FORGEJO_TOKEN=" LINES, NULL }, SECOND_REMOTE, GET_VERSION,
	  SENT_BARE("/api/v1", "sending no token to second.fake.test") },
	{ "mirror-password-file", TWO_WITH("token_file: \"@DIR@/lines\""),
	  GITLAB_ENV, MIRROR_ADD(TWO_URL),
	  NOTHING_SENT("'two.fake.test'", "@DIR@/lines", BAD_TEXT) },
	{ "mirror-password-environment", PLAIN_TWO,
	  { "GITLAB_TOKEN=" LINES, NULL }, MIRROR_ADD(ONE_URL),
	  NOTHING_SENT("one.fake.test", "GITLAB_TOKEN", BAD_TEXT) }
};

/* --verbose, and not a dry run: bodies are shown without the password */
#define MASKED \
	"[http] body: ", "\"remote_password\":\"***\"", NULL
static const CredentialCase verbose_mirror_cases[] = {
	{ "add", TWO_WITH("token: " OWN), GITLAB_ENV, GIT_REMOTE,
	  { "--verbose", "mirror", "add", "--no-create-repo", "--url",
	    TWO_URL, NULL }, MIRROR_POST, { PASSWORD(OWN), NULL }, FALSE,
	  { MASKED }, 0 },
	{ "add-option", PLAIN_TWO, { NULL }, GIT_REMOTE,
	  { "--verbose", "mirror", "add", "--no-create-repo", "--url",
	    TWO_URL, "--token=" OWN, NULL }, MIRROR_POST,
	  { PASSWORD(OWN), NULL }, FALSE, { MASKED }, 0 },
	{ "mirror-to", TWO_WITH("api_url: \"@API@\", token: " OWN),
	  GITLAB_ENV, GIT_REMOTE, { "--verbose", "repo", "create",
	  "acme/tools", "--mirror-to=" TWO_URL, NULL },
	  "POST /api/v1/orgs/acme/repos\n"
	  "GET /api/v1/repos/acme/tools\n"
	  "GET /api/v1/namespaces/dst\n"
	  "POST /api/v1/projects\n"
	  "PUT /api/v1/projects/dst/copy\n"
	  "POST /api/v1/repos/acme/tools/push_mirrors\n",
	  { PASSWORD(OWN), NULL }, FALSE, { MASKED }, 0 },
	{ "mirror-back", PLAIN_TWO, GITLAB_ENV, GIT_REMOTE,
	  { "--verbose", "repo", "migrate", "https://one.fake.test/src/tools",
	    "--to=forgejo", "--owner=acme", "--mirror-back", NULL },
	  MIGRATE_POSTS, { PASSWORD(SHARED), NULL }, TRUE, { MASKED }, 0 }
};

/* @text with the fixture's values for @API@, @GW@ and @DIR@ */
static gchar *
credential_text(Fixture *fx, const gchar *text)
{
	g_autoptr(GString) out = NULL;
	g_autofree gchar *origin = NULL;
	g_autofree gchar *api = NULL;
	GSList *uris;

	uris = soup_server_get_uris(fx->server);
	origin = g_strdup_printf("http://127.0.0.1:%u",
		g_uri_get_port((GUri *)uris->data));
	api = g_strconcat(origin, "/api/v1", NULL);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);

	out = g_string_new(text);
	g_string_replace(out, "@API@", api, 0);
	g_string_replace(out, "@GW@", origin, 0);
	g_string_replace(out, "@DIR@", fx->tmpdir, 0);
	return g_string_free((GString *)g_steal_pointer(&out), FALSE);
}

static void
credential_setup(Fixture *fx, gconstpointer data)
{
	const CredentialCase *c = data;
	static const struct {
		const gchar *name;
		const gchar *text;
		gint         mode;
	} files[] = {
		{ "good", "  " OWN "\n", 0600 },
		{ "empty", "", 0600 },
		{ "blank", " \n\t\n", 0600 },
		{ "unreadable", OWN "\n", 0000 },
		{ "lines", LINES "\n", 0600 }
	};
	g_autofree gchar *config = NULL;
	g_autofree gchar *config_path = NULL;
	gsize i;

	fixture_setup(fx, NULL);
	if (strstr(c->requests != NULL ? c->requests : "",
	           "/namespaces/dst\n") != NULL)
		fx->namespace_reply = "{\"id\":5,\"full_path\":\"dst\"}";
	fx->create_reply = "{\"full_name\":\"acme/tools\"}";
	fx->env = c->env;

	for (i = 0; i < G_N_ELEMENTS(files); i++) {
		g_autofree gchar *path = NULL;

		path = g_build_filename(fx->tmpdir, files[i].name, NULL);
		g_assert_true(g_file_set_contents(
			path, files[i].text, -1, NULL));
		g_assert_cmpint(g_chmod(path, files[i].mode), ==, 0);
	}

	config = credential_text(fx, c->config);
	config_path = g_build_filename(
		fx->tmpdir, "xdg", "gitctl", "config.yaml", NULL);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));
	run_git(fx->git_dir, "remote", "set-url", "origin", c->remote);
}

static void
test_credential_case(Fixture *fx, gconstpointer data)
{
	const CredentialCase *c = data;
	gboolean own;
	guint i;

	if (g_strcmp0(c->name, "unreadable") == 0 && geteuid() == 0) {
		g_test_skip("root can read every file");
		return;
	}

	run_gitctl_without_token(fx, c->args);

	/* first of all: where the forge-level token went */
	if ((strstr(fx->raw->str, SHARED) != NULL) != c->shared)
		g_error("forge-level token %s sent:\n%s",
			c->shared ? "not" : "was", fx->raw->str);
	own = FALSE;
	for (i = 0; c->raw[i] != NULL; i++) {
		own = own || strstr(c->raw[i], OWN) != NULL;
		if (strstr(fx->raw->str, c->raw[i]) == NULL)
			g_error("not sent: %s\n%s\n%s", c->raw[i],
				fx->raw->str, fx->err);
	}
	if (!own && strstr(fx->raw->str, OWN) != NULL)
		g_error("a host's own token was sent:\n%s", fx->raw->str);
	for (i = 0; c->err[i] != NULL; i++) {
		g_autofree gchar *part = NULL;

		part = credential_text(fx, c->err[i]);
		if (strstr(fx->err, part) == NULL)
			g_error("not in stderr: %s\n%s", part, fx->err);
	}
	/* NULL: only that there was one */
	if (c->requests != NULL)
		g_assert_cmpstr(fx->requests->str, ==, c->requests);
	else
		g_assert_cmpuint(fx->requests->len, >, 0);
	g_assert_cmpint(fx->status, ==, c->status);

	g_assert_null(strstr(fx->err, SHARED));
	g_assert_null(strstr(fx->err, OWN));
	g_assert_null(strstr(fx->out, SHARED));
	g_assert_null(strstr(fx->out, OWN));
	g_assert_null(strstr(fx->err, "X-Evil"));
}

static void
add_credential_cases(
	const gchar          *prefix,
	const CredentialCase *cases,
	gsize                 n_cases
){
	gsize i;

	for (i = 0; i < n_cases; i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat(prefix, cases[i].name, NULL);
		g_test_add(path, Fixture, &cases[i], credential_setup,
			test_credential_case, fixture_teardown);
	}
}

static void
add_credential_tests(void)
{
	add_credential_cases("/cli/shared-token/", shared_token_cases,
		G_N_ELEMENTS(shared_token_cases));
	add_credential_cases("/cli/own-token/", own_token_cases,
		G_N_ELEMENTS(own_token_cases));
	add_credential_cases("/cli/mirror-token/", mirror_token_cases,
		G_N_ELEMENTS(mirror_token_cases));
	add_credential_cases("/cli/record-token/", host_record_cases,
		G_N_ELEMENTS(host_record_cases));
	add_credential_cases("/cli/bad-token/", bad_token_cases,
		G_N_ELEMENTS(bad_token_cases));
	add_credential_cases("/cli/verbose-token/", verbose_mirror_cases,
		G_N_ELEMENTS(verbose_mirror_cases));
}

/* ── which variable is for Forgejo (VENTURE #991) ─────────────────── */

/* SHARED is a Gitea server's token here, OWN a Forgejo server's */
typedef struct {
	CredentialCase run;		/* first: credential_setup() reads it */
	guint refuse;			/* status of .../version, 0 is 200 */
	gboolean bare;			/* no request has Authorization */
	const gchar *whole_err;		/* exactly stderr, or NULL */
} ForgejoEnvCase;

#define BOTH_FORGES \
	"forges:\n  forgejo:\n    hosts: [git.fake.test]\n" \
	"    api_url: \"@API@\"\n" \
	"  gitea:\n    hosts: [tea.fake.test]\n" \
	"    api_url: \"@API@\"\n"
#define TEA_REMOTE "https://tea.fake.test/acme/tools.git"
#define GITEA_ENV { "GITEA_TOKEN=" SHARED, NULL }
#define BOTH_ENV { "GITEA_TOKEN=" SHARED, "FORGEJO_TOKEN=" OWN, NULL }
#define VERSION_ASKED "GET /api/v1/version\n"
#define NO_TOKEN_TEXT(status) \
	"error: {\"message\":\"refused by the test\"}\n" \
	"note: no token was sent, and a forge answers " status " for a " \
	"private repository without one. Set one of GITCTL_FORGEJO_TOKEN, " \
	"FORGEJO_TOKEN, or token or token_file under forges.forgejo in " \
	"the config."
#define RENAME_HINT \
	" GITEA_TOKEN is not used for Forgejo, set FORGEJO_TOKEN."
#define FORGEJO_MIRROR \
	MIRROR_ADD("https://git.fake.test/dst/copy.git")

static const ForgejoEnvCase forgejo_env_cases[] = {
	{ { "gitea-only-401", BOTH_FORGES, GITEA_ENV, GIT_REMOTE,
	    GET_VERSION, VERSION_ASKED, { NULL }, FALSE, { NULL }, 1 },
	  401, TRUE, NO_TOKEN_TEXT("401") RENAME_HINT "\n" },
	{ { "gitea-only-403", BOTH_FORGES, GITEA_ENV, GIT_REMOTE,
	    GET_VERSION, VERSION_ASKED, { NULL }, FALSE, { NULL }, 1 },
	  403, TRUE, NO_TOKEN_TEXT("403") RENAME_HINT "\n" },
	/* nothing to say about a request that works */
	{ { "gitea-only-success", BOTH_FORGES, GITEA_ENV, GIT_REMOTE,
	    GET_VERSION, VERSION_ASKED, { NULL }, FALSE, { NULL }, 0 },
	  0, TRUE, "" },
	{ { "no-gitea-401", BOTH_FORGES, { NULL }, GIT_REMOTE,
	    GET_VERSION, VERSION_ASKED, { NULL }, FALSE, { NULL }, 1 },
	  401, TRUE, NO_TOKEN_TEXT("401") "\n" },
	{ { "empty-gitea-401", BOTH_FORGES, { "GITEA_TOKEN=", NULL },
	    GIT_REMOTE, GET_VERSION, VERSION_ASKED, { NULL }, FALSE,
	    { NULL }, 1 },
	  401, TRUE, NO_TOKEN_TEXT("401") "\n" },
	{ { "gitea-only-mirror", BOTH_FORGES, GITEA_ENV, FORGEJO_MIRROR,
	    MIRROR_POST, { NULL }, FALSE, { NULL }, 0 },
	  0, TRUE, NULL },
	/* the same mirror does get a password from Forgejo's variable */
	{ { "both-mirror", BOTH_FORGES, BOTH_ENV, FORGEJO_MIRROR,
	    MIRROR_POST,
	    { "Authorization: token " OWN "\n", PASSWORD(OWN), NULL },
	    FALSE, { NULL }, 0 },
	  0, FALSE, NULL },
	/* one run, two forges, each with its own */
	{ { "both-gitea-to-forgejo", BOTH_FORGES, BOTH_ENV, TEA_REMOTE,
	    { "mirror", "add", "--no-create-repo", "--url",
	      "https://git.fake.test/dst/copy.git", NULL }, MIRROR_POST,
	    { "Authorization: token " SHARED "\n", PASSWORD(OWN), NULL },
	    TRUE, { NULL }, 0 },
	  0, FALSE, NULL },
	{ { "gitea-host", BOTH_FORGES, GITEA_ENV, TEA_REMOTE, GET_VERSION,
	    VERSION_ASKED, { "Authorization: token " SHARED "\n", NULL },
	    TRUE, { NULL }, 0 },
	  0, FALSE, "" },
	{ { "gitea-host-gitctl-wins", BOTH_FORGES,
	    { "GITEA_TOKEN=" SHARED, "GITCTL_GITEA_TOKEN=" OWN, NULL },
	    TEA_REMOTE, GET_VERSION, VERSION_ASKED,
	    { "Authorization: token " OWN "\n", NULL }, FALSE, { NULL }, 0 },
	  0, FALSE, "" }
};

static void
forgejo_env_setup(Fixture *fx, gconstpointer data)
{
	const ForgejoEnvCase *c = data;

	credential_setup(fx, &c->run);
	if (c->refuse != 0) {
		fx->refuse = "/version";
		fx->refuse_status = c->refuse;
	}
}

static void
test_forgejo_env_case(Fixture *fx, gconstpointer data)
{
	const ForgejoEnvCase *c = data;

	test_credential_case(fx, &c->run);
	if (c->bare) {
		g_assert_null(strstr(fx->raw->str, "Authorization"));
		g_assert_null(strstr(fx->raw->str, "remote_password"));
	}
	if (c->whole_err != NULL)
		g_assert_cmpstr(fx->err, ==, c->whole_err);
}

static void
add_forgejo_env_tests(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(forgejo_env_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/forgejo-env/",
			forgejo_env_cases[i].run.name, NULL);
		g_test_add(path, Fixture, &forgejo_env_cases[i],
			forgejo_env_setup, test_forgejo_env_case,
			fixture_teardown);
	}
}

/* ── repo list URL (VENTURE #947) ────────────────────────────────── */

/*
 * add_list_port:
 * @fx: the fixture
 *
 * Makes the fake server listen on one more port, so that it can stand
 * for several hosts with an origin each.
 *
 * Returns: the new port
 */
static guint
add_list_port(Fixture *fx)
{
	g_autoptr(GSocket) socket = NULL;
	g_autoptr(GInetAddress) loopback = NULL;
	g_autoptr(GSocketAddress) any_port = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GError) err = NULL;

	loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	any_port = g_inet_socket_address_new(loopback, 0);
	socket = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_DEFAULT, &err);
	g_assert_no_error(err);
	g_assert_true(g_socket_bind(socket, any_port, TRUE, &err));
	g_assert_no_error(err);
	g_assert_true(g_socket_listen(socket, &err));
	g_assert_no_error(err);
	bound = g_socket_get_local_address(socket, &err);
	g_assert_no_error(err);
	g_assert_true(soup_server_listen_socket(fx->server, socket, 0, &err));
	g_assert_no_error(err);

	return g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
}

/*
 * The hosts of the repo list tests, each with its own origin:
 *   0: git.fake.test, the Forgejo default host (and its ssh alias),
 *      with the forge-level token; the checkout's origin is here
 *   1: other.fake.test, a second Forgejo host with its own token, and
 *      lab.fake.test, the GitLab host, which is not GitLab's default
 *   2: bare.fake.test, a third Forgejo host without a token
 */
enum {
	LIST_MAIN,
	LIST_OTHER,
	LIST_BARE
};

static void
repo_list_setup(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autoptr(GError) err = NULL;
	gsize i;

	fixture_setup(fx, NULL);
	for (i = 0; i < G_N_ELEMENTS(fx->list_ports); i++)
		fx->list_ports[i] = add_list_port(fx);

	yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.fake.test\n"
		"      - host: other.fake.test\n"
		"        api_url: http://127.0.0.1:%u/api/v1\n"
		"        token: other-token\n"
		"      - host: bare.fake.test\n"
		"        api_url: http://127.0.0.1:%u/api/v1\n"
		"    default_host: git.fake.test\n"
		"    ssh_host: fake-ssh-alias\n"
		"    api_url: http://127.0.0.1:%u/api/v1\n"
		"    token: main-token\n"
		"  gitlab:\n"
		"    hosts:\n"
		"      - host: lab.fake.test\n"
		"        api_url: http://127.0.0.1:%u/api/v4\n"
		"        token: lab-token\n"
		"    default_host: lab-default.fake.test\n"
		"    api_url: http://127.0.0.1:%u/api/v4\n"
		"    token: lab-main-token\n",
		fx->list_ports[LIST_OTHER], fx->list_ports[LIST_BARE],
		fx->list_ports[LIST_MAIN], fx->list_ports[LIST_OTHER],
		fx->list_ports[LIST_MAIN]);
	path = g_build_filename(fx->tmpdir, "xdg", "gitctl", "config.yaml",
		NULL);
	g_assert_true(g_file_set_contents(path, yaml, -1, &err));
	g_assert_no_error(err);
}

/*
 * One request, to the server @port_index with exactly this token.
 * @token is the Authorization value, or PRIVATE-TOKEN when @gitlab.
 */
typedef struct {
	const gchar *name;
	const gchar *args[8];
	guint port_index;
	const gchar *raw_path;
	const gchar *token;
	gboolean gitlab;
} RepoListCase;

static const RepoListCase repo_list_cases[] = {
	{ "url-default-host",
	  { "repo", "list", "https://git.fake.test/acme", NULL },
	  LIST_MAIN, "/api/v1/users/acme/repos", "token main-token", FALSE },
	{ "url-other-host",
	  { "repo", "list", "https://other.fake.test/acme/", NULL },
	  LIST_OTHER, "/api/v1/users/acme/repos", "token other-token", FALSE },
	{ "url-host-ignores-case",
	  { "repo", "list", "https://Other.Fake.Test/acme", NULL },
	  LIST_OTHER, "/api/v1/users/acme/repos", "token other-token", FALSE },
	/* no token of another host is sent instead */
	{ "url-host-without-token",
	  { "repo", "list", "https://bare.fake.test/acme", NULL },
	  LIST_BARE, "/api/v1/users/acme/repos", NULL, FALSE },
	{ "url-ssh-host",
	  { "repo", "list", "https://fake-ssh-alias/acme", NULL },
	  LIST_MAIN, "/api/v1/users/acme/repos", "token main-token", FALSE },
	{ "url-of-repository",
	  { "repo", "list", "https://other.fake.test/acme/tools", NULL },
	  LIST_OTHER, "/api/v1/users/acme/repos", "token other-token", FALSE },
	{ "url-doubled-slash",
	  { "repo", "list", "https://other.fake.test//acme", NULL },
	  LIST_OTHER, "/api/v1/users/acme/repos", "token other-token", FALSE },
	{ "url-forge-agrees",
	  { "-f", "forgejo", "repo", "list", "https://other.fake.test/acme",
	    NULL },
	  LIST_OTHER, "/api/v1/users/acme/repos", "token other-token", FALSE },
	{ "url-gitlab-group",
	  { "repo", "list", "https://lab.fake.test/group", NULL },
	  LIST_OTHER, "/api/v4/groups/group/projects", "lab-token", TRUE },
	{ "url-gitlab-nested",
	  { "repo", "list", "https://lab.fake.test/group/sub/deep/", NULL },
	  LIST_OTHER, "/api/v4/groups/group%2Fsub%2Fdeep/projects",
	  "lab-token", TRUE },
	/* a default_host that is not repeated under hosts */
	{ "url-gitlab-default-host",
	  { "repo", "list", "https://lab-default.fake.test/group", NULL },
	  LIST_MAIN, "/api/v4/groups/group/projects", "lab-main-token", TRUE },
	{ "owner-gitlab-nested",
	  { "-f", "gitlab", "repo", "list", "group/sub", NULL },
	  LIST_MAIN, "/api/v4/groups/group%2Fsub/projects", "lab-main-token",
	  TRUE },
	/* unchanged forms */
	{ "owner",
	  { "repo", "list", "acme", NULL },
	  LIST_MAIN, "/api/v1/users/acme/repos", "token main-token", FALSE },
	{ "owner-option",
	  { "repo", "list", "--owner", "acme", NULL },
	  LIST_MAIN, "/api/v1/users/acme/repos", "token main-token", FALSE },
	{ "no-argument",
	  { "repo", "list", NULL },
	  LIST_MAIN, "/api/v1/user/repos", "token main-token", FALSE }
};

static void
test_repo_list_target(Fixture *fx, gconstpointer data)
{
	const RepoListCase *c = data;
	g_autofree gchar *want_host = NULL;
	g_autofree gchar *want_requests = NULL;

	run_gitctl_without_token(fx, c->args);

	g_assert_cmpint(fx->status, ==, 0);
	want_host = g_strdup_printf("127.0.0.1:%u",
		fx->list_ports[c->port_index]);
	g_assert_cmpstr(fx->seen_host, ==, want_host);
	g_assert_cmpstr(fx->seen_raw_path, ==, c->raw_path);
	g_assert_cmpstr(fx->seen_auth, ==, c->gitlab ? NULL : c->token);
	g_assert_cmpstr(fx->seen_gitlab_token, ==, c->gitlab ? c->token : NULL);

	/* and nothing else was asked */
	want_requests = g_strdup_printf("GET %s\n", fx->seen_path);
	g_assert_cmpstr(fx->requests->str, ==, want_requests);
}

/*
 * Which token a URL's host gets, with FORGEJO_TOKEN set as the shared
 * one.  No checkout's remote is on second.fake.test here.
 */
#define LIST_URL(host) { "repo", "list", "https://" host "/acme", NULL }
#define LIST_SENDS(token, shared) \
	"GET /api/v1/users/acme/repos\n", \
	{ "Authorization: token " token "\n", NULL }, shared, { NULL }, 0
/* second.fake.test under two forges, each with its own token */
#define LIST_TWO_FORGES \
	"forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n" \
	"      - { host: second.fake.test, api_url: \"@API@\", token: " OWN \
	" }\n" \
	"  gitea:\n    hosts:\n      - one.fake.test\n" \
	"      - { host: second.fake.test, api_url: \"@GW@/tea/api/v1\" }\n"

static const CredentialCase repo_list_token_cases[] = {
	{ "default-host", TWO_HOSTS "    api_url: \"@API@\"\n", FORGEJO_ENV,
	  SECOND_REMOTE, LIST_URL("git.fake.test"),
	  LIST_SENDS(SHARED, TRUE) },
	/* the ssh_host is the default_host, in any letter case */
	{ "ssh-host",
	  TWO_HOSTS "    ssh_host: git-ssh.fake.test\n"
	  "    api_url: \"@API@\"\n", FORGEJO_ENV,
	  SECOND_REMOTE, LIST_URL("Git-SSH.fake.test"),
	  LIST_SENDS(SHARED, TRUE) },
	{ "ssh-host-asks-default-host",
	  TWO_HOSTS "    ssh_host: git-ssh.fake.test\n", FORGEJO_ENV,
	  SECOND_REMOTE,
	  { "-n", "repo", "list", "https://Git-SSH.fake.test/acme", NULL },
	  "", { NULL }, FALSE,
	  { "[dry-run] GET https://git.fake.test/api/v1/users/acme/repos",
	    "auth: FORGEJO_TOKEN\n", NULL }, 0 },
	/* any other host does not get the shared token */
	{ "second-host",
	  SECOND_NO_URL("api_url: \"@GW@/two/api/v1\""), FORGEJO_ENV,
	  GIT_REMOTE, LIST_URL("second.fake.test"),
	  "GET /two/api/v1/users/acme/repos\n", { NULL }, FALSE,
	  { "note: sending no token to second.fake.test: ", NULL }, 0 },
	{ "second-host-config-token",
	  SECOND_NO_URL("api_url: \"@GW@/two/api/v1\"")
	  "    token: " SHARED "\n", { NULL },
	  GIT_REMOTE, LIST_URL("second.fake.test"),
	  "GET /two/api/v1/users/acme/repos\n", { NULL }, FALSE,
	  { "note: sending no token to second.fake.test: ", NULL }, 0 },
	{ "second-host-no-api-url", TWO_HOSTS, FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "repo", "list", "https://second.fake.test/acme", NULL },
	  "", { NULL }, FALSE,
	  { "[dry-run] GET https://second.fake.test/api/v1/users/acme/repos",
	    "auth: none (forge token withheld", NULL }, 0 },
	/* its own token goes to its own address */
	{ "second-host-own-token", SECOND_ENTRY("token: " OWN), FORGEJO_ENV,
	  GIT_REMOTE, LIST_URL("second.fake.test"),
	  LIST_SENDS(OWN, FALSE) },
	{ "second-host-ignores-case",
	  SECOND_ENTRY("token_file: \"@DIR@/good\""), FORGEJO_ENV,
	  GIT_REMOTE, LIST_URL("SECOND.Fake.Test"),
	  LIST_SENDS(OWN, FALSE) },
	{ "second-host-own-token-no-api-url",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: second.fake.test, token: " OWN " }\n",
	  FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "repo", "list", "https://second.fake.test/acme", NULL },
	  "", { NULL }, FALSE,
	  { "[dry-run] GET https://second.fake.test/api/v1/users/acme/repos",
	    "auth: host entry token\n", NULL }, 0 },
	/* that would go to the default_host's api_url: nothing is sent */
	{ "second-host-own-token-needs-api-url",
	  SECOND_NO_URL("token: " OWN), FORGEJO_ENV,
	  GIT_REMOTE, LIST_URL("second.fake.test"), "", { NULL }, FALSE,
	  { "'second.fake.test'", "Set api_url on the entry", NULL }, 1 },
	{ "second-host-bad-token-file",
	  SECOND_ENTRY("token_file: \"@DIR@/missing\""), FORGEJO_ENV,
	  GIT_REMOTE, LIST_URL("second.fake.test"), "", { NULL }, FALSE,
	  { "'second.fake.test'", "@DIR@/missing", NULL }, 1 },
	/* listed under two forges: the last one, or the one of --forge */
	{ "two-forges-last-wins", LIST_TWO_FORGES,
	  { "GITEA_TOKEN=" SHARED, NULL },
	  GIT_REMOTE, LIST_URL("second.fake.test"),
	  "GET /tea/api/v1/users/acme/repos\n", { NULL }, FALSE,
	  { "note: sending no token to second.fake.test: the forges.gitea",
	    NULL }, 0 },
	{ "two-forges-forge-picks", LIST_TWO_FORGES, FORGEJO_ENV,
	  GIT_REMOTE,
	  { "--forge", "forgejo", "repo", "list",
	    "https://Second.fake.test/acme", NULL },
	  LIST_SENDS(OWN, FALSE) },
	{ "two-forges-forge-last", LIST_TWO_FORGES,
	  { "GITEA_TOKEN=" SHARED, NULL }, GIT_REMOTE,
	  { "repo", "list", "https://second.fake.test/acme", "--forge",
	    "gitea", NULL },
	  "GET /tea/api/v1/users/acme/repos\n", { NULL }, FALSE,
	  { "note: sending no token to second.fake.test: the forges.gitea",
	    NULL }, 0 },
	{ "two-forges-neither", LIST_TWO_FORGES, FORGEJO_ENV, GIT_REMOTE,
	  { "--forge", "gitlab", "repo", "list",
	    "https://second.fake.test/acme", NULL },
	  "", { NULL }, FALSE,
	  { "host 'second.fake.test' is a gitea host", NULL }, 1 },

	/* the forge-level api_url is another server than second.fake.test */
	{ "second-host-needs-api-url",
	  TWO_HOSTS "    api_url: \"@API@\"\n    token: " SHARED "\n",
	  { NULL }, GIT_REMOTE, LIST_URL("second.fake.test"),
	  "", { NULL }, FALSE,
	  { "'second.fake.test' has no api_url", "Set api_url on the entry",
	    NULL }, 1 },
	{ "second-host-needs-api-url-with-forge",
	  TWO_HOSTS "    api_url: \"@API@\"\n", FORGEJO_ENV, GIT_REMOTE,
	  { "-f", "forgejo", "repo", "list", "https://second.fake.test/acme",
	    NULL },
	  "", { NULL }, FALSE,
	  { "'second.fake.test' has no api_url", NULL }, 1 },
	/* said on the entry, the same address is meant */
	{ "second-host-same-api-url", SECOND_NO_URL("api_url: \"@API@\""),
	  FORGEJO_ENV, GIT_REMOTE, LIST_URL("second.fake.test"),
	  LIST_SENDS(SHARED, TRUE) },
	{ "unlisted-host-with-forge",
	  TWO_HOSTS "    api_url: \"@API@\"\n", FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "-f", "forgejo", "repo", "list",
	    "https://third.fake.test/acme", NULL },
	  "", { NULL }, FALSE,
	  { "[dry-run] GET https://third.fake.test/api/v1/users/acme/repos",
	    "auth: none (forge token withheld", NULL }, 0 },
	/* a checkout's remote on that host still uses the forge's api_url */
	{ "second-host-remote",
	  TWO_HOSTS "    api_url: \"@API@\"\n", FORGEJO_ENV, SECOND_REMOTE,
	  { "repo", "list", "acme", NULL }, LIST_SENDS(SHARED, TRUE) },

	/* the port of the URL is not used */
	{ "port-with-api-url",
	  TWO_HOSTS "    api_url: \"@API@\"\n", FORGEJO_ENV, SECOND_REMOTE,
	  LIST_URL("git.fake.test:1"), LIST_SENDS(SHARED, TRUE) },
	{ "port-without-api-url", TWO_HOSTS, FORGEJO_ENV, GIT_REMOTE,
	  { "-n", "repo", "list", "https://second.fake.test:8443/acme",
	    NULL },
	  "", { NULL }, FALSE,
	  { "[dry-run] GET https://second.fake.test/api/v1/users/acme/repos",
	    NULL }, 0 },
	/* the ssh_host is the default_host, whatever its entry says */
	{ "ssh-host-own-token",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - { host: git-ssh.fake.test, token: " OWN " }\n"
	  "    ssh_host: git-ssh.fake.test\n    api_url: \"@API@\"\n",
	  FORGEJO_ENV, SECOND_REMOTE, LIST_URL("git-ssh.fake.test"),
	  LIST_SENDS(SHARED, TRUE) },
	/* GITCTL_FORGE is --forge */
	{ "environment-forge-picks", LIST_TWO_FORGES,
	  { "GITCTL_FORGE=forgejo", "FORGEJO_TOKEN=" SHARED, NULL },
	  GIT_REMOTE, LIST_URL("second.fake.test"),
	  LIST_SENDS(OWN, FALSE) },
	{ "environment-forge-differs", LIST_TWO_FORGES,
	  { "GITCTL_FORGE=gitlab", "FORGEJO_TOKEN=" SHARED, NULL },
	  GIT_REMOTE, LIST_URL("second.fake.test"), "", { NULL }, FALSE,
	  { "host 'second.fake.test' is a gitea host", "GITCTL_FORGE", NULL },
	  1 }
};

/* An owner is one path segment, whatever is in it. */
#define OWNER_CASE(forge, limit, name, arg, decoded, encoded) \
	{ forge "-" name, \
	  "forges:\n  " forge ":\n    hosts: [git.fake.test]\n" \
	  "    api_url: \"@API@\"\n", { NULL }, GIT_REMOTE, \
	  { "repo", "list", arg, NULL }, \
	  "GET /api/v1/users/" decoded "/repos\n", \
	  { "/api/v1/users/" encoded "/repos?" limit "=30", NULL }, FALSE, \
	  { NULL }, 0 }
#define OWNER_CASES(forge, limit) \
	OWNER_CASE(forge, limit, "query", "https://git.fake.test/a%3Fx=1", \
		"a?x=1", "a%3Fx%3D1"), \
	OWNER_CASE(forge, limit, "fragment", "https://git.fake.test/a%23b", \
		"a#b", "a%23b"), \
	OWNER_CASE(forge, limit, "slash", "https://git.fake.test/a%2Fb/tools", \
		"a/b", "a%2Fb"), \
	OWNER_CASE(forge, limit, "plain-query", "a?x=1", "a?x=1", "a%3Fx%3D1"), \
	OWNER_CASE(forge, limit, "plain-slash", "a/b", "a/b", "a%2Fb")

static const CredentialCase repo_list_owner_cases[] = {
	OWNER_CASES("github", "per_page"),
	OWNER_CASES("forgejo", "limit"),
	OWNER_CASES("gitea", "limit")
};

/* Refused with exit status 1 and no request; @err_part names why. */
static const RepoRefusalCase repo_list_refusal_cases[] = {
	{ "unknown-host",
	  { "repo", "list", "https://unknown.fake.test/acme", NULL },
	  "host 'unknown.fake.test' is not a configured forge" },
	{ "host-after-userinfo",
	  { "repo", "list", "https://git.fake.test@unknown.fake.test/acme",
	    NULL },
	  "host 'unknown.fake.test' is not a configured forge" },
	{ "bad-url",
	  { "repo", "list", "https://git.fake.test:port/acme", NULL },
	  "could not parse the URL" },
	{ "no-host", { "repo", "list", "https:///acme", NULL },
	  "the URL has no host" },
	{ "no-owner", { "repo", "list", "https://other.fake.test", NULL },
	  "host 'other.fake.test' names no owner" },
	{ "no-owner-slash",
	  { "repo", "list", "https://other.fake.test//", NULL },
	  "host 'other.fake.test' names no owner" },
	{ "no-owner-gitlab",
	  { "repo", "list", "https://lab.fake.test/", NULL },
	  "host 'lab.fake.test' names no owner" },
	{ "dot-owner",
	  { "repo", "list", "https://other.fake.test/acme/%2e%2e", NULL },
	  "host 'other.fake.test' names no owner" },
	{ "dot-owner-first",
	  { "repo", "list", "https://other.fake.test/%2E%2e/acme", NULL },
	  "host 'other.fake.test' names no owner" },
	{ "dot-owner-single",
	  { "repo", "list", "https://other.fake.test/%2e", NULL },
	  "host 'other.fake.test' names no owner" },
	{ "dot-owner-literal",
	  { "repo", "list", "https://other.fake.test/..", NULL },
	  "host 'other.fake.test' names no owner" },
	{ "dot-literal-between",
	  { "repo", "list", "https://other.fake.test/a/../acme", NULL },
	  "host 'other.fake.test' names no owner" },
	{ "dot-gitlab-component",
	  { "repo", "list", "https://lab.fake.test/group/%2e%2e/sub", NULL },
	  "host 'lab.fake.test' names no owner" },
	{ "dot-gitlab-encoded-slash",
	  { "repo", "list", "https://lab.fake.test/group%2f..%2fsub", NULL },
	  "host 'lab.fake.test' names no owner" },
	{ "plain-dot", { "repo", "list", ".", NULL },
	  "cannot name an owner" },
	{ "plain-dot-dot", { "repo", "list", "..", NULL },
	  "cannot name an owner" },
	{ "plain-dot-dot-encoded", { "repo", "list", "%2e%2E", NULL },
	  "cannot name an owner" },
	{ "option-dot-dot", { "repo", "list", "--owner", "..", NULL },
	  "cannot name an owner" },
	{ "plain-gitlab-component",
	  { "-f", "gitlab", "repo", "list", "group/../sub", NULL },
	  "cannot name an owner" },
	/* a decoded host is not always a hostname */
	{ "host-with-path",
	  { "-f", "gitlab", "repo", "list",
	    "https://lab.fake.test%2Fapi%2Fv4%2Fuser%3Fx=/g", NULL },
	  "the host of the URL is not a hostname" },
	{ "host-with-userinfo",
	  { "-f", "gitlab", "repo", "list",
	    "https://evil.test%40lab.fake.test/g", NULL },
	  "the host of the URL is not a hostname" },
	{ "host-with-control-characters",
	  { "repo", "list", "https://evil.test%1b]0;x%07/g", NULL },
	  "the host of the URL is not a hostname" },
	{ "host-ipv6",
	  { "-f", "forgejo", "repo", "list", "https://[::1]/acme", NULL },
	  "the host of the URL is not a hostname" },
	{ "password-bad-port",
	  { "repo", "list", "https://user:SECRETPW@lab.fake.test:bad/g",
	    NULL },
	  "could not parse the URL" },
	{ "password-no-host",
	  { "repo", "list", "https://user:SECRETPW@/g", NULL },
	  "the URL has no host" },
	{ "forge-differs",
	  { "-f", "forgejo", "repo", "list", "https://lab.fake.test/group",
	    NULL },
	  "host 'lab.fake.test' is a gitlab host" },
	{ "late-forge-differs",
	  { "repo", "list", "https://other.fake.test/acme", "-f", "gitlab",
	    NULL },
	  "host 'other.fake.test' is a forgejo host" }
};

/*
 * --forge says what an unlisted host is: its own origin is asked, and
 * the forge's token stays home.  Dry-run, since the name has no server.
 */
static void
test_repo_list_unlisted_with_forge(Fixture *fx, gconstpointer data)
{
	const gchar *args[] = {
		"-n", "-f", "forgejo", "repo", "list",
		"https://unlisted.fake.test/acme", NULL
	};

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	g_assert_cmpstr(fx->requests->str, ==, "");
	g_assert_nonnull(strstr(fx->err,
		"GET https://unlisted.fake.test/api/v1/users/acme/repos"));
	g_assert_nonnull(strstr(fx->err, "auth: none (forge token withheld"));
}

/* The checkout's remote does not matter, even one with no host. */
static void
test_repo_list_url_in_local_clone(Fixture *fx, gconstpointer data)
{
	g_autofree gchar *want_host = NULL;
	const gchar *args[] = {
		"repo", "list", "https://other.fake.test/acme", NULL
	};

	run_git(fx->git_dir, "remote", "set-url", "origin", "/srv/git/x.git");
	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 0);
	want_host = g_strdup_printf("127.0.0.1:%u",
		fx->list_ports[LIST_OTHER]);
	g_assert_cmpstr(fx->seen_host, ==, want_host);
	g_assert_cmpstr(fx->seen_auth, ==, "token other-token");
}

static void
add_repo_list_tests(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(repo_list_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-list/", repo_list_cases[i].name,
			NULL);
		g_test_add(path, Fixture, &repo_list_cases[i],
			repo_list_setup, test_repo_list_target,
			fixture_teardown);
	}
	for (i = 0; i < G_N_ELEMENTS(repo_list_refusal_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/repo-list-refusal/",
			repo_list_refusal_cases[i].name, NULL);
		g_test_add(path, Fixture, &repo_list_refusal_cases[i],
			repo_list_setup, test_repo_verb_refusal,
			fixture_teardown);
	}
	add_credential_cases("/cli/repo-list-token/", repo_list_token_cases,
		G_N_ELEMENTS(repo_list_token_cases));
	add_credential_cases("/cli/repo-list-owner/", repo_list_owner_cases,
		G_N_ELEMENTS(repo_list_owner_cases));
	g_test_add("/cli/repo-list/url-unlisted-with-forge", Fixture, NULL,
		repo_list_setup, test_repo_list_unlisted_with_forge,
		fixture_teardown);
	g_test_add("/cli/repo-list/url-in-local-clone", Fixture, NULL,
		repo_list_setup, test_repo_list_url_in_local_clone,
		fixture_teardown);
}

/* ── redirects (VENTURE #952, #958) ─────────────────────────────────────── */

/*
 * The fake forge listens on two ports, which makes three servers:
 *   @MAIN@   http://127.0.0.1:PORT, the forge that has the token
 *   @OTHER@  http://127.0.0.1:PORT2, another port
 *   @NAMED@  http://localhost:PORT, another host
 * A request is logged as "SERVER METHOD PATH CREDENTIAL BODY", with the
 * token header's value as CREDENTIAL and "-" for what is not there.  An
 * Authorization header beside GitLab's own follows after a "+".
 */
typedef struct {
	const gchar *at;		/* "SERVER PATH" that redirects */
	guint status;
	const gchar *location;		/* NULL is an answer without one */
} RedirectStep;

typedef struct {
	const gchar *name;
	const gchar *args[10];
	RedirectStep steps[3];
	const gchar *requests;		/* TOKEN is the forge's own header */
	gint status;
	const gchar *err[4];		/* parts of stderr, with @OTHER@ */
	guint end_status;		/* answer at .../end, 0 is a 200 */
} RedirectCase;

/* the same with another api_url than @MAIN@/api/v1 */
typedef struct {
	RedirectCase c;
	const gchar *api_url;
	gboolean no_token;		/* gitctl has none */
	gboolean start_asks;		/* .../start wants a password first */
	gboolean own_entry;		/* api_url is on the host's own entry */
} RedirectUrlCase;

typedef struct {
	const gchar *forge;
	const gchar *env;
	const gchar *header;		/* the header with the token */
	const gchar *value;
} RedirectForge;

typedef struct {
	const RedirectForge *forge;
	const RedirectCase *c;
	const RedirectUrlCase *url;	/* or NULL */
} RedirectRun;

/* in the target's user info and query, and in a request body */
#define TARGET_SECRET "hunter2"
#define BODY_SECRET "bodysecret"
#define SECRET_BODY "{\"remote_password\":\"" BODY_SECRET "\"}"
#define SECRET_TARGET(server) \
	"http://bob:" TARGET_SECRET "@" server "/api/v1/end?sig=" TARGET_SECRET

/* user info in the api_url, and what libsoup makes of it */
#define USER_SECRET "alicepw"
#define USER_API "http://alice:" USER_SECRET "@@MAINHOST@/api/v1"
#define USER_BASIC "Basic YWxpY2U6YWxpY2Vwdw=="
/* a target whose host GUri or libsoup does not take; no signal, no CRITICAL */
#define BAD_HOST(host) \
	GET_START, FROM_START(302, "http://" host "/x?s=" TARGET_SECRET), \
	"main GET /api/v1/start TOKEN -\n", 1, \
	{ "error: ", "@MAIN@ redirects (HTTP 302) to something that is not a " \
	  "usable", NULL }, 0
/* the same in the config: nothing is sent */
#define BAD_API_URL(name, address) \
	{ { name, GET_START, { { NULL, 0, NULL } }, "", 1, \
	    { "error: ", "Invalid HTTP request URL", "forges.gitlab", NULL }, \
	    0 }, address, FALSE, FALSE, FALSE }

#define GET_START { "api", "GET", "/start", NULL }
#define SEND_BODY(method) \
	{ "--verbose", "api", method, "/start", "--body", SECRET_BODY, NULL }
#define FROM_START(status, location) \
	{ { "main /api/v1/start", status, location } }
#define NOT_REPEATED(method) \
	"main " method " /api/v1/start TOKEN " SECRET_BODY "\n", 1, \
	{ "error: ", "to another server, @OTHER@: not followed", NULL }, 0

/*
 * A write to .../start, with a secret in its body, and what the server
 * got.  The name of a row says the method and the status.
 */
#define SENT(method, path, credential) \
	"main " method " " path " " credential " " SECRET_BODY "\n"
#define WRITE(method, status, name) \
	method "-" #status "-" name, SEND_BODY(method)
/* 307 and 308: the same request again, with the token */
#define REPEATED(method, status) \
	{ WRITE(method, status, "same-address"), \
	  FROM_START(status, "/api/v1/end"), \
	  SENT(method, "/api/v1/start", "TOKEN") \
	  SENT(method, "/api/v1/end", "TOKEN"), 0, \
	  { "[http] redirect (HTTP " #status "): " method \
	    " @MAIN@, auth: same token\n", NULL }, 0 }
/* 303: the answer is elsewhere */
#define ANSWER_ELSEWHERE(method) \
	{ WRITE(method, 303, "same-address"), \
	  FROM_START(303, "/api/v1/end"), \
	  SENT(method, "/api/v1/start", "TOKEN") \
	  "main GET /api/v1/end TOKEN -\n", 0, { NULL }, 0 }
/* one request, and an error that shows no more than the target's origin */
#define STOPPED(method, status) \
	SENT(method, "/api/v1/start", "TOKEN"), 1, \
	{ "error: ", "@MAIN@ redirects (HTTP " #status ") the " method \
	  " request to @MAIN@", ": gitctl did not repeat it there. Check " \
	  "whether the repository was moved or renamed\n", NULL }, 0
#define NOT_AS_GET(method, status) \
	{ WRITE(method, status, "same-address"), \
	  FROM_START(status, "/api/v1/end?s=" TARGET_SECRET), \
	  STOPPED(method, status) }
#define OTHER_API(method, status) \
	{ WRITE(method, status, "other-api-path"), \
	  FROM_START(status, "/b/api/v1/end?s=" TARGET_SECRET), \
	  STOPPED(method, status) }
#define EVERY_STATUS(method) \
	NOT_AS_GET(method, 301), NOT_AS_GET(method, 302), \
	ANSWER_ELSEWHERE(method), \
	REPEATED(method, 307), REPEATED(method, 308), \
	OTHER_API(method, 307), OTHER_API(method, 308)
/* after a 303 the write may have been done */
#define HANDLED(method) \
	"error: failed to execute API command: the server may have handled " \
	"the " method " request"
#define LOGIN_PAGE(method) \
	{ WRITE(method, 303, "login"), \
	  FROM_START(303, "/login?s=" TARGET_SECRET), \
	  SENT(method, "/api/v1/start", "TOKEN"), 1, \
	  { HANDLED(method), "@MAIN@ redirects (HTTP 303) to @MAIN@, but not", \
	    NULL }, 0 }
#define PASSWORD_ASKED(method) \
	{ { "user-info-asked-" method, \
	    { "api", method, "/start", "--body", SECRET_BODY, NULL }, \
	    { { NULL, 0, NULL } }, \
	    SENT(method, "/api/v1/start", "-") \
	    SENT(method, "/api/v1/start", USER_BASIC), 0, { NULL }, 0 }, \
	  USER_API, TRUE, TRUE, FALSE }
/* a 3xx that leads nowhere */
#define NO_ANSWER(method, status, location, text) \
	{ WRITE(method, status, "no-answer"), FROM_START(status, location), \
	  SENT(method, "/api/v1/start", "TOKEN"), 1, \
	  { "error: ", text, NULL }, 0 }

static const RedirectForge redirect_forges[] = {
	{ "github", "GITHUB_TOKEN=" SHARED, "Authorization",
	  "Bearer " SHARED },
	{ "gitlab", "GITLAB_TOKEN=" SHARED, "PRIVATE-TOKEN", SHARED },
	{ "forgejo", "FORGEJO_TOKEN=" SHARED, "Authorization",
	  "token " SHARED },
	{ "gitea", "GITEA_TOKEN=" SHARED, "Authorization", "token " SHARED }
};

/* which hop gets the token; for each forge */
static const RedirectCase redirect_token_cases[] = {
	{ "other-port", GET_START, FROM_START(302, "@OTHER@/api/v1/end"),
	  "main GET /api/v1/start TOKEN -\n"
	  "other GET /api/v1/end - -\n", 0, { NULL }, 0 },
	{ "other-host", GET_START, FROM_START(302, "@NAMED@/api/v1/end"),
	  "main GET /api/v1/start TOKEN -\n"
	  "named GET /api/v1/end - -\n", 0, { NULL }, 0 },
	/* a renamed repository: the token goes along */
	{ "same-address", GET_START, FROM_START(301, "@MAIN@/api/v1/end"),
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /api/v1/end TOKEN -\n", 0, { NULL }, 0 },
	{ "same-address-relative", GET_START,
	  FROM_START(307, "/api/v1/end?page=2"),
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /api/v1/end TOKEN -\n", 0, { NULL }, 0 },
	/* one gateway, two forges */
	{ "other-api-path", GET_START, FROM_START(302, "/b/api/v1/end"),
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /b/api/v1/end - -\n", 0, { NULL }, 0 },
	/* below the API path as text only: libsoup resolves the dots */
	{ "other-api-path-encoded-dots", GET_START,
	  FROM_START(302, "/api/v1/%2e%2e/%2e%2e/b/end"),
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /b/end - -\n", 0, { NULL }, 0 },
	/* once gone, the token does not come back */
	{ "chain-back", GET_START,
	  { { "main /api/v1/start", 302, "@OTHER@/api/v1/middle" },
	    { "other /api/v1/middle", 302, "@MAIN@/api/v1/end" } },
	  "main GET /api/v1/start TOKEN -\n"
	  "other GET /api/v1/middle - -\n"
	  "main GET /api/v1/end - -\n", 0, { NULL }, 0 },
	{ "chain-back-same-origin", GET_START,
	  { { "main /api/v1/start", 302, "/b/middle" },
	    { "main /b/middle", 302, "/api/v1/end" } },
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /b/middle - -\n"
	  "main GET /api/v1/end - -\n", 0, { NULL }, 0 }
};

/* the rest does not depend on the forge */
static const RedirectCase redirect_cases[] = {
	/* a request with a body, or a write, stays with its server */
	{ "post-307", SEND_BODY("POST"),
	  FROM_START(307, "@OTHER@/api/v1/end"), NOT_REPEATED("POST") },
	{ "post-308", SEND_BODY("POST"),
	  FROM_START(308, "@OTHER@/api/v1/end"), NOT_REPEATED("POST") },
	{ "post-302", SEND_BODY("POST"),
	  FROM_START(302, "@OTHER@/api/v1/end"), NOT_REPEATED("POST") },
	{ "post-303", SEND_BODY("POST"),
	  FROM_START(303, "@OTHER@/api/v1/end"), NOT_REPEATED("POST") },
	{ "put-307", SEND_BODY("PUT"),
	  FROM_START(307, "@OTHER@/api/v1/end"), NOT_REPEATED("PUT") },
	{ "patch-307", SEND_BODY("PATCH"),
	  FROM_START(307, "@OTHER@/api/v1/end"), NOT_REPEATED("PATCH") },
	{ "get-with-body-302", SEND_BODY("GET"),
	  FROM_START(302, "@OTHER@/api/v1/end"), NOT_REPEATED("GET") },
	{ "get-with-body-307", SEND_BODY("GET"),
	  FROM_START(307, "@OTHER@/api/v1/end"), NOT_REPEATED("GET") },
	{ "delete-307", { "api", "DELETE", "/start", NULL },
	  FROM_START(307, "@OTHER@/api/v1/end"),
	  "main DELETE /api/v1/start TOKEN -\n", 1,
	  { "error: ", "@OTHER@: not followed", NULL }, 0 },
	{ "webhook-307",
	  { "--verbose", "webhook", "create", "--url", "https://x.test/hook",
	    "--secret", BODY_SECRET, NULL },
	  { { "main /api/v1/repos/lightsite/journeys/hooks", 307,
	      "@OTHER@/api/v1/end" } },
	  NULL, 1, { "@OTHER@: not followed", NULL }, 0 },

	/* a write on its own server is repeated as it is, or is an error */
	EVERY_STATUS("POST"),
	EVERY_STATUS("PUT"),
	EVERY_STATUS("PATCH"),
	EVERY_STATUS("DELETE"),
	{ "delete-307-no-body", { "api", "DELETE", "/start", NULL },
	  FROM_START(307, "/api/v1/end"),
	  "main DELETE /api/v1/start TOKEN -\n"
	  "main DELETE /api/v1/end TOKEN -\n", 0, { NULL }, 0 },
	{ "delete-307-no-body-other-api-path",
	  { "api", "DELETE", "/start", NULL }, FROM_START(307, "/b/end"),
	  "main DELETE /api/v1/start TOKEN -\n", 1,
	  { "the DELETE request to @MAIN@", NULL }, 0 },
	/* below the API path as text only */
	{ "post-307-encoded-dots", SEND_BODY("POST"),
	  FROM_START(307, "/api/v1/%2e%2e/%2e%2e/b/end"),
	  STOPPED("POST", 307) },
	/* a GET with a body keeps it, so it needs the same address */
	{ "get-with-body-307-same-address", SEND_BODY("GET"),
	  FROM_START(307, "/api/v1/end"),
	  SENT("GET", "/api/v1/start", "TOKEN")
	  SENT("GET", "/api/v1/end", "TOKEN"), 0, { NULL }, 0 },
	{ "get-with-body-307-other-api-path", SEND_BODY("GET"),
	  FROM_START(307, "/b/end"), STOPPED("GET", 307) },
	{ "get-with-body-302-other-api-path", SEND_BODY("GET"),
	  FROM_START(302, "/b/end"), STOPPED("GET", 302) },
	/* `api` takes a method in small letters and sends it in capitals */
	{ "get-small-letters", { "api", "get", "/start", NULL },
	  FROM_START(302, "/api/v1/end"),
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /api/v1/end TOKEN -\n", 0, { NULL }, 0 },

	{ "post-small-letters-301", SEND_BODY("post"),
	  FROM_START(301, "/api/v1/end"), STOPPED("POST", 301) },
	{ "post-small-letters-307", SEND_BODY("post"),
	  FROM_START(307, "/api/v1/end"),
	  SENT("POST", "/api/v1/start", "TOKEN")
	  SENT("POST", "/api/v1/end", "TOKEN"), 0, { NULL }, 0 },
	{ "delete-small-letters-301", SEND_BODY("delete"),
	  FROM_START(301, "/api/v1/end"), STOPPED("DELETE", 301) },
	{ "delete-small-letters-307", SEND_BODY("delete"),
	  FROM_START(307, "/api/v1/end"),
	  SENT("DELETE", "/api/v1/start", "TOKEN")
	  SENT("DELETE", "/api/v1/end", "TOKEN"), 0, { NULL }, 0 },

	/* a 303 to a login page is no answer to a write */
	LOGIN_PAGE("POST"),
	LOGIN_PAGE("PUT"),
	LOGIN_PAGE("PATCH"),
	LOGIN_PAGE("DELETE"),
	{ "chain-303-other-server", SEND_BODY("POST"),
	  { { "main /api/v1/start", 303, "/api/v1/middle" },
	    { "main /api/v1/middle", 302, "@OTHER@/api/v1/end" } },
	  SENT("POST", "/api/v1/start", "TOKEN")
	  "main GET /api/v1/middle TOKEN -\n", 1,
	  { HANDLED("POST"), "redirects (HTTP 302) to @OTHER@, but not",
	    NULL }, 0 },
	{ "chain-303-login", SEND_BODY("POST"),
	  { { "main /api/v1/start", 303, "/api/v1/middle" },
	    { "main /api/v1/middle", 302, "/login" } },
	  SENT("POST", "/api/v1/start", "TOKEN")
	  "main GET /api/v1/middle TOKEN -\n", 1,
	  { HANDLED("POST"), NULL }, 0 },
	{ "chain-303-302", SEND_BODY("POST"),
	  { { "main /api/v1/start", 303, "/api/v1/middle" },
	    { "main /api/v1/middle", 302, "/api/v1/end" } },
	  SENT("POST", "/api/v1/start", "TOKEN")
	  "main GET /api/v1/middle TOKEN -\n"
	  "main GET /api/v1/end TOKEN -\n", 0, { NULL }, 0 },
	/* a GET may still go anywhere */
	{ "get-303-login", GET_START, FROM_START(303, "/login"),
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /login - -\n", 0, { NULL }, 0 },

	/* each hop is decided again */
	{ "chain-307-308", SEND_BODY("POST"),
	  { { "main /api/v1/start", 307, "/api/v1/middle" },
	    { "main /api/v1/middle", 308, "/api/v1/end" } },
	  SENT("POST", "/api/v1/start", "TOKEN")
	  SENT("POST", "/api/v1/middle", "TOKEN")
	  SENT("POST", "/api/v1/end", "TOKEN"), 0, { NULL }, 0 },
	{ "chain-307-other-api-path", SEND_BODY("POST"),
	  { { "main /api/v1/start", 307, "/api/v1/middle" },
	    { "main /api/v1/middle", 307, "/b/end" } },
	  SENT("POST", "/api/v1/start", "TOKEN")
	  SENT("POST", "/api/v1/middle", "TOKEN"), 1,
	  { "gitctl did not repeat it there", NULL }, 0 },
	{ "chain-307-other-server", SEND_BODY("POST"),
	  { { "main /api/v1/start", 307, "/api/v1/middle" },
	    { "main /api/v1/middle", 307, "@OTHER@/api/v1/end" } },
	  SENT("POST", "/api/v1/start", "TOKEN")
	  SENT("POST", "/api/v1/middle", "TOKEN"), 1,
	  { "to another server, @OTHER@: not followed", NULL }, 0 },
	{ "chain-307-303", SEND_BODY("POST"),
	  { { "main /api/v1/start", 307, "/api/v1/middle" },
	    { "main /api/v1/middle", 303, "/api/v1/end" } },
	  SENT("POST", "/api/v1/start", "TOKEN")
	  SENT("POST", "/api/v1/middle", "TOKEN")
	  "main GET /api/v1/end TOKEN -\n", 0, { NULL }, 0 },
	{ "loop-post-307", SEND_BODY("POST"),
	  FROM_START(307, "/api/v1/start?s=" TARGET_SECRET),
	  NULL, 1, { "oo many redirects", NULL }, 0 },

	/* a 3xx is not a result */
	NO_ANSWER("GET", 302, NULL, "there is no Location header"),
	NO_ANSWER("POST", 302, NULL, "there is no Location header"),
	NO_ANSWER("POST", 307, NULL, "there is no Location header"),
	NO_ANSWER("POST", 303, "", "there is no Location header"),
	NO_ANSWER("GET", 300, "/api/v1/end", "HTTP 300, which is neither"),
	NO_ANSWER("POST", 300, NULL, "HTTP 300, which is neither"),
	NO_ANSWER("GET", 304, NULL, "HTTP 304, which is neither"),

	/* commands on a renamed repository, as GitLab and GitHub answer */
	{ "repo-edit-renamed-307",
	  { "repo", "edit", "lightsite/journeys", "-d", "text", NULL },
	  { { "main /api/v1/projects/lightsite/journeys", 307,
	      "/api/v1/projects/42" } },
	  "main PUT /api/v1/projects/lightsite/journeys TOKEN "
	  "{\"description\":\"text\"}\n", 1,
	  { "so it may have been renamed", NULL }, 0 },
	{ "repo-edit-renamed-301",
	  { "repo", "edit", "lightsite/journeys", "-d", "text", NULL },
	  { { "main /api/v1/projects/lightsite/journeys", 301,
	      "/api/v1/projects/42" } },
	  "main PUT /api/v1/projects/lightsite/journeys TOKEN "
	  "{\"description\":\"text\"}\n", 1,
	  { "so it may have been renamed", NULL }, 0 },
	/* GitLab: the project has the star already */
	{ "repo-star-304", { "repo", "star", "lightsite/journeys", NULL },
	  { { "main /api/v1/projects/lightsite/journeys/star", 304, NULL } },
	  "main POST /api/v1/projects/lightsite/journeys/star TOKEN -\n",
	  0, { NULL }, 0 },

	/* 20 redirects, and then an error */
	{ "loop", GET_START, FROM_START(302, "/api/v1/start?s=" TARGET_SECRET),
	  NULL, 1, { "oo many redirects", NULL }, 0 },
	{ "loop-two-servers", GET_START,
	  { { "main /api/v1/start", 302, "@OTHER@/api/v1/start" },
	    { "other /api/v1/start", 302, "@MAIN@/api/v1/start" } },
	  NULL, 1, { "oo many redirects", NULL }, 0 },

	/* nothing of the target but its origin is printed */
	{ "target-secrets", { "--verbose", "api", "GET", "/start", NULL },
	  FROM_START(302, SECRET_TARGET("@OTHERHOST@")),
	  "main GET /api/v1/start TOKEN -\n"
	  "other GET /api/v1/end - -\n", 0,
	  { "[http] redirect (HTTP 302): GET @OTHER@, auth: none\n", NULL },
	  0 },
	/* and the user info is not used as another credential */
	{ "target-secrets-401", { "--verbose", "api", "GET", "/start", NULL },
	  FROM_START(302, SECRET_TARGET("@OTHERHOST@")),
	  "main GET /api/v1/start TOKEN -\n"
	  "other GET /api/v1/end - -\n", 1,
	  { "note: a redirect led to @OTHER@, and gitctl sends no token there",
	    NULL }, 401 },
	{ "target-secrets-post", SEND_BODY("POST"),
	  FROM_START(307, SECRET_TARGET("@OTHERHOST@")),
	  NOT_REPEATED("POST") },
	{ "target-secrets-no-server",
	  { "--verbose", "api", "GET", "/start", NULL },
	  FROM_START(302, SECRET_TARGET("127.0.0.1:1")),
	  "main GET /api/v1/start TOKEN -\n", 1,
	  { "HTTP request failed: ", NULL }, 0 },
	{ "target-other-scheme", GET_START,
	  FROM_START(302, "ftp://bob:" TARGET_SECRET "@ftp.test/?s="
	             TARGET_SECRET),
	  "main GET /api/v1/start TOKEN -\n", 1,
	  { "@MAIN@ redirects (HTTP 302) to something that is not a usable",
	    NULL }, 0 },
	{ "target-bad-port", GET_START,
	  FROM_START(302, "http://bob:" TARGET_SECRET "@127.0.0.1:x/"),
	  "main GET /api/v1/start TOKEN -\n", 1,
	  { "to something that is not a usable", NULL }, 0 },
	{ "target-host-escape", GET_START,
	  FROM_START(302, "http://a%1b]0;" TARGET_SECRET "/"),
	  "main GET /api/v1/start TOKEN -\n", 1,
	  { "to something that is not a usable", NULL }, 0 },
	{ "target-host-colon", BAD_HOST("a%3ab") },
	{ "target-host-colons", BAD_HOST("a%3ab%3ac") },
	{ "target-host-only-colon", BAD_HOST("%3a") },
	{ "target-host-half-ipv6", BAD_HOST("%3a%3a1%3a") },
	{ "target-host-long-ipv6", BAD_HOST("1%3a2%3a3%3a4%3a5%3a6%3a7%3a8%3a9") },
	{ "target-host-open-bracket", BAD_HOST("[::1") },
	{ "target-host-short-ipv6", BAD_HOST("[1:2]") },
	{ "target-host-empty", BAD_HOST("") },

	{ "user-info-in-target", GET_START,
	  FROM_START(302, SECRET_TARGET("@MAINHOST@")),
	  "main GET /api/v1/start TOKEN -\n"
	  "main GET /api/v1/end TOKEN -\n", 1, { NULL }, 401 }
};

static const RedirectUrlCase redirect_url_cases[] = {
	BAD_API_URL("api-url-host-colon", "http://a%3ab/api/v1"),
	BAD_API_URL("api-url-host-only-colon", "http://%3a/api/v1"),
	BAD_API_URL("api-url-host-half-ipv6", "http://%3a%3a1%3a/api/v1"),
	BAD_API_URL("api-url-host-user-info",
	            "http://alice:" USER_SECRET "@a%3ab/api/v1"),

	/* without a token the address decides all the same */
	{ { "no-token-307-same-address", SEND_BODY("POST"),
	    FROM_START(307, "/api/v1/end"),
	    SENT("POST", "/api/v1/start", "-")
	    SENT("POST", "/api/v1/end", "-"), 0, { NULL }, 0 },
	  "@MAIN@/api/v1", TRUE, FALSE, FALSE },
	{ { "no-token-307-other-api-path", SEND_BODY("POST"),
	    FROM_START(307, "/b/api/v1/end"),
	    SENT("POST", "/api/v1/start", "-"), 1,
	    { "@MAIN@ redirects (HTTP 307) the POST request to @MAIN@",
	      "gitctl did not repeat it there", NULL }, 0 },
	  "@MAIN@/api/v1", TRUE, FALSE, FALSE },
	/* without --verbose, which prints the api_url as it is */
	{ { "user-info-307",
	    { "api", "POST", "/start", "--body", SECRET_BODY, NULL },
	    FROM_START(307, "/api/v1/end"),
	    SENT("POST", "/api/v1/start", "-")
	    SENT("POST", "/api/v1/end", "-"), 1, { NULL }, 401 },
	  USER_API, TRUE, FALSE, FALSE },

	/* the same address, but of a host that the token is not for */
	{ { "own-entry-307", SEND_BODY("POST"),
	    FROM_START(307, "/api/v1/end"),
	    SENT("POST", "/api/v1/start", "-"), 1,
	    { "sending no token to fake-ssh-alias",
	      "gitctl did not repeat it there", NULL }, 0 },
	  "@MAIN@/api/v1", FALSE, FALSE, TRUE },
	{ { "own-entry-303", SEND_BODY("POST"),
	    FROM_START(303, "/api/v1/end"),
	    SENT("POST", "/api/v1/start", "-"), 1,
	    { HANDLED("POST"), "address that is known to be of the same API",
	      NULL }, 0 },
	  "@MAIN@/api/v1", FALSE, FALSE, TRUE },
	{ { "no-token-303-login", SEND_BODY("POST"),
	    FROM_START(303, "/login"),
	    SENT("POST", "/api/v1/start", "-"), 1,
	    { HANDLED("POST"), NULL }, 0 },
	  "@MAIN@/api/v1", TRUE, FALSE, FALSE },

	/* a write gets its body again after the 401 */
	PASSWORD_ASKED("POST"),
	PASSWORD_ASKED("PUT"),
	PASSWORD_ASKED("PATCH"),

	/* user info stays with the first request */
	{ { "user-info-other-path", GET_START, FROM_START(302, "/b/end"),
	    "main GET /api/v1/start - -\n"
	    "main GET /b/end - -\n", 1, { NULL }, 401 },
	  USER_API, TRUE, FALSE, FALSE },
	{ { "user-info-same-path", GET_START, FROM_START(302, "/api/v1/end"),
	    "main GET /api/v1/start - -\n"
	    "main GET /api/v1/end - -\n", 1, { NULL }, 401 },
	  USER_API, TRUE, FALSE, FALSE },
	/* also when libsoup has already used it, for the same realm */
	{ { "user-info-remembered", GET_START, FROM_START(302, "/b/end"),
	    "main GET /api/v1/start - -\n"
	    "main GET /api/v1/start " USER_BASIC " -\n"
	    "main GET /b/end - -\n", 1, { NULL }, 401 },
	  USER_API, TRUE, TRUE, FALSE },
	{ { "user-info-beside-token", GET_START,
	    FROM_START(302, "/api/v1/end"),
	    "main GET /api/v1/start TOKEN -\n"
	    "main GET /api/v1/start TOKEN+" USER_BASIC " -\n"
	    "main GET /api/v1/end TOKEN -\n", 1, { NULL }, 401 },
	  USER_API, FALSE, TRUE, FALSE }
};

static RedirectRun token_runs[G_N_ELEMENTS(redirect_forges)]
                             [G_N_ELEMENTS(redirect_token_cases)];
static RedirectRun redirect_runs[G_N_ELEMENTS(redirect_cases)];
static RedirectRun url_runs[G_N_ELEMENTS(redirect_url_cases)];

/* @text with the servers of @fx, and the token as @forge sends it */
static gchar *
redirect_text(Fixture *fx, const RedirectForge *forge, const gchar *text)
{
	g_autoptr(GString) out = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *at_main = NULL;
	g_autofree gchar *at_other = NULL;
	g_autofree gchar *at_named = NULL;

	other = g_strdup_printf("127.0.0.1:%u", fx->list_ports[LIST_OTHER]);
	at_main = g_strdup_printf("http://127.0.0.1:%u",
		fx->list_ports[LIST_MAIN]);
	at_other = g_strconcat("http://", other, NULL);
	at_named = g_strdup_printf("http://localhost:%u",
		fx->list_ports[LIST_MAIN]);

	out = g_string_new(text);
	g_string_replace(out, "@MAINHOST@", at_main + strlen("http://"), 0);
	g_string_replace(out, "@MAIN@", at_main, 0);
	g_string_replace(out, "@OTHER@", at_other, 0);
	g_string_replace(out, "@OTHERHOST@", other, 0);
	g_string_replace(out, "@NAMED@", at_named, 0);
	g_string_replace(out, "TOKEN", forge->value, 0);
	return g_string_free((GString *)g_steal_pointer(&out), FALSE);
}

static void
redirect_handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *raw_path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *fx = user_data;
	const RedirectRun *run = fx->redirect;
	SoupMessageHeaders *headers;
	SoupMessageBody *body;
	g_autofree gchar *path = NULL;
	g_autofree gchar *other = NULL;
	g_autofree gchar *at = NULL;
	const gchar *host;
	const gchar *name;
	const gchar *token;
	const gchar *basic;
	guint status;
	gsize i;

	path = g_uri_unescape_string(raw_path, NULL);
	headers = soup_server_message_get_request_headers(msg);
	host = soup_message_headers_get_one(headers, "Host");
	other = g_strdup_printf("127.0.0.1:%u", fx->list_ports[LIST_OTHER]);
	name = g_str_has_prefix(host, "localhost:") ? "named"
	     : g_strcmp0(host, other) == 0 ? "other" : "main";

	/* neither header may carry anything the case does not expect */
	token = soup_message_headers_get_one(headers, run->forge->header);
	if (token == NULL)
		token = soup_message_headers_get_one(headers, "Authorization");
	if (token == NULL)
		token = soup_message_headers_get_one(headers, "PRIVATE-TOKEN");
	body = soup_server_message_get_request_body(msg);
	basic = soup_message_headers_get_one(headers, "Authorization");
	g_string_append_printf(fx->requests, "%s %s %s %s%s%s %.*s\n", name,
		soup_server_message_get_method(msg), path,
		token != NULL ? token : "-",
		basic != NULL && basic != token ? "+" : "",
		basic != NULL && basic != token ? basic : "",
		body->length > 0 ? (int)body->length : 1,
		body->length > 0 ? body->data : "-");

	status = SOUP_STATUS_OK;
	if (g_str_has_suffix(path, "/end") && run->c->end_status != 0)
		status = run->c->end_status;
	if (run->url != NULL && run->url->start_asks && basic == NULL &&
	    g_str_has_suffix(path, "/start"))
		status = SOUP_STATUS_UNAUTHORIZED;
	if (status == SOUP_STATUS_UNAUTHORIZED)
		soup_message_headers_replace(
			soup_server_message_get_response_headers(msg),
			"WWW-Authenticate", "Basic realm=\"fake\"");

	at = g_strconcat(name, " ", path, NULL);
	for (i = 0; status != SOUP_STATUS_UNAUTHORIZED &&
	            i < G_N_ELEMENTS(run->c->steps); i++) {
		g_autofree gchar *location = NULL;

		if (g_strcmp0(run->c->steps[i].at, at) != 0)
			continue;
		status = run->c->steps[i].status;
		if (run->c->steps[i].location == NULL)
			continue;
		location = redirect_text(fx, run->forge,
			run->c->steps[i].location);
		soup_message_headers_replace(
			soup_server_message_get_response_headers(msg),
			"Location", location);
	}
	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_STATIC, "[]", 2);
}

static void
redirect_setup(Fixture *fx, gconstpointer data)
{
	const RedirectRun *run = data;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *api_url = NULL;
	g_autoptr(GError) err = NULL;

	fixture_setup(fx, run->forge->forge);
	fx->redirect = run;
	fx->list_ports[LIST_MAIN] = add_list_port(fx);
	fx->list_ports[LIST_OTHER] = add_list_port(fx);
	soup_server_remove_handler(fx->server, NULL);
	soup_server_add_handler(fx->server, NULL, redirect_handle, fx, NULL);

	api_url = redirect_text(fx, run->forge, run->url != NULL
		? run->url->api_url : "@MAIN@/api/v1");
	yaml = g_strdup_printf(run->url != NULL && run->url->own_entry
		? "forges:\n  %s:\n    default_host: git.fake.test\n"
		  "    hosts:\n      - git.fake.test\n"
		  "      - { host: fake-ssh-alias, api_url: \"%s\" }\n"
		: "forges:\n  %s:\n    hosts: [git.fake.test]\n"
		  "    ssh_host: fake-ssh-alias\n"
		  "    api_url: \"%s\"\n",
		run->forge->forge, api_url);
	path = g_build_filename(fx->tmpdir, "xdg", "gitctl", "config.yaml",
		NULL);
	g_assert_true(g_file_set_contents(path, yaml, -1, &err));
	g_assert_no_error(err);
}

static void
test_redirect(Fixture *fx, gconstpointer data)
{
	const RedirectRun *run = data;
	const gchar *env[] = { run->forge->env, NULL };
	const gchar *secrets[] = {
		SHARED, TARGET_SECRET, BODY_SECRET, USER_SECRET, NULL
	};
	const gchar *error;
	guint i;

	fx->env = run->url != NULL && run->url->no_token ? NULL : env;
	run_gitctl_without_token(fx, run->c->args);
	fx->env = NULL;

	if (run->c->requests != NULL) {
		g_autofree gchar *want = NULL;

		want = redirect_text(fx, run->forge, run->c->requests);
		g_assert_cmpstr(fx->requests->str, ==, want);
	} else {
		g_auto(GStrv) lines = NULL;

		/* a loop: the first request and 20 redirects; else only one */
		lines = g_strsplit(fx->requests->str, "\n", -1);
		g_assert_cmpuint(g_strv_length(lines) - 1, ==,
			g_str_has_prefix(run->c->name, "loop") ? 21 : 1);
	}
	g_assert_cmpint(fx->status, ==, run->c->status);
	if (run->c->status != 0)
		g_assert_cmpstr(fx->out, ==, "");

	/* no complaint of a library, and not more than one error */
	error = strstr(fx->err, "error: ");
	if (strstr(fx->err, "CRITICAL") != NULL ||
	    strstr(fx->err, "WARNING") != NULL ||
	    (error != NULL && strstr(error + 1, "error: ") != NULL))
		g_error("unexpected stderr:\n%s", fx->err);

	for (i = 0; run->c->err[i] != NULL; i++) {
		g_autofree gchar *part = NULL;

		part = redirect_text(fx, run->forge, run->c->err[i]);
		if (strstr(fx->err, part) == NULL)
			g_error("not in stderr: %s\n%s", part, fx->err);
	}
	for (i = 0; secrets[i] != NULL; i++) {
		if (strstr(fx->err, secrets[i]) != NULL ||
		    strstr(fx->out, secrets[i]) != NULL)
			g_error("%s was printed:\n%s\n%s", secrets[i],
				fx->out, fx->err);
	}
}

static void
add_redirect_tests(void)
{
	gsize f;
	gsize i;

	for (f = 0; f < G_N_ELEMENTS(redirect_forges); f++) {
		for (i = 0; i < G_N_ELEMENTS(redirect_token_cases); i++) {
			g_autofree gchar *path = NULL;

			token_runs[f][i].forge = &redirect_forges[f];
			token_runs[f][i].c = &redirect_token_cases[i];
			path = g_strconcat("/cli/redirect/",
				redirect_forges[f].forge, "/",
				redirect_token_cases[i].name, NULL);
			g_test_add(path, Fixture, &token_runs[f][i],
				redirect_setup, test_redirect,
				fixture_teardown);
		}
	}
	/* GitLab: its header is the one that libsoup does not know */
	for (i = 0; i < G_N_ELEMENTS(redirect_cases); i++) {
		g_autofree gchar *path = NULL;

		redirect_runs[i].forge = &redirect_forges[
			g_strcmp0(redirect_cases[i].name, "webhook-307") == 0
			? 2 : 1];
		redirect_runs[i].c = &redirect_cases[i];
		path = g_strconcat("/cli/redirect/",
			redirect_cases[i].name, NULL);
		g_test_add(path, Fixture, &redirect_runs[i],
			redirect_setup, test_redirect, fixture_teardown);
	}
	for (i = 0; i < G_N_ELEMENTS(redirect_url_cases); i++) {
		g_autofree gchar *path = NULL;

		url_runs[i].forge = &redirect_forges[1];
		url_runs[i].c = &redirect_url_cases[i].c;
		url_runs[i].url = &redirect_url_cases[i];
		path = g_strconcat("/cli/redirect/",
			redirect_url_cases[i].c.name, NULL);
		g_test_add(path, Fixture, &url_runs[i],
			redirect_setup, test_redirect, fixture_teardown);
	}
}

/* ── connections that close (VENTURE #958) ────────────────────────── */

/*
 * SoupServer cannot close a connection without an answer, so these tests
 * have a server of their own.  Whether it closes depends on what it was
 * asked and on which connection, never on time.  .../start is answered
 * with @start, anything else with a 200.
 */
typedef enum {
	CLOSE_START,		/* .../start is never answered */
	CLOSE_END,		/* .../end is never answered */
	CLOSE_REUSED		/* a connection answers only once */
} CloseWhen;

typedef struct {
	const gchar *name;
	const gchar *args[8];
	guint start;			/* 307 to .../end, or 401 once */
	CloseWhen when;
	const gchar *requests;		/* "METHOD PATH BODY", one a line */
	gint status;
	const gchar *err;		/* a part of stderr, or NULL */
} CloseCase;

typedef struct {
	const CloseCase *c;
	GMutex lock;			/* each connection has a thread */
	GString *requests;
} CloseServer;

#define CLOSE_ARGS(method) \
	{ "api", method, "/start", "--body", SECRET_BODY, NULL }
#define CLOSE_SENT(method, path) \
	method " /api/v1/" path " " SECRET_BODY "\n"
#define NOT_TWICE "may have handled it"

static const CloseCase close_cases[] = {
	/*
	 * The connection of the 307 closes under the next request.  A write
	 * is not sent on it, and arrives once and whole.
	 */
	{ "put-after-307", CLOSE_ARGS("PUT"), 307, CLOSE_REUSED,
	  CLOSE_SENT("PUT", "start") CLOSE_SENT("PUT", "end"), 0, NULL },
	{ "delete-after-307", CLOSE_ARGS("DELETE"), 307, CLOSE_REUSED,
	  CLOSE_SENT("DELETE", "start") CLOSE_SENT("DELETE", "end"), 0, NULL },
	{ "post-after-307", CLOSE_ARGS("POST"), 307, CLOSE_REUSED,
	  CLOSE_SENT("POST", "start") CLOSE_SENT("POST", "end"), 0, NULL },
	/* a GET is repeated by libsoup, with its body */
	{ "get-after-307", CLOSE_ARGS("GET"), 307, CLOSE_REUSED,
	  CLOSE_SENT("GET", "start") CLOSE_SENT("GET", "end")
	  CLOSE_SENT("GET", "end"), 0, NULL },

	/* the server may have handled what it did not answer */
	{ "put-307-unanswered", CLOSE_ARGS("PUT"), 307, CLOSE_END,
	  CLOSE_SENT("PUT", "start") CLOSE_SENT("PUT", "end"), 1,
	  "may have handled the PUT request, so look" },
	{ "delete-307-unanswered", CLOSE_ARGS("DELETE"), 307, CLOSE_END,
	  CLOSE_SENT("DELETE", "start") CLOSE_SENT("DELETE", "end"), 1,
	  "may have handled the DELETE request, so look" },
	{ "put-unanswered", CLOSE_ARGS("PUT"), 0, CLOSE_START,
	  CLOSE_SENT("PUT", "start"), 1,
	  "may have handled the PUT request, so look" },
	{ "delete-unanswered", CLOSE_ARGS("DELETE"), 0, CLOSE_START,
	  CLOSE_SENT("DELETE", "start"), 1,
	  "may have handled the DELETE request, so look" },
	/* the password goes to the connection of the 401 */
	{ "put-401-unanswered", CLOSE_ARGS("PUT"), 401, CLOSE_REUSED,
	  CLOSE_SENT("PUT", "start") CLOSE_SENT("PUT", "start"), 1,
	  NOT_TWICE },
	{ "delete-401-unanswered", CLOSE_ARGS("DELETE"), 401, CLOSE_REUSED,
	  CLOSE_SENT("DELETE", "start") CLOSE_SENT("DELETE", "start"), 1,
	  NOT_TWICE }
};

/*
 * read_request:
 * @in: the connection
 * @path: (out): the path
 * @has_auth: (out): whether it has an Authorization header
 * @proxy_auth: (out) (optional) (nullable): its Proxy-Authorization
 *
 * Returns: (transfer full) (nullable): the request as in @CloseCase, or
 *     %NULL at the end of the connection
 */
static gchar *
read_request(
	GDataInputStream  *in,
	gchar            **path,
	gboolean          *has_auth,
	gchar            **proxy_auth
){
	g_autofree gchar *line = NULL;
	g_autofree gchar *body = NULL;
	g_auto(GStrv) words = NULL;
	guint64 length = 0;
	gsize got = 0;

	*has_auth = FALSE;
	line = g_data_input_stream_read_line(in, NULL, NULL, NULL);
	if (line == NULL)
		return NULL;
	words = g_strsplit(line, " ", 3);
	if (g_strv_length(words) != 3)
		return NULL;

	for (;;) {
		g_autofree gchar *header = NULL;

		header = g_data_input_stream_read_line(in, NULL, NULL, NULL);
		if (header == NULL)
			return NULL;
		if (header[0] == '\0')
			break;
		if (g_ascii_strncasecmp(header, "Content-Length:", 15) == 0)
			length = g_ascii_strtoull(header + 15, NULL, 10);
		if (g_ascii_strncasecmp(header, "Authorization:", 14) == 0)
			*has_auth = TRUE;
		if (proxy_auth != NULL && g_ascii_strncasecmp(header,
		        "Proxy-Authorization:", 20) == 0)
			*proxy_auth = g_strdup(header + 20);
	}

	/* a body that never comes ends with the client */
	body = g_malloc0(length + 1);
	g_input_stream_read_all(G_INPUT_STREAM(in), body, length, &got, NULL,
		NULL);
	*path = g_strdup(words[1]);
	return g_strdup_printf("%s %s %s\n", words[0], words[1],
		got > 0 ? body : "-");
}

static gboolean
close_serve(
	GThreadedSocketService *service,
	GSocketConnection      *connection,
	GObject                *source,
	gpointer                user_data
){
	CloseServer *server = user_data;
	g_autoptr(GDataInputStream) in = NULL;
	GOutputStream *out;
	guint answered;

	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	g_data_input_stream_set_newline_type(in,
		G_DATA_STREAM_NEWLINE_TYPE_CR_LF);
	out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

	for (answered = 0; ; answered++) {
		g_autofree gchar *request = NULL;
		g_autofree gchar *path = NULL;
		const gchar *reply;
		gboolean has_auth;
		gboolean is_start;

		request = read_request(in, &path, &has_auth, NULL);
		if (request == NULL)
			break;
		g_mutex_lock(&server->lock);
		g_string_append(server->requests, request);
		g_mutex_unlock(&server->lock);

		is_start = g_str_has_suffix(path, "/start");
		if ((server->c->when == CLOSE_START && is_start) ||
		    (server->c->when == CLOSE_END && !is_start) ||
		    (server->c->when == CLOSE_REUSED && answered > 0))
			break;

		if (is_start && server->c->start == 307)
			reply = "HTTP/1.1 307 Temporary Redirect\r\n"
			        "Location: /api/v1/end\r\n"
			        "Content-Length: 0\r\n\r\n";
		else if (is_start && server->c->start == 401 && !has_auth)
			reply = "HTTP/1.1 401 Unauthorized\r\n"
			        "WWW-Authenticate: Basic realm=\"fake\"\r\n"
			        "Content-Length: 0\r\n\r\n";
		else
			reply = "HTTP/1.1 200 OK\r\n"
			        "Content-Type: application/json\r\n"
			        "Content-Length: 2\r\n\r\n[]";
		if (!g_output_stream_write_all(out, reply, strlen(reply),
		                               NULL, NULL, NULL))
			break;
	}
	g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
	return TRUE;
}

static void
test_close(Fixture *fx, gconstpointer data)
{
	const CloseCase *c = data;
	const gchar *env[] = { "GITLAB_TOKEN=" SHARED, NULL };
	g_autoptr(GSocketService) service = NULL;
	g_autoptr(GInetAddress) loopback = NULL;
	g_autoptr(GSocketAddress) any_port = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	CloseServer server;

	server.c = c;
	server.requests = g_string_new(NULL);
	g_mutex_init(&server.lock);

	service = g_threaded_socket_service_new(-1);
	loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	any_port = g_inet_socket_address_new(loopback, 0);
	g_assert_true(g_socket_listener_add_address(
		G_SOCKET_LISTENER(service), any_port, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_TCP, NULL, &bound, &err));
	g_assert_no_error(err);
	g_signal_connect(service, "run", G_CALLBACK(close_serve), &server);

	yaml = g_strdup_printf(
		"forges:\n  gitlab:\n    hosts: [git.fake.test]\n"
		"    ssh_host: fake-ssh-alias\n"
		"    api_url: \"http://%s127.0.0.1:%u/api/v1\"\n",
		c->start == 401 ? "alice:" USER_SECRET "@" : "",
		g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound)));
	path = g_build_filename(fx->tmpdir, "xdg", "gitctl", "config.yaml",
		NULL);
	g_assert_true(g_file_set_contents(path, yaml, -1, &err));
	g_assert_no_error(err);

	fx->env = env;
	run_gitctl_without_token(fx, c->args);
	fx->env = NULL;

	/* gitctl has ended, so every connection has, or is about to */
	g_socket_service_stop(service);
	g_socket_listener_close(G_SOCKET_LISTENER(service));
	g_mutex_lock(&server.lock);
	g_assert_cmpstr(server.requests->str, ==, c->requests);
	g_mutex_unlock(&server.lock);
	g_assert_cmpint(fx->status, ==, c->status);
	if (c->status != 0)
		g_assert_cmpstr(fx->out, ==, "");
	if (c->err != NULL && strstr(fx->err, c->err) == NULL)
		g_error("not in stderr: %s\n%s", c->err, fx->err);
	g_assert_null(strstr(fx->err, BODY_SECRET));
	g_assert_null(strstr(fx->err, USER_SECRET));
	g_assert_null(strstr(fx->err, SHARED));
	g_assert_null(strstr(fx->err, "CRITICAL"));
	g_assert_null(strstr(fx->err, "WARNING"));

	/* this waits for the threads, which use @server */
	g_clear_object(&service);
	g_string_free(server.requests, TRUE);
	g_mutex_clear(&server.lock);
}

static void
add_close_tests(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(close_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/close/", close_cases[i].name, NULL);
		g_test_add(path, Fixture, &close_cases[i],
			fixture_setup_gitlab, test_close, fixture_teardown);
	}
}

/* ── a proxy that asks for a password (VENTURE #965) ────────────────── */

#define PROXY_USER "alice:" USER_SECRET
#define PROXY_API "http://api.fake.test/api/v1"

typedef struct {
	const gchar *name;
	const gchar *method;
	const gchar *api_url;
	const gchar *password;		/* user info of the proxy's URL */
	const gchar *requests;		/* what the proxy sees; NULL: no 200 */
	gint status;
} ProxyCase;

#define TWICE_TO(method, to, body) \
	method " " to " " body "\n" method " " to " " body " auth\n"

static const ProxyCase proxy_cases[] = {
	{ "put", "PUT", PROXY_API, PROXY_USER,
	  TWICE_TO("PUT", PROXY_API "/x", SECRET_BODY), 0 },
	{ "get", "GET", PROXY_API, PROXY_USER,
	  TWICE_TO("GET", PROXY_API "/x", SECRET_BODY), 0 },
	/* the tunnel is refused in the end: no TLS here */
	{ "https", "PUT", "https://api.fake.test/api/v1", PROXY_USER,
	  TWICE_TO("CONNECT", "api.fake.test:443", "-"), 1 },
	{ "wrong", "PUT", PROXY_API, "alice:wrong", NULL, 1 },
	{ "none", "PUT", PROXY_API, NULL,
	  "PUT " PROXY_API "/x " SECRET_BODY "\n", 1 }
};

typedef struct {
	GMutex lock;
	GString *requests;
	gchar *address;			/* its own, which nobody may ask for */
	gboolean asked_itself;
} ProxyServer;

static gboolean
proxy_serve(
	GThreadedSocketService *service,
	GSocketConnection      *connection,
	GObject                *source,
	gpointer                user_data
){
	ProxyServer *server = user_data;
	g_autoptr(GDataInputStream) in = NULL;
	g_autofree gchar *encoded = NULL;
	GOutputStream *out;

	encoded = g_base64_encode((const guchar *)PROXY_USER,
		strlen(PROXY_USER));
	in = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	g_data_input_stream_set_newline_type(in,
		G_DATA_STREAM_NEWLINE_TYPE_CR_LF);
	out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

	for (;;) {
		g_autofree gchar *request = NULL;
		g_autofree gchar *path = NULL;
		g_autofree gchar *auth = NULL;
		const gchar *reply;
		gboolean has_auth;
		gboolean is_right;

		request = read_request(in, &path, &has_auth, &auth);
		if (request == NULL)
			break;
		is_right = auth != NULL && g_str_has_suffix(auth, encoded);
		g_strchomp(request);
		g_mutex_lock(&server->lock);
		g_string_append_printf(server->requests, "%s%s\n", request,
			auth != NULL ? " auth" : "");
		if (strstr(path, server->address) != NULL)
			server->asked_itself = TRUE;
		g_mutex_unlock(&server->lock);

		if (!is_right)
			reply = "HTTP/1.1 407 Proxy Authentication Required\r\n"
			        "Proxy-Authenticate: Basic realm=\"fake\"\r\n"
			        "Content-Length: 0\r\n\r\n";
		else if (g_str_has_prefix(request, "CONNECT"))
			reply = "HTTP/1.1 502 Bad Gateway\r\n"
			        "Content-Length: 0\r\n\r\n";
		else
			reply = "HTTP/1.1 200 OK\r\n"
			        "Content-Type: application/json\r\n"
			        "Content-Length: 2\r\n\r\n[]";
		if (!g_output_stream_write_all(out, reply, strlen(reply),
		                               NULL, NULL, NULL))
			break;
	}
	g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
	return TRUE;
}

/*
 * The request with the password goes to the forge's address, not to the
 * proxy's own, and gitctl only succeeds if the forge answered.
 */
static void
test_proxy(Fixture *fx, gconstpointer data)
{
	const ProxyCase *c = data;
	const gchar *args[] = { "api", c->method, "/x", "--body", SECRET_BODY,
		NULL };
	/* a desktop session has its own proxy settings, not the variables */
	const gchar *env[] = { "GITLAB_TOKEN=" SHARED,
		"XDG_CURRENT_DESKTOP=", "no_proxy=", NULL, NULL,
		NULL, NULL };
	g_autofree gchar *known_leaks = NULL;
	g_autofree gchar *lsan = NULL;
	g_autoptr(GSocketService) service = NULL;
	g_autoptr(GInetAddress) loopback = NULL;
	g_autoptr(GSocketAddress) any_port = NULL;
	g_autoptr(GSocketAddress) bound = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *http_proxy = NULL;
	g_autofree gchar *https_proxy = NULL;
	ProxyServer server;

	server.requests = g_string_new(NULL);
	server.asked_itself = FALSE;
	g_mutex_init(&server.lock);

	service = g_threaded_socket_service_new(-1);
	loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	any_port = g_inet_socket_address_new(loopback, 0);
	g_assert_true(g_socket_listener_add_address(
		G_SOCKET_LISTENER(service), any_port, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_TCP, NULL, &bound, &err));
	g_assert_no_error(err);
	server.address = g_strdup_printf("127.0.0.1:%u",
		g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound)));
	g_signal_connect(service, "run", G_CALLBACK(proxy_serve), &server);

	yaml = g_strdup_printf("forges:\n  gitlab:\n    hosts: [git.fake.test]\n"
		"    ssh_host: fake-ssh-alias\n    api_url: \"%s\"\n",
		c->api_url);
	path = g_build_filename(fx->tmpdir, "xdg", "gitctl", "config.yaml",
		NULL);
	g_assert_true(g_file_set_contents(path, yaml, -1, &err));
	g_assert_no_error(err);

	http_proxy = g_strdup_printf("http_proxy=http://%s%s%s",
		c->password != NULL ? c->password : "",
		c->password != NULL ? "@" : "", server.address);
	https_proxy = g_strconcat("https_proxy", strchr(http_proxy, '='), NULL);
	env[3] = http_proxy;
	env[4] = https_proxy;

	/* libproxy 0.5.12 leaks a URL for each lookup; this is for ASAN=1 */
	known_leaks = g_build_filename(fx->tmpdir, "lsan.supp", NULL);
	g_assert_true(g_file_set_contents(known_leaks,
		"leak:px_manager_get_proxies_sync\n", -1, NULL));
	lsan = g_strdup_printf(
		"LSAN_OPTIONS=print_suppressions=0:suppressions=%s", known_leaks);
	env[5] = lsan;
	fx->env = env;
	run_gitctl_without_token(fx, args);
	fx->env = NULL;

	g_socket_service_stop(service);
	g_socket_listener_close(G_SOCKET_LISTENER(service));
	g_mutex_lock(&server.lock);
	if (c->requests != NULL)
		g_assert_cmpstr(server.requests->str, ==, c->requests);
	/* asked once, and the refused password is not sent again */
	if (g_strcmp0(c->password, "alice:wrong") == 0) {
		g_auto(GStrv) lines = NULL;

		lines = g_strsplit(server.requests->str, "\n", -1);
		g_assert_cmpuint(g_strv_length(lines), ==, 3);
		g_assert_nonnull(strstr(fx->err, "the proxy refuses"));
	}
	g_assert_false(server.asked_itself);
	g_mutex_unlock(&server.lock);
	g_assert_cmpint(fx->status, ==, c->status);
	g_assert_cmpstr(fx->out, ==, c->status == 0 ? "[]" : "");
	g_assert_null(strstr(fx->err, USER_SECRET));
	g_assert_null(strstr(fx->err, SHARED));
	g_assert_null(strstr(fx->err, "CRITICAL"));

	/* this waits for the threads, which use @server */
	g_clear_object(&service);
	g_string_free(server.requests, TRUE);
	g_free(server.address);
	g_mutex_clear(&server.lock);
}

static void
add_proxy_tests(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(proxy_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/proxy/", proxy_cases[i].name, NULL);
		g_test_add(path, Fixture, &proxy_cases[i],
			fixture_setup_gitlab, test_proxy, fixture_teardown);
	}
}

/* ── the visibility of a mirror's destination (VENTURE #959, #951) ───── */

/* what a forge answers for a repository, by its own field names */
typedef struct {
	const gchar *forge;
	const gchar *is_public;
	const gchar *is_internal;
	const gchar *is_private;
	const gchar *create;		/* requests that create dst/copy */
	const gchar *change;		/* the one that changes it */
	const gchar *get;
	const gchar *want_private;	/* the body of the change */
} VisForge;

#define GITEA_LIKE(name) \
	{ name, "{\"private\":false,\"internal\":false}", \
	  "{\"private\":false,\"internal\":true}", \
	  "{\"private\":true,\"internal\":false}", \
	  "POST /dest/orgs/dst/repos\n", "PATCH /dest/repos/dst/copy\n", \
	  "GET /dest/repos/dst/copy\n", \
	  "{\"private\":true}" }

static const VisForge vis_forges[] = {
	GITEA_LIKE("forgejo"),
	GITEA_LIKE("gitea"),
	{ "github", "{\"private\":false,\"visibility\":\"public\"}",
	  "{\"private\":true,\"visibility\":\"internal\"}",
	  "{\"private\":true,\"visibility\":\"private\"}",
	  "POST /dest/orgs/dst/repos\n", "PATCH /dest/repos/dst/copy\n",
	  "GET /dest/repos/dst/copy\n",
	  "{\"visibility\":\"private\"}" },
	{ "gitlab", "{\"visibility\":\"public\"}",
	  "{\"visibility\":\"internal\"}", "{\"visibility\":\"private\"}",
	  "GET /dest/namespaces/dst\nPOST /dest/projects\n",
	  "PUT /dest/projects/dst/copy\n", "GET /dest/projects/dst/copy\n",
	  "{\"visibility\":\"private\"}" }
};

/*
 * An answer: a status, and one of the bodies above or a text of its own.
 * A status of 0 is a 200.  A redirect leads to /moved/ of the same API,
 * where a repository answers that is what the word says.  FOREIGN is a
 * 302 to another server, which says "private".
 */
typedef enum { V_NONE, V_PUBLIC, V_INTERNAL, V_PRIVATE } VisWord;

typedef struct {
	guint status;
	VisWord word;
	const gchar *text;
} VisAnswer;

#define FOREIGN (1302)

/* where the mirror comes from */
typedef enum { VIS_CREATE, VIS_ADD } VisCommand;

/*
 * One gitctl run.  The source forge is a Forgejo at /src, and the
 * destination's host has its own api_url, /dest.
 */
typedef struct {
	const gchar *name;
	guint forge;			/* index in vis_forges */
	const gchar *args[14];
	VisAnswer source;		/* lightsite/journeys */
	VisAnswer own;			/* the change of me/tools, and its GET */
	VisAnswer create;		/* 0 is a 409: dst/copy exists */
	VisAnswer change;		/* of dst/copy */
	VisAnswer get;
	const gchar *requests;		/* exactly, or NULL */
	const gchar *err[4];
	const gchar *not_err;
	gint status;
} VisCase;

static const gchar *
vis_body(const VisForge *forge, const VisAnswer *answer)
{
	if (answer->text != NULL)
		return answer->text;
	switch (answer->word) {
	case V_PUBLIC:   return forge->is_public;
	case V_INTERNAL: return forge->is_internal;
	case V_PRIVATE:  return forge->is_private;
	default:         return "{\"id\":1}";
	}
}

static void
vis_handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *raw_path,
	GHashTable        *query,
	gpointer           user_data
){
	static const VisAnswer created = { 201, V_NONE, "{\"id\":1}" };
	static const VisAnswer new_repo = {
		201, V_NONE, "{\"full_name\":\"me/tools\"}"
	};
	static const VisAnswer name_space = {
		200, V_NONE, "{\"id\":7,\"full_path\":\"dst\"}"
	};
	static const VisAnswer good = { 200, V_PRIVATE, NULL };
	static const VisAnswer is_public = { 200, V_PUBLIC, NULL };
	static const VisAnswer exists = { 409, V_NONE, NULL };
	static const VisAnswer unknown = { 404, V_NONE, NULL };
	Fixture *fx = user_data;
	const VisCase *c = fx->visibility;
	const VisForge *forge;
	const VisAnswer *answer;
	SoupMessageBody *request_body;
	g_autofree gchar *path = NULL;
	const gchar *method;
	const gchar *body;
	gboolean writes;
	guint status;

	path = g_uri_unescape_string(raw_path, NULL);
	method = soup_server_message_get_method(msg);
	request_body = soup_server_message_get_request_body(msg);
	/*
	 * Whether the source is empty is asked when the destination was there
	 * before.  /cli/hunt/three has that; it is left out here.
	 */
	if (g_strcmp0(method, "GET") != 0 ||
	    !g_str_has_prefix(path, "/src/repos/") ||
	    !(g_str_has_suffix(fx->requests->str,
	                       "POST /dest/orgs/dst/repos\n") ||
	      g_str_has_suffix(fx->requests->str, "POST /dest/projects\n")))
		g_string_append_printf(fx->requests, "%s %s\n", method, path);
	g_string_append_printf(fx->log, "%s %s\n%.*s\n", method, path,
		(int)request_body->length, request_body->data);

	forge = &vis_forges[0];
	writes = g_strcmp0(method, "PATCH") == 0 ||
	         g_strcmp0(method, "PUT") == 0;
	if (strstr(path, "/moved/") != NULL) {
		if (g_str_has_prefix(path, "/dest/"))
			forge = &vis_forges[c->forge];
		answer = g_str_has_suffix(path, "/new") ? &created
			: g_str_has_suffix(path, "/public") ? &is_public : &good;
	} else if (g_str_has_prefix(path, "/dest/")) {
		forge = &vis_forges[c->forge];
		if (g_str_has_prefix(path, "/dest/namespaces/"))
			answer = &name_space;
		else if (g_strcmp0(method, "POST") == 0)
			answer = c->create.status != 0 ? &c->create : &exists;
		else if (g_str_has_suffix(path, "/dst/two"))
			answer = &good;
		else
			answer = writes ? &c->change : &c->get;
	} else if (g_strcmp0(path, "/foreign") == 0) {
		forge = &vis_forges[c->forge];
		answer = &good;
	} else if (g_str_has_suffix(path, "/push_mirrors")) {
		answer = &created;
	} else if (g_strcmp0(method, "POST") == 0) {
		answer = &new_repo;
	} else if (g_str_has_suffix(path, "/me/tools")) {
		answer = &c->own;
	} else if (g_str_has_suffix(path, "/lightsite/journeys")) {
		answer = &c->source;
	} else {
		answer = &unknown;
	}

	status = answer->status != 0 ? answer->status : SOUP_STATUS_OK;
	body = vis_body(forge, answer);
	if (status == FOREIGN || (status >= 300 && status < 400)) {
		g_autofree gchar *location = NULL;

		/* the same server, but by a name that is another origin */
		if (status == FOREIGN)
			location = g_strdup_printf("http://localhost:%u/foreign",
				fx->list_ports[0]);
		else
			location = g_strdup_printf("%s/moved/%s",
				g_str_has_prefix(path, "/dest/") ? "/dest" : "/src",
				answer->word == V_PUBLIC ? "public"
				: answer->word == V_NONE ? "new" : "private");
		soup_message_headers_replace(
			soup_server_message_get_response_headers(msg),
			"Location", location);
		if (status == FOREIGN)
			status = SOUP_STATUS_FOUND;
	}
	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_COPY, body, strlen(body));
}

#define VIS_ENV { "FORGEJO_TOKEN=" SHARED, NULL }
#define VIS_URL "https://dest.fake.test/dst/copy.git"
/* a password, with an '@' in it */
#define SECRET_URL \
	"https://bob:" TARGET_SECRET "@x@dest.fake.test/dst/copy.git"

static void
vis_setup(Fixture *fx, gconstpointer data)
{
	const VisCase *c = data;
	const gchar *forge;
	g_autoptr(GString) yaml = NULL;
	g_autofree gchar *path = NULL;
	GSList *uris;
	guint port;

	fixture_setup(fx, NULL);
	fx->visibility = c;
	soup_server_remove_handler(fx->server, NULL);
	soup_server_add_handler(fx->server, NULL, vis_handle, fx, NULL);
	uris = soup_server_get_uris(fx->server);
	port = (guint)g_uri_get_port((GUri *)uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
	fx->list_ports[0] = port;

	forge = vis_forges[c->forge].forge;
	yaml = g_string_new("forges:\n");
	if (g_strcmp0(forge, "forgejo") != 0)
		g_string_append_printf(yaml, "  %s:\n    hosts:\n", forge);
	else
		g_string_append(yaml, "  forgejo:\n    hosts:\n"
		                      "      - git.fake.test\n");
	g_string_append_printf(yaml,
		"      - { host: dest.fake.test, token: " OWN ",\n"
		"          api_url: \"http://127.0.0.1:%u/dest\" }\n", port);
	if (g_strcmp0(forge, "forgejo") != 0)
		g_string_append(yaml, "  forgejo:\n"
		                      "    hosts: [git.fake.test]\n");
	g_string_append_printf(yaml,
		"    default_host: git.fake.test\n"
		"    ssh_host: fake-ssh-alias\n"
		"    api_url: \"http://127.0.0.1:%u/src\"\n", port);
	path = g_build_filename(fx->tmpdir, "xdg", "gitctl", "config.yaml",
		NULL);
	g_assert_true(g_file_set_contents(path, yaml->str, -1, NULL));
}

/* no message may hold a credential, and no test may stop on a warning */
static void
vis_run_env(
	Fixture             *fx,
	const gchar * const *args,
	const gchar * const *env
){
	fx->env = env;
	run_gitctl_without_token(fx, args);
	fx->env = NULL;
	g_assert_null(strstr(fx->err, SHARED));
	g_assert_null(strstr(fx->err, OWN));
	g_assert_null(strstr(fx->err, TARGET_SECRET));
	g_assert_null(strstr(fx->err, "CRITICAL"));
	g_assert_null(strstr(fx->err, "WARNING"));
}

static void
vis_run(Fixture *fx, const gchar * const *args)
{
	const gchar *env[] = VIS_ENV;

	vis_run_env(fx, args, env);
}

static void
vis_assert_err(Fixture *fx, const gchar *part)
{
	if (strstr(fx->err, part) == NULL)
		g_error("not in stderr: %s\n%s", part, fx->err);
}

static void
test_visibility_case(Fixture *fx, gconstpointer data)
{
	const VisCase *c = data;
	guint i;

	vis_run(fx, c->args);
	g_assert_cmpstr(fx->requests->str, ==, c->requests);
	for (i = 0; c->err[i] != NULL; i++)
		vis_assert_err(fx, c->err[i]);
	if (c->not_err != NULL)
		g_assert_null(strstr(fx->err, c->not_err));
	g_assert_cmpint(fx->status, ==, c->status);
}

/*
 * Every way the change can fail, with everything a GET can say after it:
 * the mirror is added only if that is "private".
 */
typedef struct {
	VisCommand command;
	VisCase c;
	VisWord word;
} VisGenerated;

static void
vis_generated_setup(Fixture *fx, gconstpointer data)
{
	const VisGenerated *g = data;

	vis_setup(fx, &g->c);
}

#define NOT_CONFIRMED_BY_ASKING \
	"error: dst/copy on dest.fake.test is not confirmed private: the "

static void
test_visibility_generated(Fixture *fx, gconstpointer data)
{
	const VisGenerated *g = data;
	const VisForge *forge = &vis_forges[g->c.forge];
	gboolean is_asked;
	g_autoptr(GString) want = NULL;
	g_autofree gchar *change = NULL;
	g_autofree gchar *reason = NULL;
	static const gchar * const says[] = {
		"its visibility could not be read (the answer does not say "
		"the visibility)",
		"the forge says that it is public",
		"the forge says that it is internal",
		NULL
	};

	vis_run(fx, g->c.args);

	want = g_string_new(NULL);
	if (g->command == VIS_CREATE)
		g_string_append(want, "POST /src/user/repos\n"
		                      "PATCH /src/repos/me/tools\n");
	else if (g->c.source.word != V_NONE)
		g_string_append(want, "GET /src/repos/lightsite/journeys\n");
	/* without --private one that exists is not changed */
	is_asked = g->command != VIS_CREATE && g->c.source.word != V_NONE;
	g_string_append_printf(want, "%s%s%s", forge->create,
		is_asked ? "" : forge->change, forge->get);
	if (g->word == V_PRIVATE)
		g_string_append(want, g->command == VIS_CREATE
			? "POST /src/repos/me/tools/push_mirrors\n"
			: "POST /src/repos/lightsite/journeys/push_mirrors\n");
	g_assert_cmpstr(fx->requests->str, ==, want->str);

	/* the change said private, whatever the forge calls it */
	change = g_strdup_printf("%.*s\n%s\n",
		(int)strlen(forge->change) - 1, forge->change,
		forge->want_private);
	if (!is_asked && strstr(fx->log->str, change) == NULL)
		g_error("not in the log: %s\n%s", change, fx->log->str);

	if (g->word == V_PRIVATE) {
		g_assert_cmpint(fx->status, ==, 0);
		g_assert_null(strstr(fx->err, "error:"));
		return;
	}
	g_assert_cmpint(fx->status, ==, 1);
	if (is_asked) {
		vis_assert_err(fx, NOT_CONFIRMED_BY_ASKING);
		return;
	}
	vis_assert_err(fx,
		"error: dst/copy on dest.fake.test is not confirmed private: "
		"the change to private failed (");
	reason = g->c.change.status == 302
		? g_strdup("redirects (HTTP 302)")
		: g_strdup_printf("(HTTP %u)", g->c.change.status);
	vis_assert_err(fx, reason);
	vis_assert_err(fx, says[g->word]);
	if (g->command == VIS_CREATE)
		vis_assert_err(fx, "error: repository 'me/tools' WAS created. "
			"Not done: push mirror to " VIS_URL "\n");
}

#define P { 200, V_PRIVATE, NULL }
#define PUB { 200, V_PUBLIC, NULL }
#define NOT_FOUND { 404, V_NONE, NULL }
#define FAILS { 403, V_NONE, NULL }
#define EXISTS { 0, V_NONE, NULL }
#define MADE { 201, V_NONE, NULL }
#define SOURCE_GET "GET /src/repos/lightsite/journeys\n"
#define SOURCE_MIRROR "POST /src/repos/lightsite/journeys/push_mirrors\n"
#define DEST_CREATE "POST /dest/orgs/dst/repos\n"
#define DEST_CHANGE "PATCH /dest/repos/dst/copy\n"
#define DEST_GET "GET /dest/repos/dst/copy\n"
#define TWO_ALL \
	"POST /dest/orgs/dst/repos\nPATCH /dest/repos/dst/two\n"
#define OWN_CREATE "POST /src/user/repos\nPATCH /src/repos/me/tools\n"
#define OWN_GET "GET /src/repos/me/tools\n"
#define OWN_MIRROR "POST /src/repos/me/tools/push_mirrors\n"
#define ADD(...) { "mirror", "add", __VA_ARGS__, NULL }
#define TWO_VIS_URL "--url=https://dest.fake.test/dst/two.git"
#define ELSEWHERE "https://else.fake.test/dst/copy.git"
#define FILE_URL "file:///srv/pub@dest.fake.test:dst/copy.git"
#define MOVED(status) \
	"redirects (HTTP " status ") the repository, so it may have been " \
	"renamed: use its current address"
/* private, and the name as JSON */
#define NAMED(name) { 200, V_NONE, "{\"full_name\":" name "," \
	"\"private\":true,\"visibility\":\"private\"}" }
#define GITLAB_NAMED(name) { 200, V_NONE, \
	"{\"path_with_namespace\":\"" name "\",\"visibility\":\"private\"}" }
#define PUBLIC_NAMED(name) { 200, V_NONE, \
	"{\"full_name\":\"" name "\",\"private\":false}" }
#define NOT_CONFIRMED "error: dst/copy on dest.fake.test is not confirmed private"

static const VisCase vis_cases[] = {
	/* a 200 is no confirmation, whatever it says */
	{ "change-200-says-public", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, PUB, PUB, DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED ": the forge accepted the change to private, but "
	    "the forge says that it is public", NULL }, NULL, 1 },
	{ "change-200-empty-then-private", 0,
	  ADD("--private", "--url", VIS_URL), P, P, EXISTS,
	  { 200, V_NONE, "" }, P,
	  DEST_CREATE DEST_CHANGE DEST_GET SOURCE_MIRROR, { NULL },
	  "error:", 0 },
	{ "change-200-says-private", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, P, PUB, DEST_CREATE DEST_CHANGE SOURCE_MIRROR,
	  { "warning: repo creation on forgejo failed: HTTP 409; dst/copy on "
	    "dest.fake.test may already exist", NULL }, "error:", 0 },
	/* the body of a refusal does not count */
	{ "change-403-says-private", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, { 403, V_PRIVATE, NULL }, PUB,
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, "(HTTP 403)", NULL }, NULL, 1 },
	{ "get-fails", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, NOT_FOUND, DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, "could not be read (HTTP 404)", NULL }, NULL, 1 },
	/* neither does what another server says */
	{ "get-from-elsewhere", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, { FOREIGN, V_NONE, NULL },
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, MOVED("302"), NULL }, "localhost", 1 },
	{ "source-from-elsewhere", 0, ADD("--url", VIS_URL),
	  { FOREIGN, V_NONE, NULL }, P, MADE, P, P,
	  SOURCE_GET DEST_CREATE DEST_CHANGE SOURCE_MIRROR,
	  { MOVED("302"), NULL }, "error:", 0 },

	/* an answer about another repository, by its name */
	{ "name/change-other", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, NAMED("\"dst/other\""), PUB,
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/change-other-then-get", 0,
	  ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, NAMED("\"dst/other\""), NAMED("\"dst/copy\""),
	  DEST_CREATE DEST_CHANGE DEST_GET SOURCE_MIRROR, { NULL },
	  "error:", 0 },
	{ "name/get-other", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, NAMED("\"other/copy\""),
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, "(the answer names another repository)", NULL },
	  NULL, 1 },
	{ "name/get-number", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, NAMED("7"),
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/get-null", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, NAMED("null"),
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/get-object", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, NAMED("{\"name\":\"dst/copy\"}"),
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/get-empty", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, NAMED("\"\""),
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/case", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, NAMED("\"DST/Copy\""), PUB,
	  DEST_CREATE DEST_CHANGE SOURCE_MIRROR, { NULL }, "error:", 0 },
	{ "name/github-other", 2, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, NAMED("\"dst/other\""), NAMED("\"dst/other\""),
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/gitlab-other", 3, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, GITLAB_NAMED("dst/other"), GITLAB_NAMED("dst/other"),
	  "GET /dest/namespaces/dst\nPOST /dest/projects\n"
	  "PUT /dest/projects/dst/copy\nGET /dest/projects/dst/copy\n",
	  { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/gitlab-same", 3, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, GITLAB_NAMED("dst/copy"), PUB,
	  "GET /dest/namespaces/dst\nPOST /dest/projects\n"
	  "PUT /dest/projects/dst/copy\n" SOURCE_MIRROR,
	  { NULL }, "error:", 0 },
	{ "name/source-other", 0, ADD("--url", VIS_URL),
	  PUBLIC_NAMED("lightsite/old"), P, EXISTS, PUB, PUB,
	  SOURCE_GET DEST_CREATE DEST_GET,
	  { "warning: could not read the visibility of the source (the answer "
	    "names another repository)", NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "name/source-same", 0, ADD("--url", VIS_URL),
	  PUBLIC_NAMED("lightsite/journeys"), P, EXISTS, PUB, PUB,
	  SOURCE_GET DEST_CREATE SOURCE_MIRROR, { NULL }, "error:", 0 },
	{ "name/new-other", 0, ADD("--url", VIS_URL),
	  PUB, P, { 201, V_NONE, "{\"full_name\":\"dst/copy-1\"}" }, PUB, P,
	  SOURCE_GET DEST_CREATE SOURCE_MIRROR,
	  { "warning: the forge's answer to the creation of dst/copy on "
	    "dest.fake.test names another repository", NULL }, "error:", 0 },
	{ "name/new-number", 0, ADD("--url", VIS_URL),
	  PUB, P, { 201, V_NONE, "{\"full_name\":7}" }, PUB, P,
	  SOURCE_GET DEST_CREATE SOURCE_MIRROR,
	  { "names another repository", NULL }, "error:", 0 },
	{ "name/new-same", 0, ADD("--url", VIS_URL),
	  PUB, P, { 201, V_NONE, "{\"full_name\":\"Dst/copy\"}" }, PUB, P,
	  SOURCE_GET DEST_CREATE DEST_CHANGE SOURCE_MIRROR,
	  { NULL }, "warning:", 0 },
	{ "name/created-other", 0,
	  { "repo", "create", "tools", "--private", "--mirror-to", VIS_URL,
	    NULL },
	  P, NAMED("\"me/other\""), EXISTS, P, P, OWN_CREATE OWN_GET,
	  { "error: repository 'me/tools' on git.fake.test WAS created, but "
	    "is not confirmed private", "names another repository", NULL },
	  NULL, 1 },
	/* the forge answers me/tools to every create: that name counts */
	{ "name/created-renamed", 0,
	  { "repo", "create", "my tools", "--private", NULL },
	  P, NAMED("\"me/tools\""), EXISTS, P, P, OWN_CREATE,
	  { NULL }, "error:", 0 },

	/* no redirect is followed, also not within the forge's own API */
	{ "redirect/change-307", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, { 307, V_PRIVATE, NULL }, PUB,
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED ": the change to private failed (", MOVED("307"),
	    NULL }, "/moved", 1 },
	{ "redirect/change-308", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, { 308, V_PRIVATE, NULL }, PUB,
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, MOVED("308"), NULL }, "/moved", 1 },
	{ "redirect/change-303", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, { 303, V_PRIVATE, NULL }, PUB,
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, MOVED("303"), NULL }, "/moved", 1 },
	{ "redirect/change-307-gitlab", 3, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, { 307, V_PRIVATE, NULL }, PUB,
	  "GET /dest/namespaces/dst\nPOST /dest/projects\n"
	  "PUT /dest/projects/dst/copy\nGET /dest/projects/dst/copy\n",
	  { NOT_CONFIRMED, MOVED("307"), NULL }, "/moved", 1 },
	{ "redirect/get-301", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, { 301, V_PRIVATE, NULL },
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, "could not be read (", MOVED("301"), NULL },
	  "/moved", 1 },
	{ "redirect/get-302", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, { 302, V_PRIVATE, NULL },
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, MOVED("302"), NULL }, "/moved", 1 },
	{ "redirect/get-307-create", 0, { "repo", "create", "tools",
	  "--private", "--mirror-to", VIS_URL, NULL },
	  P, P, MADE, FAILS, { 307, V_PRIVATE, NULL },
	  OWN_CREATE DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, MOVED("307"), NULL }, "/moved", 1 },
	{ "redirect/source-301", 0, ADD("--url", VIS_URL),
	  { 301, V_PUBLIC, NULL }, P, EXISTS, PUB, PUB,
	  SOURCE_GET DEST_CREATE DEST_GET,
	  { "warning: could not read the visibility of the source (",
	    MOVED("301"), NOT_CONFIRMED, NULL }, "/moved", 1 },
	{ "redirect/source-307", 0, ADD("--url", VIS_URL),
	  { 307, V_PUBLIC, NULL }, P, EXISTS, PUB, PUB,
	  SOURCE_GET DEST_CREATE DEST_GET,
	  { MOVED("307"), NOT_CONFIRMED, NULL }, "/moved", 1 },
	{ "redirect/create-307", 0, ADD("--url", VIS_URL),
	  PUB, P, { 307, V_NONE, NULL }, PUB, P,
	  SOURCE_GET DEST_CREATE SOURCE_MIRROR,
	  { "warning: repo creation on forgejo failed: ", MOVED("307"),
	    NULL }, "/moved", 0 },
	{ "redirect/create-308-private", 0, ADD("--private", "--url", VIS_URL),
	  P, P, { 308, V_NONE, NULL }, PUB, PUB,
	  DEST_CREATE DEST_CHANGE DEST_GET,
	  { MOVED("308"), NOT_CONFIRMED, NULL }, "/moved", 1 },
	{ "redirect/created-307", 0,
	  { "repo", "create", "tools", "--private", "--mirror-to", VIS_URL,
	    NULL },
	  P, { 307, V_PRIVATE, NULL }, EXISTS, P, P, OWN_CREATE OWN_GET,
	  { "error: repository 'me/tools' on git.fake.test WAS created, but "
	    "is not confirmed private", MOVED("307"),
	    "Not done: push mirrors\n", NULL }, "/moved", 1 },
	/* a value that is not the expected type, and one that contradicts */
	{ "private-is-text", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, { 200, V_NONE, "{\"private\":\"true\"}" },
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "not-json", 0, ADD("--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, { 200, V_NONE, "<html>private</html>" },
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "github-private-without-visibility", 2,
	  ADD("--private", "--url", VIS_URL), P, P, EXISTS, FAILS,
	  { 200, V_NONE, "{\"private\":true}" },
	  DEST_CREATE DEST_CHANGE DEST_GET, { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "both-flags-private-wins", 0,
	  ADD("--private", "--public", "--url", VIS_URL),
	  P, P, EXISTS, PUB, PUB, DEST_CREATE DEST_CHANGE DEST_GET,
	  { NOT_CONFIRMED, NULL }, NULL, 1 },

	/* a source that is not public, or that cannot be read */
	{ "source-internal", 0, ADD("--url", VIS_URL),
	  { 200, V_INTERNAL, NULL }, P, EXISTS, FAILS, PUB,
	  SOURCE_GET DEST_CREATE DEST_GET,
	  { NOT_CONFIRMED, NULL }, NULL, 1 },
	{ "source-unread", 0, ADD("--url", VIS_URL),
	  NOT_FOUND, P, EXISTS, FAILS, PUB,
	  SOURCE_GET DEST_CREATE DEST_GET,
	  { "warning: could not read the visibility of the source (HTTP 404)",
	    NOT_CONFIRMED, NULL }, NULL, 1 },

	/* a public source changes only what this command created */
	{ "public-source-existing", 0, ADD("--url", VIS_URL),
	  PUB, P, EXISTS, PUB, P, SOURCE_GET DEST_CREATE SOURCE_MIRROR,
	  { NULL }, "error:", 0 },
	{ "public-source-existing-gitlab", 3, ADD("--url", VIS_URL),
	  PUB, P, { 400, V_NONE, NULL }, PUB, P,
	  SOURCE_GET "GET /dest/namespaces/dst\nPOST /dest/projects\n"
	  SOURCE_MIRROR, { NULL }, "error:", 0 },
	{ "public-source-cannot-tell", 0, ADD("--url", VIS_URL),
	  PUB, P, { 200, V_NONE, NULL }, PUB, P,
	  SOURCE_GET DEST_CREATE SOURCE_MIRROR, { NULL }, "error:", 0 },
	{ "public-source-new", 0, ADD("--url", VIS_URL),
	  PUB, P, MADE, PUB, P,
	  SOURCE_GET DEST_CREATE DEST_CHANGE SOURCE_MIRROR,
	  { NULL }, "warning:", 0 },
	{ "public-source-new-change-fails", 0, ADD("--url", VIS_URL),
	  PUB, P, MADE, FAILS, P,
	  SOURCE_GET DEST_CREATE DEST_CHANGE DEST_GET SOURCE_MIRROR,
	  { "warning: dst/copy on dest.fake.test is not confirmed public",
	    NULL }, "error:", 0 },
	{ "public-flag", 0, ADD("--public", "--url", VIS_URL),
	  P, P, EXISTS, PUB, P, DEST_CREATE DEST_CHANGE SOURCE_MIRROR,
	  { NULL }, "error:", 0 },
	{ "public-flag-change-fails", 0, ADD("--public", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, P,
	  DEST_CREATE DEST_CHANGE DEST_GET SOURCE_MIRROR,
	  { "warning: dst/copy on dest.fake.test is not confirmed public: "
	    "the change to public failed (HTTP 403)", NULL }, "error:", 0 },

	/* one destination does not stop the next */
	{ "two-urls", 0, ADD("--private", "--url", VIS_URL, TWO_VIS_URL),
	  P, P, EXISTS, FAILS, PUB,
	  DEST_CREATE DEST_CHANGE DEST_GET TWO_ALL SOURCE_MIRROR,
	  { NOT_CONFIRMED, NULL }, "dst/two on dest.fake.test is not", 1 },
	{ "create-two-urls", 0, { "repo", "create", "tools", "--private",
	  "--mirror-to", VIS_URL,
	  "--mirror-to=https://dest.fake.test/dst/two.git", NULL },
	  P, P, MADE, FAILS, PUB,
	  OWN_CREATE DEST_CREATE DEST_CHANGE DEST_GET TWO_ALL OWN_MIRROR,
	  { NOT_CONFIRMED, "WAS created. Not done: push mirror to " VIS_URL
	    "\n", NULL }, NULL, 1 },
	{ "migrate-two-urls", 0, { "repo", "migrate", SRC_URL, "--to=forgejo",
	  "--owner=me", "--private", "--mirror-to", VIS_URL,
	  "--mirror-to=https://dest.fake.test/dst/two.git", NULL },
	  P, P, EXISTS, FAILS, PUB,
	  "GET /src/repos/src/tools\n"
	  "POST /src/repos/migrate\nPATCH /src/repos/me/tools\n"
	  DEST_CREATE DEST_CHANGE DEST_GET TWO_ALL OWN_MIRROR,
	  { NOT_CONFIRMED, "WAS created. Not done: push mirror to " VIS_URL
	    "\n", NULL }, NULL, 1 },

	/* the new repository itself */
	{ "created-not-private", 0, { "repo", "create", "tools", "--private",
	  "--clone", "--mirror-to", VIS_URL, NULL },
	  P, { 403, V_NONE, NULL }, EXISTS, P, P,
	  OWN_CREATE OWN_GET,
	  { "error: repository 'me/tools' on git.fake.test WAS created, but "
	    "is not confirmed private: the change to private failed (HTTP "
	    "403), and its visibility could not be read (HTTP 403). Not "
	    "done: push mirrors, clone\n", NULL }, "Cloning", 1 },
	{ "created-stays-public", 0,
	  { "repo", "create", "tools", "--private", NULL },
	  P, PUB, EXISTS, P, P, OWN_CREATE OWN_GET,
	  { "WAS created, but is not confirmed private", "the forge says "
	    "that it is public.\n", NULL }, "Not done", 1 },
	{ "created-public-warns", 0,
	  { "repo", "create", "tools", "--public", NULL },
	  P, P, EXISTS, P, P, OWN_CREATE OWN_GET,
	  { "warning: me/tools on git.fake.test is not confirmed public",
	    NULL }, "error:", 0 },
	{ "migrated-not-private", 0, { "repo", "migrate", SRC_URL,
	  "--to=forgejo", "--owner=me", "--private", "--mirror-back",
	  "--mirror-to", VIS_URL, NULL },
	  P, PUB, EXISTS, P, P,
	  "GET /src/repos/src/tools\n"
	  "POST /src/repos/migrate\nPATCH /src/repos/me/tools\n" OWN_GET,
	  { "error: repository 'me/tools' on git.fake.test WAS created, but "
	    "is not confirmed private", "Not done: mirror back, push "
	    "mirrors\n", "error: the code is there already", NULL },
	  "note: migrated", 1 },

	/* a forge that the config does not know */
	{ "unknown-forge-private", 0, ADD("--private", "--url", ELSEWHERE),
	  P, P, EXISTS, P, P, "",
	  { "error: cannot check that dst/copy on else.fake.test is private: "
	    "unknown forge", "forges.<name>.hosts", "--no-create-repo", NULL },
	  NULL, 1 },
	{ "unknown-forge-source-private", 0, ADD("--url", ELSEWHERE),
	  P, P, EXISTS, P, P, SOURCE_GET SOURCE_MIRROR,
	  { "warning: cannot check that dst/copy on else.fake.test is "
	    "private", NULL }, "error:", 0 },
	{ "unknown-forge-source-public", 0, ADD("--url", ELSEWHERE),
	  PUB, P, EXISTS, P, P, SOURCE_GET SOURCE_MIRROR,
	  { NULL }, "cannot check", 0 },
	{ "unknown-forge-create", 0, { "repo", "create", "tools", "--private",
	  "--mirror-to", ELSEWHERE, NULL },
	  P, P, EXISTS, P, P, OWN_CREATE,
	  { "error: cannot check that dst/copy on else.fake.test is private",
	    "WAS created. Not done: push mirror to " ELSEWHERE, NULL },
	  NULL, 1 },
	{ "unparsed-url", 0, ADD("--private",
	  "--url=https://bob:" TARGET_SECRET "@dest.fake.test/copy.git"),
	  P, P, EXISTS, P, P, "",
	  { "error: cannot check that 'https://dest.fake.test/copy.git' is "
	    "private", NULL }, NULL, 1 },

	/* what git reads as something else names no repository to check */
	{ "file-url", 0, ADD("--private", "--url", FILE_URL),
	  P, P, EXISTS, P, P, "", { "error: cannot check that ",
	    "the URL does not name a host", NULL }, NULL, 1 },
	{ "file-url-source-private", 0, ADD("--url", FILE_URL),
	  P, P, EXISTS, P, P, SOURCE_GET, { "error: cannot check that ",
	    NULL }, NULL, 1 },
	{ "helper-url", 0, ADD("--private",
	  "--url=ext::sh@dest.fake.test:dst/copy"),
	  P, P, EXISTS, P, P, "", { "error: cannot check that ", NULL },
	  NULL, 1 },
	{ "git-url-source-public", 0,
	  ADD("--url=git://dest.fake.test/dst/copy.git"),
	  PUB, P, EXISTS, P, P, SOURCE_GET SOURCE_MIRROR, { NULL },
	  "error:", 0 },
	{ "create-path-url", 0, { "repo", "create", "tools", "--private",
	  "--mirror-to=/srv/a@dest.fake.test:dst/copy.git", NULL },
	  P, P, EXISTS, P, P, OWN_CREATE,
	  { "error: could not parse mirror URL", "WAS created. Not done: "
	    "push mirror to ", NULL }, NULL, 1 },
	{ "upper-case-scheme", 0, ADD("--private",
	  "--url=HTTPS://u@dest.fake.test:443/dst/copy.git"),
	  P, P, EXISTS, P, P, DEST_CREATE DEST_CHANGE SOURCE_MIRROR,
	  { NULL }, "error:", 0 },
	{ "create-upper-case-scheme", 0, { "repo", "create", "tools",
	  "--private",
	  "--mirror-to=HTTPS://u@dest.fake.test:443/dst/copy.git", NULL },
	  P, P, MADE, P, P,
	  OWN_CREATE DEST_CREATE DEST_CHANGE OWN_MIRROR,
	  { NULL }, "error:", 0 },

	{ "no-create-repo", 0, ADD("--no-create-repo", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, PUB, SOURCE_MIRROR, { NULL }, "warning:", 0 },
	{ "no-create-repo-private", 0,
	  ADD("--no-create-repo", "--private", "--url", VIS_URL),
	  P, P, EXISTS, FAILS, PUB, SOURCE_MIRROR,
	  { "warning: with --no-create-repo gitctl does not check the "
	    "destination", NULL }, "error:", 0 },

	{ "dry-run-add", 0, { "-n", "mirror", "add", "--private", "--url",
	  VIS_URL, NULL }, P, P, EXISTS, FAILS, PUB, "",
	  { "/dest/repos/dst/copy\n",
	    "/repos/lightsite/journeys/push_mirrors\n", NULL }, "error:", 0 },
	{ "dry-run-add-match-source", 0, { "-n", "mirror", "add", "--url",
	  VIS_URL, NULL }, P, P, EXISTS, FAILS, PUB, "",
	  { "/repos/lightsite/journeys/push_mirrors\n", NULL }, "error:", 0 },
	{ "dry-run-create", 0, { "-n", "repo", "create", "tools", "--private",
	  "--mirror-to", VIS_URL, NULL }, P, P, EXISTS, FAILS, PUB, "",
	  { "/dest/repos/dst/copy\n", "/push_mirrors\n", NULL }, "error:",
	  0 },

	/* user info of a URL stays out of the messages */
	{ "secret-url", 0, { "repo", "create", "tools", "--private",
	  "--mirror-to", SECRET_URL, NULL },
	  P, P, EXISTS, FAILS, PUB, OWN_CREATE,
	  { "Not done: push mirror to " VIS_URL "\n", NULL }, NULL, 1 },
	{ "secret-source", 0, { "repo", "migrate",
	  "https://bob:" TARGET_SECRET "@git.fake.test/src/tools",
	  "--to=forgejo", "--owner=me", NULL },
	  P, P, EXISTS, P, P, "GET /src/repos/src/tools\n"
	  "POST /src/repos/migrate\nPATCH /src/repos/me/tools\n",
	  { "note: migrated to me/tools on git.fake.test\n", NULL },
	  NULL, 0 }
};

/*
 * Two forges with state.  A is the default_host's server, and B another
 * one.  The destination's host is as the config has it, mostly without
 * an api_url of its own.  In every string @A@ and @B@ are the ports.
 */
typedef struct {
	const gchar *name;
	const gchar *hosts;		/* more entries under hosts: */
	const gchar *args[12];		/* the first may be NAME=value */
	gboolean source_public;
	const gchar *a;			/* what A was asked, exactly */
	const gchar *b;
	const gchar *err[4];
	gint status;
} TwoCase;

typedef struct {
	Fixture fx;
	SoupServer *server;		/* B */
	GHashTable *repos[2];		/* "me/x" to "true" if private */
	GString *seen[2];
	guint port[2];
} TwoFixture;

static void
two_handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	TwoFixture *two = user_data;
	SoupMessageBody *sent;
	g_autofree gchar *text = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *name = NULL;
	const gchar *method;
	const gchar *is_private;
	guint status;
	guint i;

	i = server == two->server ? 1 : 0;
	method = soup_server_message_get_method(msg);
	g_string_append_printf(two->seen[i], "%s %s\n", method, path);
	sent = soup_server_message_get_request_body(msg);
	text = g_strndup(sent->data, sent->length);
	is_private = strstr(text, "\"private\":true") != NULL
		? "true" : "false";

	status = SOUP_STATUS_OK;
	if (g_str_has_suffix(path, "/push_mirrors")) {
		status = SOUP_STATUS_CREATED;
	} else if (g_strcmp0(method, "POST") == 0) {
		g_autofree gchar *repo = NULL;
		const gchar *start;

		/* POST /orgs/me/repos {"name":"x",...}, or "repo_name" */
		start = strstr(text, "name\":\"");
		g_assert_nonnull(start);
		start += strlen("name\":\"");
		repo = g_strndup(start, strcspn(start, "\""));
		name = g_strconcat("me/", repo, NULL);
		if (g_hash_table_contains(two->repos[i], name)) {
			status = SOUP_STATUS_CONFLICT;
		} else {
			status = SOUP_STATUS_CREATED;
			g_hash_table_insert(two->repos[i], g_strdup(name),
				g_strdup(is_private));
		}
	} else if (g_str_has_prefix(path, "/api/repos/")) {
		name = g_strdup(path + strlen("/api/repos/"));
		if (!g_hash_table_contains(two->repos[i], name))
			status = SOUP_STATUS_NOT_FOUND;
		else if (g_strcmp0(method, "PATCH") == 0)
			g_hash_table_insert(two->repos[i], g_strdup(name),
				g_strdup(is_private));
	}

	body = (name != NULL && status < 300)
		? g_strdup_printf("{\"full_name\":\"%s\",\"private\":%s}", name,
		      (const gchar *)g_hash_table_lookup(two->repos[i], name))
		: g_strdup(g_str_has_suffix(path, "/users/acme/repos")
		           ? "[]" : "{}");
	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_COPY, body, strlen(body));
}

static gchar *
two_expand(TwoFixture *two, const gchar *text)
{
	g_autoptr(GString) out = NULL;
	guint i;

	out = g_string_new(text);
	for (i = 0; i < 2; i++) {
		g_autofree gchar *port = NULL;

		port = g_strdup_printf("%u", two->port[i]);
		g_string_replace(out, i == 0 ? "@A@" : "@B@", port, 0);
	}
	return g_strdup(out->str);
}

static void
two_setup(TwoFixture *two, gconstpointer data)
{
	const TwoCase *c = data;
	const gchar *ssh_host;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *text = NULL;
	SoupServer *servers[2];
	guint i;

	fixture_setup(&two->fx, NULL);
	soup_server_remove_handler(two->fx.server, NULL);
	two->server = soup_server_new(NULL, NULL);
	g_assert_true(soup_server_listen_local(two->server, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &err));
	g_assert_no_error(err);

	servers[0] = two->fx.server;
	servers[1] = two->server;
	for (i = 0; i < 2; i++) {
		GSList *uris;

		soup_server_add_handler(servers[i], NULL, two_handle, two,
			NULL);
		uris = soup_server_get_uris(servers[i]);
		two->port[i] = (guint)g_uri_get_port((GUri *)uris->data);
		g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
		two->seen[i] = g_string_new(NULL);
		two->repos[i] = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, g_free);
	}
	g_hash_table_insert(two->repos[0], g_strdup("me/x"),
		g_strdup(c->source_public ? "false" : "true"));

	/* origin's host is the ssh_host, unless the row lists it as a host */
	ssh_host = strstr(c->hosts, "fake-ssh-alias") != NULL
		? "" : "    ssh_host: fake-ssh-alias\n";
	yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.fake.test\n"
		"%s"
		"    default_host: git.fake.test\n"
		"%s"
		"    api_url: \"http://127.0.0.1:@A@/api\"\n", c->hosts,
		ssh_host);
	text = two_expand(two, yaml);
	path = g_build_filename(two->fx.tmpdir, "xdg", "gitctl",
		"config.yaml", NULL);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

static void
two_teardown(TwoFixture *two, gconstpointer data)
{
	guint i;

	for (i = 0; i < 2; i++) {
		g_hash_table_unref(two->repos[i]);
		g_string_free(two->seen[i], TRUE);
	}
	g_clear_object(&two->server);
	fixture_teardown(&two->fx, NULL);
}

static void
test_two_servers(TwoFixture *two, gconstpointer data)
{
	const gchar *env[] = { "FORGEJO_TOKEN=" SHARED, NULL, NULL };
	const TwoCase *c = data;
	g_auto(GStrv) args = NULL;
	guint i;

	args = g_new0(gchar *, G_N_ELEMENTS(c->args) + 1);
	for (i = 0; c->args[i] != NULL; i++)
		args[i] = two_expand(two, c->args[i]);
	i = strchr(args[0], '=') != NULL ? 1 : 0;
	if (i == 1)
		env[1] = args[0];
	vis_run_env(&two->fx, (const gchar * const *)args + i, env);

	g_assert_cmpstr(two->seen[0]->str, ==, c->a);
	g_assert_cmpstr(two->seen[1]->str, ==, c->b);
	g_assert_cmpstr(g_hash_table_lookup(two->repos[0], "me/x"), ==,
		c->source_public ? "false" : "true");
	for (i = 0; c->err[i] != NULL; i++) {
		g_autofree gchar *part = NULL;

		part = two_expand(two, c->err[i]);
		vis_assert_err(&two->fx, part);
	}
	if (c->status == 0)
		g_assert_null(strstr(two->fx.err, "error:"));
	g_assert_cmpint(two->fx.status, ==, c->status);
}

#define PLAIN_HOST "      - dest.fake.test\n"
#define HOST_ON(host, api) \
	"      - { host: " host ", token: " OWN ", api_url: \"" api "\" }\n"
#define ON_B HOST_ON("127.0.0.1", "http://127.0.0.1:@B@/api")
#define TWO_ADD(...) { "-R", "me/x", "mirror", "add", __VA_ARGS__, NULL }
#define OVERRIDE "GITCTL_HOST_FORGEJO=dest.fake.test"
#define OVERRIDE_ADD(...) { OVERRIDE, "-R", "me/x", "mirror", "add", \
	__VA_ARGS__, NULL }
#define X_URL "https://dest.fake.test/me/x.git"
#define X_GET "GET /api/repos/me/x\n"
#define X_MIRROR "POST /api/repos/me/x/push_mirrors\n"
#define ALL_OF(repo) \
	"POST /api/orgs/me/repos\nPATCH /api/repos/me/" repo "\n"
#define NO_ADDRESS \
	{ "error: cannot ask for me/x on dest.fake.test: the host has no " \
	  "api_url", "No mirror to it was added. Set api_url on the entry of " \
	  "'dest.fake.test' under forges.forgejo.hosts", \
	  "--no-create-repo", NULL }
#define NOT_PRIVATE \
	{ "error: me/x on dest.fake.test is not confirmed private", \
	  "dest.fake.test", NULL }
#define NOT_NEW \
	{ "error: me/x on dest.fake.test was not created now", \
	  "Not done: push mirror to " X_URL, NULL }
#define NOT_MADE \
	{ "warning: repo creation on forgejo failed: ", "dest.fake.test", NULL }
#define OTHER_PORT(port) \
	{ "error: cannot ask for me/x on 127.0.0.1: the URL has port " port, \
	  "No mirror to it was added", NULL }

static const TwoCase two_cases[] = {
	/* no api_url: the default_host's me/x is the source itself */
	{ "no-address/private", PLAIN_HOST, TWO_ADD("--private", "--url",
	  X_URL), FALSE, "", "", NO_ADDRESS, 1 },
	{ "no-address/public", PLAIN_HOST, TWO_ADD("--public", "--url",
	  X_URL), FALSE, "", "", NO_ADDRESS, 1 },
	{ "no-address/match-private", PLAIN_HOST, TWO_ADD("--url", X_URL),
	  FALSE, X_GET, "", NO_ADDRESS, 1 },
	{ "no-address/match-public", PLAIN_HOST, TWO_ADD("--url", X_URL),
	  TRUE, X_GET, "", NO_ADDRESS, 1 },
	{ "no-address/ssh", PLAIN_HOST, TWO_ADD("--private", "--url",
	  "git@dest.fake.test:me/x.git"), FALSE, "", "", NO_ADDRESS, 1 },
	{ "no-address/dry-run", PLAIN_HOST, { "-n", "-R", "me/x", "mirror",
	  "add", "--private", "--url", X_URL, NULL }, FALSE, "", "",
	  NO_ADDRESS, 1 },
	{ "no-address/create-private", PLAIN_HOST, { "repo", "create", "me/y",
	  "--private", "--mirror-to", "https://dest.fake.test/me/y.git",
	  NULL }, FALSE, ALL_OF("y"), "",
	  { "error: cannot ask for me/y on dest.fake.test", "WAS created. "
	    "Not done: push mirror to https://dest.fake.test/me/y.git\n",
	    NULL }, 1 },
	{ "no-address/create", PLAIN_HOST, { "repo", "create", "me/y",
	  "--mirror-to", X_URL, NULL }, FALSE,
	  "POST /api/orgs/me/repos\nGET /api/repos/me/y\n",
	  "", NO_ADDRESS, 1 },
	{ "no-address/create-public", PLAIN_HOST, { "repo", "create", "me/y",
	  "--public", "--mirror-to", X_URL, NULL }, FALSE, ALL_OF("y"), "",
	  NO_ADDRESS, 1 },
	{ "no-address/migrate", PLAIN_HOST, { "repo", "migrate",
	  "https://git.fake.test/src/y", "--to=forgejo", "--owner=me",
	  "--public", "--mirror-to", X_URL, NULL }, FALSE,
	  "GET /api/repos/src/y\nPOST /api/repos/migrate\n", "",
	  NO_ADDRESS, 1 },
	{ "no-address/next-url", PLAIN_HOST ON_B, TWO_ADD("--private",
	  "--url", X_URL, "--url=http://127.0.0.1:@B@/me/x.git"), FALSE,
	  X_MIRROR, ALL_OF("x"), NO_ADDRESS, 1 },
	{ "no-address/no-create-repo", PLAIN_HOST, TWO_ADD("--no-create-repo",
	  "--url", X_URL), FALSE, X_MIRROR, "", { NULL }, 0 },

	/* these do have an address */
	{ "address/own", HOST_ON("dest.fake.test", "http://127.0.0.1:@B@/api"),
	  TWO_ADD("--private", "--url", X_URL), FALSE, X_MIRROR,
	  ALL_OF("x"), { NULL }, 0 },
	{ "address/default-host", PLAIN_HOST, TWO_ADD("--private", "--url",
	  "https://git.fake.test/me/copy.git"), FALSE,
	  ALL_OF("copy") X_MIRROR, "", { NULL }, 0 },
	{ "address/ssh-host", PLAIN_HOST, TWO_ADD("--private", "--url",
	  "git@fake-ssh-alias:me/copy.git"), FALSE,
	  ALL_OF("copy") X_MIRROR, "", { NULL }, 0 },

	/*
	 * GITCTL_HOST_FORGEJO=dest.fake.test: that host is asked at its own
	 * address, which is not there, and never the config's server.
	 */
	{ "override/private", PLAIN_HOST, OVERRIDE_ADD("--private", "--url",
	  X_URL), FALSE, X_GET, "", NOT_PRIVATE, 1 },
	{ "override/public", PLAIN_HOST, OVERRIDE_ADD("--public", "--url", X_URL),
	  FALSE, X_GET X_MIRROR, "", NOT_MADE, 0 },
	{ "override/match", PLAIN_HOST, OVERRIDE_ADD("--url", X_URL), FALSE,
	  X_GET X_GET, "", NOT_PRIVATE, 1 },
	{ "override/not-in-hosts", "", OVERRIDE_ADD("--public", "--url", X_URL),
	  TRUE, X_GET X_MIRROR, "", { NULL }, 0 },
	{ "override/create-private", PLAIN_HOST, { OVERRIDE, "repo",
	  "create", "me/y",
	  "--private", "--mirror-to", X_URL, NULL }, FALSE, ALL_OF("y"), "",
	  NOT_NEW, 1 },
	{ "override/create-public", PLAIN_HOST, { OVERRIDE, "repo",
	  "create", "me/y",
	  "--public", "--mirror-to", X_URL, NULL }, FALSE,
	  ALL_OF("y"), "", NOT_NEW, 1 },
	/* without an ssh_host in the config, its getter has the override */
	{ "override/no-ssh-host", PLAIN_HOST "      - fake-ssh-alias\n",
	  OVERRIDE_ADD("--public", "--url", X_URL), FALSE, X_GET X_MIRROR, "", NOT_MADE,
	  0 },
	/* its own api_url counts */
	{ "override/own-api-url", HOST_ON("dest.fake.test",
	  "http://127.0.0.1:@B@/api"), OVERRIDE_ADD("--private", "--url",
	  X_URL), FALSE, X_MIRROR, ALL_OF("x"), { NULL }, 0 },
	{ "override/default-host", PLAIN_HOST, OVERRIDE_ADD("--private", "--url",
	  "https://git.fake.test/me/copy.git"), FALSE,
	  ALL_OF("copy") X_MIRROR, "", { NULL }, 0 },
	{ "override/ssh-host", PLAIN_HOST, OVERRIDE_ADD("--private", "--url",
	  "git@fake-ssh-alias:me/copy.git"), FALSE,
	  ALL_OF("copy") X_MIRROR, "", { NULL }, 0 },
	{ "override/list", PLAIN_HOST, { OVERRIDE, "repo",
	  "list",
	  "https://dest.fake.test/acme", NULL }, FALSE, "", "",
	  { "error: HTTP request failed: ", "dest.fake.test", NULL }, 1 },
	{ "override/list-default-host", PLAIN_HOST, { OVERRIDE, "repo",
	  "list",
	  "https://git.fake.test/acme", NULL }, FALSE,
	  "GET /api/users/acme/repos\n", "", { NULL }, 0 },
	{ "override/list-ssh-host", PLAIN_HOST, { OVERRIDE, "repo",
	  "list",
	  "https://fake-ssh-alias/acme", NULL }, FALSE,
	  "GET /api/users/acme/repos\n", "", { NULL }, 0 },
	{ "address/list-ssh-host", PLAIN_HOST, { "repo", "list",
	  "https://fake-ssh-alias/acme", NULL }, FALSE,
	  "GET /api/users/acme/repos\n", "", { NULL }, 0 },

	/* a port that is not the API's may be another server */
	{ "port/other", HOST_ON("127.0.0.1", "http://127.0.0.1:@A@/api"),
	  TWO_ADD("--private", "--url", "http://127.0.0.1:@B@/me/x.git"),
	  FALSE, "", "", OTHER_PORT("@B@"), 1 },
	{ "port/other-public", HOST_ON("127.0.0.1",
	  "http://127.0.0.1:@A@/api"), TWO_ADD("--public", "--url",
	  "HTTP://127.0.0.1:@B@/me/x.git"), FALSE, "", "",
	  OTHER_PORT("@B@"), 1 },
	{ "port/other-dry-run", ON_B, { "-n", "-R", "me/x", "mirror", "add",
	  "--url", "http://127.0.0.1:@A@/me/x.git", NULL }, FALSE, "", "",
	  OTHER_PORT("@A@"), 1 },
	{ "port/other-create", ON_B, { "repo", "create", "me/y",
	  "--mirror-to=http://127.0.0.1:1/me/x.git", NULL }, FALSE,
	  "POST /api/orgs/me/repos\nGET /api/repos/me/y\n", "",
	  OTHER_PORT("1"), 1 },
	{ "port/api-has-none", HOST_ON("127.0.0.1", "https://127.0.0.1/api"),
	  TWO_ADD("--private", "--url", "https://127.0.0.1:@B@/me/x.git"),
	  FALSE, "", "", OTHER_PORT("@B@"), 1 },
	{ "port/other-scheme-default", ON_B, TWO_ADD("--private", "--url",
	  "https://127.0.0.1:80/me/x.git"), FALSE, "", "",
	  OTHER_PORT("80"), 1 },
	{ "port/other-host", HOST_ON("dest.fake.test",
	  "http://127.0.0.1:@B@/api"), TWO_ADD("--private", "--url",
	  "http://dest.fake.test:@B@/me/x.git"), FALSE, "", "",
	  { "error: cannot ask for me/x on dest.fake.test: the URL has port "
	    "@B@", NULL }, 1 },
	{ "port/same", ON_B, TWO_ADD("--private", "--url",
	  "http://127.0.0.1:@B@/me/x.git"), FALSE, X_MIRROR, ALL_OF("x"),
	  { NULL }, 0 },
	{ "port/none", ON_B, TWO_ADD("--private", "--url",
	  "http://127.0.0.1/me/x.git"), FALSE, X_MIRROR, ALL_OF("x"),
	  { NULL }, 0 },
	{ "port/default", ON_B, TWO_ADD("--private", "--url",
	  "https://127.0.0.1:443/me/x.git"), FALSE, X_MIRROR, ALL_OF("x"),
	  { NULL }, 0 },
	{ "port/ssh", ON_B, TWO_ADD("--private", "--url",
	  "ssh://git@127.0.0.1:2222/me/x.git"), FALSE, X_MIRROR,
	  ALL_OF("x"), { NULL }, 0 },
	{ "port/no-create-repo", ON_B, TWO_ADD("--no-create-repo", "--url",
	  "http://127.0.0.1:@A@/me/x.git"), FALSE, X_MIRROR, "",
	  { NULL }, 0 }
};

/* the change, then the word of the GET; all of them on every forge */
static void
add_visibility_generated(
	VisCommand command,
	guint      forge,
	guint      status,
	VisWord    word
){
	static const gchar * const words[] = {
		"nothing", "public", "internal", "private"
	};
	static const gchar * const commands[] = {
		"create", "add"
	};
	static const gchar * const create_args[] = {
		"repo", "create", "tools", "--private", "--mirror-to", VIS_URL
	};
	static const gchar * const add_args[] = {
		"mirror", "add", "--url", VIS_URL
	};
	static VisGenerated runs[96];	/* the tests read them later */
	static guint n_runs = 0;
	gboolean by_source;

	/* "mirror add" once with the flag, and once with a private source */
	for (by_source = FALSE; by_source <= (command == VIS_ADD);
	     by_source++) {
		VisGenerated *g;
		g_autofree gchar *path = NULL;
		guint i;

		g_assert_cmpuint(n_runs, <, G_N_ELEMENTS(runs));
		g = &runs[n_runs++];
		g->command = command;
		g->word = word;
		g->c.forge = forge;
		g->c.own.word = V_PRIVATE;
		g->c.change.status = status;
		g->c.get.word = word;
		if (command == VIS_CREATE) {
			for (i = 0; i < G_N_ELEMENTS(create_args); i++)
				g->c.args[i] = create_args[i];
			/* an empty repository is not mirrored to an old one */
			g->c.create.status = 201;
		} else {
			for (i = 0; i < G_N_ELEMENTS(add_args); i++)
				g->c.args[i] = add_args[i];
			if (by_source)
				g->c.source.word = V_PRIVATE;
			else
				g->c.args[i] = "--private";
		}
		path = g_strdup_printf(
			"/cli/visibility/%s%s/%s/change-%u/get-says-%s",
			commands[command], by_source ? "-private-source" : "",
			vis_forges[forge].forge, status, words[word]);
		g_test_add_vtable(path, sizeof(Fixture), g,
			(GTestFixtureFunc)vis_generated_setup,
			(GTestFixtureFunc)test_visibility_generated,
			(GTestFixtureFunc)fixture_teardown);
	}
}

static void
add_visibility_tests(void)
{
	static const guint statuses[] = { 403, 404, 500, 302 };
	static const VisCommand commands[] = { VIS_CREATE, VIS_ADD };
	gsize c;
	gsize f;
	gsize s;
	guint word;

	/* all four forges for one failure, and all failures for one forge */
	for (c = 0; c < G_N_ELEMENTS(commands); c++)
		for (f = 0; f < G_N_ELEMENTS(vis_forges); f++)
			for (s = 0; s < (f == 0 ? G_N_ELEMENTS(statuses) : 1); s++)
				for (word = V_NONE; word <= V_PRIVATE; word++)
					add_visibility_generated(commands[c],
						f, statuses[s],
						(VisWord)word);

	for (c = 0; c < G_N_ELEMENTS(vis_cases); c++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/visibility/", vis_cases[c].name, NULL);
		g_test_add(path, Fixture, &vis_cases[c], vis_setup,
			test_visibility_case, fixture_teardown);
	}

	for (c = 0; c < G_N_ELEMENTS(two_cases); c++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/visibility/", two_cases[c].name, NULL);
		g_test_add(path, TwoFixture, &two_cases[c], two_setup,
			test_two_servers, two_teardown);
	}
}

/* ── secrets stay out of the output (VENTURE #953, #957) ─────────────────── */

/*
 * One place where a secret can stand.  Every dummy secret starts with
 * HUSH, and a run prints none of it, neither with no flag nor with
 * --verbose, --dry-run or both.
 */
#define HUSH "hush-"
#define HUSH_URL(name) \
	"https://bob:" HUSH name "-pw@git.fake.test/acme/copy.git"
#define HUSH_FULL(name) \
	HUSH_URL(name) "?sig=" HUSH name "-query#" HUSH name "-fragment"

/* what is printed of them */
#define HUSH_SHOWN "https://git.fake.test/acme/copy.git"

typedef struct {
	const gchar *name;
	const gchar *config;		/* NULL is SECRET_CONFIG */
	const gchar *env[4];
	const gchar *remote;		/* origin's URL, or NULL */
	const gchar *args[10];
	const gchar *sent[3];		/* the server must see these */
	const gchar *err;		/* printed with --verbose, or NULL */
	const gchar *refuse;		/* as in the Fixture */
	const gchar *refuse_body;
	gint status;
} SecretCase;

#define SECRET_FORGE(forge) \
	"forges:\n  " forge ":\n    hosts: [git.fake.test]\n" \
	"    api_url: \"@API@\"\n"
#define SECRET_CONFIG SECRET_FORGE("forgejo")
#define SECRET_ALIAS \
	SECRET_CONFIG "aliases:\n" \
	"  ver: \"api GET /version?private_token=" HUSH "alias\"\n"
/* a verb that does not exist */
#define VERB(noun) \
	{ "verb-" noun, NULL, { NULL }, NULL, { noun, HUSH_FULL("verb"), NULL }, \
	  { NULL }, "unknown verb 'https://git.fake.test/acme/copy.git'", \
	  NULL, NULL, 1 }

static const SecretCase secret_cases[] = {
	/* the request line */
	{ "api-query", NULL, { NULL }, NULL,
	  { "api", "GET", "/version?page=2&private_token=" HUSH "query", NULL },
	  { "/api/v1/version?page=2&private_token=" HUSH "query", NULL },
	  "/api/v1/version?page=2&private_token=***\n", NULL, NULL, 0 },
	{ "api-path-url", NULL, { NULL }, NULL,
	  { "api", "GET", "/https://bob:" HUSH "path@x.test/version", NULL },
	  { HUSH "path@x.test/version", NULL }, "//x.test/version\n",
	  NULL, NULL, 1 },
	{ "api-method", NULL, { NULL }, NULL,
	  { "api", HUSH_FULL("method"), "/version", NULL }, { NULL },
	  NULL, NULL, NULL, 1 },
	{ "pr-number", NULL, { NULL }, NULL,
	  { "pr", "get", HUSH_FULL("number"), NULL }, { "/pulls/", NULL },
	  "/pulls/" HUSH_SHOWN "\n", NULL, NULL, 1 },
	{ "api-url", "forges:\n  forgejo:\n    hosts: [git.fake.test]\n"
	  "    api_url: \"http://bob:" HUSH "api@@APIHOST@/api/v1\"\n",
	  { NULL }, NULL, { "api", "GET", "/version", NULL },
	  { "GET http://127.0.0.1", NULL }, "/api/v1/version\n", NULL, NULL,
	  0 },
	{ "api-url-invalid", "forges:\n  forgejo:\n    hosts: [git.fake.test]\n"
	  "    api_url: \"http://bob:" HUSH "api@git.fake.test:x/api\"\n",
	  { NULL }, NULL, { "api", "GET", "/version", NULL }, { NULL },
	  "error: ", NULL, NULL, 1 },
	{ "api-url-scheme", "forges:\n  forgejo:\n    hosts: [git.fake.test]\n"
	  "    api_url: \"ftp://bob:" HUSH "api@git.fake.test/api?token="
	  HUSH "q\"\n",
	  { NULL }, NULL, { "api", "GET", "/version", NULL }, { NULL },
	  "error: ", NULL, NULL, 1 },

	/* a CI secret's value has a common name (VENTURE #980) */
	{ "ci-secret", NULL, { NULL }, NULL,
	  { "api", "PUT", "/repos/lightsite/journeys/actions/secrets/KEY",
	    "--body", "{\"data\":\"" HUSH "data\"}", NULL },
	  { "{\"data\":\"" HUSH "data\"}", NULL }, "{\"data\":\"***\"}",
	  NULL, NULL, 0 },
	{ "ci-variable", NULL, { NULL }, NULL,
	  { "api", "PUT", "/projects/1/variables/K", "--body",
	    "{\"key\":\"K\",\"value\":\"" HUSH "value\"}", NULL },
	  { HUSH "value", NULL }, "{\"key\":\"K\",\"value\":\"***\"}",
	  NULL, NULL, 0 },
	/* the request body */
	{ "body-url", NULL, { NULL }, NULL,
	  { "api", "POST", "/repos/lightsite/journeys/releases", "--body",
	    "{\"list\":[{\"clone_addr\":\"" HUSH_FULL("body") "\"}],"
	    "\"text\":\"see " HUSH_URL("text") " now\"}", NULL },
	  { HUSH_FULL("body"), HUSH_URL("text"), NULL },
	  "\"clone_addr\":\"https://git.fake.test/acme/copy.git\"", NULL,
	  NULL, 0 },
	{ "body-token", NULL, { NULL }, NULL,
	  { "api", "POST", "/repos/lightsite/journeys/releases", "--body",
	    "{\"deep\":[{\"runners_token\":\"" HUSH "token\"}]}", NULL },
	  { "\"" HUSH "token\"", NULL }, "\"runners_token\":\"***\"", NULL,
	  NULL, 0 },
	{ "body-not-json", NULL, { NULL }, NULL,
	  { "api", "POST", "/repos/lightsite/journeys/releases", "--body",
	    "{\"password\":\"" HUSH "broken\"", NULL },
	  { HUSH "broken", NULL }, "[http] body: (not JSON", NULL, NULL, 0 },
	{ "webhook", NULL, { NULL }, NULL,
	  { "webhook", "create", "--url", HUSH_FULL("hook"), "--secret",
	    HUSH "hook-secret", NULL },
	  { HUSH_FULL("hook"), "\"" HUSH "hook-secret\"", NULL },
	  "\"url\":\"https://git.fake.test/acme/copy.git\"", NULL, NULL, 0 },

	/* a URL as argument */
	{ "mirror-add", NULL, { NULL }, NULL,
	  { "mirror", "add", "--no-create-repo", "--url", HUSH_FULL("mirror"),
	    "--token=" HUSH "mirror-token", NULL },
	  { HUSH "mirror-pw", "\"" HUSH "mirror-token\"", NULL },
	  "\"remote_address\":\"https://git.fake.test/acme/copy.git\"",
	  NULL, NULL, 0 },
	{ "mirror-add-refused", NULL, { NULL }, NULL,
	  { "mirror", "add", "--no-create-repo", "--url",
	    "https://git.fake.test/acme/copy.git",
	    "--token=" HUSH "mirror-token", NULL },
	  { "\"" HUSH "mirror-token\"", NULL }, NULL,
	  "/push_mirrors", "{\"message\":\"cannot push to "
	  "https://oauth2:" HUSH "answer@git.fake.test/acme/copy.git?"
	  HUSH "answer-query\"}", 1 },
	{ "mirror-add-user-info", NULL, { NULL }, NULL,
	  { "mirror", "add", "--no-create-repo", "--url", HUSH_URL("mirror"),
	    NULL }, { HUSH "mirror-pw", NULL }, "\"remote_address\":\""
	  "https://git.fake.test/acme/copy.git\"", NULL, NULL, 0 },
	{ "create-mirror-to", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", "--mirror-to", HUSH_FULL("to"),
	    NULL }, { "POST http://127.0.0.1", NULL },
	  "could not parse mirror URL 'https://git.fake.test/acme/copy.git'",
	  NULL, NULL, 1 },
	{ "create-mirror-to-user-info", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", "--mirror-to", HUSH_URL("to"),
	    "--token-forgejo=" HUSH "to-token", NULL },
	  { HUSH "to-pw", "\"" HUSH "to-token\"", NULL },
	  "\"remote_address\":\"https://git.fake.test/acme/copy.git\"",
	  NULL, NULL, 0 },
	{ "migrate-source", NULL, { NULL }, NULL,
	  { "repo", "migrate", HUSH_URL("source"), "--to=forgejo",
	    "--owner=acme", NULL },
	  { "POST http://127.0.0.1", NULL },
	  "note: migrating https://git.fake.test/acme/copy.git -> ", NULL, NULL,
	  0 },
	{ "migrate-to", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools", "--to",
	    HUSH_FULL("forge"), NULL }, { NULL },
	  "unknown forge type 'https://git.fake.test/acme/copy.git'", NULL,
	  NULL, 1 },
	{ "list-url", NULL, { NULL }, NULL,
	  { "repo", "list", "https://bob:" HUSH "list@git.fake.test:x/acme",
	    NULL }, { NULL }, "error: ", NULL, NULL, 1 },
	{ "list-extra", NULL, { NULL }, NULL,
	  { "repo", "list", "acme", HUSH_FULL("extra"), NULL }, { NULL },
	  "extra argument 'https://git.fake.test/acme/copy.git'", NULL, NULL,
	  1 },
	{ "create-extra", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", HUSH_FULL("extra"), NULL },
	  { NULL }, "extra argument 'https://git.fake.test/acme/copy.git'",
	  NULL, NULL, 1 },
	{ "migrate-extra", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools",
	    HUSH_FULL("extra"), "--to=forgejo", NULL }, { NULL },
	  "extra argument 'https://git.fake.test/acme/copy.git'", NULL, NULL,
	  1 },
	{ "get-extra", NULL, { NULL }, NULL,
	  { "repo", "get", "acme/tools", "bob:" HUSH "extra@git.fake.test/x",
	    NULL }, { NULL }, "extra argument 'git.fake.test/x'", NULL, NULL,
	  1 },

	/* the repository of the command */
	{ "repo-option", NULL, { NULL }, NULL,
	  { "-R", "https://bob:" HUSH "slug@git.fake.test", "pr", "list",
	    NULL }, { NULL }, "--repo: 'https://git.fake.test'", NULL, NULL, 1 },
	{ "repo-variable", NULL,
	  { "GITCTL_REPO=bob:" HUSH "slug@git.fake.test", NULL }, NULL,
	  { "pr", "list", NULL }, { NULL }, "GITCTL_REPO: 'git.fake.test'", NULL, NULL, 1 },
	{ "remote-invalid", NULL, { NULL },
	  "https://bob:" HUSH "remote@git.fake.test:x/acme/tools.git",
	  { "pr", "list", NULL }, { NULL }, "error: ", NULL, NULL, 1 },
	{ "remote-unknown-host", NULL, { NULL },
	  "https://bob:" HUSH "remote@other.fake.test/acme/tools.git?" HUSH "q",
	  { "pr", "list", NULL }, { NULL }, "error: ", NULL, NULL, 1 },
	{ "remote-no-repo", NULL, { NULL },
	  "https://bob:" HUSH "remote@git.fake.test/",
	  { "pr", "list", NULL }, { NULL }, "error: ", NULL, NULL, 1 },
	{ "remote-option", NULL, { NULL }, NULL,
	  { "-r", HUSH_FULL("name"), "pr", "list", NULL }, { NULL },
	  NULL, NULL, NULL, 1 },

	/* an error of the command line, and names in it */
	VERB("ci"), VERB("commit"), VERB("config"), VERB("issue"),
	VERB("key"), VERB("label"), VERB("mirror"), VERB("notification"),
	VERB("pr"), VERB("release"), VERB("repo"), VERB("webhook"),
	{ "command", NULL, { NULL }, NULL, { HUSH_FULL("command"), NULL },
	  { NULL }, "unknown command 'https://git.fake.test/acme/copy.git'",
	  NULL, NULL, 1 },
	{ "option-value", NULL, { NULL }, NULL,
	  { "repo", "list", "--limit=bob:" HUSH "limit@git.fake.test/x",
	    NULL }, { NULL }, "git.fake.test/x", NULL, NULL, 1 },
	{ "global-output", NULL, { NULL }, NULL,
	  { "--output=" HUSH_FULL("output"), "pr", "list", NULL }, { NULL },
	  "'https://git.fake.test/acme/copy.git'", NULL, NULL, 1 },
	{ "global-forge", NULL, { NULL }, NULL,
	  { "--forge=" HUSH_FULL("forge"), "pr", "list", NULL }, { NULL },
	  "'https://git.fake.test/acme/copy.git'", NULL, NULL, 1 },
	{ "global-config", NULL, { NULL }, NULL,
	  { "--config=" HUSH_FULL("config"), "pr", "list", NULL }, { NULL },
	  "failed to load config 'https://git.fake.test/acme/copy.git'", NULL,
	  NULL, 1 },
	{ "completion", NULL, { NULL }, NULL,
	  { "completion", HUSH_FULL("shell"), NULL }, { NULL },
	  "'https://git.fake.test/acme/copy.git'", NULL, NULL, 1 },
	{ "config-key", NULL, { NULL }, NULL,
	  { "config", "get", HUSH_FULL("key"), NULL }, { NULL },
	  "'https://git.fake.test/acme/copy.git'", NULL, NULL, 1 },
	{ "config-set", NULL, { NULL }, NULL,
	  { "config", "set", "default.remote", HUSH_FULL("value"), NULL },
	  { NULL }, NULL, NULL, NULL, 0 },
	{ "delete", NULL, { NULL }, NULL,
	  { "webhook", "delete", HUSH_FULL("id"), NULL }, { NULL },
	  "https://git.fake.test/acme/copy.git", NULL, NULL, 1 },
	{ "alias", SECRET_ALIAS, { NULL }, NULL, { "ver", NULL },
	  { "private_token=" HUSH "alias", NULL },
	  "alias: ver -> api GET /version\n", NULL, NULL, 0 },

	/* a value that only some forges know, or the config */
	{ "visibility-github", SECRET_FORGE("github"), { NULL }, NULL,
	  { "repo", "edit", "acme/tools", "--visibility", HUSH_FULL("vis"),
	    NULL }, { NULL }, "unknown visibility '" HUSH_SHOWN "'", NULL,
	  NULL, 1 },
	{ "visibility-gitlab", SECRET_FORGE("gitlab"), { NULL }, NULL,
	  { "repo", "edit", "acme/tools", "--visibility", HUSH_FULL("vis"),
	    NULL }, { NULL }, "unknown visibility '" HUSH_SHOWN "'", NULL,
	  NULL, 1 },
	{ "visibility-forgejo", NULL, { NULL }, NULL,
	  { "repo", "edit", "acme/tools", "--visibility", HUSH_FULL("vis"),
	    NULL }, { NULL }, "unknown visibility '" HUSH_SHOWN "'", NULL,
	  NULL, 1 },
	{ "webhook-event", SECRET_FORGE("gitlab"), { NULL }, NULL,
	  { "webhook", "create", "--url", "https://ci.test/", "--events",
	    HUSH_FULL("event"), NULL }, { NULL },
	  "webhook event '" HUSH_SHOWN "'", NULL, NULL, 1 },
	{ "config-get", "remote: \"" HUSH_FULL("remote") "\"\n"
	  SECRET_CONFIG, { NULL }, NULL,
	  { "config", "get", "default.remote", NULL }, { NULL }, NULL, NULL,
	  NULL, 0 },
	{ "config-set-output", NULL, { NULL }, NULL,
	  { "config", "set", "output.format", HUSH_FULL("value"), NULL },
	  { NULL }, "format '" HUSH_SHOWN "'", NULL, NULL, 1 },
	{ "config-set-forge", NULL, { NULL }, NULL,
	  { "config", "set", "default.forge", HUSH_FULL("value"), NULL },
	  { NULL }, "type '" HUSH_SHOWN "'", NULL, NULL, 1 },
	{ "config-set-key", NULL, { NULL }, NULL,
	  { "config", "set", HUSH_FULL("key"), "x", NULL },
	  { NULL }, "key '" HUSH_SHOWN "'", NULL, NULL, 1 },
	{ "config-default-forge", "default_forge: \"" HUSH_FULL("forge") "\"\n"
	  SECRET_CONFIG, { NULL }, NULL, { "api", "GET", "/version", NULL },
	  { NULL }, "type '" HUSH_SHOWN "'", NULL, NULL, 0 },
	{ "config-forge-name", SECRET_CONFIG "  \"" HUSH_FULL("name") "\":\n"
	  "    hosts: [x.test]\n", { NULL }, NULL,
	  { "api", "GET", "/version", NULL },
	  { NULL }, "forge '" HUSH_SHOWN "'", NULL, NULL, 0 },
	{ "config-host-is-url",
	  "forges:\n  forgejo:\n    hosts:\n      - git.fake.test\n"
	  "      - \"" HUSH_FULL("host") "\"\n      - \"" HUSH_FULL("host")
	  "\"\n    api_url: \"@API@\"\n", { NULL }, NULL,
	  { "api", "GET", "/version", NULL },
	  { NULL }, "'" HUSH_SHOWN "' in forges.forgejo.hosts is not", NULL,
	  NULL, 0 },

	/* what is left of the messages about a repository */
	{ "browse", NULL, { NULL }, NULL,
	  { "-n", "issue", "browse", HUSH_FULL("number"), NULL }, { NULL },
	  "open https://", NULL, NULL, 0 },
	{ "mirror-add-private", NULL, { NULL }, NULL,
	  { "mirror", "add", "--private", "--url", HUSH_FULL("mirror"), NULL },
	  { NULL }, "check that '" HUSH_SHOWN "'", NULL, NULL, 1 },
	{ "create-mirror-to-private", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", "--private", "--mirror-to",
	    HUSH_FULL("to"), NULL }, { NULL },
	  "Not done: push mirror to " HUSH_SHOWN "\n", NULL, NULL, 1 },
	{ "repo-differs", NULL, { NULL }, NULL,
	  { "-R", "me/x", "repo", "get", "acme/tools?token=" HUSH "arg",
	    NULL }, { NULL }, "argument 'acme/tools'", NULL, NULL, 1 },
	{ "remote-query", NULL, { NULL },
	  "https://git.fake.test:x/acme/tools.git?" HUSH "q",
	  { "pr", "list", NULL }, { NULL }, "https://git.fake.test:x/", NULL,
	  NULL, 1 },
	{ "remote-ssh-query", NULL, { NULL },
	  "ssh://git.fake.test:x/acme/tools.git?" HUSH "q",
	  { "pr", "list", NULL }, { NULL }, "ssh://git.fake.test:x/", NULL,
	  NULL, 1 },
	{ "remote-scp-query", NULL, { NULL }, "git.fake.test:?" HUSH "q",
	  { "pr", "list", NULL }, { NULL }, "error: ", NULL, NULL, 1 },
	{ "remote-path-query", NULL, { NULL }, "/srv/x.git?" HUSH "q",
	  { "pr", "list", NULL }, { NULL }, "/srv/x.git", NULL, NULL, 1 },
	{ "command-line-option", NULL, { NULL }, NULL,
	  { "--" HUSH_FULL("option"), "pr", "list", NULL }, { NULL },
	  "unknown command '--" HUSH_SHOWN "'", NULL, NULL, 1 },
	{ "alias-name", SECRET_CONFIG "aliases:\n  \"" HUSH_FULL("alias")
	  "\": \"api GET /version\"\n", { NULL }, NULL,
	  { HUSH_FULL("alias"), NULL }, { NULL },
	  "alias: " HUSH_SHOWN " -> ", NULL, NULL, 0 },
	{ "commit", NULL, { NULL }, NULL,
	  { "commit", "get", HUSH_FULL("revision"), NULL }, { NULL },
	  HUSH_SHOWN, NULL, NULL, 1 },
	{ "commit-list", NULL, { NULL }, NULL,
	  { "commit", "list", HUSH_FULL("branch"), NULL }, { NULL },
	  NULL, NULL, NULL, 1 },
	{ "create-differs", NULL, { NULL }, NULL,
	  { "-R", "me/x", "repo", "create", "acme/tools?token=" HUSH "arg",
	    NULL }, { NULL }, "argument 'acme/tools'", NULL, NULL, 1 },
	/* a word that has no reason to be a URL */
	{ "name", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools",
	    "--to=forgejo", "--name=" HUSH_URL("name"), "--owner=acme",
	    NULL }, { NULL }, HUSH_SHOWN, NULL, NULL, 0 },

	{ "name-query", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools",
	    "--to=forgejo", "--name=" HUSH_FULL("name"), "--owner=acme",
	    NULL }, { NULL }, "(repo: " HUSH_SHOWN ")", NULL, NULL, 0 },
	{ "owner-query", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools",
	    "--to=forgejo", "--owner=" HUSH_FULL("owner"), "--private",
	    NULL }, { NULL }, "nested groups like '" HUSH_SHOWN "'",
	  NULL, NULL, 1 },
	{ "owner-query-gitlab", SECRET_FORGE("gitlab"), { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools",
	    "--to=gitlab", "--owner=" HUSH_FULL("owner"), "--public",
	    NULL }, { NULL }, "the GitLab namespace '" HUSH_SHOWN "'",
	  NULL, NULL, 1 },
	{ "service", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools",
	    "--to=forgejo", "--service=" HUSH_FULL("service"),
	    "--owner=acme", NULL }, { NULL }, "unknown --service '" HUSH_SHOWN "'",
	  NULL, NULL, 1 },
	{ "create-query", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools?token=" HUSH "arg", "--private",
	    NULL }, { NULL }, "note: setting acme/tools visibility", NULL,
	  NULL, 0 },
	{ "delete-query", NULL, { NULL }, NULL,
	  { "repo", "delete", "acme/tools?token=" HUSH "arg", NULL },
	  { NULL }, "delete repository 'acme/tools'", NULL, NULL, 1 },
	{ "forced-query", NULL, { NULL }, NULL,
	  { "-R", "acme/tools?token=" HUSH "arg", "repo", "get", "me/x",
	    NULL }, { NULL }, "GITCTL_REPO) 'acme/tools' name", NULL, NULL,
	  1 },

	/* the file with a token, given as a URL by mistake */
	{ "token-file", SECRET_CONFIG "    token_file: \"" HUSH_FULL("file")
	  "\"\n", { NULL }, NULL, { "api", "GET", "/version", NULL },
	  { NULL }, NULL, NULL, NULL, 0 },
	{ "host-token-file",
	  "forges:\n  forgejo:\n    hosts:\n      - { host: git.fake.test,\n"
	  "          token_file: \"" HUSH_FULL("file") "\" }\n"
	  "    api_url: \"@API@\"\n", { NULL }, NULL,
	  { "api", "GET", "/version", NULL }, { NULL },
	  "Failed to open file \342\200\234" HUSH_SHOWN "\342\200\235",
	  NULL, NULL, 1 },
	{ "config-output", "output: \"" HUSH_FULL("output") "\"\n"
	  SECRET_CONFIG, { NULL }, NULL, { "api", "GET", "/version", NULL },
	  { NULL }, "unknown output format '" HUSH_SHOWN "'", NULL, NULL, 0 },

	/* an '@' behind a '?': its end is not a host (VENTURE #983) */
	{ "at-mirror-add", NULL, { NULL }, NULL,
	  { "mirror", "add", "--url",
	    "https://h.test/o/a?token=AB@" HUSH "query", NULL }, { NULL },
	  "cannot check that 'https://***' is private", NULL, NULL, 1 },
	{ "at-mirror-add-password", NULL, { NULL }, NULL,
	  { "mirror", "add", "--url",
	    "https://bob:" HUSH "pw?" HUSH "pw@h.test/a", NULL }, { NULL },
	  "cannot check that 'https://***' is private", NULL, NULL, 1 },
	{ "at-path-user-info", NULL, { NULL }, NULL,
	  { "api", "GET", "/repos/a:b@c/issues?token=AB@" HUSH "query",
	    NULL }, { NULL }, "/api/v1/repos/***", NULL, NULL, 1 },
	{ "at-repo-option", NULL, { NULL }, NULL,
	  { "-R", "git@h.test:/o/a?token=AB@" HUSH "query", "status", NULL },
	  { NULL }, "--repo: '***' is a URL", NULL, NULL, 1 },
	{ "at-path-one-slash", NULL, { NULL }, NULL,
	  { "api", "GET", "/x/http:/h/a?token=AB@" HUSH "query", NULL },
	  { NULL }, "/api/v1/x/***", NULL, NULL, 1 },
	{ "at-fragment", NULL, { NULL }, NULL,
	  { "api", "GET", "/x#token=http:/" HUSH "fragment@z", NULL },
	  { NULL }, "a '#' ends the path of a URL", NULL, NULL, 1 },

	/* a refused URL says why (VENTURE #983) */
	{ "why-mirror-to", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", "--private", "--mirror-to",
	    "https://x.test/a", NULL }, { NULL },
	  "could not parse mirror URL 'https://x.test/a', skipping: "
	  "give it as ", NULL, NULL, 1 },
	{ "why-mirror-to-any", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", "--mirror-to",
	    "https://x.test/a", NULL }, { NULL },
	  "none of []@:?# in the owner or name\n", NULL, NULL, 1 },
	{ "why-migrate", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://x.test/a", "--to=forgejo", NULL },
	  { NULL }, "could not parse source URL 'https://x.test/a': give it "
	  "as ", NULL, NULL, 1 },

	/* a body with a member twice is sent as it is (VENTURE #983) */
	{ "body-twice", NULL, { NULL }, NULL,
	  { "api", "POST", "/x", "--body",
	    "{\"password\":\"" HUSH "pw\",\"password\":null}", NULL },
	  { "{\"password\":\"" HUSH "pw\",\"password\":null}", NULL },
	  "[http] body: {\"password\":null}", NULL, NULL, 1 },

	/* a URL with a slash missing, which git reads as the scp form */
	{ "slash-mirror-add", NULL, { NULL }, NULL,
	  { "mirror", "add", "--url", "http:/bob:" HUSH "pw@h.test/a", NULL },
	  { NULL }, "cannot check that 'h.test/a' is private", NULL, NULL,
	  1 },
	{ "slash-mirror-add-name", NULL, { NULL }, NULL,
	  { "mirror", "add", "--url", "https:/a/bob:" HUSH "pw@h.test", NULL },
	  { NULL }, "cannot check that 'h.test' is private", NULL, NULL, 1 },
	{ "slash-mirror-add-query", NULL, { NULL }, NULL,
	  { "mirror", "add", "--url", "http:/h.test/a/b?t=" HUSH "query",
	    NULL }, { NULL }, "cannot check that 'http:/h.test/a/b' is ",
	  NULL, NULL, 1 },
	{ "slash-mirror-add-no-create", NULL, { NULL }, NULL,
	  { "mirror", "add", "--no-create-repo", "--url",
	    "http:/bob:" HUSH "pw@h.test/a", NULL },
	  { "http:/bob:" HUSH "pw@h.test/a", NULL },
	  "\"remote_address\":\"h.test/a\"", NULL, NULL, 0 },
	{ "slash-create-mirror-to", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", "--private", "--mirror-to",
	    "http:/bob:" HUSH "pw@h.test/a", NULL }, { NULL },
	  "could not parse mirror URL 'h.test/a'", NULL, NULL, 1 },
	{ "slash-create-mirror-to-any", NULL, { NULL }, NULL,
	  { "repo", "create", "acme/tools", "--mirror-to",
	    "http:/bob:" HUSH "pw@h.test/a", NULL }, { NULL },
	  "could not parse mirror URL 'h.test/a'", NULL, NULL, 1 },
	{ "slash-migrate", NULL, { NULL }, NULL,
	  { "repo", "migrate", "http:/bob:" HUSH "pw@h.test/a",
	    "--to=forgejo", NULL }, { NULL },
	  "could not parse source URL 'h.test/a'", NULL, NULL, 1 },
	{ "slash-pr-number", NULL, { NULL }, NULL,
	  { "pr", "get", "http:/bob:" HUSH "pw@h.test/a", NULL },
	  { "/pulls/", NULL }, "/pulls/h.test/a\n", NULL, NULL, 1 },
	{ "slash-pr-number-ssh", NULL, { NULL }, NULL,
	  { "pr", "get", "ssh:/bob:" HUSH "pw@h.test/a", NULL },
	  { "/pulls/", NULL }, "/pulls/h.test/a\n", NULL, NULL, 1 },
	{ "slash-pr-checkout", NULL, { NULL }, NULL,
	  { "pr", "checkout", "http:/bob:" HUSH "pw@h.test/a", NULL },
	  { NULL }, NULL, NULL, NULL, 1 },
	{ "slash-name", NULL, { NULL }, NULL,
	  { "repo", "migrate", "https://git.fake.test/src/tools",
	    "--to=forgejo", "--name=http:/bob:" HUSH "pw@h.test/a",
	    "--owner=acme", NULL }, { NULL }, "(repo: h.test/a)", NULL, NULL,
	  0 },
	{ "slash-remote", NULL, { NULL }, "http:/bob:" HUSH "pw@h.test/a",
	  { "--forge=forgejo", "status", NULL }, { NULL }, NULL, NULL, NULL,
	  1 },

	/* git's command line, and its answer */
	{ "pr-checkout", NULL, { NULL },
	  "https://bob:" HUSH "remote@git.fake.test/lightsite/journeys.git",
	  { "-r", "origin", "pr", "checkout", "805", NULL }, { NULL }, NULL,
	  NULL, NULL, 1 },

	/* a token of the environment and of the config */
	{ "token-variable", NULL, { "FORGEJO_TOKEN=" HUSH "variable", NULL },
	  NULL, { "api", "GET", "/version", NULL },
	  { "Authorization: token " HUSH "variable\n", NULL },
	  "auth: FORGEJO_TOKEN", NULL, NULL, 0 },
	{ "token-config", SECRET_CONFIG "    token: " HUSH "config\n",
	  { NULL }, NULL, { "api", "GET", "/version", NULL },
	  { "Authorization: token " HUSH "config\n", NULL },
	  "auth: forge config token", NULL, NULL, 0 }
};

static void
secret_setup(Fixture *fx, gconstpointer data)
{
	const SecretCase *c = data;
	g_autofree gchar *config = NULL;
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *origin = NULL;
	g_autoptr(GString) text = NULL;

	fixture_setup(fx, NULL);
	fx->create_reply = "{\"full_name\":\"acme/tools\"}";
	fx->refuse = c->refuse;
	fx->refuse_body = c->refuse_body;
	fx->env = c->env;

	config = credential_text(fx, c->config != NULL
		? c->config : SECRET_CONFIG);
	origin = credential_text(fx, "@GW@");
	host = g_strdup(origin + strlen("http://"));
	text = g_string_new(config);
	g_string_replace(text, "@APIHOST@", host, 0);
	config_path = g_build_filename(
		fx->tmpdir, "xdg", "gitctl", "config.yaml", NULL);
	g_assert_true(g_file_set_contents(config_path, text->str, -1, NULL));
	run_git(fx->git_dir, "remote", "set-url", "origin",
		c->remote != NULL ? c->remote : GIT_REMOTE);
}

static void
test_secret_case(Fixture *fx, gconstpointer data)
{
	const SecretCase *c = data;
	static const gchar * const flags[4][3] = {
		{ NULL }, { "--verbose", NULL }, { "--dry-run", NULL },
		{ "--verbose", "--dry-run", NULL }
	};
	guint mode;
	guint i;

	for (mode = 0; mode < G_N_ELEMENTS(flags); mode++) {
		g_autoptr(GPtrArray) args = NULL;

		args = g_ptr_array_new();
		for (i = 0; flags[mode][i] != NULL; i++)
			g_ptr_array_add(args, (gpointer)flags[mode][i]);
		for (i = 0; c->args[i] != NULL; i++)
			g_ptr_array_add(args, (gpointer)c->args[i]);
		g_ptr_array_add(args, NULL);
		g_string_truncate(fx->raw, 0);
		g_clear_pointer(&fx->out, g_free);
		g_clear_pointer(&fx->err, g_free);

		run_gitctl_without_token(fx,
			(const gchar * const *)args->pdata);
		if (strstr(fx->err, HUSH) != NULL ||
		    strstr(fx->out, HUSH) != NULL)
			g_error("mode %u prints a secret:\n%s\n%s", mode,
				fx->out, fx->err);
		if (strstr(fx->err, "CRITICAL") != NULL)
			g_error("mode %u:\n%s", mode, fx->err);

		/* a dry run sends nothing */
		if (mode >= 2) {
			g_assert_cmpstr(fx->raw->str, ==, "");
			continue;
		}
		for (i = 0; c->sent[i] != NULL; i++) {
			if (strstr(fx->raw->str, c->sent[i]) == NULL)
				g_error("not sent: %s\n%s\n%s", c->sent[i],
					fx->raw->str, fx->err);
		}
		if (mode == 1 && c->err != NULL)
			vis_assert_err(fx, c->err);
		if (fx->status != c->status)
			g_error("status %d, not %d:\n%s", fx->status,
				c->status, fx->err);
	}
}

static void
add_secret_tests(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(secret_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/secret/", secret_cases[i].name, NULL);
		g_test_add(path, Fixture, &secret_cases[i], secret_setup,
			test_secret_case, fixture_teardown);
	}
}

/* ── which mirror URL gets the host's token (VENTURE #953) ───────────────── */

typedef enum {
	PW_SENT,
	PW_PORT,	/* not sent: another port */
	PW_PORT_80,	/* not sent: http on port 80, and the API is not */
	PW_CLEAR	/* not sent: http */
} PwResult;

/*
 * A push mirror to @url, whose host is @host.  The host's token, its own
 * or the forge's variable, is the password only if the config has that
 * server for @host.  @PORT@ is the fake forge's port.
 */
typedef struct {
	const gchar *name;
	const gchar *host;
	const gchar *api;		/* the host's own api_url, or NULL */
	const gchar *forge_api;		/* another host is the default_host,
					   and this is the api_url of that */
	const gchar *url;
	PwResult want;
} PwUrl;

#define TWO "two.fake.test"
#define TWO_AT(scheme, port) scheme "://" TWO port "/dst/copy.git"

/* nothing is asked of these hosts */
static const PwUrl pw_urls[] = {
	/* https on its own port: as ever */
	{ "https", TWO, NULL, NULL, TWO_AT("https", ""), PW_SENT },
	{ "https-443", TWO, NULL, NULL, TWO_AT("https", ":443"), PW_SENT },
	{ "https-api-elsewhere", TWO, "https://api.fake.test/v4", NULL,
	  TWO_AT("https", ""), PW_SENT },
	{ "https-no-address", TWO, NULL, "https://one.fake.test/api",
	  TWO_AT("https", ""), PW_SENT },

	/* https on another port: only that of the API */
	{ "https-port", TWO, NULL, NULL, TWO_AT("https", ":8443"), PW_PORT },
	{ "https-port-0", TWO, NULL, NULL, TWO_AT("https", ":0"), PW_PORT },
	{ "https-port-of-api", TWO, "https://" TWO ":8443/api", NULL,
	  TWO_AT("https", ":8443"), PW_SENT },
	{ "https-port-of-http-api", TWO, "http://" TWO ":8443/api", NULL,
	  TWO_AT("https", ":8443"), PW_SENT },
	{ "https-port-not-of-api", TWO, "https://" TWO ":9443/api", NULL,
	  TWO_AT("https", ":8443"), PW_PORT },
	{ "https-port-of-other-host", TWO, "https://api.fake.test:8443/", NULL,
	  TWO_AT("https", ":8443"), PW_PORT },
	{ "https-port-no-address", TWO, NULL, "https://" TWO ":8443/api",
	  TWO_AT("https", ":8443"), PW_PORT },

	/* http: only if the API is http on that host */
	{ "http", TWO, NULL, NULL, TWO_AT("http", ""), PW_CLEAR },
	{ "http-case", TWO, NULL, NULL, TWO_AT("HTTP", ""), PW_CLEAR },
	{ "http-https-api", TWO, "https://" TWO "/api", NULL,
	  TWO_AT("http", ""), PW_CLEAR },
	{ "http-port-of-https-api", TWO, "https://" TWO ":3000/api", NULL,
	  TWO_AT("http", ":3000"), PW_CLEAR },
	{ "http-api", TWO, "http://" TWO "/api", NULL, TWO_AT("http", ""),
	  PW_SENT },
	{ "http-80-api", TWO, "http://" TWO "/api", NULL,
	  TWO_AT("http", ":80"), PW_SENT },
	/* without a port it is port 80, which the config does not know */
	{ "http-api-port", TWO, "http://" TWO ":3000/api", NULL,
	  TWO_AT("http", ""), PW_PORT_80 },
	{ "http-80-api-port", TWO, "http://" TWO ":3000/api", NULL,
	  TWO_AT("http", ":80"), PW_PORT_80 },
	{ "http-api-80", TWO, "http://" TWO ":80/api", NULL,
	  TWO_AT("http", ""), PW_SENT },
	{ "http-port-of-api", TWO, "http://" TWO ":3000/api", NULL,
	  TWO_AT("http", ":3000"), PW_SENT },
	{ "http-port-not-of-api", TWO, "http://" TWO ":3000/api", NULL,
	  TWO_AT("http", ":3001"), PW_PORT },
	{ "http-api-of-other-host", TWO, "http://api.fake.test/", NULL,
	  TWO_AT("http", ""), PW_CLEAR },
	{ "http-no-address", TWO, NULL, "http://" TWO "/api",
	  TWO_AT("http", ""), PW_CLEAR },

	/* no password goes over ssh */
	{ "ssh", TWO, NULL, NULL, "ssh://git@" TWO "/dst/copy.git", PW_SENT },
	{ "ssh-port", TWO, NULL, NULL, "ssh://git@" TWO ":2222/dst/copy.git",
	  PW_SENT },
	{ "scp", TWO, NULL, NULL, "git@" TWO ":dst/copy.git", PW_SENT }
};

/* the repository is created first, so the API is the fake forge */
static const PwUrl pw_created_urls[] = {
	{ "https", "127.0.0.1", "@API@", NULL,
	  "https://127.0.0.1/dst/copy.git", PW_SENT },
	{ "https-port-of-api", "127.0.0.1", "@API@", NULL,
	  "https://127.0.0.1:@PORT@/dst/copy.git", PW_SENT },
	{ "http", "127.0.0.1", "@API@", NULL,
	  "http://127.0.0.1/dst/copy.git", PW_PORT_80 },
	{ "http-port-of-api", "127.0.0.1", "@API@", NULL,
	  "http://127.0.0.1:@PORT@/dst/copy.git", PW_SENT },
	{ "http-api-of-other-host", "localhost", "@API@", NULL,
	  "http://localhost/dst/copy.git", PW_CLEAR },
	{ "https-api-of-other-host", "localhost", "@API@", NULL,
	  "https://localhost/dst/copy.git", PW_SENT },
	{ "ssh-port", "localhost", "@API@", NULL,
	  "ssh://git@localhost:2222/dst/copy.git", PW_SENT }
};

/* one way to a push mirror; its URL is the last argument, or @back */
typedef struct {
	const gchar *name;
	const gchar *args[8];
	gboolean back;			/* the URL is the first one */
	const gchar *option;		/* the option with a token, or NULL */
	const gchar *instead;		/* what the note names */
	gboolean asks;			/* the token is for requests too */
} PwWay;

#define OPTION_TOKEN "option-token"

static const PwWay pw_ways[] = {
	{ "add-no-create", { "mirror", "add", "--no-create-repo", "--url",
	  NULL }, FALSE, "--token=" OPTION_TOKEN, "give it with --token.\n",
	  FALSE },
	{ "mirror-back", { "repo", "migrate", "--to=forgejo",
	  "--owner=acme", "--mirror-back", NULL }, TRUE, NULL,
	  "'mirror add --token'", TRUE }
};

static const PwWay pw_created_ways[] = {
	{ "add", { "mirror", "add", "--public", "--url", NULL }, FALSE,
	  "--token=" OPTION_TOKEN, "give it with --token.\n", TRUE },
	{ "create", { "repo", "create", "acme/tools", "--mirror-to", NULL },
	  FALSE, "--token-gitlab=" OPTION_TOKEN,
	  "give it with --token-gitlab.\n", TRUE },
	{ "migrate", { "repo", "migrate", "https://git.fake.test/src/tools",
	  "--to=forgejo", "--owner=acme", "--mirror-to", NULL }, FALSE,
	  "--token-gitlab=" OPTION_TOKEN, "give it with --token-gitlab.\n",
	  TRUE }
};

/* where the token is from */
typedef enum {
	PW_FROM_ENTRY,
	PW_FROM_VARIABLE,
	PW_FROM_BAD_FILE,
	PW_FROM_OPTION,
	PW_FROM_NOWHERE,
	PW_N_FROM
} PwFrom;

typedef struct {
	const PwUrl *url;
	const PwWay *way;
	PwFrom from;
} PwCase;

static gchar *
pw_text(Fixture *fx, const gchar *text)
{
	g_autoptr(GString) out = NULL;
	g_autofree gchar *origin = NULL;
	g_autofree gchar *known = NULL;

	origin = credential_text(fx, "@GW@");
	known = credential_text(fx, text);
	out = g_string_new(known);
	g_string_replace(out, "@PORT@", strrchr(origin, ':') + 1, 0);
	return g_strdup(out->str);
}

static void
pw_setup(Fixture *fx, gconstpointer data)
{
	const PwCase *c = data;
	static const gchar *entry_token[PW_N_FROM] = {
		", token: " OWN, "", ", token_file: \"@DIR@/missing\"",
		", token: " OWN, ""
	};
	static const gchar *env[] = { "GITLAB_TOKEN=" SHARED, NULL };
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	g_autoptr(GString) entry = NULL;

	fixture_setup(fx, NULL);
	fx->create_reply = "{\"full_name\":\"acme/tools\"}";
	fx->namespace_reply = "{\"id\":5,\"full_path\":\"dst\"}";
	if (c->from == PW_FROM_VARIABLE)
		fx->env = env;

	entry = g_string_new(NULL);
	if (c->url->forge_api != NULL)
		g_string_append(entry, "      - one.fake.test\n");
	g_string_append_printf(entry, "      - { host: %s%s", c->url->host,
		entry_token[c->from]);
	if (c->url->api != NULL)
		g_string_append_printf(entry, ", api_url: \"%s\"",
			c->url->api);
	g_string_append(entry, " }\n");
	if (c->url->forge_api != NULL)
		g_string_append_printf(entry, "    api_url: \"%s\"\n",
			c->url->forge_api);

	yaml = g_strdup_printf(SECRET_CONFIG "  gitlab:\n    hosts:\n%s",
		entry->str);
	text = pw_text(fx, yaml);
	path = g_build_filename(fx->tmpdir, "xdg", "gitctl", "config.yaml",
		NULL);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	run_git(fx->git_dir, "remote", "set-url", "origin", GIT_REMOTE);
}

static void
test_pw_case(Fixture *fx, gconstpointer data)
{
	const PwCase *c = data;
	g_autoptr(GPtrArray) args = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *address = NULL;
	const gchar *token;
	gboolean sent;
	guint i;

	url = pw_text(fx, c->url->url);
	args = g_ptr_array_new();
	for (i = 0; c->way->args[i] != NULL; i++) {
		g_ptr_array_add(args, (gpointer)c->way->args[i]);
		if (i == 1 && c->way->back)
			g_ptr_array_add(args, url);
	}
	if (!c->way->back)
		g_ptr_array_add(args, url);
	if (c->from == PW_FROM_OPTION)
		g_ptr_array_add(args, (gpointer)c->way->option);
	g_ptr_array_add(args, NULL);

	run_gitctl_without_token(fx, (const gchar * const *)args->pdata);

	g_assert_null(strstr(fx->err, OWN));
	g_assert_null(strstr(fx->err, SHARED));
	g_assert_null(strstr(fx->err, OPTION_TOKEN));
	g_assert_null(strstr(fx->err, "CRITICAL"));

	/* a token that is needed and cannot be read stops it all */
	if (c->from == PW_FROM_BAD_FILE &&
	    (c->url->want == PW_SENT || c->way->asks)) {
		g_assert_cmpint(fx->status, ==, 1);
		g_assert_cmpstr(fx->requests->str, ==, "");
		vis_assert_err(fx, "/missing");
		return;
	}

	/* what the source forge received */
	sent = c->from != PW_FROM_NOWHERE &&
		(c->url->want == PW_SENT || c->from == PW_FROM_OPTION);
	token = c->from == PW_FROM_OPTION ? PASSWORD(OPTION_TOKEN)
		: c->from == PW_FROM_VARIABLE ? PASSWORD(SHARED)
		: PASSWORD(OWN);
	address = g_strdup_printf("\"remote_address\":\"%s\"", url);
	if (strstr(fx->seen_body != NULL ? fx->seen_body : "", address) == NULL)
		g_error("no mirror was added:\n%s\n%s", fx->raw->str, fx->err);
	if ((strstr(fx->seen_body, token) != NULL) != sent)
		g_error("the password was %s sent:\n%s\n%s",
			sent ? "not" : "", fx->seen_body, fx->err);
	if (!sent && (strstr(fx->seen_body, OWN) != NULL ||
	              strstr(fx->seen_body, SHARED) != NULL))
		g_error("a token was sent: %s", fx->seen_body);

	/* the note, and only then */
	if (sent || c->from == PW_FROM_NOWHERE) {
		g_assert_null(strstr(fx->err, "using no token"));
	} else {
		vis_assert_err(fx, "note: using no token for the mirror to ");
		vis_assert_err(fx, c->url->want == PW_PORT
			? "the URL has port "
			: c->url->want == PW_PORT_80
			? "the URL is http on port 80, but the API address of "
			  "that host is on port " : "clear text");
		vis_assert_err(fx, c->way->instead);
	}
	g_assert_cmpint(fx->status, ==, 0);
}

static void
add_pw_case(const PwUrl *url, const PwWay *way, PwFrom from)
{
	static const gchar *names[PW_N_FROM] = {
		"own", "variable", "bad-file", "option", "none"
	};
	static PwCase cases[PW_N_FROM *
		(G_N_ELEMENTS(pw_ways) * G_N_ELEMENTS(pw_urls) +
		 G_N_ELEMENTS(pw_created_ways) *
		 G_N_ELEMENTS(pw_created_urls))];
	static guint n_cases = 0;
	g_autofree gchar *path = NULL;
	PwCase *c;

	/* the variable is the default host's only */
	if (from == PW_FROM_VARIABLE && url->forge_api != NULL)
		return;
	if (from == PW_FROM_OPTION && way->option == NULL)
		return;

	/* they have to last until the tests run */
	g_assert_cmpuint(n_cases, <, G_N_ELEMENTS(cases));
	c = &cases[n_cases++];
	c->url = url;
	c->way = way;
	c->from = from;
	path = g_strdup_printf("/cli/mirror-password/%s/%s/%s", way->name,
		url->name, names[from]);
	g_test_add_vtable(path, sizeof(Fixture), c,
		(GTestFixtureFunc)pw_setup, (GTestFixtureFunc)test_pw_case,
		(GTestFixtureFunc)fixture_teardown);
}

/*
 * URLs that look like the default host's and are not, or that git and
 * gitctl could read differently: whatever becomes of them, no token.
 */
static const gchar *crafted_urls[] = {
	" https://evil.test/@github.com:o/r.git",
	"https://evil.test/@github.com:o/r.git",
	"https://evil.test/@github.com/o/r.git",
	"https://evil.test?@github.com/o/r.git",
	"https://evil.test#@github.com/o/r.git",
	"https://evil.test\\@github.com/o/r.git",
	"https:/evil.test@github.com:o/r.git",
	"http:/evil.test:x@github.com/r.git",
	"https://github.com@evil.test/o/r.git",
	"https://github.com:443@evil.test/o/r.git",
	"https://[evil.test]@github.com/o/r.git",
	"https://github.com%2F@evil.test/o/r.git",
	"https://github.com%2Fo%2Fr@evil.test/o/r.git",
	"https:/github.com/o/r.git",
	"https:///github.com/o/r.git",
	"\nhttps://github.com/o/r.git",
	"https://github.com\n.evil.test/o/r.git",
	"https://github.com.evil.test/o/r.git",
	"ext::https://github.com/o/r.git",
	"evil.test::https://github.com/o/r.git",
	"git@evil.test:https://github.com/o/r.git",
	"git@[evil.test]:x@github.com:o/r.git",
	"[evil.test]@github.com:o/r.git",
	"git@github.com:o/x@[evil.test]:r.git",
	"ssh://git@github.com/o/a@[evil.test]/b/r.git",
	"file:///srv/@github.com:o/r.git",
	"git://github.com/o/r.git",
	"http://github.com/o/r.git",
	"https://github.com:8443/o/r.git"
};

static void
test_crafted_mirror_urls(Fixture *fx, gconstpointer data)
{
	static const gchar *env[] = { "GITHUB_TOKEN=" SHARED, NULL };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(crafted_urls); i++) {
		const gchar *add[] = {
			"mirror", "add", "--no-create-repo", "--url",
			crafted_urls[i], NULL
		};
		const gchar *back[] = {
			"repo", "migrate", crafted_urls[i], "--to=forgejo",
			"--owner=acme", "--mirror-back", NULL
		};
		const gchar *create[] = {
			"repo", "create", "acme/tools", "--mirror-to",
			crafted_urls[i], NULL
		};
		const gchar * const *ways[] = { add, back, create };
		guint w;

		/* the last creates at the host, which has no server here */
		for (w = 0; w < G_N_ELEMENTS(ways); w++) {
			g_string_truncate(fx->raw, 0);
			g_clear_pointer(&fx->out, g_free);
			g_clear_pointer(&fx->err, g_free);
			vis_run_env(fx, ways[w], env);
			if (strstr(fx->raw->str, SHARED) != NULL)
				g_error("%s, way %u: a token was sent:\n%s",
					crafted_urls[i], w, fx->raw->str);
		}
	}
}

/* the counter-example: github.com itself does get it */
static void
test_crafted_mirror_plain(Fixture *fx, gconstpointer data)
{
	static const gchar *env[] = { "GITHUB_TOKEN=" SHARED, NULL };
	const gchar *args[] = {
		"mirror", "add", "--no-create-repo", "--url",
		"https://github.com/o/r.git", NULL
	};

	vis_run_env(fx, args, env);
	g_assert_nonnull(strstr(fx->raw->str, PASSWORD(SHARED)));
}

static void
add_pw_tests(void)
{
	static const SecretCase forgejo_only = {
		"crafted", NULL, { NULL }, NULL, { NULL }, { NULL }, NULL,
		NULL, NULL, 0
	};
	gsize u;
	gsize w;
	guint from;

	for (from = 0; from < PW_N_FROM; from++) {
		for (w = 0; w < G_N_ELEMENTS(pw_ways); w++)
			for (u = 0; u < G_N_ELEMENTS(pw_urls); u++)
				add_pw_case(&pw_urls[u], &pw_ways[w],
					(PwFrom)from);
		for (w = 0; w < G_N_ELEMENTS(pw_created_ways); w++)
			for (u = 0; u < G_N_ELEMENTS(pw_created_urls); u++)
				add_pw_case(&pw_created_urls[u],
					&pw_created_ways[w], (PwFrom)from);
	}
	g_test_add("/cli/mirror-password/crafted", Fixture, &forgejo_only,
		secret_setup, test_crafted_mirror_urls, fixture_teardown);
	g_test_add("/cli/mirror-password/crafted-plain", Fixture,
		&forgejo_only, secret_setup, test_crafted_mirror_plain,
		fixture_teardown);
}

/* ── a big answer takes no time to print (VENTURE #953) ──────────────────── */

/*
 * So generous that a loaded machine does not reach it, and so big that
 * looking for something up to the end each time takes minutes.
 */
#define BIG_LIMIT 60
#define BIG_SIZE (8 * 1024 * 1024)

typedef struct {
	const gchar *name;
	const gchar *head;
	const gchar *unit;	/* repeated until the answer is that big */
	guint status;
} BigCase;

#define BIG(name, head, unit) \
	{ name "/200", head, unit, 200 }, { name "/404", head, unit, 404 }

static const BigCase big_cases[] = {
	BIG("plain", "", "a"),
	BIG("separator", "", "://"),
	BIG("separator-query", "", "://?'"),
	BIG("separator-at", "", "://@"),
	BIG("colon", "", ":"),
	BIG("query", "?a=://", "&a=://"),
	/* printed in a locale without the character: an arrow each */
	{ "ascii/404", "", "\342\206\222", 404 }
};

static void
test_big_answer(Fixture *fx, gconstpointer data)
{
	const BigCase *c = data;
	const gchar *args[] = { "api", "GET", "/big", NULL };
	g_autoptr(GString) body = NULL;
	gsize size;

	/*
	 * g_convert_with_fallback() is slow at every character, not slower
	 * with each: 8 MB take it 55 s, too near to the limit to tell.
	 */
	size = BIG_SIZE;
	if (g_str_has_prefix(c->name, "ascii/"))
		size *= 4;

	body = g_string_new(c->head);
	while (body->len < size)
		g_string_append(body, c->unit);
	fx->refuse = "/big";
	fx->refuse_status = c->status;
	fx->refuse_body = body->str;
	fx->limit = BIG_LIMIT;
	if (g_str_has_prefix(c->name, "ascii/"))
		fx->locale = "C";

	run_gitctl_without_token(fx, args);

	if (c->status == 200) {
		g_assert_cmpint(fx->status, ==, 0);
		g_assert_true(g_str_equal(fx->out, body->str));
		g_assert_cmpstr(fx->err, ==, "");
	} else {
		g_assert_cmpint(fx->status, ==, 1);
		vis_assert_err(fx, "no token was sent");
		if (fx->locale != NULL)
			g_assert_true(g_str_has_prefix(fx->err, "error: ???") ||
				g_str_has_prefix(fx->err, "???"));
	}
}

/*
 * A character the console does not have is a '?' behind the end of the
 * two-byte mode, not a byte inside of it (VENTURE #983).
 */
static void
test_console_shift_state(Fixture *fx, gconstpointer data)
{
	static const gchar *env[] = { "CHARSET=ISO-2022-JP", NULL };
	const gchar *args[] = { "api", "GET", "/big", NULL };
	GIConv probe;

	probe = g_iconv_open("ISO-2022-JP", "UTF-8");
	if (probe == (GIConv)-1) {
		g_test_skip("no ISO-2022-JP converter");
		return;
	}
	g_iconv_close(probe);

	fx->refuse = "/big";
	fx->refuse_status = 404;
	/* HIRAGANA A, a face that ISO-2022-JP has not */
	fx->refuse_body = "\343\201\202\360\237\230\200\343\201\202";
	fx->env = env;

	run_gitctl_without_token(fx, args);

	g_assert_cmpint(fx->status, ==, 1);
	vis_assert_err(fx, "\033$B$\"\033(B?\033$B$\"\033(B");
}

static void
add_big_tests(void)
{
	gsize i;

	g_test_add("/cli/console/shift-state", Fixture, NULL, fixture_setup,
		test_console_shift_state, fixture_teardown);
	for (i = 0; i < G_N_ELEMENTS(big_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/big-answer/", big_cases[i].name,
			NULL);
		g_test_add(path, Fixture, &big_cases[i],
			fixture_setup_forgejo, test_big_answer,
			fixture_teardown);
	}
}

/* ── a second config file on top of the first (VENTURE #954) ─────────────── */

/* How gitctl is told about the second file. */
typedef enum {
	OVERLAY_OPTION,		/* gitctl --config FILE ... */
	OVERLAY_ENV,		/* GITCTL_CONFIG=FILE */
	OVERLAY_LATE,		/* gitctl NOUN VERB --config FILE */
	N_OVERLAY_WAYS
} OverlayWay;

static const gchar * const overlay_ways[N_OVERLAY_WAYS] = {
	"option", "env", "late"
};

/*
 * Two servers, A and B, and two config files.  In the files @A@ and @B@
 * are the API addresses, and @DIR@ has the files "first" and "second"
 * with the tokens tok-first and tok-second.  What a server was sent is
 * one "[Authorization header]" for each request, "[-]" without one.
 */
typedef struct {
	const gchar *name;
	const gchar *host;		/* of origin */
	const gchar *first;		/* the default config file */
	const gchar *second;		/* or NULL for one that is missing */
	const gchar *a;
	const gchar *b;
	const gchar *err[4];
	gint status;
	const gchar *alias;		/* run this for "repo get", or NULL */
} OverlayCase;

typedef struct {
	const OverlayCase *c;
	OverlayWay way;
} OverlayRun;

typedef struct {
	Fixture fx;
	SoupServer *server;		/* B */
	GString *seen[2];
	gchar *second_path;
} OverlayFixture;

static void
overlay_handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	static const gchar body[] =
		"{\"id\":9,\"name\":\"fake\",\"private\":false}";
	OverlayFixture *ov = user_data;
	const gchar *auth;

	auth = soup_message_headers_get_one(
		soup_server_message_get_request_headers(msg),
		"Authorization");
	g_string_append_printf(ov->seen[server == ov->server ? 1 : 0],
		"[%s]", auth != NULL ? auth : "-");
	soup_server_message_set_status(msg, SOUP_STATUS_OK, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_STATIC, body, strlen(body));
}

/* @text with the addresses and the directory in it. */
static GString *
overlay_text(OverlayFixture *ov, const gchar *text)
{
	GString *out;
	SoupServer *servers[2];
	guint i;

	out = g_string_new(text);
	servers[0] = ov->fx.server;
	servers[1] = ov->server;
	for (i = 0; i < 2; i++) {
		g_autofree gchar *address = NULL;
		GSList *uris;

		uris = soup_server_get_uris(servers[i]);
		address = g_strdup_printf("\"http://127.0.0.1:%d/api/v1\"",
			g_uri_get_port((GUri *)uris->data));
		g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
		g_string_replace(out, i == 0 ? "@A@" : "@B@", address, 0);
	}
	g_string_replace(out, "@DIR@", ov->fx.tmpdir, 0);
	return out;
}

/* Writes @text to @path, with the addresses and the directory in it. */
static void
overlay_write(OverlayFixture *ov, const gchar *path, const gchar *text)
{
	g_autoptr(GString) out = NULL;

	out = overlay_text(ov, text);
	g_assert_true(g_file_set_contents(path, out->str, -1, NULL));
}

static void
overlay_setup(OverlayFixture *ov, gconstpointer data)
{
	const OverlayCase *c = ((const OverlayRun *)data)->c;
	static const gchar * const tokens[] = { "first", "second" };
	g_autoptr(GError) err = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *url = NULL;
	guint i;

	fixture_setup(&ov->fx, NULL);
	soup_server_remove_handler(ov->fx.server, NULL);
	ov->server = soup_server_new(NULL, NULL);
	g_assert_true(soup_server_listen_local(ov->server, 0,
		SOUP_SERVER_LISTEN_IPV4_ONLY, &err));
	g_assert_no_error(err);
	soup_server_add_handler(ov->fx.server, NULL, overlay_handle, ov, NULL);
	soup_server_add_handler(ov->server, NULL, overlay_handle, ov, NULL);

	for (i = 0; i < 2; i++) {
		g_autofree gchar *file = NULL;
		g_autofree gchar *text = NULL;

		ov->seen[i] = g_string_new(NULL);
		file = g_build_filename(ov->fx.tmpdir, tokens[i], NULL);
		text = g_strdup_printf("tok-%s\n", tokens[i]);
		g_assert_true(g_file_set_contents(file, text, -1, NULL));
	}

	home = g_build_filename(ov->fx.tmpdir, "home", NULL);
	g_assert_cmpint(g_mkdir(home, 0700), ==, 0);
	path = g_build_filename(ov->fx.tmpdir, "xdg", "gitctl",
		"config.yaml", NULL);
	if (c->first != NULL)
		overlay_write(ov, path, c->first);
	else
		g_assert_cmpint(g_unlink(path), ==, 0);
	ov->second_path = g_build_filename(ov->fx.tmpdir, "second.yaml", NULL);
	if (c->second != NULL)
		overlay_write(ov, ov->second_path, c->second);

	url = g_strdup_printf("https://%s/o/r.git", c->host);
	run_git(ov->fx.git_dir, "remote", "set-url", "origin", url);
}

static void
overlay_teardown(OverlayFixture *ov, gconstpointer data)
{
	guint i;

	for (i = 0; i < 2; i++)
		g_string_free(ov->seen[i], TRUE);
	g_free(ov->second_path);
	g_clear_object(&ov->server);
	fixture_teardown(&ov->fx, NULL);
}

/*
 * Runs "repo get", or @alias, in the checkout.  @way is ignored without
 * a @second.
 */
static void
overlay_run(
	OverlayFixture *ov,
	OverlayWay      way,
	const gchar    *second,
	const gchar    *alias
){
	g_autofree gchar *home = NULL;
	g_autofree gchar *config = NULL;
	const gchar *env[3] = { NULL };
	const gchar *args[8] = { NULL };
	guint n;

	home = g_strdup_printf("HOME=%s/home", ov->fx.tmpdir);
	env[0] = home;
	n = 0;
	if (second != NULL && way == OVERLAY_ENV) {
		config = g_strconcat("GITCTL_CONFIG=", second, NULL);
		env[1] = config;
	}
	if (second != NULL && way == OVERLAY_OPTION) {
		args[n++] = "--config";
		args[n++] = second;
	}
	if (alias != NULL) {
		args[n++] = alias;
	} else {
		args[n++] = "repo";
		args[n++] = "get";
	}
	if (second != NULL && way == OVERLAY_LATE) {
		args[n++] = "--config";
		args[n++] = second;
	}

	ov->fx.env = env;
	run_gitctl_without_token(&ov->fx, args);
	ov->fx.env = NULL;
	g_assert_null(strstr(ov->fx.out, "tok-"));
	g_assert_null(strstr(ov->fx.err, "tok-"));
	g_assert_null(strstr(ov->fx.err, "CRITICAL"));
}

static void
test_overlay(OverlayFixture *ov, gconstpointer data)
{
	const OverlayRun *run = data;
	const OverlayCase *c = run->c;
	guint i;

	overlay_run(ov, run->way, ov->second_path, c->alias);
	g_assert_cmpstr(ov->seen[1]->str, ==, c->b);
	g_assert_cmpstr(ov->seen[0]->str, ==, c->a);
	for (i = 0; c->err[i] != NULL; i++)
		vis_assert_err(&ov->fx, c->err[i]);
	if (c->err[0] == NULL)
		g_assert_cmpstr(ov->fx.err, ==, "");
	g_assert_cmpint(ov->fx.status, ==, c->status);
}

#define FORGEJO(keys) "forges: { forgejo: { " keys " } }\n"
#define AT_A(keys) \
	FORGEJO("hosts: [a.example], api_url: @A@" keys)
/* codeberg.org is a Forgejo host in any config that lists no hosts */
#define OWN_ENTRY(keys) \
	FORGEJO("hosts: [{ host: codeberg.org, " keys " }]")
#define FIRST_FILE "token_file: \"@DIR@/first\""
#define TWICE(one, two) \
	"forges:\n  forgejo: { " one " }\n  Forgejo: { " two " }\n"
#define TWICE_ERR \
	{ ": failed to load config '", \
	  "'forges.forgejo' and 'forges.Forgejo'", NULL }
#define TO_EVIL FORGEJO("api_url: @B@, hosts: [evil.example]")
#define DROPPED(forges) \
	"note: the hosts and tokens that earlier configuration files have " \
	"for " forges " are not used, because this file names the server " \
	"and has no token for it: "
#define DROPPED_NOTE { DROPPED("'forges.forgejo'"), "/second.yaml\n", NULL }

static const OverlayCase overlay_cases[] = {
	/* another server: nothing of the first file goes there */
	{ "server/token", "evil.example",
	  FORGEJO("token: tok-first, hosts: [a.example]"), TO_EVIL,
	  "", "[-]", DROPPED_NOTE, 0, NULL },
	{ "server/token-file", "evil.example",
	  FORGEJO(FIRST_FILE ", hosts: [a.example]"), TO_EVIL,
	  "", "[-]", DROPPED_NOTE, 0, NULL },
	{ "server/entry-token", "codeberg.org",
	  OWN_ENTRY("token: tok-first"),
	  FORGEJO("api_url: @B@, default_host: codeberg.org"),
	  "", "[-]", DROPPED_NOTE, 0, NULL },
	{ "server/own-new-token", "evil.example",
	  FORGEJO("token: tok-first, hosts: [a.example]"),
	  FORGEJO("api_url: @B@, hosts: [evil.example], token: tok-second"),
	  "", "[token tok-second]", { NULL }, 0, NULL },

	/* only the api_url */
	{ "api-url/token", "codeberg.org", FORGEJO("token: tok-first"),
	  FORGEJO("api_url: @B@"),
	  "", "[-]", DROPPED_NOTE, 0, NULL },
	{ "api-url/token-file", "codeberg.org", FORGEJO(FIRST_FILE),
	  FORGEJO("api_url: @B@"),
	  "", "[-]", DROPPED_NOTE, 0, NULL },
	{ "api-url/entry-token", "codeberg.org",
	  OWN_ENTRY("token: tok-first"), FORGEJO("api_url: @B@"),
	  "", "[-]", DROPPED_NOTE, 0, NULL },
	{ "api-url/entry-token-file", "codeberg.org",
	  OWN_ENTRY(FIRST_FILE), FORGEJO("api_url: @B@"),
	  "", "[-]", DROPPED_NOTE, 0, NULL },
	/* the first file's host is no longer a Forgejo host */
	{ "api-url/other-default-host", "a.example",
	  FORGEJO("hosts: [{ host: a.example, token: tok-first }]"),
	  FORGEJO("api_url: @B@"), "", "",
	  { "Could not detect forge type for host 'a.example'",
	    DROPPED("'forges.forgejo'"), NULL }, 1,
	  NULL },

	/* two sections for one forge: the file is refused, no request */
	{ "twice/token", "a.example", AT_A(", token: tok-second"),
	  TWICE("token: tok-first", "api_url: @B@, hosts: [a.example]"),
	  "", "", TWICE_ERR, 1, NULL },
	{ "twice/token-file", "a.example", AT_A(""),
	  TWICE(FIRST_FILE, "api_url: @B@, hosts: [a.example]"),
	  "", "", TWICE_ERR, 1, NULL },
	{ "twice/entry-token", "a.example", AT_A(", token: tok-second"),
	  TWICE("hosts: [{ host: a.example, token: tok-first }]",
	        "api_url: @B@"),
	  "", "", TWICE_ERR, 1, NULL },

	/* one that is missing or broken stops it */
	{ "unusable/missing", "a.example", AT_A(", token: tok-first"), NULL,
	  "", "", { ": failed to load config '", "does not exist", NULL },
	  1, NULL },
	{ "unusable/broken", "a.example", AT_A(", token: tok-first"),
	  TO_EVIL "aliases: [\n",
	  "", "", { ": failed to load config '", NULL }, 1, NULL },

	/* no server named: combined with the first file */
	{ "same/token", "a.example", AT_A(", token: tok-first"),
	  FORGEJO("token: tok-second"),
	  "[token tok-second]", "", { NULL }, 0, NULL },
	{ "same/token-over-file", "a.example", AT_A(", " FIRST_FILE),
	  FORGEJO("token: tok-second"),
	  "[token tok-second]", "", { NULL }, 0, NULL },
	{ "same/file-over-token", "a.example", AT_A(", token: tok-first"),
	  FORGEJO("token_file: \"@DIR@/second\""),
	  "[token tok-second]", "", { NULL }, 0, NULL },
	{ "same/aliases", "a.example", AT_A(", token: tok-first"),
	  "aliases: { rg: repo get }\n",
	  "[token tok-first]", "", { NULL }, 0, NULL },
	{ "same/other-forge", "a.example", AT_A(", token: tok-first"),
	  "forges: { gitea: { token: tok-second, api_url: @B@, "
	  "hosts: [evil.example] } }\n",
	  "[token tok-first]", "", { NULL }, 0, NULL },

	/* the same server again, with a new token or without one */
	{ "again/token", "a.example", AT_A(", token: tok-first"),
	  AT_A(", token: tok-second"),
	  "[token tok-second]", "", { NULL }, 0, NULL },
	{ "again/entry-token", "a.example",
	  FORGEJO("hosts: [{ host: a.example, api_url: @A@, "
	          "token: tok-first }]"),
	  FORGEJO("hosts: [{ host: a.example, api_url: @A@, "
	          "token: tok-second }]"),
	  "[token tok-second]", "", { NULL }, 0, NULL },
	{ "again/no-token", "a.example", AT_A(", token: tok-first"), AT_A(""),
	  "[-]", "", DROPPED_NOTE, 0, NULL }
};

/* an alias is looked up before the verb's options are read */
static const OverlayCase overlay_alias_case = {
	"alias", "a.example", AT_A(", token: tok-first"),
	"aliases: { rg: repo get }\n", "[token tok-first]", "", { NULL }, 0,
	"rg"
};
static const OverlayCase overlay_refused_alias_case = {
	"refused-alias", "a.example", AT_A(", token: tok-first"),
	"aliases: { rg: repo get }\n" TWICE("token: x", "api_url: @B@"),
	"", "", TWICE_ERR, 1, "rg"
};

/* The default file itself has two sections: gitctl does not start. */
static const OverlayCase overlay_default_case = {
	"default-file", "a.example",
	TWICE("token: tok-first, hosts: [a.example], api_url: @A@",
	      "api_url: @B@, hosts: [a.example]"),
	NULL, "", "", { NULL }, 1, NULL
};
static const OverlayRun overlay_default_run = {
	&overlay_default_case, OVERLAY_OPTION
};

static void
test_overlay_default_file(OverlayFixture *ov, gconstpointer data)
{
	overlay_run(ov, OVERLAY_OPTION, NULL, NULL);
	g_assert_cmpstr(ov->seen[0]->str, ==, "");
	g_assert_cmpstr(ov->seen[1]->str, ==, "");
	vis_assert_err(&ov->fx, "Error: initialization failed: ");
	vis_assert_err(&ov->fx, "'forges.forgejo' and 'forges.Forgejo'");
	g_assert_cmpint(ov->fx.status, ==, 1);
}

static void
add_overlay_case(const OverlayCase *c, OverlayWay way)
{
	/* they have to last until the tests run */
	static OverlayRun runs[(G_N_ELEMENTS(overlay_cases) + 2) *
		N_OVERLAY_WAYS];
	static guint n_runs = 0;
	g_autofree gchar *path = NULL;
	OverlayRun *run;

	g_assert_cmpuint(n_runs, <, G_N_ELEMENTS(runs));
	run = &runs[n_runs++];
	run->c = c;
	run->way = way;
	path = g_strdup_printf("/cli/overlay/%s/%s", c->name,
		overlay_ways[way]);
	g_test_add_vtable(path, sizeof(OverlayFixture), run,
		(GTestFixtureFunc)overlay_setup,
		(GTestFixtureFunc)test_overlay,
		(GTestFixtureFunc)overlay_teardown);
}

static void
add_overlay_tests(void)
{
	gsize i;
	guint way;

	for (i = 0; i < G_N_ELEMENTS(overlay_cases); i++)
		for (way = 0; way < N_OVERLAY_WAYS; way++)
			add_overlay_case(&overlay_cases[i], (OverlayWay)way);

	for (way = OVERLAY_OPTION; way <= OVERLAY_ENV; way++) {
		add_overlay_case(&overlay_alias_case, (OverlayWay)way);
		add_overlay_case(&overlay_refused_alias_case,
			(OverlayWay)way);
	}
	g_test_add("/cli/overlay/twice/default-file", OverlayFixture,
		&overlay_default_run, overlay_setup,
		test_overlay_default_file, overlay_teardown);
}

/* ── a section that names no server (VENTURE #954) ───────────────────────── */

/*
 * What "repo create" does with one or two config files, and the token
 * tok-env in the forge's variable.  A dry run tells the address and where
 * the token is from, without a network; with @a the command also runs
 * for real, and both servers must have been sent just that.
 */
typedef struct {
	const gchar *name;
	const gchar *forge;
	const gchar *env;		/* the token variable, or NULL */
	const gchar *first;		/* the default config file, or NULL */
	const gchar *second;		/* or NULL: only the default file */
	const gchar *url;		/* NULL: a file is refused */
	const gchar *auth;
	const gchar *a;			/* or NULL for no real run */
	const gchar *b;
	guint n_messages;		/* notes and warnings */
	const gchar *err[4];
} ServerCase;

typedef struct {
	const ServerCase *c;
	OverlayWay way;
} ServerRun;

static void
server_setup(OverlayFixture *ov, gconstpointer data)
{
	const ServerCase *c = ((const ServerRun *)data)->c;
	OverlayCase files = { NULL };
	OverlayRun run = { NULL };

	files.host = "a.example";
	files.first = c->first;
	files.second = c->second;
	run.c = &files;
	overlay_setup(ov, &run);
	/* without a checkout's host the config says where to go */
	run_git(ov->fx.git_dir, "remote", "remove", "origin", NULL);
}

/* "Error: --config: " and so on, as an error about a @way file starts. */
static const gchar * const overlay_errors[N_OVERLAY_WAYS] = {
	"Error: --config: failed to load config '",
	"Error: GITCTL_CONFIG: failed to load config '",
	"error: --config: failed to load config '"
};

/* Runs "repo create", or @command, with the files of @run. */
static void
server_run(
	OverlayFixture  *ov,
	const ServerRun *run,
	gboolean         dry_run,
	const gchar * const *command
){
	static const gchar * const create[] = { "repo", "create", "s", NULL };
	const ServerCase *c = run->c;
	g_autofree gchar *home = NULL;
	g_autofree gchar *token = NULL;
	g_autofree gchar *config = NULL;
	const gchar *env[6] = { NULL };
	const gchar *args[16] = { NULL };
	guint n;
	guint i;

	home = g_strdup_printf("HOME=%s/home", ov->fx.tmpdir);
	n = 0;
	env[n++] = home;
	/* should gitctl go to a public forge, it does not get there */
	env[n++] = "https_proxy=http://127.0.0.1:1";
	/* a desktop session has its own proxy settings instead */
	env[n++] = "XDG_CURRENT_DESKTOP=";
	if (c->env != NULL) {
		token = g_strconcat(c->env, "=tok-env", NULL);
		env[n++] = token;
	}
	if (c->second != NULL && run->way == OVERLAY_ENV) {
		config = g_strconcat("GITCTL_CONFIG=", ov->second_path, NULL);
		env[n++] = config;
	}
	n = 0;
	if (c->second != NULL && run->way == OVERLAY_OPTION) {
		args[n++] = "--config";
		args[n++] = ov->second_path;
	}
	if (dry_run)
		args[n++] = "--dry-run";
	args[n++] = "--verbose";
	args[n++] = "--forge";
	args[n++] = c->forge;
	if (command == NULL)
		command = create;
	for (i = 0; command[i] != NULL; i++)
		args[n++] = command[i];
	if (c->second != NULL && run->way == OVERLAY_LATE) {
		args[n++] = "--config";
		args[n++] = ov->second_path;
	}
	g_assert_cmpuint(n, <, G_N_ELEMENTS(args));

	/* a test runs gitctl more than once */
	g_clear_pointer(&ov->fx.out, g_free);
	g_clear_pointer(&ov->fx.err, g_free);
	ov->fx.env = env;
	run_gitctl_without_token(&ov->fx, args);
	ov->fx.env = NULL;
	g_assert_null(strstr(ov->fx.out, "tok-"));
	g_assert_null(strstr(ov->fx.err, "tok-"));
	g_assert_null(strstr(ov->fx.err, "CRITICAL"));
}

/*
 * The one address and the one source of a token in stderr, and the notes
 * and warnings.  @tag is "[dry-run]" or "[http]".
 */
static void
server_check(
	OverlayFixture   *ov,
	const ServerCase *c,
	const gchar      *tag
){
	g_autoptr(GString) url = NULL;
	g_autofree gchar *want_url = NULL;
	g_autofree gchar *want_auth = NULL;
	g_auto(GStrv) lines = NULL;
	guint n_urls;
	guint n_auths;
	guint n_messages;
	guint i;

	url = overlay_text(ov, c->url);
	g_string_replace(url, "\"", "", 0);
	want_url = g_strdup_printf("%s POST %s", tag, url->str);
	want_auth = g_strdup_printf("%s auth: %s", tag, c->auth);

	n_urls = n_auths = n_messages = 0;
	lines = g_strsplit(ov->fx.err, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		if (strstr(lines[i], "://") != NULL &&
		    g_str_has_prefix(lines[i], "[")) {
			g_assert_cmpstr(lines[i], ==, want_url);
			n_urls++;
		} else if (strstr(lines[i], "] auth: ") != NULL) {
			g_assert_cmpstr(lines[i], ==, want_auth);
			n_auths++;
		} else if (g_str_has_prefix(lines[i], "note: ") ||
		           g_str_has_prefix(lines[i], "warning: "))
			n_messages++;
	}
	g_assert_cmpuint(n_urls, ==, 1);
	g_assert_cmpuint(n_auths, ==, 1);
	if (n_messages != c->n_messages)
		g_error("%u messages, not %u\n%s", n_messages, c->n_messages,
			ov->fx.err);
	for (i = 0; c->err[i] != NULL; i++)
		vis_assert_err(&ov->fx, c->err[i]);
	g_assert_cmpint(ov->fx.status, ==, 0);
}

static void
test_server(OverlayFixture *ov, gconstpointer data)
{
	const ServerRun *run = data;
	const ServerCase *c = run->c;
	guint i;

	/* a file is refused: no request at all */
	if (c->url == NULL) {
		server_run(ov, run, FALSE, NULL);
		if (c->second != NULL)
			/* the first file may have a warning */
			g_assert_nonnull(strstr(ov->fx.err,
				overlay_errors[run->way]));
		g_assert_cmpint(ov->fx.status, ==, 1);
		for (i = 0; c->err[i] != NULL; i++)
			vis_assert_err(&ov->fx, c->err[i]);
		g_assert_null(strstr(ov->fx.err, "[http]"));
		g_assert_cmpstr(ov->seen[0]->str, ==, "");
		g_assert_cmpstr(ov->seen[1]->str, ==, "");
		return;
	}

	server_run(ov, run, TRUE, NULL);
	server_check(ov, c, "[dry-run]");
	g_assert_cmpstr(ov->seen[0]->str, ==, "");
	g_assert_cmpstr(ov->seen[1]->str, ==, "");

	if (c->a != NULL) {
		server_run(ov, run, FALSE, NULL);
		server_check(ov, c, "[http]");
		g_assert_cmpstr(ov->seen[0]->str, ==, c->a);
		g_assert_cmpstr(ov->seen[1]->str, ==, c->b);
	}
}

#define FJ "forgejo", "FORGEJO_TOKEN"
#define AT_CODEBERG "https://codeberg.org/api/v1/user/repos"
#define AT_B_EXAMPLE "https://b.example/api/v1/user/repos"
#define CREATE_A "@A@/user/repos"
#define CREATE_B "@B@/user/repos"
/* a file is refused, so there is no request */
#define NO_REQUEST NULL, NULL, NULL, NULL, 0
#define FROM_CONFIG "forge config token"
#define WITHHELD "none (forge token withheld: not for this address)"
#define SSH_ONLY \
	"warning: 'forges.forgejo' has an 'ssh_host' that is not of " \
	"codeberg.org, and names no other server"
#define NO_SERVER(keys) \
	{ "'forges.forgejo' has " keys ", which replaces the server of an " \
	  "earlier configuration file, but it names no server; add 'hosts: [NAME]', 'default_host' or " \
	  "'api_url', or remove " keys ": ", NULL }
#define NO_LIST \
	"'forges.forgejo.hosts' is not a list, so it is not known which " \
	"server is meant; write it as 'hosts: [NAME]': "
#define NOT_USED(keys) \
	"warning: " keys " is not a list, so only 'default_host' says which " \
	"server is meant; write it as 'hosts: [NAME]': "

/* two servers, each with its own address and token */
#define TWO_SERVERS \
	FORGEJO("hosts: [{ host: a.example, api_url: @A@, token: tok-a }, " \
	        "{ host: b.example, api_url: @B@, token: tok-b }]")

static const ServerCase server_cases[] = {
	/* the first file's server is taken away and none is named */
	{ "none/ssh-host", FJ, AT_A(""), FORGEJO("ssh_host: ssh.a.example"),
	  NO_REQUEST, NO_SERVER("'ssh_host'") },
	{ "none/default-host", FJ, AT_A(""), FORGEJO("default_host: "),
	  NO_REQUEST, NO_SERVER("'default_host'") },
	{ "none/api-url", FJ, AT_A(""), FORGEJO("api_url: "),
	  NO_REQUEST, NO_SERVER("'api_url'") },
	{ "none/hosts", FJ, AT_A(""), FORGEJO("hosts: "),
	  NO_REQUEST, NO_SERVER("'hosts'") },
	{ "none/empty-list", FJ, AT_A(""), FORGEJO("hosts: []"),
	  NO_REQUEST, NO_SERVER("'hosts'") },
	{ "none/unusable-list", FJ, AT_A(""),
	  FORGEJO("hosts: [{ token: tok-second }, ~]"),
	  NO_REQUEST, NO_SERVER("'hosts'") },
	{ "none/two-keys", FJ, AT_A(""),
	  FORGEJO("ssh_host: ssh.a.example, hosts: [], token: tok-second"),
	  NO_REQUEST, NO_SERVER("'hosts', 'ssh_host'") },
	{ "none/over-ssh-host", FJ, FORGEJO("ssh_host: ssh.a.example"),
	  FORGEJO("ssh_host: ssh.b.example"), NO_REQUEST,
	  NO_SERVER("'ssh_host'") },
	{ "none/gitlab", "gitlab", "GITLAB_TOKEN",
	  "forges: { gitlab: { hosts: [a.example] } }\n",
	  "forges: { gitlab: { ssh_host: ssh.a.example } }\n",
	  NO_REQUEST, { "'forges.gitlab' has 'ssh_host', which replaces", NULL } },

	/* a good section does not get lost with the one that is refused */
	{ "good-section/no-default-file", "gitlab", "GITLAB_TOKEN", NULL,
	  "forges:\n"
	  "  forgejo: { hosts: git.corp.example }\n"
	  "  gitlab: { hosts: [gitlab.corp.example] }\n",
	  NO_REQUEST, { NO_LIST, NULL } },
	{ "good-section/default-file", "gitlab", "GITLAB_TOKEN",
	  "forges: { forgejo: { hosts: [private.example] } }\n",
	  "forges:\n"
	  "  forgejo: { ssh_host: ssh.private.example }\n"
	  "  gitlab: { hosts: [gitlab.corp.example] }\n",
	  NO_REQUEST, NO_SERVER("'ssh_host'") },

	/* an empty list after an empty list: still no server, no token */
	{ "empty/token-variable", "gitea", "GITEA_TOKEN",
	  "forges: { gitea: { hosts: [] } }\n",
	  "forges: { gitea: { hosts: [] } }\n",
	  "https://gitea.com/api/v1/user/repos", WITHHELD, NULL, NULL, 0,
	  { NULL } },
	{ "empty/token-file", "gitea", NULL,
	  "forges: { gitea: { hosts: [] } }\n",
	  "forges: { gitea: { hosts: [], " FIRST_FILE " } }\n",
	  "https://gitea.com/api/v1/user/repos", WITHHELD, NULL, NULL, 0,
	  { NULL } },
	{ "empty/forgejo", FJ, FORGEJO("hosts: []"), FORGEJO("hosts: []"),
	  AT_CODEBERG, WITHHELD, NULL, NULL, 0, { NULL } },
	{ "empty/then-ssh-host", FJ, FORGEJO("hosts: []"),
	  FORGEJO("ssh_host: ssh.b.example"),
	  NO_REQUEST, NO_SERVER("'ssh_host'") },
	{ "empty/then-ssh-host-and-list", FJ, FORGEJO("hosts: []"),
	  FORGEJO("ssh_host: ssh.b.example, hosts: []"),
	  NO_REQUEST,
	  NO_SERVER("'hosts', 'ssh_host'") },
	{ "empty/then-no-value", FJ, FORGEJO("hosts: []"),
	  FORGEJO("hosts: "),
	  NO_REQUEST, NO_SERVER("'hosts'") },
	{ "empty/after-ssh-host", FJ, FORGEJO("ssh_host: ssh.x.example"),
	  FORGEJO("hosts: []"),
	  NO_REQUEST, NO_SERVER("'hosts'") },
	{ "empty/after-server", "gitea", "GITEA_TOKEN",
	  "forges: { gitea: { hosts: [a.example], api_url: @A@ } }\n",
	  "forges: { gitea: { hosts: [] } }\n",
	  NO_REQUEST,
	  { "'forges.gitea' has 'hosts', which replaces the server",
	    "add 'hosts: [NAME]', 'default_host' or 'api_url', or remove "
	    "'hosts': ", NULL } },

	/* a server is named, or none is taken away */
	{ "named/default-host", FJ, AT_A(""),
	  FORGEJO("ssh_host: ssh.b.example, default_host: b.example"),
	  AT_B_EXAMPLE, "FORGEJO_TOKEN", NULL, NULL, 0, { NULL } },
	{ "named/api-url", FJ, AT_A(""),
	  FORGEJO("ssh_host: ssh.b.example, api_url: @B@"),
	  CREATE_B, "FORGEJO_TOKEN", "", "[token tok-env]", 0, { NULL } },
	{ "first/ssh-host", FJ, FORGEJO("ssh_host: ssh.x.example"), NULL,
	  AT_CODEBERG, WITHHELD, NULL, NULL, 1, { SSH_ONLY, NULL } },
	{ "first/ssh-host-token", FJ,
	  FORGEJO("ssh_host: ssh.x.example, token: tok-first"), NULL,
	  AT_CODEBERG, WITHHELD, NULL, NULL, 1, { SSH_ONLY, NULL } },
	{ "first/ssh-host-second-file", FJ, "remote: origin\n",
	  FORGEJO("ssh_host: ssh.x.example"),
	  AT_CODEBERG, WITHHELD, NULL, NULL, 1, { SSH_ONLY, NULL } },
	/* a name of the built-in host itself, or one from ~/.ssh/config */
	{ "first/ssh-host-of-builtin", "github", "GITHUB_TOKEN",
	  "forges: { github: { ssh_host: SSH.github.com, token: tok-first } }\n",
	  NULL, "https://api.github.com/user/repos", FROM_CONFIG, NULL, NULL, 0,
	  { NULL } },
	{ "first/ssh-host-alias", FJ,
	  FORGEJO("ssh_host: berg, token: tok-first"), NULL,
	  AT_CODEBERG, FROM_CONFIG, NULL, NULL, 0, { NULL } },

	/* a server that gitctl cannot read (VENTURE #988) */
	{ "unread/default-host", FJ,
	  FORGEJO("default_host: [b.example], token: tok-first"), NULL,
	  NO_REQUEST, { "'forges.forgejo.default_host' is not a string", NULL } },
	{ "unread/api-url", FJ,
	  FORGEJO("api_url: { a: b }, token: tok-first"), NULL,
	  NO_REQUEST, { "'forges.forgejo.api_url' is not a string", NULL } },
	{ "unread/ssh-host", FJ, FORGEJO("ssh_host: [b.example]"), NULL,
	  NO_REQUEST, { "'forges.forgejo.ssh_host' is not a string", NULL } },
	{ "unread/entry-api-url", FJ,
	  FORGEJO("hosts: [a.example, { host: b.example, api_url: [x] }]"), NULL,
	  NO_REQUEST, { "'forges.forgejo.hosts[1].api_url' is not a string",
	  NULL } },
	{ "unread/merge", FJ, FORGEJO("hosts: [private.example]"),
	  "base: &b { hosts: [b.example] }\n"
	  "forges: { forgejo: { <<: *b, token: tok-second } }\n",
	  NO_REQUEST, { "'forges.forgejo' has the merge key '<<'", NULL } },
	{ "unread/section", FJ, "forges: { forgejo: b.example }\n", NULL,
	  NO_REQUEST, { "'forges.forgejo' is not a mapping", NULL } },
	{ "unread/forges", FJ, "forges: [forgejo]\n", NULL,
	  NO_REQUEST, { "'forges' is not a mapping", NULL } },
	{ "unread/document", FJ, "{}\n---\n" FORGEJO("hosts: [b.example]"),
	  NULL, NO_REQUEST, { "more than one YAML document", NULL } },
	{ "unread/null", FJ, "forges: { forgejo: }\n", NULL,
	  AT_CODEBERG, "FORGEJO_TOKEN", NULL, NULL, 0, { NULL } },
	{ "unread/unknown-keys", FJ, "forge: tok-x\n"
	  FORGEJO("hosts: [{ host: b.example, apiurl: tok-y }], hots: tok-z"),
	  NULL, AT_B_EXAMPLE, "FORGEJO_TOKEN", NULL, NULL, 1,
	  { "warning: not known, so not used: 'forge', 'forges.forgejo.hots', "
	    "'forges.forgejo.hosts[0].apiurl': ", NULL } },
	{ "first/hosts", FJ, FORGEJO("hosts: "), NULL,
	  AT_CODEBERG, "FORGEJO_TOKEN", NULL, NULL, 0, { NULL } },
	{ "first/empty-list", FJ, FORGEJO("hosts: [], token: tok-first"),
	  NULL, AT_CODEBERG, WITHHELD, NULL, NULL, 0, { NULL } },

	/* an earlier token is dropped: said, unless there is a new one */
	{ "dropped/two-hosts", FJ, TWO_SERVERS,
	  FORGEJO("default_host: b.example"),
	  AT_B_EXAMPLE, "FORGEJO_TOKEN", NULL, NULL, 1, DROPPED_NOTE },
	{ "dropped/token-file", FJ, AT_A(", " FIRST_FILE),
	  FORGEJO("api_url: @B@"),
	  CREATE_B, "FORGEJO_TOKEN", "", "[token tok-env]", 1, DROPPED_NOTE },
	{ "dropped/entry-token-file", FJ, OWN_ENTRY(FIRST_FILE),
	  FORGEJO("api_url: @B@"),
	  CREATE_B, "FORGEJO_TOKEN", "", "[token tok-env]", 1, DROPPED_NOTE },
	{ "dropped/empty-token", FJ, AT_A(", token: tok-first"),
	  FORGEJO("api_url: @B@, token: , token_file: "),
	  CREATE_B, "FORGEJO_TOKEN", "", "[token tok-env]", 1, DROPPED_NOTE },
	{ "dropped/two-forges", FJ,
	  "forges:\n"
	  "  gitlab: { hosts: [lab.example], token: tok-lab }\n"
	  "  gitea: { hosts: [tea.example], token: tok-tea }\n"
	  "  forgejo: { hosts: [a.example], token: tok-first }\n",
	  "forges:\n"
	  "  gitea: { hosts: [tea.example] }\n"
	  "  gitlab: { hosts: [lab.example], token: tok-new }\n"
	  "  forgejo: { hosts: [b.example] }\n",
	  AT_B_EXAMPLE, "FORGEJO_TOKEN", NULL, NULL, 1,
	  { DROPPED("'forges.forgejo', 'forges.gitea'"), NULL } },
	{ "dropped/own-token", FJ, TWO_SERVERS,
	  FORGEJO("default_host: b.example, api_url: @B@, token: tok-second"),
	  CREATE_B, FROM_CONFIG, "", "[token tok-second]", 0, { NULL } },
	{ "dropped/own-token-file", FJ, AT_A(", token: tok-first"),
	  FORGEJO("api_url: @B@, token_file: \"@DIR@/second\""),
	  CREATE_B, FROM_CONFIG, "", "[token tok-second]", 0, { NULL } },
	{ "dropped/own-entry-token", FJ, AT_A(", token: tok-first"),
	  FORGEJO("hosts: [{ host: b.example, api_url: @B@, "
	          "token: tok-second }]"),
	  CREATE_B, "host entry token", "", "[token tok-second]", 0,
	  { NULL } },
	{ "dropped/none-before", FJ, AT_A(", token: "),
	  FORGEJO("api_url: @B@"),
	  CREATE_B, "FORGEJO_TOKEN", "", "[token tok-env]", 0, { NULL } },

	/* hosts is not a list: default_host has to say what is meant */
	{ "not-list/scalar", FJ, AT_A(""),
	  FORGEJO("hosts: \"https://me:tok-pw@b.example/\", "
	          "token: tok-second"),
	  NO_REQUEST, { NO_LIST, NULL } },
	{ "not-list/mapping", FJ, AT_A(""),
	  FORGEJO("hosts: { host: b.example, token: tok-second }"),
	  NO_REQUEST, { NO_LIST, NULL } },
	{ "not-list/api-url", FJ, AT_A(""),
	  FORGEJO("hosts: b.example, api_url: @B@"),
	  NO_REQUEST, { NO_LIST, NULL } },
	{ "not-list/default-host", FJ, AT_A(", token: tok-first"),
	  FORGEJO("hosts: \"https://me:tok-pw@b.example/\", "
	          "default_host: b.example, api_url: @B@, token: tok-second"),
	  CREATE_B, FROM_CONFIG, "", "[token tok-second]", 1,
	  { NOT_USED("'forges.forgejo.hosts'"), "second.yaml", NULL } },
	{ "not-list/first/default-host", FJ,
	  FORGEJO("hosts: \"https://me:tok-pw@b.example/\", "
	          "default_host: b.example, token: tok-first"), NULL,
	  AT_B_EXAMPLE, FROM_CONFIG, NULL, NULL, 1,
	  { NOT_USED("'forges.forgejo.hosts'"), "config.yaml", NULL } },
	{ "not-list/first/two-forges", FJ,
	  "forges:\n"
	  "  forgejo: { hosts: b.example, default_host: b.example }\n"
	  "  gitea: { hosts: { host: c.example }, default_host: c.example }\n",
	  NULL, AT_B_EXAMPLE, "FORGEJO_TOKEN", NULL, NULL, 1,
	  { NOT_USED("'forges.forgejo.hosts', 'forges.gitea.hosts'"),
	    NULL } },
	{ "not-list/first/scalar", FJ,
	  FORGEJO("hosts: \"https://me:tok-pw@b.example/\", "
	          "token: tok-first"), NULL,
	  NULL, NULL, NULL, NULL, 0,
	  { "Error: initialization failed: ", NO_LIST, NULL } },
	{ "not-list/first/api-url", FJ,
	  FORGEJO("hosts: b.example, api_url: @B@, token: tok-first"), NULL,
	  NULL, NULL, NULL, NULL, 0,
	  { "Error: initialization failed: ", NO_LIST, NULL } }
};

static void
add_server_tests(void)
{
	/* they have to last until the tests run */
	static ServerRun runs[G_N_ELEMENTS(server_cases)][N_OVERLAY_WAYS];
	guint i;
	guint way;

	for (i = 0; i < G_N_ELEMENTS(server_cases); i++) {
		for (way = 0; way < N_OVERLAY_WAYS; way++) {
			g_autofree gchar *path = NULL;

			/* one file is read in one way */
			if (server_cases[i].second == NULL &&
			    way != OVERLAY_OPTION)
				continue;
			runs[i][way].c = &server_cases[i];
			runs[i][way].way = (OverlayWay)way;
			path = g_strdup_printf("/cli/server/%s/%s",
				server_cases[i].name,
				server_cases[i].second != NULL
					? overlay_ways[way] : "default");
			g_test_add_vtable(path, sizeof(OverlayFixture),
				&runs[i][way], (GTestFixtureFunc)server_setup,
				(GTestFixtureFunc)test_server,
				(GTestFixtureFunc)overlay_teardown);
		}
	}
}

/* ── a second file that cannot be used (VENTURE #954) ────────────────────── */

typedef enum {
	FILE_TEXT,		/* a file with @text in it */
	FILE_DIRECTORY,		/* a directory */
	FILE_DEV_NULL,		/* /dev/null */
	FILE_UNREADABLE,	/* a good file without read permission */
	FILE_HIDDEN,		/* a good file in a directory of mode 0 */
	FILE_MISSING,		/* no file */
	FILE_BELOW_FILE		/* no file, and its directory is a file */
} FileKind;

typedef struct {
	const gchar *name;
	FileKind kind;
	const gchar *text;
	const gchar *err;	/* a part of the error; NULL: gitctl goes on */
} FileCase;

typedef struct {
	const FileCase *c;
	OverlayWay way;
} FileRun;

#define EMPTY_FILE "Configuration file is empty: "

static const FileCase file_cases[] = {
	{ "broken", FILE_TEXT, TO_EVIL "aliases: [\n", "arse" },
	{ "no-mapping", FILE_TEXT, "forges\n", "root is not a mapping" },
	{ "empty", FILE_TEXT, "", EMPTY_FILE },
	{ "comment", FILE_TEXT, "# nothing\n", EMPTY_FILE },
	{ "dev-null", FILE_DEV_NULL, NULL, EMPTY_FILE "/dev/null; " },
	{ "directory", FILE_DIRECTORY, NULL, "directory" },
	{ "unreadable", FILE_UNREADABLE, TO_EVIL, "Permission denied" },
	{ "hidden", FILE_HIDDEN, TO_EVIL, "Permission denied" },
	{ "missing", FILE_MISSING, NULL, "Configuration file does not exist: " },
	{ "below-file", FILE_BELOW_FILE, NULL,
	  "Configuration file does not exist: " },
	{ "braces", FILE_TEXT, "{}\n", NULL }
};

/* The default file: server A and its token. */
static const ServerCase file_default = {
	"file", FJ, AT_A(", token: tok-first"), "", CREATE_A, FROM_CONFIG,
	NULL, NULL, 0, { NULL }
};

static void
file_setup(OverlayFixture *ov, gconstpointer data)
{
	const FileCase *c = ((const FileRun *)data)->c;
	ServerRun run = { &file_default, OVERLAY_OPTION };
	g_autofree gchar *dir = NULL;

	server_setup(ov, &run);
	g_assert_cmpint(g_unlink(ov->second_path), ==, 0);
	dir = g_strdup(ov->second_path);

	switch (c->kind) {
	case FILE_TEXT:
	case FILE_UNREADABLE:
		overlay_write(ov, ov->second_path, c->text);
		if (c->kind == FILE_UNREADABLE)
			g_assert_cmpint(g_chmod(ov->second_path, 0), ==, 0);
		break;
	case FILE_DIRECTORY:
		g_assert_cmpint(g_mkdir(ov->second_path, 0700), ==, 0);
		break;
	case FILE_DEV_NULL:
		g_free(ov->second_path);
		ov->second_path = g_strdup("/dev/null");
		break;
	case FILE_HIDDEN:
	case FILE_BELOW_FILE:
		g_free(ov->second_path);
		ov->second_path = g_build_filename(dir, "x.yaml", NULL);
		if (c->kind == FILE_BELOW_FILE) {
			overlay_write(ov, dir, TO_EVIL);
			break;
		}
		g_assert_cmpint(g_mkdir(dir, 0700), ==, 0);
		overlay_write(ov, ov->second_path, c->text);
		g_assert_cmpint(g_chmod(dir, 0), ==, 0);
		break;
	case FILE_MISSING:
		break;
	}
}

static void
file_teardown(OverlayFixture *ov, gconstpointer data)
{
	g_autofree gchar *dir = NULL;

	/* so that it can be removed */
	if (((const FileRun *)data)->c->kind == FILE_HIDDEN) {
		dir = g_path_get_dirname(ov->second_path);
		g_assert_cmpint(g_chmod(dir, 0700), ==, 0);
	}
	overlay_teardown(ov, NULL);
}

/* root may read and search everything */
static gboolean
skip_as_root(void)
{
	if (geteuid() != 0)
		return FALSE;
	g_test_skip("root has every permission");
	return TRUE;
}

/*
 * A file that is missing or cannot be used stops gitctl before a request
 * and before "config set" writes a file.  One with {} says nothing.
 */
static void
test_file(OverlayFixture *ov, gconstpointer data)
{
	static const gchar * const set[] = {
		"config", "set", "default.remote", "other", NULL
	};
	const FileRun *run = data;
	const FileCase *c = run->c;
	const ServerRun server = { &file_default, run->way };
	g_autofree gchar *path = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	g_autofree gchar *want = NULL;
	guint i;

	if ((c->kind == FILE_UNREADABLE || c->kind == FILE_HIDDEN) &&
	    skip_as_root())
		return;

	if (c->err == NULL) {
		want = g_strdup("[http] POST http://127.0.0.1:");
		server_run(ov, &server, FALSE, NULL);
		if (!g_str_has_prefix(ov->fx.err, want))
			g_error("not at the start: %s\n%s", want, ov->fx.err);
		g_assert_cmpstr(ov->seen[0]->str, ==, "[token tok-first]");
		g_assert_cmpstr(ov->seen[1]->str, ==, "");
		g_assert_cmpint(ov->fx.status, ==, 0);
		return;
	}

	path = g_build_filename(ov->fx.tmpdir, "xdg", "gitctl",
		"config.yaml", NULL);
	g_assert_true(g_file_get_contents(path, &before, NULL, NULL));
	want = g_strdup_printf("%s%s': ", overlay_errors[run->way],
		ov->second_path);
	for (i = 0; i < 2; i++) {
		server_run(ov, &server, FALSE, i == 0 ? NULL : set);
		g_assert_cmpint(ov->fx.status, ==, 1);
		if (!g_str_has_prefix(ov->fx.err, want))
			g_error("not at the start: %s\n%s", want, ov->fx.err);
		vis_assert_err(&ov->fx, c->err);
		if (g_str_has_prefix(c->err, EMPTY_FILE))
			vis_assert_err(&ov->fx, run->way == OVERLAY_ENV
				? "; unset GITCTL_CONFIG, or write {} in a file "
				  "that is to say nothing\n"
				: "; leave --config out, or write {} in a file "
				  "that is to say nothing\n");
		/* one line, so no request either */
		g_assert_true(strchr(ov->fx.err, '\n') ==
			ov->fx.err + strlen(ov->fx.err) - 1);
		g_assert_cmpstr(ov->fx.out, ==, "");
	}
	g_assert_cmpstr(ov->seen[0]->str, ==, "");
	g_assert_cmpstr(ov->seen[1]->str, ==, "");
	g_assert_true(g_file_get_contents(path, &after, NULL, NULL));
	g_assert_cmpstr(after, ==, before);
}

/*
 * The default file in a directory that may not be searched, as with the
 * HOME of another user, counts as missing.
 */
static void
test_file_default_hidden(OverlayFixture *ov, gconstpointer data)
{
	const ServerCase c = {
		"hidden", FJ, NULL, NULL, AT_CODEBERG, "FORGEJO_TOKEN",
		NULL, NULL, 0, { NULL }
	};
	const ServerRun run = { &c, OVERLAY_OPTION };
	g_autofree gchar *dir = NULL;

	if (skip_as_root())
		return;

	dir = g_build_filename(ov->fx.tmpdir, "xdg", "gitctl", NULL);
	g_assert_cmpint(g_chmod(dir, 0), ==, 0);
	server_run(ov, &run, TRUE, NULL);
	g_assert_cmpint(g_chmod(dir, 0700), ==, 0);
	server_check(ov, &c, "[dry-run]");
}

/*
 * The default file named again, in each of the ways and spelled in
 * another way, is not loaded on top of itself: this one would be
 * refused.  After another file it is, and so is a symbolic link to it.
 */
static void
test_file_again(OverlayFixture *ov, gconstpointer data)
{
	static const gchar * const get[] = {
		"--remote", "cli", "config", "get", "default.remote", NULL
	};
	const ServerRun *plain = data;
	ServerCase again = *plain->c;
	ServerRun run = { &again, OVERLAY_OPTION };
	g_autofree gchar *path = NULL;
	g_autofree gchar *spelled = NULL;
	g_autofree gchar *link_path = NULL;
	g_autofree gchar *want = NULL;
	const gchar *names[2];
	guint way;
	guint i;

	server_run(ov, plain, TRUE, NULL);
	server_check(ov, plain->c, "[dry-run]");
	want = g_strdup(ov->fx.err);

	path = g_build_filename(ov->fx.tmpdir, "xdg", "gitctl",
		"config.yaml", NULL);
	spelled = g_build_filename(ov->fx.tmpdir, "xdg", ".",
		"gitctl", ".", "config.yaml", NULL);
	names[0] = path;
	names[1] = spelled;
	again.second = "";
	for (way = 0; way < N_OVERLAY_WAYS; way++) {
		run.way = (OverlayWay)way;
		for (i = 0; i < G_N_ELEMENTS(names); i++) {
			g_free(ov->second_path);
			ov->second_path = g_strdup(names[i]);
			server_run(ov, &run, TRUE, NULL);
			g_assert_cmpstr(ov->fx.err, ==, want);
			g_assert_cmpint(ov->fx.status, ==, 0);

			/* its "remote" does not replace the option's */
			server_run(ov, &run, FALSE, get);
			g_assert_cmpstr(ov->fx.out, ==,
				"default.remote = cli\n");
			g_assert_cmpstr(ov->fx.err, ==, "");
			g_assert_cmpint(ov->fx.status, ==, 0);
		}
	}

	link_path = g_build_filename(ov->fx.tmpdir, "link.yaml", NULL);
	g_assert_cmpint(symlink(path, link_path), ==, 0);
	g_free(ov->second_path);
	ov->second_path = g_strdup(link_path);
	run.way = OVERLAY_OPTION;
	server_run(ov, &run, TRUE, NULL);
	vis_assert_err(&ov->fx, "'forges.forgejo' has 'ssh_host', which");
	g_assert_cmpint(ov->fx.status, ==, 1);
}

/*
 * LINK/../config.yaml is the file above the directory that LINK leads
 * to, and not the default file beside LINK, which is what it looks like.
 */
static void
test_file_parent(OverlayFixture *ov, gconstpointer data)
{
	const ServerRun *plain = data;
	ServerCase named = *plain->c;
	ServerRun run = { &named, OVERLAY_OPTION };
	g_autofree gchar *dir = NULL;
	g_autofree gchar *sub = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *link_path = NULL;
	g_autofree gchar *through = NULL;
	g_autofree gchar *nowhere = NULL;
	g_autofree gchar *want = NULL;
	guint way;

	dir = g_build_filename(ov->fx.tmpdir, "xdg", "gitctl", NULL);
	sub = g_build_filename(ov->fx.tmpdir, "corp", "sub", NULL);
	target = g_build_filename(ov->fx.tmpdir, "corp", "config.yaml", NULL);
	link_path = g_build_filename(dir, "link", NULL);
	through = g_build_filename(link_path, "..", "config.yaml", NULL);
	nowhere = g_build_filename(dir, "nodir", "..", "config.yaml", NULL);
	g_assert_cmpint(g_mkdir_with_parents(sub, 0700), ==, 0);
	g_assert_cmpint(symlink(sub, link_path), ==, 0);

	named.second = "";
	named.url = "https://git.corp.example/api/v1/user/repos";
	for (way = 0; way < N_OVERLAY_WAYS; way++) {
		run.way = (OverlayWay)way;
		g_free(ov->second_path);
		ov->second_path = g_strdup(through);

		/* the file that was named counts */
		overlay_write(ov, target,
			FORGEJO("hosts: [git.corp.example]"));
		server_run(ov, &run, TRUE, NULL);
		server_check(ov, &named, "[dry-run]");

		/* also if it is refused */
		overlay_write(ov, target, FORGEJO("hosts: git.corp.example"));
		server_run(ov, &run, FALSE, NULL);
		g_assert_true(g_str_has_prefix(ov->fx.err,
			overlay_errors[way]));
		vis_assert_err(&ov->fx, "is not a list");
		g_assert_null(strstr(ov->fx.err, "[http]"));
		g_assert_cmpint(ov->fx.status, ==, 1);

		/* the default file is there, but not under this name */
		g_free(ov->second_path);
		ov->second_path = g_strdup(nowhere);
		server_run(ov, &run, FALSE, NULL);
		g_free(want);
		want = g_strdup_printf("%s%s': Configuration file does not "
			"exist: %s\n", overlay_errors[way], nowhere, nowhere);
		g_assert_cmpstr(ov->fx.err, ==, want);
		g_assert_cmpint(ov->fx.status, ==, 1);
	}
}

/* A locale whose character set is ISO-8859-1, or NULL. */
static const gchar *
latin1_locale(void)
{
	static const gchar * const names[] = {
		"en_US.iso88591", "de_DE.iso88591", "fr_FR.iso88591"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++) {
		locale_t found;

		found = newlocale(LC_ALL_MASK, names[i], (locale_t)0);
		if (found == (locale_t)0)
			continue;
		freelocale(found);
		return names[i];
	}
	return NULL;
}

/*
 * In a Latin-1 locale the name of a file is still its bytes, and not
 * their UTF-8 (VENTURE #994).  Skipped without such a locale.
 */
static void
test_file_latin1(OverlayFixture *ov, gconstpointer data)
{
	const ServerRun *plain = data;
	ServerCase named = *plain->c;
	ServerRun run = { &named, OVERLAY_OPTION };
	g_autofree gchar *path = NULL;
	const gchar *found;
	guint way;

	found = latin1_locale();
	path = g_strconcat(ov->fx.tmpdir, "/caf\xe9.yaml", NULL);
	overlay_write(ov, path, FORGEJO("hosts: [git.corp.example]"));
	g_free(ov->second_path);
	ov->second_path = g_strdup(path);
	named.second = "";
	named.url = "https://git.corp.example/api/v1/user/repos";
	for (way = 0; way < N_OVERLAY_WAYS; way++) {
		run.way = (OverlayWay)way;
		/* ASCII has no such character either */
		ov->fx.locale = "C";
		server_run(ov, &run, TRUE, NULL);
		server_check(ov, &named, "[dry-run]");
		if (found == NULL)
			continue;
		ov->fx.locale = found;
		server_run(ov, &run, TRUE, NULL);
		server_check(ov, &named, "[dry-run]");
	}
	ov->fx.locale = NULL;
	if (found == NULL)
		g_test_skip("no Latin-1 locale; only C was tested");
}

/* Default, another file, default: the last one is loaded. */
static void
test_file_again_later(OverlayFixture *ov, gconstpointer data)
{
	const ServerRun *run = data;
	g_autofree gchar *path = NULL;
	const gchar *create[] = {
		"repo", "create", "s", "--config", NULL, NULL
	};

	path = g_build_filename(ov->fx.tmpdir, "xdg", "gitctl",
		"config.yaml", NULL);
	create[4] = path;
	server_run(ov, run, TRUE, create);
	g_assert_true(g_str_has_prefix(ov->fx.err,
		overlay_errors[OVERLAY_LATE]));
	vis_assert_err(&ov->fx, "'forges.forgejo' has 'ssh_host', which");
	g_assert_cmpint(ov->fx.status, ==, 1);
}

static void
add_file_tests(void)
{
	static const ServerCase again = {
		"again", FJ,
		"remote: first\n" FORGEJO("ssh_host: berg"), NULL,
		AT_CODEBERG, "FORGEJO_TOKEN", NULL, NULL, 0, { NULL }
	};
	static const ServerCase later = {
		"later", FJ,
		"remote: first\n" FORGEJO("ssh_host: berg"),
		"remote: second\n",
		NULL, NULL, NULL, NULL, 0, { NULL }
	};
	static const ServerRun again_run = { &again, OVERLAY_OPTION };
	static const ServerRun later_run = { &later, OVERLAY_OPTION };
	/* they have to last until the tests run */
	static FileRun runs[G_N_ELEMENTS(file_cases)][N_OVERLAY_WAYS];
	static const ServerRun hidden = { &file_default, OVERLAY_OPTION };
	guint i;
	guint way;

	for (i = 0; i < G_N_ELEMENTS(file_cases); i++) {
		for (way = 0; way < N_OVERLAY_WAYS; way++) {
			g_autofree gchar *path = NULL;

			runs[i][way].c = &file_cases[i];
			runs[i][way].way = (OverlayWay)way;
			path = g_strdup_printf("/cli/config-file/%s/%s",
				file_cases[i].name, overlay_ways[way]);
			g_test_add_vtable(path, sizeof(OverlayFixture),
				&runs[i][way], (GTestFixtureFunc)file_setup,
				(GTestFixtureFunc)test_file,
				(GTestFixtureFunc)file_teardown);
		}
	}
	g_test_add("/cli/config-file/again", OverlayFixture, &again_run,
		server_setup, test_file_again, overlay_teardown);
	g_test_add("/cli/config-file/parent", OverlayFixture, &again_run,
		server_setup, test_file_parent, overlay_teardown);
	g_test_add("/cli/config-file/latin1", OverlayFixture, &again_run,
		server_setup, test_file_latin1, overlay_teardown);
	g_test_add("/cli/config-file/again-later", OverlayFixture, &later_run,
		server_setup, test_file_again_later, overlay_teardown);
	g_test_add("/cli/config-file/default-hidden", OverlayFixture,
		&hidden, server_setup, test_file_default_hidden,
		overlay_teardown);
}

/* ── status takes the global options after the noun (VENTURE #993) ── */

typedef struct {
	const gchar *name;
	const gchar *args[6];
	gint status;
	gboolean asks;		/* whether the forge gets requests */
	const gchar *out;	/* a part of stdout, or NULL for none at all */
	const gchar *err;	/* a part of stderr, or NULL */
} StatusCase;

static const StatusCase status_cases[] = {
	{ "plain", { "status", NULL }, 1, TRUE, "Host:       git.fake.test",
	  "could not count the open pull requests: " },
	{ "dry-run", { "status", "--dry-run", NULL }, 0, FALSE,
	  "Open PRs:   (dry run)", "[dry-run] GET http://127.0.0.1:" },
	{ "dry-run-before", { "--dry-run", "status", NULL }, 0, FALSE,
	  "Open Issues: (dry run)", "[dry-run] GET http://127.0.0.1:" },
	{ "forge", { "status", "--dry-run", "--forge", "github", NULL }, 0,
	  FALSE, "Host:       github.com", "https://api.github.com/" },
	{ "repo", { "status", "-R", "other/thing", NULL }, 1, TRUE,
	  "(unable to retrieve recent commits)", NULL },
	{ "config", { "status", "--config", "/nonexistent/x.yaml", NULL }, 1,
	  FALSE, NULL, "error: --config: failed to load config" },
	{ "unknown-option", { "status", "--nope", NULL }, 1, FALSE, NULL,
	  "Unknown option --nope" },
	{ "argument", { "status", "extra", NULL }, 1, FALSE, NULL,
	  "unexpected argument 'extra'" }
};

static void
test_status(Fixture *fx, gconstpointer data)
{
	const StatusCase *c = data;

	run_gitctl_without_token(fx, c->args);
	g_assert_cmpint(fx->status, ==, c->status);
	if ((fx->requests->len > 0) != c->asks)
		g_error("requests:\n%s\n%s", fx->requests->str, fx->err);
	if (c->out == NULL)
		g_assert_cmpstr(fx->out, ==, "");
	else if (strstr(fx->out, c->out) == NULL)
		g_error("not in stdout: %s\n%s", c->out, fx->out);
	if (c->err != NULL && strstr(fx->err, c->err) == NULL)
		g_error("not in stderr: %s\n%s", c->err, fx->err);
}

static void
add_status_tests(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(status_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/status/", status_cases[i].name, NULL);
		g_test_add(path, Fixture, &status_cases[i],
			fixture_setup_forgejo, test_status, fixture_teardown);
	}
}

/* ── repo migrate --mass-migrate (VENTURE #950) ──────────────────────── */

/* what the test server has: three pages of an owner's repositories */
#define MASS_REPO(owner, name, is_private) \
	"{\"name\":\"" name "\",\"owner\":{\"login\":\"" owner "\"}," \
	"\"full_name\":\"" owner "/" name "\",\"private\":" is_private "}"

typedef struct {
	const gchar *name;
	const gchar *pages[4];		/* the list, page by page; then "[]" */
	const gchar *args[14];
	const gchar *requests;		/* "METHOD path?query body-part" */
	const gchar *err[4];
	const gchar *never;		/* not in the log or stderr, or NULL */
	gint status;
	const gchar *user;		/* GITCTL_USER */
	gboolean token;			/* FORGEJO_TOKEN is set */
} MassCase;

/*
 * mass_handle:
 *
 * Lists the pages of the case and "migrates": the answer has the owner,
 * name and visibility asked for.  A repository named "taken" exists.
 */
static void
mass_handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *raw_path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *fx = (Fixture *)user_data;
	const MassCase *c = (const MassCase *)fx->visibility;
	SoupMessageBody *sent;
	const gchar *method;
	const gchar *page_text;
	const gchar *given;
	g_autofree gchar *text = NULL;
	g_autofree gchar *body = NULL;
	guint status;
	guint page;
	guint i;

	method = soup_server_message_get_method(msg);
	sent = soup_server_message_get_request_body(msg);
	text = g_strndup(sent->data, sent->length);
	g_string_append_printf(fx->log, "%s %s %s\n", method, raw_path, text);
	status = SOUP_STATUS_OK;

	if (g_strcmp0(method, "GET") == 0) {
		page_text = query != NULL
			? (const gchar *)g_hash_table_lookup(query, "page")
			: NULL;
		page = page_text != NULL
			? (guint)g_ascii_strtoull(page_text, NULL, 10) : 1;
		given = soup_message_headers_get_one(
			soup_server_message_get_request_headers(msg),
			"Authorization");
		g_string_append_printf(fx->requests, "GET %s %u%s\n", raw_path,
			page, given != NULL && strstr(given, OPTION_TOKEN) != NULL
				? " " OPTION_TOKEN : "");
		if (g_str_has_suffix(raw_path, "/fj/user")) {
			/* the token is of the first name, if there are two */
			body = c->user != NULL && strchr(c->user, ',') != NULL
				? g_strdup_printf("{\"login\":\"%.*s\"}",
					(gint)strcspn(c->user, ","), c->user)
				: g_strdup("{}");
			soup_server_message_set_status(msg, SOUP_STATUS_OK,
				NULL);
			soup_server_message_set_response(msg,
				"application/json", SOUP_MEMORY_COPY, body,
				strlen(body));
			return;
		}
		body = g_strdup("[]");
		if (g_str_has_suffix(raw_path, "/groups/nogroup/projects"))
			status = SOUP_STATUS_NOT_FOUND;
		for (i = 0; i < 4 && c->pages[i] != NULL; i++) {
			/* "*" is a server that knows no pages */
			if (i + 1 == page || g_strcmp0(c->pages[1], "*") == 0) {
				g_free(body);
				body = g_strdup(c->pages[i]);
				break;
			}
		}
	} else if (g_str_has_suffix(raw_path, "/repos/migrate")) {
		given = soup_message_headers_get_one(
			soup_server_message_get_request_headers(msg),
			"Authorization");
		g_assert_true(given == NULL ||
			strstr(given, OPTION_TOKEN) == NULL);
		g_autoptr(JsonParser) parser = NULL;
		JsonObject *obj;
		const gchar *name;
		gboolean is_private;

		parser = json_parser_new();
		g_assert_true(json_parser_load_from_data(parser, text, -1,
			NULL));
		obj = json_node_get_object(json_parser_get_root(parser));
		name = json_object_get_string_member(obj, "repo_name");
		is_private = json_object_get_boolean_member(obj, "private");
		g_string_append_printf(fx->requests, "migrate %s %s/%s %s\n",
			json_object_get_string_member(obj, "clone_addr"),
			json_object_get_string_member(obj, "repo_owner"),
			name, is_private ? "private" : "public");
		if (g_strcmp0(name, "taken") == 0) {
			status = SOUP_STATUS_CONFLICT;
			body = g_strdup("{\"message\":\"exists\"}");
		} else {
			status = SOUP_STATUS_CREATED;
			body = g_strdup_printf("{\"full_name\":\"%s/%s\","
				"\"private\":%s}",
				json_object_get_string_member(obj,
					"repo_owner"), name,
				is_private ? "true" : "false");
		}
	} else {
		g_string_append_printf(fx->requests, "%s %s\n", method,
			raw_path);
		status = SOUP_STATUS_CREATED;
		body = g_strdup("{}");
	}

	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_COPY, body, strlen(body));
}

static void
mass_setup(Fixture *fx, gconstpointer data)
{
	const MassCase *c = (const MassCase *)data;
	static const gchar *env[] = { "FORGEJO_TOKEN=" SHARED, NULL };
	g_autoptr(GSList) uris = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *path = NULL;
	guint port;

	fixture_setup(fx, NULL);
	fx->visibility = c;
	soup_server_add_handler(fx->server, NULL, mass_handle, fx, NULL);
	uris = soup_server_get_uris(fx->server);
	port = (guint)g_uri_get_port((GUri *)uris->data);
	g_slist_free_full((GSList *)g_steal_pointer(&uris),
		(GDestroyNotify)g_uri_unref);
	yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts: [git.fake.test]\n"
		"    api_url: http://127.0.0.1:%u/fj\n"
		"  gitlab:\n"
		"    hosts: [lab.fake.test]\n"
		"    api_url: http://127.0.0.1:%u/gl\n", port, port);
	path = g_build_filename(fx->tmpdir, "xdg", "gitctl", "config.yaml",
		NULL);
	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
	if (c->token)
		fx->env = env;
}

static void
test_mass_case(Fixture *fx, gconstpointer data)
{
	const MassCase *c = (const MassCase *)data;
	guint i;

	if (c->user != NULL)
		g_setenv("GITCTL_USER", c->user, TRUE);
	run_gitctl_without_token(fx, c->args);
	g_unsetenv("GITCTL_USER");

	for (i = 0; i < G_N_ELEMENTS(c->err) && c->err[i] != NULL; i++) {
		if (strstr(fx->err, c->err[i]) == NULL)
			g_error("not in stderr: %s\n%s", c->err[i], fx->err);
	}
	g_assert_cmpstr(fx->requests->str, ==, c->requests);
	g_assert_cmpint(fx->status, ==, c->status);
	g_assert_null(strstr(fx->err, SHARED));
	if (c->never != NULL) {
		g_assert_null(strstr(fx->err, c->never));
		g_assert_null(strstr(fx->log->str, c->never));
	}
}

#define MASS(url, ...) { "repo", "migrate", url, "--to=forgejo", \
	"--mass-migrate", __VA_ARGS__ }
#define MASS_ACME "https://git.fake.test/acme"
#define USER_LIST(page) "GET /fj/users/acme/repos " page "\n"
#define COPY(name, vis) \
	"migrate " MASS_ACME "/" name ".git new/" name " " vis "\n"

static const MassCase mass_cases[] = {
	/* every page; what is not known to be public becomes private */
	{ "pages", { "[" MASS_REPO("acme", "one", "false") ","
	  MASS_REPO("acme", "two", "true") "]",
	  "[{\"name\":\"three\",\"owner\":{\"login\":\"acme\"}}]", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL),
	  USER_LIST("1") USER_LIST("2") USER_LIST("3")
	  COPY("one", "public") COPY("two", "private")
	  COPY("three", "private"),
	  { "note: migrated 3 of 3 repositories", NULL }, "auth_token", 0,
	  NULL, FALSE },
	{ "private", { "[" MASS_REPO("acme", "one", "false") "]", NULL },
	  MASS(MASS_ACME "/", "--owner=new", "--private", NULL),
	  USER_LIST("1") USER_LIST("2") COPY("one", "private"), { NULL },
	  NULL, 0, NULL, FALSE },
	/* one that fails does not stop the others */
	{ "one-fails", { "[" MASS_REPO("acme", "taken", "false") ","
	  MASS_REPO("acme", "two", "false") "]", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL),
	  USER_LIST("1") USER_LIST("2") COPY("taken", "public")
	  COPY("two", "public"),
	  { "note: 'new/taken' was not migrated", "note: migrated 1 of 2 "
	    "repositories", NULL }, NULL, 1, NULL, FALSE },
	/* a server that sends the same page again and again */
	{ "no-pages", { "[" MASS_REPO("acme", "one", "false") "]", "*" },
	  MASS(MASS_ACME, "--owner=new", NULL),
	  USER_LIST("1") USER_LIST("2") COPY("one", "public"),
	  { "note: migrated 1 of 1", NULL }, NULL, 0, NULL, FALSE },
	/* the token's own account has private ones, and those of others */
	{ "own", { "[" MASS_REPO("acme", "one", "true") ","
	  MASS_REPO("other", "foreign", "false") "]", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL),
	  "GET /fj/user 1\nGET /fj/user/repos 1\nGET /fj/user/repos 2\n"
	  COPY("one", "private"),
	  { "gets the token for git.fake.test, to read the source", NULL },
	  "foreign", 0, "acme", TRUE },
	/* GITCTL_USER is another account there */
	{ "own-is-not", { "[" MASS_REPO("other", "one", "true") "]", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL),
	  "GET /fj/user 1\nGET /fj/user/repos 1\nGET /fj/user/repos 2\n"
	  USER_LIST("1") USER_LIST("2"),
	  { "note: no repositories of acme found", NULL }, NULL, 0, "acme",
	  TRUE },
	/* one of several names in GITCTL_USER, and the token is another's */
	{ "own-of-two", { "[" MASS_REPO("acme", "one", "true") ","
	  MASS_REPO("acme", "two", "false") "]", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL),
	  "GET /fj/user 1\n" USER_LIST("1") USER_LIST("2")
	  COPY("one", "private") COPY("two", "public"),
	  { "note: migrated 2 of 2", NULL }, NULL, 0, "me,acme", TRUE },
	{ "own-second-name", { "[" MASS_REPO("acme", "one", "true") "]",
	  NULL }, MASS(MASS_ACME, "--owner=new", NULL),
	  "GET /fj/user 1\nGET /fj/user/repos 1\nGET /fj/user/repos 2\n"
	  COPY("one", "private"), { NULL }, NULL, 0, "Acme,me", TRUE },
	/* an account of GitLab is not a group (404), or is known to be ours */
	{ "gitlab-user", { "[{\"path\":\"tool\",\"namespace\":"
	  "{\"full_path\":\"nogroup\"},\"visibility\":\"public\"}]", NULL },
	  MASS("https://lab.fake.test/nogroup", "--owner=new", NULL),
	  "GET /gl/groups/nogroup/projects 1\n"
	  "GET /gl/users/nogroup/projects 1\nGET /gl/users/nogroup/projects 2\n"
	  "migrate https://lab.fake.test/nogroup/tool.git new/tool public\n",
	  { NULL }, NULL, 0, NULL, FALSE },
	/* not everybody can read these */
	{ "limited", { "[{\"name\":\"one\",\"private\":false,\"internal\":false,"
	  "\"owner\":{\"login\":\"acme\",\"visibility\":\"limited\"}}]", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL),
	  USER_LIST("1") USER_LIST("2") COPY("one", "private"), { NULL },
	  NULL, 0, NULL, FALSE },
	{ "gitlab-members", { "[{\"path\":\"tool\",\"namespace\":"
	  "{\"full_path\":\"acme\"},\"visibility\":\"public\","
	  "\"repository_access_level\":\"private\"}]", NULL },
	  MASS("https://lab.fake.test/acme", "--owner=new", NULL),
	  "GET /gl/users/acme/projects 1\nGET /gl/users/acme/projects 2\n"
	  "migrate https://lab.fake.test/acme/tool.git new/tool private\n",
	  { NULL }, NULL, 0, "acme", FALSE },
	/* a public source gets no token of the config, but one that is given */
	{ "include-public", { "[" MASS_REPO("acme", "one", "false") "]",
	  NULL }, MASS(MASS_ACME, "--owner=new", "--include=all", NULL),
	  USER_LIST("1") USER_LIST("2") COPY("one", "public"), { NULL },
	  "auth_token", 0, NULL, TRUE },
	{ "include-given-token", { "[" MASS_REPO("acme", "one", "false") "]",
	  NULL }, MASS(MASS_ACME, "--owner=new", "--include=all",
	  "--token=" OPTION_TOKEN, NULL),
	  "GET /fj/users/acme/repos 1 " OPTION_TOKEN "\n"
	  "GET /fj/users/acme/repos 2 " OPTION_TOKEN "\n"
	  COPY("one", "private"), { NULL }, NULL, 0, NULL, FALSE },
	{ "gitlab-own", { "[]", NULL },
	  MASS("https://lab.fake.test/acme", "--owner=new", NULL),
	  "GET /gl/users/acme/projects 1\n",
	  { "note: no repositories of acme found", NULL }, NULL, 0, "acme",
	  FALSE },
	/* --token is for the list too, and not for the destination */
	{ "given-token", { "[" MASS_REPO("acme", "one", "true") "]", NULL },
	  MASS(MASS_ACME, "--owner=new", "--token=" OPTION_TOKEN, NULL),
	  "GET /fj/user 1 " OPTION_TOKEN "\n"
	  "GET /fj/user/repos 1 " OPTION_TOKEN "\n"
	  "GET /fj/user/repos 2 " OPTION_TOKEN "\n" COPY("one", "private"),
	  { NULL }, NULL, 0, "acme", FALSE },
	{ "other-port", { NULL }, MASS("https://git.fake.test:8443/acme",
	  "--owner=new", NULL), "", { "cannot list the repositories on "
	  "git.fake.test: the URL has port 8443", NULL }, NULL, 1, NULL,
	  FALSE },
	{ "gitlab-group", { "[{\"path\":\"tool\",\"name\":\"A Tool\","
	  "\"namespace\":{\"full_path\":\"a/b\"},"
	  "\"visibility\":\"internal\"}]", NULL },
	  MASS("https://lab.fake.test/a/b", "--owner=new",
	  "--include=all", NULL),
	  "GET /gl/groups/a%2Fb/projects 1\nGET /gl/groups/a%2Fb/projects 2\n"
	  "migrate https://lab.fake.test/a/b/tool.git new/tool private\n",
	  { NULL }, NULL, 0, NULL, FALSE },
	{ "mirrors", { "[" MASS_REPO("acme", "one", "false") "]", NULL },
	  MASS(MASS_ACME, "--owner=new", "--mirror-back", NULL),
	  USER_LIST("1") USER_LIST("2") COPY("one", "public")
	  "POST /fj/repos/new/one/push_mirrors\n", { NULL }, NULL, 0, NULL,
	  FALSE },
	{ "dry-run", { NULL }, { "-n", "repo", "migrate", MASS_ACME,
	  "--to=forgejo", "--mass-migrate", "--owner=new", NULL }, "",
	  { "would migrate each repository of acme", NULL }, NULL, 0, NULL,
	  FALSE },

	/* nothing is migrated from a list that cannot be trusted */
	{ "bad-name", { "[" MASS_REPO("acme", "one", "false") ","
	  MASS_REPO("acme", "../x", "false") "]", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL), USER_LIST("1"),
	  { "without a usable owner and name", NULL }, NULL, 1, NULL, FALSE },
	{ "no-list", { "{\"message\":\"no\"}", NULL },
	  MASS(MASS_ACME, "--owner=new", NULL), USER_LIST("1"),
	  { "is not a list of repositories", NULL }, NULL, 1, NULL, FALSE },

	/* refused before any request */
	{ "repo-url", { NULL }, MASS(MASS_ACME "/one", "--owner=new", NULL),
	  "", { "expects the URL of a user or organization", NULL }, NULL, 1,
	  NULL, FALSE },
	{ "nested-owner", { NULL }, MASS("https://lab.fake.test/a/b", NULL),
	  "", { "has no nested groups like 'a/b'", NULL }, NULL, 1, NULL,
	  FALSE },
	{ "user-info", { NULL }, MASS("https://bob:pw-x@git.fake.test/acme",
	  NULL), "", { "give a token with --token", NULL }, "pw-x", 1, NULL,
	  FALSE },
	{ "name", { NULL }, MASS(MASS_ACME, "--name=x", NULL), "",
	  { "--name is for one repository", NULL }, NULL, 1, NULL, FALSE },
	{ "to-gitlab", { NULL }, { "repo", "migrate", MASS_ACME,
	  "--to=gitlab", "--mass-migrate", NULL }, "",
	  { "error: --mass-migrate needs a destination that copies", NULL },
	  NULL, 1, NULL, FALSE },
	{ "include-unknown", { NULL }, MASS(MASS_ACME, "--include=lfs,stars",
	  NULL), "", { "unknown --include item 'stars'", NULL }, NULL, 1,
	  NULL, FALSE },
	{ "both-directions", { NULL }, MASS(MASS_ACME, "--mirror",
	  "--mirror-back", NULL), "", { "both directions", NULL }, NULL, 1,
	  NULL, FALSE }
};

static void
add_mass_tests(void)
{
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(mass_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/mass-migrate/", mass_cases[i].name,
			NULL);
		g_test_add(path, Fixture, &mass_cases[i], mass_setup,
			test_mass_case, fixture_teardown);
	}
}

/* ── one table for the bug hunt of 2026-12 (VENTURE #1004 to #1012) ─── */

typedef struct {
	const gchar *name;
	const gchar *forge;		/* the forge that is configured */
	const gchar *args[20];
	const gchar *replies[9];	/* "METHOD path?query", where '*' is
					 * any text, then the answer */
	const gchar *log;		/* "METHOD path?query body", or NULL */
	gint         status;
	const gchar *out;		/* in stdout, or NULL */
	const gchar *err;		/* in stderr, or NULL */
	const gchar *setup;		/* a shell line, run in the checkout */
	const gchar *env[4];
	gint         signal;		/* sent to gitctl by a POST */
	gboolean     slow;		/* only with -m slow */
} HuntCase;

/*
 * hunt_handle:
 *
 * Answers as the case says, else with 200 and "{}".  An answer that
 * starts with "404 " and the like has that status.  "NEXT " says that
 * there is another page, and "TOTAL=2 " how long the whole list is.
 */
static void
hunt_handle(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *raw_path,
	GHashTable        *query,
	gpointer           user_data
){
	Fixture *fx = (Fixture *)user_data;
	const HuntCase *c = (const HuntCase *)fx->visibility;
	SoupMessageHeaders *headers;
	SoupMessageBody *sent;
	const gchar *uri_query;
	const gchar *path;
	const gchar *body;
	g_autofree gchar *asked = NULL;
	guint status;
	guint i;

	path = raw_path + strlen("/api/v1");
	uri_query = g_uri_get_query(soup_server_message_get_uri(msg));
	asked = g_strdup_printf("%s %s%s%s",
		soup_server_message_get_method(msg), path,
		uri_query != NULL ? "?" : "",
		uri_query != NULL ? uri_query : "");
	sent = soup_server_message_get_request_body(msg);
	g_string_append_printf(fx->requests, "%s%s%.*s\n", asked,
		sent->length > 0 ? " " : "", (gint)sent->length,
		sent->length > 0 ? sent->data : "");

	if (c->signal != 0 &&
	    g_strcmp0(soup_server_message_get_method(msg), "POST") == 0)
		/* at once, unlike g_subprocess_send_signal() */
		kill((pid_t)atoi(g_subprocess_get_identifier(fx->proc)),
		     c->signal);

	status = SOUP_STATUS_OK;
	body = "{}";
	for (i = 0; i + 1 < G_N_ELEMENTS(c->replies) &&
	     c->replies[i] != NULL; i += 2) {
		if (!g_pattern_match_simple(c->replies[i], asked))
			continue;
		body = c->replies[i + 1];
		if (g_ascii_isdigit(body[0]) && strlen(body) >= 4 &&
		    body[3] == ' ') {
			status = (guint)atoi(body);
			body += 4;
		}
		headers = soup_server_message_get_response_headers(msg);
		if (g_str_has_prefix(body, "NEXT ")) {
			soup_message_headers_append(headers, "Link",
				"<https://x.test/?page=9>; rel=\"next\", "
				"<https://x.test/?page=9>; rel=\"last\"");
			body += strlen("NEXT ");
		} else if (g_str_has_prefix(body, "STYLE ")) {
			/* a link that a proxy added, and a total */
			soup_message_headers_append(headers, "Link",
				"</a.css>; rel=preload; as=style");
			soup_message_headers_append(headers, "X-Total-Count",
				"2");
			body += strlen("STYLE ");
		} else if (g_str_has_prefix(body, "TOTAL=")) {
			g_autofree gchar *total = NULL;

			body += strlen("TOTAL=");
			total = g_strndup(body, strcspn(body, " "));
			soup_message_headers_append(headers, "X-Total-Count",
				total);
			body += strlen(total) + 1;
		}
		break;
	}
	soup_server_message_set_status(msg, status, NULL);
	soup_server_message_set_response(msg, "application/json",
		SOUP_MEMORY_COPY, body, strlen(body));
}

static void
hunt_setup(Fixture *fx, gconstpointer data)
{
	const HuntCase *c = (const HuntCase *)data;

	fixture_setup(fx, c->forge);
	fx->visibility = c;
	soup_server_add_handler(fx->server, NULL, hunt_handle, fx, NULL);
	run_git(fx->git_dir, "remote", "set-url", "origin",
		"https://git.fake.test/o/r.git");
}

static void
test_hunt(Fixture *fx, gconstpointer data)
{
	const HuntCase *c = (const HuntCase *)data;

	if (c->slow && !g_test_slow()) {
		g_test_skip("slow");
		return;
	}
	fx->signal = c->signal;
	if (c->setup != NULL) {
		g_autoptr(GSubprocess) sh = NULL;

		sh = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
			G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
			"sh", "-c", "cd \"$1\" && eval \"$2\"", "sh",
			fx->git_dir, c->setup, NULL);
		g_assert_true(g_subprocess_wait_check(sh, NULL, NULL));
	}
	if (c->env[0] != NULL)
		fx->env = c->env;
	run_gitctl_without_token(fx, c->args);

	if (g_strcmp0(fx->requests->str, c->log != NULL ? c->log : "") != 0)
		g_error("sent:\n%swanted:\n%s\nstderr: %s", fx->requests->str,
			c->log != NULL ? c->log : "", fx->err);
	if (c->out != NULL && strstr(fx->out, c->out) == NULL)
		g_error("not in stdout: %s\n%s", c->out, fx->out);
	if (c->err != NULL && strstr(fx->err, c->err) == NULL)
		g_error("not in stderr: %s\n%s", c->err, fx->err);
	if (fx->status != c->status)
		g_error("exit %d, not %d: %s", fx->status, c->status, fx->err);
}

#define FJ_ "forgejo"
#define GH_ "github"
#define GL_ "gitlab"
#define GT_ "gitea"
#define NO_REPLY { NULL }
#define MURL "https://other.test/a/b.git"
/* "origin" is gone and the checkout has another remote */
#define OTHER_REMOTE "git remote rename origin fork"

#define ONE_COMMIT "git -c user.name=t -c user.email=t@fake.test commit -q " \
	"--allow-empty -m mine"
#define ON_GITHUB "git remote set-url origin https://github.com/o/r.git"
#define STATUS_LOG "GET /repos/o/r/pulls?state=open&limit=50\n" \
	"GET /repos/o/r/issues?type=issues&state=open&limit=50\n"

#define LABELS_LOG "GET /repos/o/r/issues/5\n" \
	"GET /repos/o/r/labels?limit=50&page=1\n" \
	"PUT /repos/o/r/issues/5/labels {\"labels\":[1]}\n" \
	"GET /repos/o/r/issues/5\n"
#define MIRROR_SENT(name) \
	"POST /repos/o/r/push_mirrors {\"remote_address\":" \
	"\"https://git.fake.test/a/" name "\",\"remote_username\":\"a\"," \
	"\"interval\":\"8h0m0s\",\"sync_on_commit\":false}\n"

static const HuntCase hunt_cases[] = {
	/* #1004: what would reach another object or server is not sent */
	{ .name = "target/webhook-dots", FJ_, { "webhook", "delete", "--yes", "..",
	  NULL }, NO_REPLY, NULL, 1, NULL, "'..' is not a number or an id" },
	{ .name = "target/webhook-dots-dry", FJ_, { "-n", "webhook", "delete",
	  "..", NULL }, NO_REPLY, NULL, 1, NULL, "no request was sent" },
	{ .name = "target/mirror-dots", FJ_, { "mirror", "remove", "--yes", "..",
	  NULL }, NO_REPLY, NULL, 1, NULL, "'..' is not" },
	{ .name = "target/label-dot", GL_, { "label", "delete", "--yes", ".",
	  NULL }, NO_REPLY, NULL, 1, NULL, "'.' is not" },
	{ .name = "target/key-dots", GH_, { "key", "remove", "--yes", "..", NULL },
	  NO_REPLY, NULL, 1, NULL, "'..' is not" },
	{ .name = "target/release-empty", FJ_, { "release", "delete", "--yes", "",
	  NULL }, NO_REPLY, NULL, 1, NULL, "'' is not" },
	{ .name = "target/three-dots", FJ_, { "webhook", "delete", "--yes", "...",
	  NULL }, NO_REPLY, "DELETE /repos/o/r/hooks/...\n", 0 },
	{ .name = "target/remote-typo", FJ_, { "-r", "orgin", "-R", "me/app", "repo",
	  "delete", "me/app", "--yes", NULL }, NO_REPLY, NULL, 1, NULL,
	  "has no remote 'orgin' (remotes: origin)" },
	{ .name = "target/no-origin", FJ_, { "issue", "close", "5", NULL },
	  NO_REPLY, NULL, 1, NULL, "has no remote 'origin' (remotes: fork)",
	  OTHER_REMOTE },
	{ .name = "target/no-origin-forced", FJ_, { "-f", "forgejo", "-R", "a/b",
	  "issue", "close", "5", NULL }, NO_REPLY,
	  "GET /repos/a/b/issues/5\n"
	  "PATCH /repos/a/b/issues/5 {\"state\":\"closed\"}\n", 0, NULL,
	  NULL, OTHER_REMOTE },
	{ .name = "target/remote-env-empty", FJ_, { "issue", "close", "5", NULL },
	  NO_REPLY, "GET /repos/o/r/issues/5\n"
	  "PATCH /repos/o/r/issues/5 {\"state\":\"closed\"}\n", 0,
	  NULL, NULL, NULL, { "GITCTL_REMOTE=", NULL } },
	{ .name = "target/not-owned", FJ_, { "repo", "create", "new", NULL },
	  NO_REPLY, NULL, 1, NULL, "git cannot read this repository", NULL,
	  { "GIT_TEST_ASSUME_DIFFERENT_OWNER=1", NULL } },
	{ .name = "target/new-checkout", FJ_, { "-f", "forgejo", "pr", "list",
	  NULL }, NO_REPLY, NULL, 1, NULL, "no repository given",
	  "git remote remove origin" },
	{ .name = "target/close-two", FJ_, { "pr", "close", "7", "8", NULL },
	  NO_REPLY, NULL, 1, NULL,
	  "only one number may be given, but found extra argument '8'" },
	{ .name = "target/list-extra", FJ_, { "pr", "list", "x", NULL }, NO_REPLY,
	  NULL, 1, NULL, "unexpected argument 'x'" },
	{ .name = "target/dash-tag", GL_, { "release", "delete", "--yes", "--",
	  "-v1", NULL }, NO_REPLY, "DELETE /projects/o%2Fr/releases/-v1\n",
	  0 },
	{ .name = "target/api-extra", FJ_, { "api", "POST", "/x", "{}", NULL },
	  NO_REPLY, NULL, 1, NULL, "extra argument '{}'" },
	{ .name = "target/api-hash", FJ_, { "api", "DELETE", "/heads/feat#1", NULL },
	  NO_REPLY, NULL, 1, NULL, "write it as %23" },
	{ .name = "target/api-number", FJ_, { "api", "PATCH", "/issues/{number}",
	  NULL }, NO_REPLY, NULL, 1, NULL, "no value for {number}" },
	{ .name = "target/api-no-repo", FJ_, { "-f", "forgejo", "api", "PUT",
	  "/repos/{owner}/{repo}/x", NULL }, NO_REPLY, NULL, 1, NULL,
	  "asks for a repository", "git remote remove origin" },
	/* #1005: nothing is changed for a mirror that cannot be */
	{ .name = "mirror/pull", FJ_, { "mirror", "add", "--url", MURL,
	  "--direction", "pull", NULL }, NO_REPLY, NULL, 1, NULL,
	  "--direction 'pull' is not possible" },
	{ .name = "mirror/github", GH_, { "mirror", "add", "--url", MURL,
	  "--private", NULL }, NO_REPLY, NULL, 1, NULL,
	  "push mirrors not supported on github" },
	{ .name = "mirror/no-source", FJ_, { "-f", "forgejo", "mirror", "add",
	  "--url", MURL, NULL }, NO_REPLY, NULL, 1, NULL,
	  "no repository given to mirror from",
	  "git remote remove origin" },
	{ .name = "mirror/branches-empty", FJ_, { "mirror", "add", "--url", MURL,
	  "--branches", " , ", NULL }, NO_REPLY, NULL, 1, NULL,
	  "--branches names no branch" },
	{ .name = "mirror/gitlab-login", GL_, { "mirror", "add", "--url",
	  "https://old:pw@other.test/a/b.git", "--no-create-repo",
	  "--token", "t/k@1", "--username", "me", NULL }, NO_REPLY,
	  "POST /projects/o%2Fr/remote_mirrors {\"url\":"
	  "\"https://me:t%2Fk%401@other.test/a/b.git\",\"enabled\":true}\n",
	  0 },
	{ .name = "mirror/gitlab-owner", GL_, { "mirror", "add", "--url", MURL,
	  "--no-create-repo", "--token", "tk", "--interval", "1h", NULL },
	  NO_REPLY, "POST /projects/o%2Fr/remote_mirrors {\"url\":"
	  "\"https://a:tk@other.test/a/b.git\",\"enabled\":true}\n", 0,
	  NULL, "--interval will be ignored" },
	{ .name = "mirror/gitlab-ssh", GL_, { "mirror", "add", "--url",
	  "ssh://git@other.test/a/b.git", "--no-create-repo", "--token", "tk",
	  NULL }, NO_REPLY, "POST /projects/o%2Fr/remote_mirrors {\"url\":"
	  "\"ssh://git@other.test/a/b.git\",\"enabled\":true}\n", 0 },
	{ .name = "mirror/sync-one", FJ_, { "mirror", "sync", "7", NULL },
	  NO_REPLY, NULL, 1, NULL, "leave the id out" },
	{ .name = "mirror/sync-all", GT_, { "mirror", "sync", NULL }, NO_REPLY,
	  "POST /repos/o/r/push_mirrors-sync\n", 0 },
	{ .name = "mirror/sync-gitlab", GL_, { "mirror", "sync", NULL }, NO_REPLY,
	  NULL, 1, NULL, "GitLab syncs one mirror at a time" },
	{ .name = "mirror/sync-gitlab-one", GL_, { "mirror", "sync", "7", NULL },
	  NO_REPLY, "POST /projects/o%2Fr/remote_mirrors/7/sync\n", 0 },
	{ .name = "create/github-mirror", GH_, { "repo", "create", "r",
	  "--mirror-to", MURL, NULL }, NO_REPLY, NULL, 1, NULL,
	  "push mirrors not supported on github" },
	{ .name = "create/migrate-github-mirror", GH_, { "repo", "migrate", MURL,
	  "--to", "github", "--mirror-back", NULL }, NO_REPLY, NULL, 1, NULL,
	  "push mirrors not supported on github" },
	{ .name = "create/gitea-branches", GT_, { "-n", "repo", "create", "r",
	  "--mirror-to", MURL, "--mirror-branches", "main", NULL }, NO_REPLY,
	  NULL, 1, NULL, "--mirror-branches will be ignored" },
	{ .name = "create/branch-refused", FJ_, { "repo", "create", "r",
	  "--default-branch", "trunk", NULL },
	  { "POST *", "201 {\"full_name\":\"o/r\"}", "PATCH *",
	    "422 {\"message\":\"no such branch\"}" },
	  "POST /user/repos {\"name\":\"r\"}\n"
	  "PATCH /repos/o/r {\"default_branch\":\"trunk\"}\n", 1, NULL,
	  "default branch was not set to 'trunk'" },
	{ .name = "create/gitlab-path", GL_, { "repo", "create", "my.site", NULL },
	  { "POST *", "201 {\"path_with_namespace\":\"o/my.site\"}" },
	  "POST /projects {\"name\":\"my.site\",\"path\":\"my.site\"}\n", 0 },
	{ .name = "create/gitlab-name", GL_, { "repo", "create", "My Site", NULL },
	  { "POST *", "201 {\"path_with_namespace\":\"o/my-site\"}" },
	  "POST /projects {\"name\":\"My Site\"}\n", 0 },
	/* #1006: a verb does what it says, or nothing */
	{ .name = "verb/read-one-fj", FJ_, { "notification", "read", "7", NULL },
	  NO_REPLY,
	  "PATCH /notifications/threads/7\n", 0 },
	{ .name = "verb/read-one-gt", GT_, { "notification", "read", "7", NULL },
	  NO_REPLY,
	  "PATCH /notifications/threads/7\n", 0 },
	{ .name = "verb/read-one-gh", GH_, { "notification", "read", "7", NULL },
	  NO_REPLY,
	  "PATCH /notifications/threads/7\n", 0 },
	{ .name = "verb/read-one-gl", GL_, { "notification", "read", "7", NULL },
	  NO_REPLY,
	  "POST /todos/7/mark_as_done\n", 0 },
	{ .name = "verb/read-all", FJ_, { "notification", "read", NULL },
	  NO_REPLY,
	  "PUT /notifications {}\n", 0 },
	{ .name = "verb/release-delete", FJ_, { "release", "delete", "2024", "--yes", NULL },
	  NO_REPLY,
	  "DELETE /repos/o/r/releases/tags/2024\n", 0 },
	{ .name = "verb/release-delete-gh", GH_, { "release", "delete", "2024", "--yes", NULL },
	  { "GET *", "{\"id\":55,\"tag_name\":\"2024\"}" },
	  "GET /repos/o/r/releases/tags/2024\n"
	  "DELETE /repos/o/r/releases/55\n", 0 },
	{ .name = "verb/release-delete-gh-other", GH_, { "release", "delete", "2024", "--yes", NULL },
	  { "GET *", "{\"id\":55,\"tag_name\":\"x\"}" },
	  "GET /repos/o/r/releases/tags/2024\n", 1, NULL, "nothing was deleted" },
	{ .name = "verb/release-delete-gh-none", GH_, { "release", "delete", "2024", "--yes", NULL },
	  { "GET *", "404 {}" },
	  "GET /repos/o/r/releases/tags/2024\n", 1, NULL, "could not look up the release" },
	{ .name = "verb/release-delete-gh-dry", GH_, { "-n", "release", "delete", "v1", NULL },
	  NO_REPLY,
	  NULL, 0, NULL, "/releases/RELEASE_ID" },
	{ .name = "verb/label-delete", FJ_, { "label", "delete", "7", "--yes", NULL },
	  { "GET *", "[{\"id\":7,\"name\":\"bug\"},{\"id\":9,\"name\":\"7\"}]" },
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "DELETE /repos/o/r/labels/9\n", 0 },
	{ .name = "verb/label-delete-none", GT_, { "label", "delete", "x", "--yes", NULL },
	  { "GET *page=1", "[{\"id\":7,\"name\":\"bug\"},{\"id\":9,\"name\":\"7\"}]", "GET *", "[]" },
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "GET /repos/o/r/labels?limit=50&page=2\n", 1, NULL, "there is no label 'x'" },
	{ .name = "verb/label-delete-gh", GH_, { "label", "delete", "7", "--yes", NULL },
	  NO_REPLY,
	  "DELETE /repos/o/r/labels/7\n", 0 },
	{ .name = "verb/label-color-fj", FJ_, { "label", "create", "-n", "x", "-c", "ff0000", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/labels {\"name\":\"x\",\"color\":\"#ff0000\"}\n", 0 },
	{ .name = "verb/label-color-gl", GL_, { "label", "create", "-n", "x", "-c", "ff0000", NULL },
	  NO_REPLY,
	  "POST /projects/o%2Fr/labels {\"name\":\"x\",\"color\":\"#ff0000\"}\n", 0 },
	{ .name = "verb/label-color-gh", GH_, { "label", "create", "-n", "x", "-c", "#ff0000", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/labels {\"name\":\"x\",\"color\":\"ff0000\"}\n", 0 },
	{ .name = "verb/label-no-color", GT_, { "label", "create", "-n", "x", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/labels {\"name\":\"x\",\"color\":\"#ededed\"}\n", 0 },
	{ .name = "verb/merge-fj", FJ_, { "pr", "merge", "5", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/pulls/5/merge {\"Do\":\"merge\"}\n", 0 },
	{ .name = "verb/merge-gt", GT_, { "pr", "merge", "5", "-m", "squash", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/pulls/5/merge {\"do\":\"squash\"}\n", 0 },
	{ .name = "verb/merge-gl", GL_, { "pr", "merge", "5", "-m", "squash", NULL },
	  NO_REPLY,
	  "PUT /projects/o%2Fr/merge_requests/5/merge {\"squash\":true}\n", 0 },
	{ .name = "verb/merge-gl-rebase", GL_, { "pr", "merge", "5", "-m", "rebase", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "unknown merge method 'rebase' (valid on GitLab: merge, squash)" },
	{ .name = "verb/merge-typo", GH_, { "pr", "merge", "5", "-m", "sqash", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "nothing was merged" },
	{ .name = "verb/approve", FJ_, { "pr", "review", "5", "--approve", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/pulls/5/reviews {\"event\":\"APPROVED\"}\n", 0 },
	{ .name = "verb/approve-gh", GH_, { "pr", "review", "5", "--approve", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/pulls/5/reviews {\"event\":\"APPROVE\"}\n", 0 },
	{ .name = "verb/approve-both", GH_, { "pr", "review", "5", "--approve", "--request-changes", "-b", "x", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "exclude each other" },
	{ .name = "verb/diff-gl", GL_, { "pr", "diff", "5", NULL },
	  { "GET *", "diff --git a b" },
	  "GET /projects/o%2Fr/merge_requests/5/raw_diffs\n", 0 },
	{ .name = "verb/comment-empty", FJ_, { "pr", "comment", "5", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "--body is required" },
	{ .name = "verb/release-no-tag", FJ_, { "release", "create", "-t", "x", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "release tag required" },
	/* #1008: every option of create and edit arrives */
	{ .name = "edit/issue-create-fj", FJ_, { "issue", "create", "-t", "T", "-a", "me,you", "-l", "bug, 7", NULL },
	  { "GET *", "[{\"id\":7,\"name\":\"bug\"},{\"id\":9,\"name\":\"7\"}]" },
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "POST /repos/o/r/issues {\"title\":\"T\",\"assignees\":[\"me\",\"you\"],\"labels\":[7,9]}\n", 0 },
	{ .name = "edit/issue-org-label", FJ_, { "issue", "create", "-t", "T", "-l", "org", NULL },
	  { "GET /repos/*", "[]", "GET /orgs/*", "[{\"id\":3,\"name\":\"org\"}]" },
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "GET /orgs/o/labels?limit=50&page=1\n"
	  "POST /repos/o/r/issues {\"title\":\"T\",\"labels\":[3]}\n", 0 },
	{ .name = "edit/issue-create-gh", GH_, { "issue", "create", "-t", "T", "-a", "me", "-l", "a,b", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"a\"},{\"id\":2,\"name\":\"b\"}]" },
	  "GET /repos/o/r/labels?per_page=50&page=1\n"
	  "POST /repos/o/r/issues {\"title\":\"T\",\"assignees\":[\"me\"],\"labels\":[\"a\",\"b\"]}\n", 0 },
	{ .name = "edit/issue-create-gl", GL_, { "issue", "create", "-t", "T", "-a", "me", "-l", "a,b", NULL },
	  { "*labels*", "[{\"id\":1,\"name\":\"a\"},{\"id\":2,\"name\":\"b\"}]",
	    "GET *", "[{\"id\":4}]" },
	  "GET /projects/o%2Fr/labels?per_page=50&page=1\n"
	  "GET /users?username=me\n"
	  "POST /projects/o%2Fr/issues {\"title\":\"T\",\"labels\":\"a,b\",\"assignee_ids\":[4]}\n", 0 },
	{ .name = "edit/no-user", GL_, { "issue", "create", "-t", "T", "-a", "me", NULL },
	  { "GET *", "[]" },
	  "GET /users?username=me\n", 1, NULL, "there is no user 'me'" },
	{ .name = "edit/issue-labels", FJ_, { "issue", "edit", "5", "-l", "bug", NULL },
	  { "GET *", "[{\"id\":7,\"name\":\"bug\"},{\"id\":9,\"name\":\"7\"}]" },
	  "GET /repos/o/r/issues/5\n"
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "PUT /repos/o/r/issues/5/labels {\"labels\":[7]}\n", 0 },
	{ .name = "edit/issue-labels-title", GT_, { "issue", "edit", "5", "-l", "bug", "-t", "T", NULL },
	  { "GET *", "[{\"id\":7,\"name\":\"bug\"},{\"id\":9,\"name\":\"7\"}]" },
	  "GET /repos/o/r/issues/5\n"
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "PATCH /repos/o/r/issues/5 {\"title\":\"T\"}\n"
	  "PUT /repos/o/r/issues/5/labels {\"labels\":[7]}\n", 0 },
	{ .name = "edit/issue-labels-fail", GT_, { "issue", "edit", "5", "-l", "bug", "-t", "T", NULL },
	  { "GET *", "[{\"id\":7,\"name\":\"bug\"},{\"id\":9,\"name\":\"7\"}]", "PUT *", "403 {}" },
	  "GET /repos/o/r/issues/5\n"
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "PATCH /repos/o/r/issues/5 {\"title\":\"T\"}\n"
	  "PUT /repos/o/r/issues/5/labels {\"labels\":[7]}\n", 1, NULL, "but not its labels" },
	{ .name = "edit/pr-fj", FJ_, { "pr", "edit", "5", "-l", "bug", "-a", "me", NULL },
	  { "GET *", "[{\"id\":7,\"name\":\"bug\"},{\"id\":9,\"name\":\"7\"}]" },
	  "GET /repos/o/r/labels?limit=50&page=1\n"
	  "PATCH /repos/o/r/pulls/5 {\"assignees\":[\"me\"],\"labels\":[7]}\n", 0 },
	{ .name = "edit/pr-gh", GH_, { "pr", "edit", "5", "-l", "bug", NULL },
	  { "*labels*", "[{\"id\":1,\"name\":\"Bug\"}]" },
	  "GET /repos/o/r/pulls/5\n"
	  "GET /repos/o/r/labels?per_page=50&page=1\n"
	  "PATCH /repos/o/r/issues/5 {\"labels\":[\"bug\"]}\n", 0 },
	{ .name = "edit/pr-gh-title", GH_, { "pr", "edit", "5", "-t", "T", NULL },
	  NO_REPLY,
	  "PATCH /repos/o/r/pulls/5 {\"title\":\"T\"}\n", 0 },
	{ .name = "edit/pr-gl-none", GL_, { "pr", "edit", "5", "-a", "", NULL },
	  NO_REPLY,
	  "PUT /projects/o%2Fr/merge_requests/5 {\"assignee_ids\":[]}\n", 0 },
	{ .name = "edit/nothing", FJ_, { "pr", "edit", "5", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "nothing to change was given" },
	{ .name = "edit/pr-create", FJ_, { "pr", "create", "-t", "T", "-d", NULL },
	  { "GET *", "{\"default_branch\":\"main\"}" },
	  "GET /repos/o/r\n"
	  "POST /repos/o/r/pulls {\"title\":\"WIP: T\",\"head\":\"feat/x\",\"base\":\"main\"}\n", 0, NULL, NULL, "git symbolic-ref HEAD refs/heads/feat/x" },
	{ .name = "edit/pr-create-gl", GL_, { "pr", "create", "-t", "T", "-d", "-H", "f", "-B", "m", NULL },
	  NO_REPLY,
	  "POST /projects/o%2Fr/merge_requests {\"title\":\"Draft: T\",\"source_branch\":\"f\",\"target_branch\":\"m\"}\n", 0 },
	{ .name = "edit/pr-create-gh", GH_, { "pr", "create", "-t", "T", "-d", "-H", "f", "-B", "m", NULL },
	  NO_REPLY,
	  "POST /repos/o/r/pulls {\"title\":\"T\",\"head\":\"f\",\"base\":\"m\",\"draft\":true}\n", 0 },
	{ .name = "edit/pr-create-other", FJ_, { "-R", "a/b", "pr", "create", "-t", "T", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "name it with --head" },
	{ .name = "edit/pr-create-no-title", FJ_, { "pr", "create", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "--title is required" },
	/* #1007: lists are filtered, sorted and complete */
	{ .name = "list/pr-open-gl", GL_, { "pr", "list", NULL },
	  { "GET *", "[]" },
	  "GET /projects/o%2Fr/merge_requests?state=opened&per_page=30\n", 0, NULL, NULL },
	{ .name = "list/issue-opened-gl", GL_, { "issue", "list", "-s", "opened", "-a", "u", "-A", "v", "-L", "a,b", NULL },
	  { "GET *", "[]" },
	  "GET /projects/o%2Fr/issues?state=opened&author_username=u&assignee_username=v&labels=a%2Cb&per_page=30\n", 0, NULL, NULL },
	{ .name = "list/pr-merged-gl", GL_, { "pr", "list", "-s", "merged", NULL },
	  { "GET *", "[]" },
	  "GET /projects/o%2Fr/merge_requests?state=merged&per_page=100\n", 0, NULL, NULL },
	{ .name = "list/pr-merged-gh", GH_, { "-o", "csv", "pr", "list", "-s", "merged", NULL },
	  { "GET *", "[{\"number\":1,\"title\":\"t1\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null},{\"number\":2,\"title\":\"t2\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":\"2026-01-01T00:00:00Z\"}]" },
	  "GET /repos/o/r/pulls?state=closed&per_page=100\n", 0, "STATE,AUTHOR\n#2,", NULL },
	{ .name = "list/pr-merged-fj", FJ_, { "-o", "csv", "pr", "list", "-s", "merged", NULL },
	  { "GET *", "[{\"number\":1,\"title\":\"t1\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null},{\"number\":2,\"title\":\"t2\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":\"2026-01-01T00:00:00Z\"}]" },
	  "GET /repos/o/r/pulls?state=closed&limit=50\n", 0, "STATE,AUTHOR\n#2,", NULL },
	{ .name = "list/pr-state-typo", FJ_, { "pr", "list", "-s", "mreged", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "--state 'mreged' is not known here; it is one of: open, closed, merged, all" },
	{ .name = "list/issue-merged", GH_, { "issue", "list", "-s", "merged", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "one of: open, closed, all" },
	{ .name = "list/limit-zero", FJ_, { "pr", "list", "-l", "0", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "--limit must be 1 or more" },
	{ .name = "list/pr-filters-gh", GH_, { "-o", "csv", "pr", "list", "-a", "u", "-L", "a, b", "-A", "me", NULL },
	  { "GET *", "[{\"number\":1,\"title\":\"t1\",\"state\":\"open\",\"user\":{\"login\":\"other\"},\"labels\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":2,\"title\":\"t2\",\"state\":\"open\",\"user\":{\"login\":\"U\"},\"labels\":[{\"name\":\"a\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":3,\"title\":\"t3\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[{\"name\":\"b\"},{\"name\":\"a\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":4,\"title\":\"t4\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"assignees\":[],\"merged_at\":null}]" },
	  "GET /repos/o/r/pulls?state=open&per_page=100\n", 0, "AUTHOR\n#3,t3,open,u\n", NULL },
	{ .name = "list/pr-filters-gt", GT_, { "-o", "csv", "pr", "list", "-a", "u", "-L", "a, b", "-A", "me", NULL },
	  { "GET *", "[{\"number\":1,\"title\":\"t1\",\"state\":\"open\",\"user\":{\"login\":\"other\"},\"labels\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":2,\"title\":\"t2\",\"state\":\"open\",\"user\":{\"login\":\"U\"},\"labels\":[{\"name\":\"a\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":3,\"title\":\"t3\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[{\"name\":\"b\"},{\"name\":\"a\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":4,\"title\":\"t4\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"assignees\":[],\"merged_at\":null}]" },
	  "GET /repos/o/r/pulls?state=open&poster=u&limit=50\n", 0, "AUTHOR\n#3,t3,open,u\n", NULL },
	{ .name = "list/issue-filters-gh", GH_, { "issue", "list", "-a", "u", "-A", "none", "-L", "a", NULL },
	  { "GET *", "[]" },
	  "GET /repos/o/r/issues?state=open&creator=u&assignee=none&labels=a&per_page=100\n", 0, NULL, NULL },
	{ .name = "list/issue-filters-fj", FJ_, { "-o", "csv", "issue", "list", "-a", "u", "-L", "a,b", "-A", "me", NULL },
	  { "GET *", "[{\"number\":1,\"title\":\"t1\",\"state\":\"open\",\"user\":{\"login\":\"other\"},\"labels\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":2,\"title\":\"t2\",\"state\":\"open\",\"user\":{\"login\":\"U\"},\"labels\":[{\"name\":\"a\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":3,\"title\":\"t3\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[{\"name\":\"b\"},{\"name\":\"a\"}],\"assignees\":[{\"login\":\"me\"}],\"merged_at\":null},{\"number\":4,\"title\":\"t4\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"assignees\":[],\"merged_at\":null}]" },
	  "GET /repos/o/r/issues?type=issues&state=open&created_by=u&assigned_by=me&labels=a%2Cb&limit=50\n", 0, "AUTHOR\n#3,t3,open,u\n", NULL },
	{ .name = "list/pages-link", GH_, { "-o", "csv", "pr", "list", "-l", "101", NULL },
	  { "*page=2", "[{\"number\":7,\"title\":\"t7\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null}]",
	    "GET *", "NEXT [{\"number\":6,\"title\":\"t6\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null}]" },
	  "GET /repos/o/r/pulls?state=open&per_page=100\n"
	  "GET /repos/o/r/pulls?state=open&per_page=100&page=2\n", 0, "#6,t6,open,u\n#7,t7,open,u\n", NULL },
	{ .name = "list/pages-total", FJ_, { "-o", "csv", "label", "list", NULL },
	  { "*page=2", "TOTAL=2 [{\"id\":2,\"name\":\"b\"}]",
	    "GET *", "TOTAL=2 [{\"id\":1,\"name\":\"a\"}]" },
	  "GET /repos/o/r/labels?limit=50\n"
	  "GET /repos/o/r/labels?limit=50&page=2\n", 0, "\na,,\nb,", NULL },
	{ .name = "list/pages-cut", GH_, { "-o", "csv", "issue", "list", "-l", "1", NULL },
	  { "GET *", "NEXT [{\"number\":1,\"title\":\"t1\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null,\"pull_request\":{}},{\"number\":2,\"title\":\"t2\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null},{\"number\":3,\"title\":\"t3\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null}]" },
	  "GET /repos/o/r/issues?state=open&per_page=100\n", 0, "AUTHOR\n#2,t2,open,u\n", NULL },
	{ .name = "list/pages-fail", GH_, { "pr", "list", "-l", "200", NULL },
	  { "*page=2", "500 {\"message\":\"broken\"}",
	    "GET *", "NEXT [{\"number\":6,\"title\":\"t6\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null}]" },
	  "GET /repos/o/r/pulls?state=open&per_page=100\n"
	  "GET /repos/o/r/pulls?state=open&per_page=100&page=2\n", 1, "", "broken" },
	{ .name = "list/pages-sizes", GL_, { "webhook", "list", NULL },
	  { "GET *", "[]" },
	  "GET /projects/o%2Fr/hooks?per_page=100\n", 0, NULL, NULL },
	{ .name = "list/not-a-list", FJ_, { "pr", "list", NULL },
	  { "GET *", "<html>Sign in</html>" },
	  "GET /repos/o/r/pulls?state=open&limit=30\n", 1, NULL, "the answer is not a list" },
	{ .name = "list/not-a-list-object", GH_, { "issue", "list", NULL },
	  { "GET *", "{\"message\":\"hi\"}" },
	  "GET /repos/o/r/issues?state=open&per_page=100\n", 1, NULL, "the answer is not a list" },
	{ .name = "list/null", GT_, { "webhook", "list", NULL },
	  { "GET *", "null" },
	  "GET /repos/o/r/hooks?limit=50\n", 0, NULL, NULL },
	{ .name = "list/status-counts", GH_, { "-o", "json", "status", NULL },
	  { "*page=2", "[{\"number\":2,\"title\":\"t2\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null},{\"number\":3,\"title\":\"t3\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null}]",
	    "*pulls*", "NEXT [{\"number\":1,\"title\":\"t1\",\"state\":\"open\",\"user\":{\"login\":\"u\"},\"labels\":[],\"assignees\":[],\"merged_at\":null}]",
	    "GET *", "[]" },
	  "GET /repos/o/r/pulls?state=open&per_page=100\n"
	  "GET /repos/o/r/pulls?state=open&per_page=100&page=2\n"
	  "GET /repos/o/r/issues?state=open&per_page=100\n", 0, "\"open_prs\" : 3", NULL },
	{ .name = "list/status-sign-in", FJ_, { "-o", "json", "status", NULL },
	  { "GET *", "<html>" },
	  "GET /repos/o/r/pulls?state=open&limit=50\n"
	  "GET /repos/o/r/issues?type=issues&state=open&limit=50\n", 1, "\"open_prs\" : null",
	  "could not count the open issues" },
	{ .name = "list/ci-running-gh", GH_, { "ci", "list", "-s", "running", NULL },
	  { "GET *", "{\"total_count\":0,\"workflow_runs\":[]}" },
	  "GET /repos/o/r/actions/runs?status=in_progress&per_page=20\n", 0, NULL, NULL },
	{ .name = "list/ci-failed-fj", FJ_, { "ci", "list", "-s", "failed", NULL },
	  { "GET *", "{\"total_count\":0,\"workflow_runs\":[]}" },
	  "GET /repos/o/r/actions/runs?status=failure&limit=20\n", 0, NULL, NULL },
	{ .name = "list/ci-running-gt", GT_, { "ci", "list", "-s", "running", NULL },
	  { "GET *", "{\"total_count\":0,\"workflow_runs\":[]}" },
	  "GET /repos/o/r/actions/runs?status=in_progress&limit=20\n", 0, NULL, NULL },
	{ .name = "list/ci-failure-gl", GL_, { "ci", "list", "-s", "failure", NULL },
	  { "GET *", "[]" },
	  "GET /projects/o%2Fr/pipelines?status=failed&per_page=20\n", 0, NULL, NULL },
	{ .name = "list/ci-all", GH_, { "ci", "list", "-s", "all", NULL },
	  { "GET *", "{\"total_count\":0,\"workflow_runs\":[]}" },
	  "GET /repos/o/r/actions/runs?per_page=20\n", 0, NULL, NULL },
	{ .name = "list/repo-own-gl", GL_, { "repo", "list", NULL },
	  { "GET *", "[]" },
	  "GET /projects?membership=true&per_page=30\n", 0, NULL, NULL },
	{ .name = "list/repo-filters-gl", GL_, { "repo", "list", "--visibility", "private", "--topic", "x", "-L", "C", "-s", "stars", NULL },
	  { "GET *", "[]" },
	  "GET /projects?membership=true&visibility=private&topic=x&with_programming_language=C&order_by=star_count&sort=desc&per_page=100\n", 0, NULL, NULL },
	{ .name = "list/repo-language-group", GL_, { "repo", "list", "grp", "-L", "C", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "GitLab can filter by --language only" },
	{ .name = "list/repo-visibility-fj", FJ_, { "-o", "csv", "repo", "list", "--visibility", "public", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"b\",\"full_name\":\"me/b\",\"private\":true,\"language\":\"C\",\"topics\":[\"x\"],\"stars_count\":1,\"created_at\":\"2026-01-02T00:00:00+05:00\"},{\"id\":1,\"name\":\"A\",\"full_name\":\"me/A\",\"private\":false,\"language\":\"c\",\"topics\":[\"X\"],\"stars_count\":5,\"created_at\":\"2026-01-01T22:00:00Z\"},{\"id\":1,\"name\":\"c\",\"full_name\":\"me/c\",\"private\":false,\"internal\":true,\"language\":null,\"topics\":[],\"stars_count\":9,\"created_at\":\"2025-01-01T00:00:00Z\"}]" },
	  "GET /user/repos?limit=50\n", 0, "VISIBILITY\nA,", NULL },
	{ .name = "list/repo-internal-fj", FJ_, { "-o", "csv", "repo", "list", "--visibility", "internal", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"b\",\"full_name\":\"me/b\",\"private\":true,\"language\":\"C\",\"topics\":[\"x\"],\"stars_count\":1,\"created_at\":\"2026-01-02T00:00:00+05:00\"},{\"id\":1,\"name\":\"A\",\"full_name\":\"me/A\",\"private\":false,\"language\":\"c\",\"topics\":[\"X\"],\"stars_count\":5,\"created_at\":\"2026-01-01T22:00:00Z\"},{\"id\":1,\"name\":\"c\",\"full_name\":\"me/c\",\"private\":false,\"internal\":true,\"language\":null,\"topics\":[],\"stars_count\":9,\"created_at\":\"2025-01-01T00:00:00Z\"}]" },
	  "GET /user/repos?limit=50\n", 0, "VISIBILITY\nc,", NULL },
	{ .name = "list/repo-language-fj", FJ_, { "-o", "csv", "repo", "list", "-L", "C", "--topic", "x", "-l", "1", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"b\",\"full_name\":\"me/b\",\"private\":true,\"language\":\"C\",\"topics\":[\"x\"],\"stars_count\":1,\"created_at\":\"2026-01-02T00:00:00+05:00\"},{\"id\":1,\"name\":\"A\",\"full_name\":\"me/A\",\"private\":false,\"language\":\"c\",\"topics\":[\"X\"],\"stars_count\":5,\"created_at\":\"2026-01-01T22:00:00Z\"},{\"id\":1,\"name\":\"c\",\"full_name\":\"me/c\",\"private\":false,\"internal\":true,\"language\":null,\"topics\":[],\"stars_count\":9,\"created_at\":\"2025-01-01T00:00:00Z\"}]" },
	  "GET /user/repos?limit=50\n", 0, "VISIBILITY\nb,", NULL },
	{ .name = "list/repo-sort-name-fj", FJ_, { "-o", "csv", "repo", "list", "-s", "name", "-l", "1", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"b\",\"full_name\":\"me/b\",\"private\":true,\"language\":\"C\",\"topics\":[\"x\"],\"stars_count\":1,\"created_at\":\"2026-01-02T00:00:00+05:00\"},{\"id\":1,\"name\":\"A\",\"full_name\":\"me/A\",\"private\":false,\"language\":\"c\",\"topics\":[\"X\"],\"stars_count\":5,\"created_at\":\"2026-01-01T22:00:00Z\"},{\"id\":1,\"name\":\"c\",\"full_name\":\"me/c\",\"private\":false,\"internal\":true,\"language\":null,\"topics\":[],\"stars_count\":9,\"created_at\":\"2025-01-01T00:00:00Z\"}]" },
	  "GET /user/repos?limit=50\n", 0, "VISIBILITY\nA,", NULL },
	{ .name = "list/repo-sort-created-fj", FJ_, { "-o", "csv", "repo", "list", "-s", "created", "-l", "1", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"b\",\"full_name\":\"me/b\",\"private\":true,\"language\":\"C\",\"topics\":[\"x\"],\"stars_count\":1,\"created_at\":\"2026-01-02T00:00:00+05:00\"},{\"id\":1,\"name\":\"A\",\"full_name\":\"me/A\",\"private\":false,\"language\":\"c\",\"topics\":[\"X\"],\"stars_count\":5,\"created_at\":\"2026-01-01T22:00:00Z\"},{\"id\":1,\"name\":\"c\",\"full_name\":\"me/c\",\"private\":false,\"internal\":true,\"language\":null,\"topics\":[],\"stars_count\":9,\"created_at\":\"2025-01-01T00:00:00Z\"}]" },
	  "GET /user/repos?limit=50\n", 0, "VISIBILITY\nA,", NULL },
	{ .name = "list/repo-sort-stars-fj", FJ_, { "-o", "csv", "repo", "list", "-s", "stars", "-l", "1", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"b\",\"full_name\":\"me/b\",\"private\":true,\"language\":\"C\",\"topics\":[\"x\"],\"stars_count\":1,\"created_at\":\"2026-01-02T00:00:00+05:00\"},{\"id\":1,\"name\":\"A\",\"full_name\":\"me/A\",\"private\":false,\"language\":\"c\",\"topics\":[\"X\"],\"stars_count\":5,\"created_at\":\"2026-01-01T22:00:00Z\"},{\"id\":1,\"name\":\"c\",\"full_name\":\"me/c\",\"private\":false,\"internal\":true,\"language\":null,\"topics\":[],\"stars_count\":9,\"created_at\":\"2025-01-01T00:00:00Z\"}]" },
	  "GET /user/repos?limit=50\n", 0, "VISIBILITY\nc,", NULL },
	{ .name = "list/repo-sort-gh", GH_, { "repo", "list", "-s", "updated", "--visibility", "private", NULL },
	  { "GET *", "[]" },
	  "GET /user/repos?visibility=private&sort=updated&direction=desc&per_page=100\n", 0, NULL, NULL },
	{ .name = "list/repo-stars-gh", GH_, { "repo", "list", "ann", "-s", "stars", "--visibility", "public", NULL },
	  { "GET *", "[]" },
	  "GET /users/ann/repos?per_page=100\n", 0, NULL, NULL },
	{ .name = "list/repo-sort-typo", GH_, { "repo", "list", "-s", "size", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "one of: name, created, updated, stars" },
	/* #1009, #1010: ids, columns and answers as they are */
	{ .name = "ci/list-gh", GH_, { "-o", "csv", "ci", "list", NULL },
	  { "GET *", "{\"total_count\":1,\"workflow_runs\":[{\"id\":17254328357,\"run_number\":9,\"name\":\"CI\",\"display_title\":\"Fix\",\"status\":\"completed\",\"conclusion\":\"failure\",\"head_branch\":\"main\",\"html_url\":\"https://h.test/run/1\"}]}" },
	  "GET /repos/o/r/actions/runs?per_page=20\n", 0, "\n17254328357,Fix,failure,main\n", NULL },
	{ .name = "ci/list-gh-table", GH_, { "ci", "list", NULL },
	  { "GET *", "{\"total_count\":1,\"workflow_runs\":[{\"id\":17254328357,\"run_number\":9,\"name\":\"CI\",\"display_title\":\"Fix\",\"status\":\"completed\",\"conclusion\":\"failure\",\"head_branch\":\"main\",\"html_url\":\"https://h.test/run/1\"}]}" },
	  "GET /repos/o/r/actions/runs?per_page=20\n", 0, "17254328357  Fix", NULL },
	{ .name = "ci/get-json", GH_, { "-o", "json", "ci", "get", "17254328357", NULL },
	  { "GET *", "{\"id\":17254328357,\"run_number\":9,\"name\":\"CI\",\"display_title\":\"Fix\",\"status\":\"completed\",\"conclusion\":\"failure\",\"head_branch\":\"main\",\"html_url\":\"https://h.test/run/1\"}" },
	  "GET /repos/o/r/actions/runs/17254328357\n", 0, "\"number\" : 17254328357", NULL },
	{ .name = "ci/list-running", GH_, { "-o", "csv", "ci", "list", NULL },
	  { "GET *", "{\"workflow_runs\":[{\"id\":5,\"name\":\"CI\",\"status\":\"in_progress\",\"conclusion\":null,\"head_branch\":\"m\"}]}" },
	  "GET /repos/o/r/actions/runs?per_page=20\n", 0, "\n5,CI,in_progress,m\n", NULL },
	{ .name = "ci/list-gl", GL_, { "-o", "csv", "ci", "list", NULL },
	  { "GET *", "[{\"id\":3000000001,\"iid\":4,\"status\":\"failed\",\"ref\":\"main\",\"source\":\"push\",\"web_url\":\"https://h.test/p/3\"}]" },
	  "GET /projects/o%2Fr/pipelines?per_page=20\n", 0, "\n3000000001,push,failed,main\n", NULL },
	{ .name = "ci/list-fj", FJ_, { "-o", "csv", "ci", "list", NULL },
	  { "GET *", "{\"workflow_runs\":[{\"id\":77,\"index_in_repo\":2,\"title\":\"Fix\",\"status\":\"success\",\"prettyref\":\"main\",\"created\":\"2026-01-01T00:00:00Z\",\"trigger_user\":{\"login\":\"u\"}}]}" },
	  "GET /repos/o/r/actions/runs?limit=20\n", 0, "\n77,Fix,success,main\n", NULL },
	{ .name = "ci/log-gh", GH_, { "ci", "log", "7", NULL },
	  { "*page=1", "{\"total_count\":3,\"jobs\":[{\"id\":30000000012,\"name\":\"test\",\"status\":\"completed\",\"conclusion\":\"failure\"},{\"id\":11,\"name\":\"build\",\"status\":\"completed\",\"conclusion\":\"success\"},{\"id\":13,\"name\":\"ship\",\"status\":\"completed\",\"conclusion\":\"skipped\"}]}",
	    "*/11/logs", "one\n",
	    "*/30000000012/logs", "two\n" },
	  "GET /repos/o/r/actions/runs/7/jobs?per_page=100&page=1\n"
	  "GET /repos/o/r/actions/jobs/11/logs\n"
	  "GET /repos/o/r/actions/jobs/30000000012/logs\n", 0, "==> build <==\none\n==> test <==\ntwo\n", "no log of the job 'ship': it is skipped" },
	{ .name = "ci/log-gl", GL_, { "ci", "log", "7", NULL },
	  { "*page=1", "[{\"id\":5,\"name\":\"b\",\"status\":\"success\"}]",
	    "*trace", "raw\n" },
	  "GET /projects/o%2Fr/pipelines/7/jobs?per_page=100&page=1\n"
	  "GET /projects/o%2Fr/jobs/5/trace\n", 0, "raw\n", NULL },
	{ .name = "ci/log-gt", GT_, { "ci", "log", "7", NULL },
	  { "*page=1", "{\"jobs\":[{\"id\":5,\"name\":\"b\",\"status\":\"completed\"}]}",
	    "*logs", "raw\n" },
	  "GET /repos/o/r/actions/runs/7/jobs?limit=50&page=1\n"
	  "GET /repos/o/r/actions/jobs/5/logs\n", 0, "raw\n", NULL },
	{ .name = "ci/log-one-missing", FJ_, { "ci", "log", "7", NULL },
	  { "*page=1", "[{\"id\":30000000012,\"name\":\"test\",\"status\":\"completed\",\"conclusion\":\"failure\"},{\"id\":11,\"name\":\"build\",\"status\":\"completed\",\"conclusion\":\"success\"}]",
	    "*/11/logs", "404 gone",
	    "*logs", "two\n" },
	  "GET /repos/o/r/actions/runs/7/jobs?limit=50&page=1\n"
	  "GET /repos/o/r/actions/jobs/11/logs\n"
	  "GET /repos/o/r/actions/jobs/30000000012/logs\n", 1, "two\n", "gone" },
	{ .name = "ci/log-job", GL_, { "ci", "log", "--job", "5", NULL },
	  { "*trace", "raw\n" },
	  "GET /projects/o%2Fr/jobs/5/trace\n", 0, "raw\n", NULL },
	{ .name = "ci/log-both", GL_, { "ci", "log", "7", "--job", "5", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "not both" },
	{ .name = "ci/log-dots", GL_, { "ci", "log", "..", NULL },
	  NO_REPLY,
	  NULL, 1, NULL, "'..' is not" },
	{ .name = "ci/log-dry", GH_, { "-n", "ci", "log", "7", NULL },
	  NO_REPLY,
	  NULL, 0, NULL, "/actions/runs/7/jobs" },
	{ .name = "ci/browse-id", FJ_, { "ci", "browse", "77", NULL },
	  { "GET *", "{\"id\":77,\"html_url\":\"file:///etc/passwd\"}" },
	  "GET /repos/o/r/actions/runs/77\n", 1, NULL, "does not say where the page" },
	{ .name = "ci/browse-dry", GL_, { "-n", "ci", "browse", NULL },
	  NO_REPLY,
	  NULL, 0, NULL, "open https://git.fake.test/o/r/-/pipelines" },
	{ .name = "columns/key-gh", GH_, { "-o", "csv", "key", "list", NULL },
	  { "GET *", "[{\"id\":4,\"title\":\"k\",\"key\":\"ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIOMqqnkVzrm0SdG6UOoqKLsabgH5C9okWi0dh2l9GKJl\"}]" },
	  "GET /user/keys?per_page=100\n", 0, "\n4,k,SHA256:+DiY3wvvV6TuJJhbpZisF/zLDA0zPMSvHdkr4UvCOqU\n", NULL },
	{ .name = "columns/key-fj", FJ_, { "-o", "csv", "key", "list", NULL },
	  { "GET *", "[{\"id\":4,\"title\":\"k\",\"key\":\"x\",\"fingerprint\":\"SHA256:abc\",\"url\":\"https://api/x\"}]" },
	  "GET /user/keys?limit=50\n", 0, "\n4,k,SHA256:abc\n", NULL },
	{ .name = "columns/label-gl", GL_, { "-o", "csv", "label", "list", NULL },
	  { "GET *", "[{\"id\":4,\"name\":\"bug\",\"color\":\"#ff0000\",\"description\":\"d\"}]" },
	  "GET /projects/o%2Fr/labels?per_page=100\n", 0, "\nbug,ff0000,d\n", NULL },
	{ .name = "columns/webhook-gh", GH_, { "-o", "csv", "webhook", "list", NULL },
	  { "GET *", "[{\"id\":4,\"name\":\"web\",\"url\":\"https://api/x\",\"events\":[\"push\",\"release\"],\"active\":false,\"config\":{\"url\":\"https://me.test/h\"}}]" },
	  "GET /repos/o/r/hooks?per_page=100\n", 0, "\n4,https://me.test/h,\"push,release\",false\n", NULL },
	{ .name = "columns/webhook-gl", GL_, { "-o", "csv", "webhook", "list", NULL },
	  { "GET *", "[{\"id\":4,\"url\":\"https://me.test/h\",\"push_events\":true,\"issues_events\":false,\"tag_push_events\":true,\"alert_status\":\"executable\"}]" },
	  "GET /projects/o%2Fr/hooks?per_page=100\n", 0, "\n4,https://me.test/h,\"push,tag_push\",true\n", NULL },
	{ .name = "columns/notification-gh", GH_, { "-o", "json", "notification", "list", NULL },
	  { "GET *", "[{\"id\":\"17254328357\",\"subject\":{\"title\":\"T\",\"type\":\"PullRequest\",\"url\":\"https://api/repos/o/r/pulls/5\"},\"repository\":{\"full_name\":\"o/r\",\"html_url\":\"https://h.test/o/r\"},\"url\":\"https://api/n/1\"}]" },
	  "GET /notifications?per_page=100\n", 0, "\"url\" : \"https://h.test/o/r/pull/5\"", NULL },
	{ .name = "columns/notification-gh-id", GH_, { "-o", "csv", "notification", "list", NULL },
	  { "GET *", "[{\"id\":\"17254328357\",\"subject\":{\"title\":\"T\",\"type\":\"Issue\"},\"repository\":{\"full_name\":\"o/r\"}}]" },
	  "GET /notifications?per_page=100\n", 0, "\n17254328357,Issue,T,o/r\n", NULL },
	{ .name = "columns/notification-gl", GL_, { "-o", "csv", "notification", "list", NULL },
	  { "GET *", "[{\"id\":9,\"target_type\":\"MergeRequest\",\"target\":{\"title\":\"T\"},\"target_url\":\"https://h.test/m\",\"project\":{\"path_with_namespace\":\"g/p\"}}]" },
	  "GET /todos?per_page=100\n", 0, "\n9,MergeRequest,T,g/p\n", NULL },
	{ .name = "columns/url", FJ_, { "-o", "json", "pr", "get", "5", NULL },
	  { "GET *", "{\"number\":5,\"title\":\"T\",\"state\":\"closed\",\"merged\":true,\"url\":\"https://api/x\",\"html_url\":\"https://h.test/5\"}" },
	  "GET /repos/o/r/pulls/5\n", 0, "\"url\" : \"https://h.test/5\"", NULL },
	{ .name = "columns/merged-gh", GH_, { "-o", "csv", "pr", "list", "-s", "all", NULL },
	  { "GET *", "[{\"number\":5,\"title\":\"T\",\"state\":\"closed\",\"user\":{\"login\":\"u\"},\"merged_at\":\"2026-01-01T00:00:00Z\"},{\"number\":6,\"title\":\"T\",\"state\":\"closed\",\"user\":{\"login\":\"u\"},\"merged_at\":null}]" },
	  "GET /repos/o/r/pulls?state=all&per_page=30\n", 0, "\n#5,T,merged,u\n#6,T,closed,u\n", NULL },
	{ .name = "columns/internal-repo", FJ_, { "-o", "csv", "repo", "list", NULL },
	  { "GET *", "[{\"id\":1,\"name\":\"a\",\"private\":false,\"internal\":true}]" },
	  "GET /user/repos?limit=30\n", 0, "\na,,internal\n", NULL },
	{ .name = "answer/write-html", FJ_, { "issue", "close", "5", NULL },
	  { "PATCH *", "<html>Sign in" },
	  "GET /repos/o/r/issues/5\n"
	  "PATCH /repos/o/r/issues/5 {\"state\":\"closed\"}\n", 1, "", "the answer is not JSON" },
	{ .name = "answer/write-empty", FJ_, { "issue", "close", "5", NULL },
	  { "PATCH *", "" },
	  "GET /repos/o/r/issues/5\n"
	  "PATCH /repos/o/r/issues/5 {\"state\":\"closed\"}\n", 0, NULL, NULL },
	{ .name = "answer/empty-error", FJ_, { "issue", "close", "5", NULL },
	  { "PATCH *", "502 " },
	  "GET /repos/o/r/issues/5\n"
	  "PATCH /repos/o/r/issues/5 {\"state\":\"closed\"}\n", 1, NULL, "error: HTTP 502 Bad Gateway" },
	/* review of #1004 to #1012 */
	{ .name = "review/url-login", GL_, { "mirror", "add", "--url",
	  "https://bot:LIMITED@github.com/x/y.git", "--no-create-repo", NULL },
	  NO_REPLY, "POST /projects/o%2Fr/remote_mirrors {\"url\":"
	  "\"https://bot:LIMITED@github.com/x/y.git\",\"enabled\":true}\n",
	  0, NULL, NULL, NULL, { "GITHUB_TOKEN=whole-account", NULL } },
	{ .name = "review/url-login-fj", FJ_, { "mirror", "add", "--url",
	  "https://bot:LIMITED@github.com/x/y.git", "--no-create-repo", NULL },
	  NO_REPLY, "POST /repos/o/r/push_mirrors {\"remote_address\":"
	  "\"https://bot:LIMITED@github.com/x/y.git\",\"interval\":"
	  "\"8h0m0s\",\"sync_on_commit\":false}\n",
	  0, NULL, NULL, NULL, { "GITHUB_TOKEN=whole-account", NULL } },
	{ .name = "review/url-login-username", FJ_, { "mirror", "add", "--url",
	  "https://bot:LIMITED@github.com/x/y.git", "--no-create-repo",
	  "--username", "me", NULL }, NO_REPLY, NULL, 1, NULL,
	  "--username would replace the login" },
	{ .name = "review/draft-gitlab", GL_, { "release", "create", "v2",
	  "--draft", NULL }, NO_REPLY, NULL, 1, NULL, "no draft" },
	{ .name = "review/two-tags", FJ_, { "release", "create", "v1", "--tag",
	  "v2", NULL }, NO_REPLY, NULL, 1, NULL, "name two tags" },
	{ .name = "review/hook-form", GL_, { "webhook", "create", "--url",
	  "https://x.test/", "--content-type", "form", NULL }, NO_REPLY, NULL,
	  1, NULL, "as JSON only" },
	{ .name = "review/edit-both", FJ_, { "repo", "edit", "--archive",
	  "--unarchive", NULL }, NO_REPLY, NULL, 1, NULL, "exclude each other" },
	{ .name = "review/pr-is-issue", GH_, { "pr", "edit", "5", "--label",
	  "bug", NULL }, { "*pulls/5", "404 {}" },
	  "GET /repos/o/r/pulls/5\n", 1, NULL, "nothing was changed" },
	{ .name = "review/label-number", GL_, { "label", "delete", "--yes",
	  "42", NULL }, { "*labels?*",
	  "[{\"id\":42,\"name\":\"bug\"},{\"id\":7,\"name\":\"42\"}]" },
	  "GET /projects/o%2Fr/labels?per_page=50&page=1\n"
	  "DELETE /projects/o%2Fr/labels/7\n", 0 },
	{ .name = "review/branches-free", GL_, { "mirror", "add", "--url",
	  "https://other.test/a/b.git", "--no-create-repo", "--branches",
	  "main", NULL }, { "*remote_mirrors", "{\"id\":3}" },
	  "POST /projects/o%2Fr/remote_mirrors {\"url\":"
	  "\"https://other.test/a/b.git\",\"enabled\":true,"
	  "\"mirror_branch_regex\":\"^(main)$\"}\n", 1,
	  NULL, "may push every branch" },
	{ .name = "review/user-list", GL_, { "repo", "list", "ann", NULL },
	  { "*groups/ann/*", "404 {}", "*users/ann/*", "[]" },
	  "GET /groups/ann/projects?per_page=30\n"
	  "GET /users/ann/projects?per_page=30\n", 0 },
	{ .name = "review/github-owner", GH_, { "repo", "list", "ann", NULL },
	  { "*users/ann/*", "[]" }, "GET /users/ann/repos?per_page=30\n", 0,
	  NULL,
	  "only the public repositories" },
	{ .name = "review/label-case", GH_, { "-o", "csv", "pr", "list",
	  "--label", "Bug", NULL }, { "*pulls?*",
	  "[{\"number\":4,\"title\":\"hit\",\"labels\":[{\"name\":\"bug\"}]}]" },
	  "GET /repos/o/r/pulls?state=open&per_page=100\n", 0, "hit" },
	{ .name = "review/other-answer", FJ_, { "pr", "get", "5", NULL },
	  { "GET *", "{\"message\":\"moved\"}" },
	  "GET /repos/o/r/pulls/5\n", 1, NULL, "does not describe" },
	{ .name = "review/array-answer", FJ_, { "pr", "get", "5", NULL },
	  { "GET *", "[[1]]" },
	  "GET /repos/o/r/pulls/5\n", 1, NULL, "does not describe" },
	{ .name = "review/log-no-newline", FJ_, { "ci", "log", "3", NULL },
	  { "*page=1", "{\"jobs\":[{\"id\":1,\"name\":\"a\"},"
	    "{\"id\":2,\"name\":\"b\"}]}", "*logs", "x" },
	  "GET /repos/o/r/actions/runs/3/jobs?limit=50&page=1\n"
	  "GET /repos/o/r/actions/jobs/1/logs\n"
	  "GET /repos/o/r/actions/jobs/2/logs\n", 0, "x\n==> b <==" },
	{ .name = "review/commit-path", FJ_, { "commit", "get", "nosuch*", NULL },
	  NO_REPLY, NULL, 1, NULL, "error:" },
	{ .name = "review/empty-env", FJ_, { "issue", "close", "5", NULL },
	  NO_REPLY, "GET /repos/o/r/issues/5\n"
	  "PATCH /repos/o/r/issues/5 {\"state\":\"closed\"}\n", 0,
	  NULL, NULL, NULL,
	  { "GITCTL_FORGE=", "GITCTL_OUTPUT=", "GITCTL_REPO=", NULL } },
	/* the v0.5.0 bug hunt */
	{ .name = "two/delete-renamed", FJ_, { "repo", "delete", "o/r",
	  "--yes", NULL }, { "DELETE */repos/o/r", "307 {}" },
	  "DELETE /repos/o/r\n", 1, NULL, "may have been renamed" },
	{ .name = "two/edit-renamed", FJ_, { "repo", "edit", "o/r",
	  "--visibility", "public", NULL }, { "PATCH */repos/o/r", "308 {}" },
	  "PATCH /repos/o/r {\"private\":false}\n", 1, NULL,
	  "may have been renamed" },
	{ .name = "two/webhook-renamed", FJ_, { "webhook", "delete", "5",
	  "--yes", NULL }, { "DELETE *", "307 {}" },
	  "DELETE /repos/o/r/hooks/5\n", 1, NULL, "may have been renamed" },
	{ .name = "two/create-sign-in", FJ_, { "repo", "create", "acme/tools",
	  NULL }, { "POST *", "<html>Sign in" },
	  "POST /orgs/acme/repos {\"name\":\"tools\"}\n", 1, NULL,
	  "the answer is not JSON" },
	{ .name = "two/fork-body", FJ_, { "repo", "fork", "x/y", NULL },
	  NO_REPLY, "POST /repos/x/y/forks {}\n", 0 },
	{ .name = "two/fork-body-gitea", GT_, { "repo", "fork", "x/y", NULL },
	  NO_REPLY, "POST /repos/x/y/forks {}\n", 0 },
	{ .name = "two/diff-github", GH_, { "pr", "diff", "5", NULL },
	  { "GET *", "diff --git a/x b/x\n" }, "GET /repos/o/r/pulls/5\n", 0,
	  "diff --git a/x b/x\n" },
	{ .name = "two/diff-forgejo", FJ_, { "pr", "diff", "5", NULL },
	  { "GET *", "diff --git a/x b/x\n" },
	  "GET /repos/o/r/pulls/5.diff\n", 0, "diff --git a/x b/x\n" },
	{ .name = "two/notification", GT_, { "notification", "list", NULL },
	  { "GET *", "[]" },
	  "GET /notifications?status-types=unread&limit=50\n", 0 },
	{ .name = "two/queued-forgejo", FJ_, { "ci", "list", "--state",
	  "queued", NULL }, { "GET *", "[]" },
	  "GET /repos/o/r/actions/runs?status=waiting&limit=20\n", 0 },
	{ .name = "two/canceled-gitea", GT_, { "ci", "list", "--state",
	  "canceled", NULL }, { "GET *", "[]" },
	  "GET /repos/o/r/actions/runs?status=cancelled&limit=20\n", 0 },
	{ .name = "two/hook-no-event", GL_, { "webhook", "create", "--url",
	  "https://x.test/", "--events", " , ", NULL }, NO_REPLY, NULL, 1,
	  NULL, "names no event" },
	{ .name = "two/hook-unknown-events", FJ_, { "webhook", "create",
	  "--url", "https://x.test/", "--events", "tag", NULL },
	  { "POST *", "{\"id\":1,\"events\":[]}" },
	  "POST /repos/o/r/hooks {\"type\":\"forgejo\",\"active\":true,"
	  "\"events\":[\"tag\"],\"config\":{\"url\":\"https://x.test/\","
	  "\"content_type\":\"json\"}}\n", 1, NULL, "will never be called" },
	{ .name = "two/hook-one-unknown", GT_, { "webhook", "create",
	  "--url", "https://x.test/", "--events", "push,tag", NULL },
	  { "POST *", "{\"id\":1,\"events\":[\"push\"]}" },
	  "POST /repos/o/r/hooks {\"type\":\"gitea\",\"active\":true,"
	  "\"events\":[\"push\",\"tag\"],\"config\":{\"url\":"
	  "\"https://x.test/\",\"content_type\":\"json\"}}\n", 0, NULL,
	  "does not list the event 'tag'" },
	{ .name = "two/private-wins", GL_, { "-n", "--verbose", "repo",
	  "create", "tools", "--private", "--public", NULL }, NO_REPLY, NULL,
	  0, NULL, "\"visibility\":\"private\"}" },
	{ .name = "two/list-other-link", FJ_, { "-o", "csv", "label", "list",
	  NULL }, { "*page=2", "TOTAL=2 [{\"id\":2,\"name\":\"two\"}]",
	  "GET *", "STYLE [{\"id\":1,\"name\":\"one\"}]" },
	  "GET /repos/o/r/labels?limit=50\n"
	  "GET /repos/o/r/labels?limit=50&page=2\n", 0, "two" },
	{ .name = "two/list-blank-page", FJ_, { "label", "list", NULL },
	  { "*page=2", "", "GET *",
	    "TOTAL=2 [{\"id\":1,\"name\":\"one\"}]" },
	  "GET /repos/o/r/labels?limit=50\n"
	  "GET /repos/o/r/labels?limit=50&page=2\n", 1, "",
	  "the answer is empty" },
	{ .name = "two/api-percent", FJ_, { "api", "GET", "/search?q=100%",
	  NULL }, NO_REPLY, NULL, 1, NULL, "literal one as %25" },
	{ .name = "two/api-nul", FJ_, { "api", "GET", "/x%00y", NULL },
	  NO_REPLY, NULL, 1, NULL, "other than %00" },
	{ .name = "two/api-encoded", FJ_, { "api", "GET", "/search?q=100%25",
	  NULL }, NO_REPLY, "GET /search?q=100%25\n", 0 },
	{ .name = "two/api-url", FJ_, { "api", "GET",
	  "https://git.fake.test/api/v1/user", NULL }, NO_REPLY, NULL, 1,
	  NULL, "not a whole URL" },
	{ .name = "two/mirror-to-existing", FJ_, { "repo", "create", "tools",
	  "--public", "--mirror-to", "https://git.fake.test/a/old.git", NULL },
	  { "POST /user/repos", "201 {\"full_name\":\"me/tools\",\"private\":false}",
	    "PATCH */me/tools", "{\"full_name\":\"me/tools\",\"private\":false}",
	    "POST /orgs/a/repos", "409 {}" },
	  "POST /user/repos {\"name\":\"tools\"}\n"
	  "PATCH /repos/me/tools {\"private\":false}\n"
	  "POST /orgs/a/repos {\"name\":\"old\"}\n", 1, NULL,
	  "would delete its branches and tags" },
	{ .name = "two/mirror-sign-in", FJ_, { "repo", "create", "tools",
	  "--public", "--mirror-to", "https://git.fake.test/a/new.git", NULL },
	  { "POST /user/repos", "201 {\"full_name\":\"me/tools\",\"private\":false}",
	    "PATCH *", "{\"private\":false}",
	    "POST /orgs/a/repos", "201 {\"full_name\":\"a/new\"}",
	    "POST *push_mirrors", "<html>Sign in" },
	  "POST /user/repos {\"name\":\"tools\"}\n"
	  "PATCH /repos/me/tools {\"private\":false}\n"
	  "POST /orgs/a/repos {\"name\":\"new\"}\n"
	  "PATCH /repos/a/new {\"private\":false}\n"
	  "POST /repos/me/tools/push_mirrors {\"remote_address\":"
	  "\"https://git.fake.test/a/new.git\",\"remote_username\":\"a\","
	  "\"interval\":\"8h0m0s\",\"sync_on_commit\":false}\n", 1, NULL,
	  "the answer is not JSON" },
	{ .name = "two/create-output", FJ_, { "-o", "json", "repo", "create",
	  "acme/tools", NULL }, { "POST *",
	  "201 {\"name\":\"tools\",\"full_name\":\"acme/tools\",\"empty\":true}" },
	  "POST /orgs/acme/repos {\"name\":\"tools\"}\n", 0, "\"title\"" },
	{ .name = "two/create-runners-token", GL_, { "repo", "create", "tools",
	  NULL }, { "POST *", "201 {\"path_with_namespace\":\"me/tools\","
	  "\"runners_token\":\"not-shown\"}" },
	  "POST /projects {\"name\":\"tools\",\"path\":\"tools\"}\n", 0,
	  "{\"path_with_namespace\":\"me/tools\"}" },
	/* the review of the fixes: an empty source, and one with code */
	{ .name = "three/add-empty", FJ_, { "mirror", "add", "--url",
	  "https://git.fake.test/a/old", "--private", NULL },
	  { "POST /orgs/a/repos", "409 {}",
	    "GET */o/r", "{\"full_name\":\"o/r\",\"empty\":true}" },
	  "POST /orgs/a/repos {\"name\":\"old\",\"private\":true}\n"
	  "GET /repos/o/r\n", 1, NULL, "would delete its branches and tags" },
	{ .name = "three/add-empty-gitlab", GL_, { "mirror", "add", "--url",
	  "https://git.fake.test/a/old", "--public", NULL },
	  { "GET */namespaces/*", "{\"id\":7,\"full_path\":\"a\"}",
	    "POST /projects", "400 {}",
	    "GET */projects/o%2Fr", "{\"empty_repo\":true}" },
	  "GET /namespaces/a\n"
	  "POST /projects {\"name\":\"old\",\"namespace_id\":7,"
	  "\"path\":\"old\",\"visibility\":\"public\"}\n"
	  "GET /projects/o%2Fr\n", 1, NULL, "would delete its branches" },
	{ .name = "three/add-not-empty", FJ_, { "mirror", "add", "--url",
	  "https://git.fake.test/a/old", "--private", NULL },
	  { "POST /orgs/a/repos", "409 {}",
	    "GET */o/r", "{\"full_name\":\"o/r\",\"empty\":false}",
	    "PATCH *", "{\"private\":true}", "POST *", "201 {\"id\":1}" },
	  "POST /orgs/a/repos {\"name\":\"old\",\"private\":true}\n"
	  "GET /repos/o/r\n"
	  "PATCH /repos/a/old {\"private\":true}\n"
	  "POST /repos/o/r/push_mirrors {\"remote_address\":"
	  "\"https://git.fake.test/a/old\",\"remote_username\":\"a\","
	  "\"interval\":\"8h0m0s\",\"sync_on_commit\":false}\n", 0 },
	{ .name = "three/back-blank", GL_, { "repo", "migrate",
	  "https://git.fake.test/a/old", "--to", "gitlab", "--mirror-back",
	  NULL }, NO_REPLY, NULL, 1, NULL, "of the source" },
	{ .name = "three/migrate-empty", FJ_, { "repo", "migrate",
	  "https://git.fake.test/s/new", "--to", "forgejo", "--owner", "me",
	  "--public", "--mirror-to", "https://git.fake.test/a/old", NULL },
	  { "POST */migrate",
	    "201 {\"full_name\":\"me/new\",\"private\":false,\"empty\":true}",
	    "POST /orgs/a/repos", "409 {}",
	    "GET */me/new", "{\"full_name\":\"me/new\",\"empty\":true}" },
	  "POST /repos/migrate {\"clone_addr\":\"https://git.fake.test/s/new\","
	  "\"repo_name\":\"new\",\"repo_owner\":\"me\",\"service\":\"forgejo\","
	  "\"private\":false,\"mirror\":false,\"lfs\":false,\"wiki\":false,"
	  "\"issues\":false,\"pull_requests\":false,\"milestones\":false,"
	  "\"labels\":false,\"releases\":false}\n"
	  "POST /orgs/a/repos {\"name\":\"old\"}\n"
	  "GET /repos/me/new\n", 1, NULL, "would delete its branches and tags" },
	{ .name = "three/labels-output", FJ_, { "-o", "csv", "issue", "edit",
	  "5", "--label", "bug", NULL },
	  { "GET */issues/5", "{\"number\":5,\"title\":\"the issue\"}",
	    "GET */labels?*", "[{\"id\":1,\"name\":\"bug\"}]",
	    "PUT *", "[{\"id\":1,\"name\":\"bug\"}]", "GET *", "[]" },
	  LABELS_LOG, 0, "5,the issue" },
	{ .name = "three/two-mirrors", FJ_, { "-o", "csv", "mirror", "add",
	  "--no-create-repo", "--url", "https://git.fake.test/a/one", "--url",
	  "https://git.fake.test/a/two", NULL },
	  { "POST *", "201 {\"remote_name\":\"m\",\"remote_address\":"
	    "\"https://git.fake.test/a/x\"}" },
	  MIRROR_SENT("one") MIRROR_SENT("two"), 0,
	  "m,https://git.fake.test/a/x,push,,(all)\nm,https" },
	{ .name = "three/label-case", GH_, { "issue", "create", "-t", "T", "-l",
	  "\303\274n", NULL }, { "GET *", "[{\"id\":1,\"name\":\"\303\234N\"}]" },
	  "GET /repos/o/r/labels?per_page=50&page=1\n"
	  "POST /repos/o/r/issues {\"title\":\"T\",\"labels\":"
	  "[\"\303\274n\"]}\n", 0 },
	{ .name = "three/hook-parts", GT_, { "webhook", "create", "--url",
	  "https://x.test/", "--events", "pull_request_review", NULL },
	  { "POST *", "{\"id\":1,\"events\":[\"pull_request_review_approved\"]}" },
	  "POST /repos/o/r/hooks {\"type\":\"gitea\",\"active\":true,"
	  "\"events\":[\"pull_request_review\"],\"config\":{\"url\":"
	  "\"https://x.test/\",\"content_type\":\"json\"}}\n", 0, "{" },
	{ .name = "three/config-utf8", FJ_, { "-o", "json", "config", "get",
	  "default.branch", NULL }, NO_REPLY, NULL, 0,
	  "m\303\244in", NULL, "sed -i '1i default_branch: m\303\244in' "
	  "../xdg/gitctl/config.yaml", { "LC_ALL=C", NULL } },
	/* the hunt in 0.5.0 */
	{ .name = "second/issue-is-pr", GH_, { "issue", "close", "5", NULL },
	  { "GET *", "{\"number\":5,\"pull_request\":{\"url\":\"x\"}}" },
	  "GET /repos/o/r/issues/5\n", 1, NULL, "5 is a pull request and not an "
	  "issue; nothing was changed. Use 'gitctl pr close 5'" },
	{ .name = "second/issue-edit-is-pr", FJ_, { "issue", "edit", "5", "-l",
	  "bug", NULL }, { "GET *", "{\"number\":5,\"pull_request\":{}}" },
	  "GET /repos/o/r/issues/5\n", 1, NULL, "Use 'gitctl pr edit 5'" },
	{ .name = "second/issue-reopen", GT_, { "issue", "reopen", "5", NULL },
	  { "GET *", "{\"number\":5,\"pull_request\":null}" },
	  "GET /repos/o/r/issues/5\n"
	  "PATCH /repos/o/r/issues/5 {\"state\":\"open\"}\n", 0 },
	{ .name = "second/pr-is-issue", GT_, { "pr", "comment", "5", "-b", "x",
	  NULL }, { "GET *", "{\"number\":5,\"pull_request\":null}" },
	  "GET /repos/o/r/issues/5\n", 1, NULL, "5 is an issue and not a pull "
	  "request; nothing was changed. Use 'gitctl issue comment 5'" },
	{ .name = "second/pr-comment", GH_, { "pr", "comment", "5", "-b", "x",
	  NULL }, { "GET *", "{\"number\":5,\"pull_request\":{}}" },
	  "GET /repos/o/r/issues/5\n"
	  "POST /repos/o/r/issues/5/comments {\"body\":\"x\"}\n", 0 },
	{ .name = "second/kind-unknown", FJ_, { "issue", "comment", "5", "-b", "x",
	  NULL }, { "GET *", "403 {}" },
	  "GET /repos/o/r/issues/5\n"
	  "POST /repos/o/r/issues/5/comments {\"body\":\"x\"}\n", 0 },
	{ .name = "second/kind-gitlab", GL_, { "issue", "close", "5", NULL },
	  NO_REPLY,
	  "PUT /projects/o%2Fr/issues/5 {\"state_event\":\"close\"}\n", 0 },
	{ .name = "second/no-label-gh", GH_, { "issue", "create", "-t", "T", "-l",
	  "bug,bugg", NULL }, { "*page=1", "[{\"id\":1,\"name\":\"bug\"}]",
	  "GET *", "[]" },
	  "GET /repos/o/r/labels?per_page=50&page=1\n"
	  "GET /repos/o/r/labels?per_page=50&page=2\n", 1, NULL,
	  "there is no label 'bugg'; nothing was changed" },
	{ .name = "second/no-label-gl", GL_, { "pr", "edit", "5", "-l", "bugg",
	  NULL }, { "GET *", "[]" },
	  "GET /projects/o%2Fr/labels?per_page=50&page=1\n", 1, NULL,
	  "there is no label 'bugg'" },
	{ .name = "second/label-next-page", GL_, { "issue", "edit", "5", "-l",
	  "ui", NULL }, { "*page=1", "[{\"id\":1,\"name\":\"bug\"}]",
	  "*page=2", "[{\"id\":2,\"name\":\"ui\"}]" },
	  "GET /projects/o%2Fr/labels?per_page=50&page=1\n"
	  "GET /projects/o%2Fr/labels?per_page=50&page=2\n"
	  "PUT /projects/o%2Fr/issues/5 {\"labels\":\"ui\"}\n", 0 },
	{ .name = "second/label-none-gh", GH_, { "issue", "edit", "5", "-l", "",
	  NULL }, NO_REPLY, "GET /repos/o/r/issues/5\n"
	  "PATCH /repos/o/r/issues/5 {\"labels\":[]}\n", 0 },
	/* GitLab would read a 3 in these */
	{ .name = "second/label-digit", GL_, { "label", "delete", "--yes",
	  "3d printing", NULL }, { "*labels?*",
	  "[{\"id\":3,\"name\":\"vital\"},{\"id\":8,\"name\":\"3d printing\"}]" },
	  "GET /projects/o%2Fr/labels?per_page=50&page=1\n"
	  "DELETE /projects/o%2Fr/labels/8\n", 0 },
	{ .name = "second/label-plus", GL_, { "label", "delete", "--yes", "+3",
	  NULL }, { "*page=1", "[{\"id\":3,\"name\":\"vital\"}]", "GET *", "[]" },
	  "GET /projects/o%2Fr/labels?per_page=50&page=1\n"
	  "GET /projects/o%2Fr/labels?per_page=50&page=2\n", 1, NULL,
	  "there is no label '+3'" },
	{ .name = "second/label-word", GL_, { "label", "delete", "--yes", "bug",
	  NULL }, NO_REPLY, "DELETE /projects/o%2Fr/labels/bug\n", 0 },
	{ .name = "second/color-gh", GH_, { "label", "create", "-n", "x", "-c",
	  "#f0a", NULL }, NO_REPLY,
	  "POST /repos/o/r/labels {\"name\":\"x\",\"color\":\"ff00aa\"}\n", 0 },
	{ .name = "second/color-fj", FJ_, { "label", "create", "-n", "x", "-c",
	  "f0a", NULL }, NO_REPLY,
	  "POST /repos/o/r/labels {\"name\":\"x\",\"color\":\"#ff00aa\"}\n", 0 },
	{ .name = "second/log-cancelled", GH_, { "ci", "log", "7", NULL },
	  { "*page=1", "{\"total_count\":2,\"jobs\":[{\"id\":1,\"name\":\"a\","
	    "\"conclusion\":\"success\"},{\"id\":2,\"name\":\"late\","
	    "\"conclusion\":\"cancelled\"}]}",
	    "*/1/logs", "one\n", "*/2/logs", "404 gone" },
	  "GET /repos/o/r/actions/runs/7/jobs?per_page=100&page=1\n"
	  "GET /repos/o/r/actions/jobs/1/logs\n"
	  "GET /repos/o/r/actions/jobs/2/logs\n", 0, "==> a <==\none\n",
	  "note: no log of the job 'late': it was cancelled" },
	{ .name = "second/log-cancelled-has-one", GL_, { "ci", "log", "7", NULL },
	  { "*page=1", "[{\"id\":2,\"name\":\"late\",\"status\":\"canceled\"}]",
	    "*trace", "begun\n" },
	  "GET /projects/o%2Fr/pipelines/7/jobs?per_page=100&page=1\n"
	  "GET /projects/o%2Fr/jobs/2/trace\n", 0, "begun\n" },
	{ .name = "second/log-cancelled-error", GL_, { "ci", "log", "7", NULL },
	  { "*page=1", "[{\"id\":2,\"name\":\"late\",\"status\":\"canceled\"}]",
	    "*trace", "403 refused" },
	  "GET /projects/o%2Fr/pipelines/7/jobs?per_page=100&page=1\n"
	  "GET /projects/o%2Fr/jobs/2/trace\n", 1, NULL, "refused" },
	{ .name = "second/log-job-dots", GL_, { "ci", "log", "--job", "..",
	  NULL }, NO_REPLY, NULL, 1, "", "'..' is not" },
	{ .name = "second/log-job-missing", GL_, { "ci", "log", "--job", "5",
	  NULL }, { "GET *", "404 gone" }, "GET /projects/o%2Fr/jobs/5/trace\n",
	  1, "", "error: gone" },
	{ .name = "second/commit-note", FJ_, { "-R", "a/b", "commit", "list",
	  NULL }, NO_REPLY, NULL, 0, "mine", "--repo and GITCTL_REPO have no "
	  "effect", ONE_COMMIT },
	{ .name = "second/commit-limit", FJ_, { "commit", "list", "--limit", "-1",
	  NULL }, NO_REPLY, NULL, 1, "", "--limit must be 1 or more",
	  ONE_COMMIT },
	{ .name = "second/commit-limit-0", FJ_, { "commit", "list", "--limit",
	  "0", NULL }, NO_REPLY, NULL, 1, "", "--limit must be 1 or more",
	  ONE_COMMIT },
	/* the remote is o/r on another server */
	{ .name = "second/status-other-host", FJ_, { "-f", "forgejo", "-R", "o/r",
	  "-o", "json", "status", NULL }, { "GET *", "[]" }, STATUS_LOG, 0,
	  "\"recent_commits\" : null", NULL, ONE_COMMIT " && " ON_GITHUB },
	{ .name = "second/status-other-host-no-repo", FJ_, { "-f", "forgejo",
	  "-o", "json", "status", NULL }, { "GET *", "[]" }, STATUS_LOG, 0,
	  "\"recent_commits\" : null", NULL, ONE_COMMIT " && " ON_GITHUB },
	{ .name = "second/status-same", FJ_, { "-R", "O/R", "-o", "json",
	  "status", NULL }, { "GET *", "[]" },
	  "GET /repos/O/R/pulls?state=open&limit=50\n"
	  "GET /repos/O/R/issues?type=issues&state=open&limit=50\n", 0, "mine",
	  NULL, ONE_COMMIT },
	{ .name = "second/checkout-no-repo", FJ_, { "-f", "forgejo", "-n", "pr",
	  "checkout", "5", NULL }, NO_REPLY, NULL, 1, "", "no repository given",
	  OTHER_REMOTE },
	/* #1012: signals and long runs of git */
	{ .name = "signal/int", FJ_, { "repo", "create", "new", "--mirror-to",
	  "https://git.fake.test/a/new.git", NULL }, NO_REPLY,
	  "POST /user/repos {\"name\":\"new\"}\n", 128 + SIGINT,
	  .signal = SIGINT },
	{ .name = "signal/term", FJ_, { "repo", "create", "new", "--mirror-to",
	  "https://git.fake.test/a/new.git", NULL }, NO_REPLY,
	  "POST /user/repos {\"name\":\"new\"}\n", 128 + SIGTERM,
	  .signal = SIGTERM },
	{ .name = "signal/slow-clone", FJ_, { "repo", "clone", "a/b", NULL },
	  NO_REPLY, NULL, 0, "", "", "mkdir bin && printf '%s\\n' '#!/bin/sh' "
	  "'[ \"$1\" = clone ] && exec sleep 32' "
	  "'exec /usr/bin/git \"$@\"' > bin/git && chmod +x bin/git",
	  { "PATH=./bin:/usr/bin:/bin", NULL }, .slow = TRUE },
};

static void
add_hunt_tests(void)
{
	guint i;

	for (i = 0; i < G_N_ELEMENTS(hunt_cases); i++) {
		g_autofree gchar *path = NULL;

		path = g_strconcat("/cli/hunt/", hunt_cases[i].name, NULL);
		g_test_add(path, Fixture, &hunt_cases[i], hunt_setup,
			test_hunt, fixture_teardown);
	}
}

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);

	/* tests that need it set it for one run */
	g_unsetenv("GITCTL_USER");

	add_credential_tests();
	add_forgejo_env_tests();
	add_status_tests();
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
	add_namespace_tests("/cli/mirror-owner/", mirror_owner_cases,
		G_N_ELEMENTS(mirror_owner_cases));
	add_mass_tests();
	add_namespace_tests("/cli/repo-migrate/", repo_migrate_cases,
		G_N_ELEMENTS(repo_migrate_cases));
	add_repo_list_tests();
	add_redirect_tests();
	add_close_tests();
	add_proxy_tests();
	add_visibility_tests();
	add_secret_tests();
	add_pw_tests();
	add_big_tests();
	add_overlay_tests();
	add_server_tests();
	add_file_tests();
	add_hunt_tests();

	return g_test_run();
}
