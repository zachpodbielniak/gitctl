/*
 * test-http-auth.c - Tests that API tokens only go to hosts they belong to
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two local HTTP servers stand in for forges.  Server "ours" is the
 * forge the config's forge-level api_url and token belong to; server
 * "theirs" is another host of the same forge type.  Each server
 * records the Authorization header of the last request it received.
 * The tokens below are dummies.
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <string.h>

typedef struct {
	SoupServer *server;
	guint       port;
	GMutex      lock;
	gboolean    hit;
	gchar      *auth;
} FakeForge;

typedef struct {
	GMainContext *context;
	GMainLoop    *loop;
	GThread      *thread;
	FakeForge     ours;
	FakeForge     theirs;
	GMutex        ready_lock;
	GCond         ready_cond;
	gboolean      ready;
} Servers;

static Servers servers;

static void
fake_forge_handler(
	SoupServer        *server,
	SoupServerMessage *msg,
	const char        *path,
	GHashTable        *query,
	gpointer           user_data
){
	FakeForge *forge;
	const gchar *auth;

	forge = (FakeForge *)user_data;
	auth = soup_message_headers_get_one(
		soup_server_message_get_request_headers(msg), "Authorization");

	g_mutex_lock(&forge->lock);
	forge->hit = TRUE;
	g_free(forge->auth);
	forge->auth = g_strdup(auth);
	g_mutex_unlock(&forge->lock);

	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, "application/json",
	                                 SOUP_MEMORY_STATIC, "[]", 2);
}

static void
fake_forge_start(FakeForge *forge)
{
	g_autoptr(GError) err = NULL;
	GSList *uris;

	g_mutex_init(&forge->lock);
	forge->server = soup_server_new(NULL, NULL);
	soup_server_add_handler(forge->server, NULL, fake_forge_handler,
	                        forge, NULL);
	g_assert_true(soup_server_listen_local(forge->server, 0,
	              SOUP_SERVER_LISTEN_IPV4_ONLY, &err));
	g_assert_no_error(err);

	uris = soup_server_get_uris(forge->server);
	g_assert_nonnull(uris);
	forge->port = (guint)g_uri_get_port((GUri *)uris->data);
	g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
}

static gpointer
server_thread(gpointer data)
{
	g_main_context_push_thread_default(servers.context);

	fake_forge_start(&servers.ours);
	fake_forge_start(&servers.theirs);

	g_mutex_lock(&servers.ready_lock);
	servers.ready = TRUE;
	g_cond_signal(&servers.ready_cond);
	g_mutex_unlock(&servers.ready_lock);

	g_main_loop_run(servers.loop);

	g_main_context_pop_thread_default(servers.context);
	return NULL;
}

static void
servers_start(void)
{
	servers.context = g_main_context_new();
	servers.loop = g_main_loop_new(servers.context, FALSE);
	g_mutex_init(&servers.ready_lock);
	g_cond_init(&servers.ready_cond);

	servers.thread = g_thread_new("fake-forges", server_thread, NULL);

	g_mutex_lock(&servers.ready_lock);
	while (!servers.ready)
		g_cond_wait(&servers.ready_cond, &servers.ready_lock);
	g_mutex_unlock(&servers.ready_lock);
}

static void
fake_forge_reset(FakeForge *forge)
{
	g_mutex_lock(&forge->lock);
	forge->hit = FALSE;
	g_clear_pointer(&forge->auth, g_free);
	g_mutex_unlock(&forge->lock);
}

/*
 * fake_forge_take_auth:
 *
 * Asserts @forge received a request and returns its Authorization
 * header (%NULL when none was sent).
 */
static gchar *
fake_forge_take_auth(FakeForge *forge)
{
	gchar *auth;
	gboolean hit;

	g_mutex_lock(&forge->lock);
	hit = forge->hit;
	auth = g_steal_pointer(&forge->auth);
	forge->hit = FALSE;
	g_mutex_unlock(&forge->lock);

	g_assert_true(hit);
	return auth;
}

static gchar *
origin(FakeForge *forge)
{
	return g_strdup_printf("http://127.0.0.1:%u/api/v1", forge->port);
}

static void
clear_token_env(void)
{
	g_unsetenv("GITCTL_FORGEJO_TOKEN");
	g_unsetenv("FORGEJO_TOKEN");
	g_unsetenv("GITEA_TOKEN");
	g_unsetenv("GITCTL_HOST_FORGEJO");
}

static GctlConfig *
load_config(const gchar *yaml, gchar **out_dir)
{
	g_autoptr(GError) err = NULL;
	g_autofree gchar *path = NULL;
	GctlConfig *config;
	gchar *dir;

	dir = g_dir_make_tmp("gitctl-http-auth-XXXXXX", &err);
	g_assert_no_error(err);
	path = g_build_filename(dir, "config.yaml", NULL);
	g_file_set_contents(path, yaml, -1, &err);
	g_assert_no_error(err);

	config = gctl_config_new();
	g_assert_true(gctl_config_load(config, path, &err));
	g_assert_no_error(err);

	g_unlink(path);
	*out_dir = dir;
	return config;
}

static void
remove_dir(gchar *dir)
{
	g_autofree gchar *cmd = NULL;

	cmd = g_strdup_printf("rm -rf '%s'", dir);
	g_spawn_command_line_sync(cmd, NULL, NULL, NULL, NULL);
	g_free(dir);
}

/* Sends GET @url as a Forgejo request and returns what @forge saw. */
static gchar *
send_get(GctlConfig *config, const gchar *url, FakeForge *forge)
{
	g_autoptr(GctlHttpClient) client = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GctlCommandResult) res = NULL;
	g_autoptr(GError) err = NULL;

	fake_forge_reset(forge);
	client = gctl_http_client_new(config);
	req = gctl_http_request_new("GET", url, NULL);
	res = gctl_http_client_send(client, req, GCTL_FORGE_TYPE_FORGEJO, &err);
	g_assert_no_error(err);
	g_assert_nonnull(res);

	return fake_forge_take_auth(forge);
}

/*
 * Resolves remote @remote in a temp repo with @config and sends the
 * "pr list" request; returns what @forge saw.
 */
static gchar *
send_pr_list(GctlConfig *config, const gchar *remote, FakeForge *forge)
{
	g_autoptr(GctlContextResolver) resolver = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GError) err = NULL;
	g_autofree gchar *git_dir = NULL;
	g_autofree gchar *cmd = NULL;
	gchar *dir;
	gchar *auth;

	dir = g_dir_make_tmp("gitctl-http-auth-repo-XXXXXX", &err);
	g_assert_no_error(err);
	cmd = g_strdup_printf("git -C '%s' init -q", dir);
	g_assert_true(g_spawn_command_line_sync(cmd, NULL, NULL, NULL, NULL));
	g_free(cmd);
	cmd = g_strdup_printf("git -C '%s' remote add origin '%s'", dir, remote);
	g_assert_true(g_spawn_command_line_sync(cmd, NULL, NULL, NULL, NULL));
	git_dir = g_build_filename(dir, ".git", NULL);

	resolver = gctl_context_resolver_new(config);
	g_setenv("GIT_DIR", git_dir, TRUE);
	ctx = gctl_context_resolver_resolve(resolver, "origin", &err);
	g_unsetenv("GIT_DIR");
	g_assert_no_error(err);
	g_assert_nonnull(ctx);

	req = gctl_api_make_request(GCTL_FORGE_TYPE_FORGEJO, ctx, "GET",
	                            "/repos/{owner}/{repo}/pulls", NULL, NULL);
	auth = send_get(config, gctl_http_request_get_url(req), forge);

	remove_dir(dir);
	return auth;
}

/* Our server: listed hosts, ssh alias, forge-level api_url and token. */
static gchar *
legacy_yaml(const gchar *token_line)
{
	g_autofree gchar *ours = origin(&servers.ours);

	return g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.ours.example\n"
		"      - ours-ssh\n"
		"    default_host: git.ours.example\n"
		"    ssh_host: ours-ssh\n"
		"    api_url: %s\n"
		"%s",
		ours, token_line);
}

/*
 * An unlisted host gets no forge-level token from the config, while
 * our own server still does.
 */
static void
test_unlisted_host_gets_no_config_token(void)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *ours = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *auth_theirs = NULL;
	g_autofree gchar *auth_ours = NULL;
	g_autoptr(GctlConfig) config = NULL;
	gchar *dir;

	clear_token_env();
	yaml = legacy_yaml("    token: ours-config-token\n");
	config = load_config(yaml, &dir);

	theirs = origin(&servers.theirs);
	url = g_strdup_printf("%s/repos/upstream/widget/pulls", theirs);
	auth_theirs = send_get(config, url, &servers.theirs);
	g_assert_null(auth_theirs);

	ours = origin(&servers.ours);
	g_free(url);
	url = g_strdup_printf("%s/repos/acme/widget/pulls", ours);
	auth_ours = send_get(config, url, &servers.ours);
	g_assert_cmpstr(auth_ours, ==, "token ours-config-token");

	remove_dir(dir);
}

/*
 * FORGEJO_TOKEN (and GITCTL_FORGEJO_TOKEN) is a forge-level credential:
 * it does not go to an unlisted host either.
 */
static void
test_unlisted_host_gets_no_env_token(void)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *ours = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *auth = NULL;
	g_autoptr(GctlConfig) config = NULL;
	gchar *dir;

	clear_token_env();
	yaml = legacy_yaml("");
	config = load_config(yaml, &dir);
	theirs = origin(&servers.theirs);
	ours = origin(&servers.ours);

	g_setenv("FORGEJO_TOKEN", "ours-env-token", TRUE);
	url = g_strdup_printf("%s/repos/upstream/widget/pulls", theirs);
	auth = send_get(config, url, &servers.theirs);
	g_assert_null(auth);

	g_setenv("GITCTL_FORGEJO_TOKEN", "ours-gitctl-env-token", TRUE);
	auth = send_get(config, url, &servers.theirs);
	g_assert_null(auth);

	/* Our own server still gets the env token. */
	g_free(url);
	url = g_strdup_printf("%s/repos/acme/widget/pulls", ours);
	auth = send_get(config, url, &servers.ours);
	g_assert_cmpstr(auth, ==, "token ours-gitctl-env-token");

	clear_token_env();
	remove_dir(dir);
}

/* A host entry's own token is sent to that host, not the forge token. */
static void
test_per_host_token_used_for_its_host(void)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *ours = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *auth = NULL;
	g_autoptr(GctlConfig) config = NULL;
	gchar *dir;

	clear_token_env();
	g_setenv("FORGEJO_TOKEN", "ours-env-token", TRUE);
	ours = origin(&servers.ours);
	theirs = origin(&servers.theirs);
	yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.ours.example\n"
		"      - ours-ssh\n"
		"      - host: git.theirs.example\n"
		"        api_url: %s\n"
		"        token: theirs-host-token\n"
		"    default_host: git.ours.example\n"
		"    ssh_host: ours-ssh\n"
		"    api_url: %s\n"
		"    token: ours-config-token\n",
		theirs, ours);
	config = load_config(yaml, &dir);

	auth = send_pr_list(config,
	                    "https://git.theirs.example/upstream/widget.git",
	                    &servers.theirs);
	g_assert_cmpstr(auth, ==, "token theirs-host-token");
	g_free(auth);

	/* Our own hosts keep the forge-level token. */
	auth = send_pr_list(config, "git@ours-ssh:acme/widget.git",
	                    &servers.ours);
	g_assert_cmpstr(auth, ==, "token ours-config-token");

	clear_token_env();
	remove_dir(dir);
}

/*
 * A host entry that only sets its own api_url (another server) does
 * not inherit the forge-level token or the env token.
 */
static void
test_host_with_own_api_url_gets_no_forge_token(void)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *ours = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *auth = NULL;
	g_autoptr(GctlConfig) config = NULL;
	gchar *dir;

	clear_token_env();
	g_setenv("FORGEJO_TOKEN", "ours-env-token", TRUE);
	ours = origin(&servers.ours);
	theirs = origin(&servers.theirs);
	yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.ours.example\n"
		"      - host: git.theirs.example\n"
		"        api_url: %s\n"
		"    api_url: %s\n"
		"    token: ours-config-token\n",
		theirs, ours);
	config = load_config(yaml, &dir);

	auth = send_pr_list(config,
	                    "https://git.theirs.example/upstream/widget.git",
	                    &servers.theirs);
	g_assert_null(auth);

	clear_token_env();
	remove_dir(dir);
}

/* A host entry's token_file works like the forge-level token_file. */
static void
test_per_host_token_file_used_for_its_host(void)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *ours = NULL;
	g_autofree gchar *theirs = NULL;
	g_autofree gchar *auth = NULL;
	g_autofree gchar *token_dir = NULL;
	g_autofree gchar *token_path = NULL;
	g_autoptr(GctlConfig) config = NULL;
	g_autoptr(GError) err = NULL;
	gchar *dir;

	clear_token_env();
	token_dir = g_dir_make_tmp("gitctl-http-auth-tok-XXXXXX", &err);
	g_assert_no_error(err);
	token_path = g_build_filename(token_dir, "theirs.token", NULL);
	g_file_set_contents(token_path, "  theirs-file-token\n", -1, &err);
	g_assert_no_error(err);

	ours = origin(&servers.ours);
	theirs = origin(&servers.theirs);
	yaml = g_strdup_printf(
		"forges:\n"
		"  forgejo:\n"
		"    hosts:\n"
		"      - git.ours.example\n"
		"      - host: git.theirs.example\n"
		"        api_url: %s\n"
		"        token_file: %s\n"
		"    api_url: %s\n"
		"    token: ours-config-token\n",
		theirs, token_path, ours);
	config = load_config(yaml, &dir);

	auth = send_pr_list(config,
	                    "https://git.theirs.example/upstream/widget.git",
	                    &servers.theirs);
	g_assert_cmpstr(auth, ==, "token theirs-file-token");

	remove_dir(dir);
	remove_dir(g_steal_pointer(&token_dir));
}

/*
 * The old config shape (string hosts, one forge-level api_url and
 * token) still authenticates the listed host and the ssh alias.
 */
static void
test_legacy_config_sends_forge_token_to_listed_hosts(void)
{
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *auth = NULL;
	g_autoptr(GctlConfig) config = NULL;
	gchar *dir;

	clear_token_env();
	yaml = legacy_yaml("    token: ours-config-token\n");
	config = load_config(yaml, &dir);

	auth = send_pr_list(config, "git@ours-ssh:acme/widget.git",
	                    &servers.ours);
	g_assert_cmpstr(auth, ==, "token ours-config-token");
	g_free(auth);

	auth = send_pr_list(config, "https://git.ours.example/acme/widget.git",
	                    &servers.ours);
	g_assert_cmpstr(auth, ==, "token ours-config-token");
	g_free(auth);

	/* And the env token, when the config has none. */
	g_object_unref(config);
	g_free(yaml);
	remove_dir(dir);
	yaml = legacy_yaml("");
	config = load_config(yaml, &dir);
	g_setenv("FORGEJO_TOKEN", "ours-env-token", TRUE);

	auth = send_pr_list(config, "git@ours-ssh:acme/widget.git",
	                    &servers.ours);
	g_assert_cmpstr(auth, ==, "token ours-env-token");

	clear_token_env();
	remove_dir(dir);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	clear_token_env();
	servers_start();

	g_test_add_func("/http-auth/unlisted-host-gets-no-config-token",
	                test_unlisted_host_gets_no_config_token);
	g_test_add_func("/http-auth/unlisted-host-gets-no-env-token",
	                test_unlisted_host_gets_no_env_token);
	g_test_add_func("/http-auth/per-host-token-used-for-its-host",
	                test_per_host_token_used_for_its_host);
	g_test_add_func("/http-auth/host-with-own-api-url-gets-no-forge-token",
	                test_host_with_own_api_url_gets_no_forge_token);
	g_test_add_func("/http-auth/per-host-token-file-used-for-its-host",
	                test_per_host_token_file_used_for_its_host);
	g_test_add_func("/http-auth/legacy-config-sends-forge-token-to-listed-hosts",
	                test_legacy_config_sends_forge_token_to_listed_hosts);

	return g_test_run();
}
