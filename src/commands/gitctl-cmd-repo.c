/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-repo.c - Repository command handler
 *
 * Implements the "repo" command with verb dispatch for: list, get,
 * create, fork, clone, delete, browse, star, unstar, and migrate.
 *
 * All verbs parse their options and delegate to gctl_cmd_execute_verb().
 */

#define GCTL_COMPILATION

#include <string.h>
#include <json-glib/json-glib.h>

#include "commands/gitctl-cmd-common-private.h"
#include <signal.h>
#include "commands/gitctl-cmd-repo.h"
#include "commands/gitctl-cmd-mirror.h"
#include "core/gitctl-config-private.h"
#include "core/gitctl-remote-url-private.h"

/* ── Verb dispatch table ─────────────────────────────────────────────── */

static const GctlVerbEntry repo_verbs[] = {
	{ "list",   "List repositories",                GCTL_VERB_LIST   },
	{ "get",    "View a single repository",         GCTL_VERB_GET    },
	{ "create", "Create a new repository",          GCTL_VERB_CREATE },
	{ "edit",   "Edit repository settings",         GCTL_VERB_EDIT   },
	{ "fork",   "Fork a repository",                GCTL_VERB_FORK   },
	{ "clone",  "Clone a repository",               GCTL_VERB_CLONE  },
	{ "delete", "Delete a repository",              GCTL_VERB_DELETE },
	{ "browse", "Open the repository in browser",   GCTL_VERB_BROWSE },
	{ "star",   "Star a repository",               GCTL_VERB_STAR   },
	{ "unstar",   "Remove star from repository",     GCTL_VERB_UNSTAR  },
	{ "migrate",  "Migrate a repository to another forge", GCTL_VERB_MIGRATE },
};

static const gsize N_REPO_VERBS = G_N_ELEMENTS(repo_verbs);

/* ── Usage printer ───────────────────────────────────────────────────── */

/**
 * print_usage:
 *
 * Prints the usage summary for the "repo" command, listing all
 * available verbs and their descriptions.
 */
static void
print_usage(void)
{
	gctl_cmd_print_verb_table("repo", repo_verbs, N_REPO_VERBS);
	g_printerr("  %-14s %s\n", "mirror",
	           "Manage push/pull mirrors (see: gitctl mirror --help)");
}

/*
 * repo_print_extra:
 * @what: what the verb takes one of
 * @arg: the argument that is one too many
 */
static void
repo_print_extra(
	const gchar *what,
	const gchar *arg
){
	g_autofree gchar *shown = NULL;

	shown = gctl_arg_for_message(arg);
	g_printerr("error: only one %s may be given, but found extra "
	           "argument '%s'\n", what, shown);
}

/* ── repo list ───────────────────────────────────────────────────────── */

/*
 * repo_list_forge_for_host:
 * @config: the #GctlConfig
 * @host: the host of a URL
 * @forced: the forge of --forge, or %GCTL_FORGE_TYPE_UNKNOWN
 *
 * Finds the forge @host belongs to.  A host can belong to two forges,
 * so @forced is the answer whenever @host is one of its hosts, and
 * gctl_config_get_forge_for_host() decides only for the rest.  Beyond
 * that function this knows a `default_host` that the config (or
 * GITCTL_HOST_*) names without listing it under `hosts`.
 *
 * Returns: the forge type, or %GCTL_FORGE_TYPE_UNKNOWN
 */
static GctlForgeType
repo_list_forge_for_host(
	GctlConfig    *config,
	const gchar   *host,
	GctlForgeType  forced
){
	static const GctlForgeType forge_types[] = {
		GCTL_FORGE_TYPE_GITHUB,
		GCTL_FORGE_TYPE_GITLAB,
		GCTL_FORGE_TYPE_FORGEJO,
		GCTL_FORGE_TYPE_GITEA
	};
	GctlForgeType forge_type;
	guint i;

	/* without an ssh_host, get_ssh_host() is the default_host */
	if (forced != GCTL_FORGE_TYPE_UNKNOWN &&
	    (gctl_config_has_host(config, forced, host) ||
	     gctl_same_host(host, gctl_config_get_default_host(
	        config, forced)) ||
	     gctl_same_host(host, gctl_config_get_ssh_host(config, forced))))
		return forced;

	forge_type = gctl_config_get_forge_for_host(config, host);
	for (i = 0; forge_type == GCTL_FORGE_TYPE_UNKNOWN &&
	            i < G_N_ELEMENTS(forge_types); i++)
	{
		if (gctl_same_host(host, gctl_config_get_default_host(
		        config, forge_types[i])))
			forge_type = forge_types[i];
	}

	return forge_type;
}

/*
 * repo_list_has_dot_component:
 * @text: an owner, a group path or the path of a URL
 *
 * Whether a component of @text is "." or "..", as it is or
 * percent-encoded.  Escaping leaves dots alone, so in a request path
 * such a component would name something else than an owner.
 *
 * Returns: %TRUE if there is one
 */
static gboolean
repo_list_has_dot_component(const gchar *text)
{
	g_autofree gchar *decoded = NULL;
	g_auto(GStrv) parts = NULL;
	gint i;

	/* %NULL is a '%' that encodes nothing: take @text as it is */
	decoded = g_uri_unescape_string(text, NULL);
	parts = g_strsplit(decoded != NULL ? decoded : text, "/", -1);
	for (i = 0; parts[i] != NULL; i++)
	{
		if (g_strcmp0(parts[i], ".") == 0 ||
		    g_strcmp0(parts[i], "..") == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * repo_list_url_has_dots:
 * @url: a URL that g_uri_parse() accepts
 *
 * Whether the path of @url has a "." or ".." component.  This reads
 * @url itself, because g_uri_parse() resolves them, also when they are
 * percent-encoded, and would leave a path the user did not write.
 *
 * Returns: %TRUE if it has one
 */
static gboolean
repo_list_url_has_dots(const gchar *url)
{
	g_autofree gchar *path = NULL;
	const gchar *start;

	/* the host ends at the first of these, and the path at '?' or '#' */
	start = strstr(url, "://");
	start = start != NULL ? start + 3 : url;
	start += strcspn(start, "/?#");
	path = g_strndup(start, strcspn(start, "?#"));

	return repo_list_has_dot_component(path);
}

/*
 * repo_list_owner_from_path:
 * @path: the still encoded path of a parsed forge URL
 * @nested: whether the forge has nested groups (GitLab)
 *
 * Takes the owner from the path: all of it on a forge with nested
 * groups, else its first component, so that a repository's URL lists
 * the repositories next to it.  Empty components (a trailing or doubled
 * slash) are skipped.  Components are decoded after the split, so an
 * encoded slash stays part of its component.
 *
 * Returns: (transfer full) (nullable): the owner, or %NULL if the path
 *     names none: it is empty or does not decode to text
 */
static gchar *
repo_list_owner_from_path(
	const gchar  *path,
	gboolean      nested
){
	g_auto(GStrv) parts = NULL;
	g_autoptr(GString) owner = NULL;
	gint i;

	owner = g_string_new(NULL);
	parts = g_strsplit(path, "/", -1);
	for (i = 0; parts[i] != NULL; i++)
	{
		g_autofree gchar *part = NULL;

		if (parts[i][0] == '\0')
			continue;
		part = g_uri_unescape_string(parts[i], NULL);
		if (part == NULL || !g_utf8_validate(part, -1, NULL))
			return NULL;
		if (owner->len > 0)
			g_string_append_c(owner, '/');
		g_string_append(owner, part);
		if (!nested)
			break;
	}

	if (owner->len == 0)
		return NULL;

	return g_string_free(g_steal_pointer(&owner), FALSE);
}

/*
 * repo_list_host_is_plain:
 * @host: the decoded host of a URL
 *
 * Whether @host has only the characters of a hostname.  A URL can hide
 * any other in it percent-encoded, and '/', '?' or '@' would change the
 * address the request, and its token, go to.  An IPv6 literal does not
 * pass either.
 *
 * Returns: %TRUE if @host can be used and printed
 */
static gboolean
repo_list_host_is_plain(const gchar *host)
{
	const gchar *p;

	for (p = host; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_' && *p != '-')
			return FALSE;
	}

	return TRUE;
}

/*
 * repo_parse_owner_url:
 * @app: the #GctlApp instance
 * @url: the URL of an owner
 * @forced: the forge of --forge, or unknown
 * @out_forge_type: (out): the forge of the URL's host
 * @out_host: (out) (transfer full): that host
 * @out_owner: (out) (transfer full): the owner or group it names
 *
 * A URL that does
 * not say whom to ask, or for whose repositories, is refused: any
 * fallback would list another forge or the user's own account
 * (VENTURE #947).  No message prints a part of @url that was not
 * checked: it can hold a password or control characters.
 *
 * A host the config does not list is accepted with --forge, as a
 * checkout's remote is.  The request then goes to that host's own https
 * origin and carries no token, because the HTTP client sends the
 * forge-level token only to the forge's default_host, its ssh_host and
 * the forge-level api_url.
 *
 * Returns: %TRUE on success, %FALSE after printing the error
 */
static gboolean
repo_parse_owner_url(
	GctlApp        *app,
	const gchar    *url,
	GctlForgeType   forced,
	GctlForgeType  *out_forge_type,
	gchar         **out_host,
	gchar         **out_owner
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *host = NULL;
	GctlConfig *config;
	GctlForgeType forge_type;

	/* GLib's own message can repeat a part of the password */
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED_PATH, NULL);
	if (uri == NULL)
	{
		g_printerr("error: could not parse the URL; give it as "
		           "https://HOST/OWNER\n");
		return FALSE;
	}

	host = g_strdup(g_uri_get_host(uri));
	if (host == NULL || *host == '\0')
	{
		g_printerr("error: the URL has no host; give it as "
		           "https://HOST/OWNER\n");
		return FALSE;
	}
	if (!repo_list_host_is_plain(host))
	{
		g_printerr("error: the host of the URL is not a hostname: only "
		           "letters, digits, '.', '_' and '-' are allowed\n");
		return FALSE;
	}

	config = gctl_app_get_config(app);
	gctl_config_name_host_with_port(config, forced, url, &host);
	forge_type = repo_list_forge_for_host(config, host, forced);
	if (forge_type == GCTL_FORGE_TYPE_UNKNOWN)
		forge_type = forced;
	if (forge_type == GCTL_FORGE_TYPE_UNKNOWN)
	{
		g_printerr("error: host '%s' is not a configured forge; add it "
		           "under forges.<forge>.hosts in the config, or give "
		           "--forge\n", host);
		return FALSE;
	}
	if (forced != GCTL_FORGE_TYPE_UNKNOWN && forced != forge_type)
	{
		g_printerr("error: host '%s' is a %s host, but --forge (or "
		           "GITCTL_FORGE) is %s\n", host,
		           gctl_forge_type_to_string(forge_type),
		           gctl_forge_type_to_string(forced));
		return FALSE;
	}

	if (!gctl_cmd_host_has_address(config, forge_type, host))
	{
		const gchar *key;

		key = gctl_forge_type_to_string(forge_type);
		g_printerr("error: host '%s' has no api_url, and forges.%s."
		           "api_url is the address of the configured default_host. "
		           "Set "
		           "api_url on the entry of '%s' under forges.%s.hosts\n",
		           host, key, host, key);
		return FALSE;
	}

	if (!repo_list_url_has_dots(url))
	{
		g_autofree gchar *prefix = NULL;

		prefix = gctl_config_dup_web_prefix(config, forge_type, host);
		owner = repo_list_owner_from_path(
			gctl_skip_path_prefix(g_uri_get_path(uri), prefix),
			forge_type == GCTL_FORGE_TYPE_GITLAB);
	}
	if (owner == NULL)
	{
		g_printerr("error: the URL for host '%s' names no owner; give "
		           "it as https://%s/OWNER\n", host, host);
		return FALSE;
	}

	*out_forge_type = forge_type;
	*out_host = (gchar *)g_steal_pointer(&host);
	*out_owner = (gchar *)g_steal_pointer(&owner);
	return TRUE;
}

/*
 * repo_list_select_url:
 * @app: the #GctlApp instance
 * @url: the URL argument of "repo list"
 * @out_owner: (out) (transfer full): the owner or group it names
 *
 * Points the resolver at the host and forge of @url.
 *
 * Returns: %TRUE on success, %FALSE after printing the error
 */
static gboolean
repo_list_select_url(
	GctlApp      *app,
	const gchar  *url,
	gchar       **out_owner
){
	g_autofree gchar *host = NULL;
	GctlContextResolver *resolver;
	GctlForgeType forge_type;

	resolver = gctl_app_get_resolver(app);
	if (!repo_parse_owner_url(app, url,
	        gctl_context_resolver_get_forced_forge(resolver),
	        &forge_type, &host, out_owner))
		return FALSE;
	gctl_context_resolver_set_forced_forge(resolver, forge_type);
	gctl_context_resolver_set_forced_host(resolver, host);
	return TRUE;
}

/**
 * cmd_repo_list:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo list [owner | URL]".  Parses the options and
 * lists the repositories of the owner, on the host of the URL if one
 * was given.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_list(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	gint limit = 30;
	gchar *visibility = NULL;
	gchar *owner = NULL;
	gchar *language = NULL;
	gchar *topic = NULL;
	gchar *sort = NULL;
	gboolean use_pager = FALSE;
	gint ret;

	GOptionEntry entries[] = {
		{ "limit", 'l', 0, G_OPTION_ARG_INT, &limit,
		  "Maximum number of results (default: 30)", "N" },
		{ "visibility", 0, 0, G_OPTION_ARG_STRING, &visibility,
		  "Filter by visibility (public/private/internal/all)", "VIS" },
		{ "owner", 'O', 0, G_OPTION_ARG_STRING, &owner,
		  "List repos for a user or organization", "OWNER" },
		{ "language", 'L', 0, G_OPTION_ARG_STRING, &language,
		  "Filter by programming language", "LANG" },
		{ "topic", 0, 0, G_OPTION_ARG_STRING, &topic,
		  "Filter by topic/tag", "TOPIC" },
		{ "sort", 's', 0, G_OPTION_ARG_STRING, &sort,
		  "Sort by: name, created, updated, stars", "FIELD" },
		{ "pager", 0, 0, G_OPTION_ARG_NONE, &use_pager,
		  "Pipe output through $PAGER", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[owner] - list repositories", entries))
	{
		return 1;
	}

	if (argc > 2 || (argc == 2 && owner != NULL))
	{
		repo_print_extra("owner", argv[argc - 1]);
		return 1;
	}

	/*
	 * Accept owner as a positional arg for convenience:
	 *   gitctl repo list immutablue
	 *   gitctl repo list https://gitlab.com/immutablue
	 *   gitctl repo list https://git.podbielniak.com/zachpodbielniak
	 *
	 * An arg with "://" is a URL.  It names the host to ask as well
	 * as the owner, so it works from any checkout without --forge.
	 */
	if (owner == NULL && argc >= 2 && argv[1] != NULL &&
	    argv[1][0] != '-')
	{
		if (strstr(argv[1], "://") == NULL)
			owner = g_strdup(argv[1]);
		else if (!repo_list_select_url(app, argv[1], &owner))
		{
			g_free(visibility);
			g_free(language);
			g_free(topic);
			g_free(sort);
			return 1;
		}
	}

	if (owner != NULL && repo_list_has_dot_component(owner))
	{
		g_printerr("error: '.' and '..' cannot name an owner or a "
		           "group\n");
		g_free(owner);
		g_free(visibility);
		g_free(language);
		g_free(topic);
		g_free(sort);
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	{
		gchar *limit_str;

		limit_str = g_strdup_printf("%d", limit);
		g_hash_table_insert(params, g_strdup("limit"), limit_str);
	}

	if (visibility != NULL)
		g_hash_table_insert(params, g_strdup("visibility"),
		                    g_strdup(visibility));
	if (owner != NULL)
		g_hash_table_insert(params, g_strdup("owner"),
		                    g_strdup(owner));
	if (language != NULL)
		g_hash_table_insert(params, g_strdup("language"),
		                    g_strdup(language));
	if (topic != NULL)
		g_hash_table_insert(params, g_strdup("topic"),
		                    g_strdup(topic));
	if (sort != NULL)
		g_hash_table_insert(params, g_strdup("sort"),
		                    g_strdup(sort));

	if (use_pager)
		g_hash_table_insert(params, g_strdup("pager"), g_strdup("true"));

	ret = gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                            GCTL_VERB_LIST, NULL, params);

	g_free(visibility);
	g_free(owner);
	g_free(language);
	g_free(topic);
	g_free(sort);

	return ret;
}

/* ── Target repository ───────────────────────────────────────────────── */

/*
 * repo_select_target:
 * @app: the #GctlApp instance
 * @argc: argument count after option parsing
 * @argv: argument vector after option parsing; argv[0] is the verb
 * @required: whether the verb needs the OWNER/REPO argument
 *
 * Makes the verb act on its OWNER/REPO argument by forcing it on the
 * resolver, exactly as -R does, so that request paths and clone URLs
 * are built from it and not from the checkout (VENTURE #941).  Without
 * an argument the target stays the -R repository or the checkout's.
 * An argument that disagrees with -R is refused: guessing which one
 * was meant could delete the wrong repository.
 *
 * Returns: %TRUE on success, %FALSE after printing the error
 */
static gboolean
repo_select_target(
	GctlApp   *app,
	gint       argc,
	gchar    **argv,
	gboolean   required
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	GctlContextResolver *resolver;
	const gchar *forced_owner;
	const gchar *forced_repo;

	if (argc < 2 && !required)
		return TRUE;

	if (argc != 2)
	{
		if (argc < 2)
			g_printerr("error: repository identifier required "
			           "(owner/repo)\n");
		else
			repo_print_extra("repository", argv[2]);
		g_printerr("Usage: gitctl repo %s [options] %s\n", argv[0],
		           required ? "<owner/repo>" : "[owner/repo]");
		return FALSE;
	}

	if (!gctl_parse_repo_slug(argv[1], &owner, &repo, &error))
	{
		g_printerr("error: %s\n", error->message);
		return FALSE;
	}

	resolver = gctl_app_get_resolver(app);
	if (gctl_context_resolver_get_forced_repo(
	        resolver, &forced_owner, &forced_repo) &&
	    (g_strcmp0(owner, forced_owner) != 0 ||
	     g_strcmp0(repo, forced_repo) != 0))
	{
		g_autofree gchar *shown = NULL;
		g_autofree gchar *shown_forced = NULL;

		shown = gctl_arg_for_message(argv[1]);
		shown_forced = gctl_repo_for_message(
			forced_owner, forced_repo);
		g_printerr("error: argument '%s' and --repo (or GITCTL_REPO) "
		           "'%s' name different repositories\n",
		           shown, shown_forced);
		return FALSE;
	}

	gctl_context_resolver_set_forced_repo(resolver, owner, repo);
	return TRUE;
}

/* ── repo get ────────────────────────────────────────────────────────── */

/**
 * cmd_repo_get:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo get [owner/repo]".  Without an argument, shows
 * the repository of the current checkout.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_get(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;

	GOptionEntry entries[] = {
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[owner/repo] - view a repository", entries))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, FALSE))
		return 1;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                             GCTL_VERB_GET, NULL, params);
}

/* ── repo create ─────────────────────────────────────────────────────── */

/* Mirror-to option variables (used by cmd_repo_create) */
static gchar **opt_mirror_to = NULL;
static gchar **opt_mirror_branches = NULL;

/*
 * Normalized form of --mirror-branches, i.e. the comma-separated branch
 * filter applied to every push mirror this invocation configures.  It is
 * computed once after option parsing and shared by "repo create" and
 * "repo migrate", both of which set up mirrors through setup_mirror_to().
 */
static gchar *mirror_branch_filter = NULL;
static gchar *opt_token_github = NULL;
static gchar *opt_token_gitlab = NULL;
static gchar *opt_token_forgejo = NULL;
static gchar *opt_token_gitea = NULL;

/* ── Mirror setup helper ─────────────────────────────────────────────── */

/**
 * get_token_for_forge:
 * @forge_type: the destination forge type
 *
 * Returns the appropriate token for a given forge type based on the
 * --token-* options passed on the command line.
 *
 * Returns: (transfer none) (nullable): the token string, or %NULL
 */
static const gchar *
get_token_for_forge(GctlForgeType forge_type)
{
	switch (forge_type)
	{
		case GCTL_FORGE_TYPE_GITHUB:  return opt_token_github;
		case GCTL_FORGE_TYPE_GITLAB:  return opt_token_gitlab;
		case GCTL_FORGE_TYPE_FORGEJO: return opt_token_forgejo;
		case GCTL_FORGE_TYPE_GITEA:   return opt_token_gitea;
		default:                      return NULL;
	}
}

/*
 * repo_check_mirror_hosts:
 * @app: the #GctlApp instance
 * @urls: (nullable): the --mirror-to URLs
 *
 * Checks the tokens of the mirror destinations before the repository is
 * created.  A URL that does not parse is setup_mirror_to()'s to report.
 *
 * Returns: %FALSE after printing the error if the token that belongs to
 *     a destination cannot be used
 */
static gboolean
repo_check_mirror_hosts(
	GctlApp  *app,
	gchar   **urls
){
	gint i;

	for (i = 0; urls != NULL && urls[i] != NULL; i++)
	{
		g_autofree gchar *host = NULL;
		g_autofree gchar *owner = NULL;
		g_autofree gchar *repo = NULL;
		GctlForgeType forge_type;

		if (!gctl_cmd_parse_forge_url(app, urls[i], &host, &owner, &repo))
			continue;

		forge_type = gctl_config_get_forge_for_host(
			gctl_app_get_config(app), host);
		if (!gctl_cmd_check_host_token(app, forge_type, host) ||
		    (get_token_for_forge(forge_type) == NULL &&
		     !gctl_cmd_check_mirror_password(app, forge_type, host,
		                                     urls[i])))
			return FALSE;
	}

	return TRUE;
}

/*
 * repo_add_push_mirror:
 * @app: the #GctlApp instance
 * @context: the repository to mirror from
 * @url: the URL to push to
 * @username: (nullable): the user name for @url
 * @token: (nullable): the password for @url
 * @sync_on_commit: whether to sync on every push
 * @branch_filter: (nullable): comma-separated branch filter
 *
 * Adds a push mirror to the repository of @context.  The forge's module
 * builds the request, because the endpoints differ.
 *
 * Returns: %FALSE after printing the error if the mirror is not there, or
 *     not as it was asked for
 */
static gboolean
repo_add_push_mirror(
	GctlApp          *app,
	GctlForgeContext *context,
	const gchar      *url,
	const gchar      *username,
	const gchar      *token,
	gboolean          sync_on_commit,
	const gchar      *branch_filter
){
	g_autofree gchar *body = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	GctlForgeType forge_type;
	GctlForge *forge;
	const gchar *owner;
	const gchar *repo;
	const gchar *stderr_text;
	g_autofree gchar *shown_url = NULL;

	shown_url = gctl_url_for_message(url);
	forge_type = gctl_forge_context_get_forge_type(context);
	forge = gctl_module_manager_find_forge(
		gctl_app_get_module_manager(app), forge_type);
	if (forge == NULL)
	{
		g_printerr("error: no module for source forge %s, "
		           "cannot add push mirror\n",
		           gctl_forge_type_to_string(forge_type));
		return FALSE;
	}

	body = gctl_cmd_build_push_mirror_body(
		forge_type, url, username, token, "8h0m0s",
		sync_on_commit, branch_filter, gctl_app_get_dry_run(app));
	if (body == NULL)
	{
		g_printerr("error: push mirrors not supported on %s, "
		           "skipping mirror to %s\n",
		           gctl_forge_type_to_string(forge_type), shown_url);
		return FALSE;
	}

	owner = gctl_forge_context_get_owner(context);
	repo = gctl_forge_context_get_repo_name(context);
	if (owner == NULL || repo == NULL)
	{
		g_printerr("error: cannot determine owner/repo for "
		           "push mirror, skipping mirror to %s\n", shown_url);
		return FALSE;
	}

	if (gctl_app_get_verbose(app))
	{
		g_autofree gchar *shown_repo = NULL;

		shown_repo = gctl_repo_for_message(owner, repo);
		g_printerr("note: adding push mirror on %s\n", shown_repo);
	}

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("body"),
	                    (gchar *)g_steal_pointer(&body));
	result = gctl_cmd_forge_call(
		app, forge, context,
		GCTL_RESOURCE_KIND_MIRROR, GCTL_VERB_CREATE, params, &error);

	if (result == NULL)
	{
		g_printerr("error: push mirror setup failed for %s: %s\n",
		           shown_url, error != NULL ? error->message
		                                    : "unknown error");
		return FALSE;
	}

	if (gctl_command_result_get_exit_code(result) != 0)
	{
		stderr_text = gctl_command_result_get_stderr(result);
		g_printerr("error: push mirror setup failed for %s",
		           shown_url);
		if (stderr_text != NULL && stderr_text[0] != '\0')
			g_printerr(": %s", stderr_text);
		g_printerr("\n");
		return FALSE;
	}

	if (!gctl_cmd_check_change_answer(result) ||
	    !gctl_cmd_check_mirror_branches(forge_type, params, result))
		return FALSE;

	if (gctl_app_get_verbose(app) && !gctl_app_get_dry_run(app))
		g_printerr("note: push mirror to %s configured successfully\n",
		           shown_url);
	return TRUE;
}

/**
 * setup_mirror_to:
 * @app: the #GctlApp instance
 * @mirror_url: the destination mirror URL
 * @source_context: the source forge context (the repo we just created)
 * @sync_on_commit: whether to sync on every push
 * @visibility: what the destination has to be
 * @branch_filter: (nullable): comma-separated branch filter, e.g.
 *     "master,hotfix*"; %NULL mirrors every branch
 * @source_is_empty: whether the source has no code yet; the destination
 *     has to be a new repository then
 *
 * Sets up a push mirror from the source repository to the destination
 * specified by @mirror_url.  This involves:
 *
 * 1. Parsing the mirror URL to extract host, owner, and repo
 * 2. Looking up the destination forge type from config
 * 3. Creating the destination and seeing to its visibility, see
 *    gctl_cmd_prepare_mirror_destination()
 * 4. Adding a push mirror on the source forge pointing to the dest
 *
 * Returns: %FALSE after printing the error if there is no mirror
 */
static gboolean
setup_mirror_to(
	GctlApp          *app,
	const gchar      *mirror_url,
	GctlForgeContext *source_context,
	gboolean          sync_on_commit,
	GctlDestVisibility visibility,
	const gchar      *branch_filter,
	gboolean          source_is_empty
){
	GctlConfig *config;
	g_autofree gchar *shown_url = NULL;
	g_autofree gchar *dest_host = NULL;
	g_autofree gchar *dest_owner = NULL;
	g_autofree gchar *dest_repo = NULL;
	GctlForgeType dest_forge_type;
	GctlForge *dest_forge;
	g_autofree gchar *token = NULL;
	g_autofree gchar *instead = NULL;

	config = gctl_app_get_config(app);
	shown_url = gctl_url_for_message(mirror_url);

	/* Step 1: Parse the mirror URL */
	if (!gctl_cmd_parse_forge_url(app, mirror_url, &dest_host, &dest_owner,
	                               &dest_repo))
	{
		g_printerr("error: could not parse mirror URL '%s', skipping: "
		           "%s\n", shown_url, GCTL_CMD_MIRROR_URL_RULE);
		return FALSE;
	}

	if (gctl_app_get_verbose(app))
		g_printerr("note: setting up mirror to %s/%s on %s\n",
		           dest_owner, dest_repo, dest_host);

	/* Step 2: Look up dest forge type */
	dest_forge_type = gctl_config_get_forge_for_host(config, dest_host);
	if (dest_forge_type == GCTL_FORGE_TYPE_UNKNOWN)
	{
		if (visibility == GCTL_DEST_VISIBILITY_PRIVATE)
			g_printerr("error: cannot check that %s/%s on %s is "
			           "private: unknown forge for host '%s'. Add "
			           "the host to forges.<name>.hosts in the "
			           "config, or add the mirror without a check "
			           "with 'mirror add --no-create-repo'\n",
			           dest_owner, dest_repo, dest_host, dest_host);
		else
			g_printerr("error: unknown forge for host '%s', "
			           "skipping mirror. Add the host to "
			           "forges.<name>.hosts in the config, or use "
			           "'mirror add'\n", dest_host);
		return FALSE;
	}

	dest_forge = gctl_module_manager_find_forge(
		gctl_app_get_module_manager(app), dest_forge_type);
	if (dest_forge == NULL)
	{
		g_printerr("error: no module for %s, skipping mirror to "
		           "%s/%s on %s\n",
		           gctl_forge_type_to_string(dest_forge_type),
		           dest_owner, dest_repo, dest_host);
		return FALSE;
	}

	/* Step 3: Create the dest repo */
	if (!gctl_cmd_prepare_mirror_destination(
	        app, dest_forge, mirror_url,
	        dest_host, dest_owner, dest_repo, visibility,
	        source_context, source_is_empty))
		return FALSE;

	/*
	 * Step 4: Add push mirror on the SOURCE forge.  Auto-detect the
	 * username from the destination URL's owner and the token from the
	 * per-forge flag, else from the destination host's credentials.
	 * This matches the behavior of gitctl mirror add.
	 */
	token = g_strdup(get_token_for_forge(dest_forge_type));
	instead = g_strdup_printf("give it with --token-%s",
		gctl_forge_type_to_string(dest_forge_type));
	if (token == NULL &&
	    !gctl_cmd_choose_mirror_password(app, dest_forge_type, dest_host,
	                                     mirror_url, instead, &token))
	{
		g_printerr("error: skipping mirror to %s\n", shown_url);
		return FALSE;
	}
	return repo_add_push_mirror(app, source_context, mirror_url,
	                            dest_owner, token, sync_on_commit,
	                            branch_filter);
}

/*
 * repo_setup_mirrors:
 * @app: the #GctlApp instance
 * @urls: (nullable): the --mirror-to URLs
 * @created: the context of the new repository
 * @sync_on_commit: whether to sync on every push
 * @make_private: whether the destinations have to be private
 * @make_public: whether to create destination repos as public
 * @branch_filter: (nullable): comma-separated branch filter
 * @is_empty: whether the new repository has no code yet
 *
 * Runs setup_mirror_to() for every URL, also after one was refused.
 * Without @make_private and @make_public the destinations follow the new
 * repository, which its forge is asked for: one that is not public must
 * not be mirrored to a public one.
 *
 * Returns: %FALSE after printing what was not done if one was refused
 */
static gboolean
repo_setup_mirrors(
	GctlApp           *app,
	gchar            **urls,
	GctlForgeContext  *created,
	gboolean           sync_on_commit,
	gboolean           make_private,
	gboolean           make_public,
	const gchar       *branch_filter,
	gboolean           is_empty
){
	g_autoptr(GString) refused = NULL;
	g_autofree gchar *shown_repo = NULL;
	GctlDestVisibility visibility;
	gint i;

	if (urls == NULL || urls[0] == NULL)
		return TRUE;
	/* private wins over public */
	visibility = make_private ? GCTL_DEST_VISIBILITY_PRIVATE
		: make_public ? GCTL_DEST_VISIBILITY_PUBLIC
		: GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW;
	if (visibility == GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW)
	{
		g_autofree gchar *reason = NULL;
		GctlForge *forge;

		forge = gctl_module_manager_find_forge(
			gctl_app_get_module_manager(app),
			gctl_forge_context_get_forge_type(created));
		if (forge != NULL &&
		    gctl_cmd_get_repo_visibility(app, forge, created,
		                                 &reason) ==
		    GCTL_REPO_VISIBILITY_PUBLIC)
			visibility = GCTL_DEST_VISIBILITY_PUBLIC_IF_NEW;
		if (reason != NULL && !gctl_app_get_dry_run(app))
			g_printerr("warning: could not read the visibility of "
			           "the new repository (%s); the mirrors have "
			           "to be private\n", reason);
	}

	refused = g_string_new(NULL);
	for (i = 0; urls != NULL && urls[i] != NULL; i++)
	{
		g_autofree gchar *shown_url = NULL;

		if (setup_mirror_to(app, urls[i], created, sync_on_commit,
		                    visibility, branch_filter, is_empty))
			continue;
		shown_url = gctl_url_for_message(urls[i]);
		g_string_append_printf(refused, "%spush mirror to %s",
			refused->len > 0 ? ", " : "", shown_url);
	}
	if (refused->len == 0)
		return TRUE;

	shown_repo = gctl_repo_for_message(
		gctl_forge_context_get_owner(created),
		gctl_forge_context_get_repo_name(created));
	/* in a dry run there is no repository */
	if (gctl_app_get_dry_run(app))
		g_printerr("error: would not be done: %s\n", refused->str);
	else
		g_printerr("error: repository '%s' WAS created. "
		           "Not done: %s\n", shown_repo, refused->str);
	return FALSE;
}

/*
 * repo_ensure_created_visibility:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @created: the context of the new repository
 * @want_private: %TRUE for private, %FALSE for public
 * @pending: (nullable): the steps after this one, for the error message
 *
 * The visibility of the repository that was just created.  One that has
 * to be private and is not confirmed to be is an error, and the caller
 * must stop: the next steps would bring code there.
 *
 * Returns: %FALSE after printing that error
 */
static gboolean
repo_ensure_created_visibility(
	GctlApp          *app,
	GctlForge        *forge,
	GctlForgeContext *created,
	gboolean          want_private,
	const gchar      *pending
){
	g_autofree gchar *reason = NULL;
	g_autofree gchar *shown_repo = NULL;
	g_autofree gchar *shown_host = NULL;
	const gchar *host;

	if (gctl_cmd_ensure_repo_visibility(
	        app, forge, created, want_private, &reason))
		return TRUE;

	shown_repo = gctl_repo_for_message(
		gctl_forge_context_get_owner(created),
		gctl_forge_context_get_repo_name(created));
	host = gctl_forge_context_get_host(created);
	if (host == NULL)
		host = gctl_forge_type_to_string(
			gctl_forge_context_get_forge_type(created));
	shown_host = gctl_arg_for_message(host);

	if (!want_private)
	{
		g_printerr("warning: %s on %s is not confirmed public: "
		           "%s\n", shown_repo, shown_host, reason);
		return TRUE;
	}

	g_printerr("error: repository '%s' on %s WAS created, but is not "
	           "confirmed private: %s.%s%s\n",
	           shown_repo, shown_host, reason,
	           pending != NULL ? " Not done: " : "",
	           pending != NULL ? pending : "");
	return FALSE;
}

/* ── repo create: where the repository is ────────────────────────────── */

/* the owner a dry run shows when neither the user nor a response says */
#define REPO_OWNER_PLACEHOLDER "OWNER"

/*
 * json_string_member:
 * @obj: (nullable): a JSON object
 * @member: member name
 *
 * Returns: (transfer none) (nullable): the member's value if it is a
 *     non-empty string
 */
static const gchar *
json_string_member(
	JsonObject  *obj,
	const gchar *member
){
	JsonNode *node;
	const gchar *value;

	node = (obj != NULL) ? json_object_get_member(obj, member) : NULL;
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;

	value = json_node_get_string(node);
	return (value != NULL && *value != '\0') ? value : NULL;
}

/*
 * json_object_member:
 * @obj: a JSON object
 * @member: member name
 *
 * Returns: (transfer none) (nullable): the member if it is an object
 */
static JsonObject *
json_object_member(
	JsonObject  *obj,
	const gchar *member
){
	JsonNode *node;

	node = json_object_get_member(obj, member);
	return (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
		? json_node_get_object(node) : NULL;
}

/*
 * repo_parse_created:
 * @response: the forge's answer to the create request
 * @out_owner: (out) (transfer full): owner or nested namespace
 * @inout_repo: (inout) (transfer full): the name asked for, replaced by
 *     the one the forge gave (GitHub and GitLab rewrite some names)
 *
 * Reads where the repository was created.  GitLab answers with
 * path_with_namespace and namespace.full_path; GitHub, Forgejo and
 * Gitea with full_name and owner.login.
 *
 * Returns: %TRUE if @response names the owner
 */
static gboolean
repo_parse_created(
	const gchar  *response,
	gchar       **out_owner,
	gchar       **inout_repo
){
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	JsonNode *root;
	JsonObject *obj;
	const gchar *text;

	parser = json_parser_new();
	if (response == NULL ||
	    !json_parser_load_from_data(parser, response, -1, NULL))
		return FALSE;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return FALSE;
	obj = json_node_get_object(root);

	/* the whole path, when there is one */
	text = json_string_member(obj, "path_with_namespace");
	if (text == NULL)
		text = json_string_member(obj, "full_name");
	if (text != NULL && gctl_parse_repo_slug(text, &owner, &repo, NULL))
	{
		*out_owner = (gchar *)g_steal_pointer(&owner);
		g_free(*inout_repo);
		*inout_repo = (gchar *)g_steal_pointer(&repo);
		return TRUE;
	}

	/* otherwise the owner alone */
	text = json_string_member(
		json_object_member(obj, "namespace"), "full_path");
	if (text == NULL)
		text = json_string_member(
			json_object_member(obj, "owner"), "login");
	if (text == NULL)
		return FALSE;

	*out_owner = g_strdup(text);
	return TRUE;
}

/*
 * repo_note_owner_is_org:
 * @owner: an owner gctl_cmd_owner_is_org() accepted
 * @advice: what to do when it is the user's own account
 *
 * Explains a failed create: the owner may be a user after all.
 */
static void
repo_note_owner_is_org(
	const gchar *owner,
	const gchar *advice
){
	g_autofree gchar *shown = NULL;

	shown = gctl_arg_for_message(owner);
	g_printerr("note: '%s' was taken as an organization or group. "
	           "For your own account %s.\n", shown, advice);
}

/*
 * repo_create_target:
 * @app: the #GctlApp instance
 * @arg: the NAME or OWNER/NAME argument
 * @out_owner: (out) (transfer full) (nullable): the owner the user
 *     named, or %NULL for the authenticated user
 * @out_repo: (out) (transfer full): the repository name
 *
 * Splits the argument and reconciles it with -R by the rule of the
 * other repo verbs: both must name the same repository.
 *
 * Returns: %TRUE on success, %FALSE after printing the error
 */
static gboolean
repo_create_target(
	GctlApp      *app,
	const gchar  *arg,
	gchar       **out_owner,
	gchar       **out_repo
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	const gchar *forced_owner;
	const gchar *forced_repo;

	if (strchr(arg, '/') == NULL)
	{
		repo = g_strdup(arg);
	}
	else if (!gctl_parse_repo_slug(arg, &owner, &repo, &error))
	{
		g_printerr("error: %s\n", error->message);
		return FALSE;
	}

	if (gctl_context_resolver_get_forced_repo(
	        gctl_app_get_resolver(app), &forced_owner, &forced_repo))
	{
		if (g_strcmp0(repo, forced_repo) != 0 ||
		    (owner != NULL && g_strcmp0(owner, forced_owner) != 0))
		{
			g_autofree gchar *shown = NULL;
			g_autofree gchar *shown_forced = NULL;

			shown = gctl_arg_for_message(arg);
			shown_forced = gctl_repo_for_message(
				forced_owner, forced_repo);
			g_printerr("error: argument '%s' and --repo (or "
			           "GITCTL_REPO) '%s' name different "
			           "repositories\n", shown, shown_forced);
			return FALSE;
		}
		if (owner == NULL)
			owner = g_strdup(forced_owner);
	}

	*out_owner = (gchar *)g_steal_pointer(&owner);
	*out_repo = (gchar *)g_steal_pointer(&repo);
	return TRUE;
}

/*
 * repo_created_context:
 * @app: the #GctlApp instance
 * @context: the context the create request was sent with
 * @result: the successful create result
 * @asked_owner: (nullable): the owner the user named
 * @sent_owner: whether the request itself was addressed to @asked_owner
 * @repo: the repository name asked for
 * @pending: (nullable): the steps still to do, for the error message
 *
 * The context of the repository that now exists.  Its owner is the one
 * in the response and never the checkout's (VENTURE #942).  Without
 * one in the response, only a request addressed to an owner tells;
 * otherwise the caller must stop, because the next steps would change
 * a guessed repository.
 *
 * A dry run has no response.  It shows the owner asked for, else
 * GITCTL_USER, else a placeholder.
 *
 * Returns: (transfer full) (nullable): the context, or %NULL after
 *     printing the error
 */
static GctlForgeContext *
repo_created_context(
	GctlApp                 *app,
	GctlForgeContext        *context,
	const GctlCommandResult *result,
	const gchar             *asked_owner,
	gboolean                 sent_owner,
	const gchar             *repo,
	const gchar             *pending
){
	g_autofree gchar *owner = NULL;
	g_autofree gchar *name = NULL;
	GctlForgeContext *created;

	name = g_strdup(repo);

	if (gctl_app_get_dry_run(app))
	{
		const gchar *user;

		/* the first name, of several */
		user = gctl_cmd_own_accounts();
		if (asked_owner != NULL)
			owner = g_strdup(asked_owner);
		else if (*user != '\0' && *user != ',')
			owner = g_strndup(user, strcspn(user, ", "));
		else
		{
			owner = g_strdup(REPO_OWNER_PLACEHOLDER);
			g_printerr("note: %s stands for the account the forge "
			           "creates the repository in; set GITCTL_USER "
			           "to show it\n", owner);
		}
	}
	else if (!repo_parse_created(
	             gctl_command_result_get_stdout(result), &owner, &name))
	{
		/* a sign-in page with 200 created nothing */
		if (!gctl_cmd_check_change_answer(result))
			return NULL;
		if (!sent_owner)
		{
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(repo);
			g_printerr("error: repository '%s' WAS created, but the "
			           "response does not say under which owner.%s%s\n",
			           shown, pending != NULL ? " Not done: " : "",
			           pending != NULL ? pending : "");
			return NULL;
		}
		owner = g_strdup(asked_owner);
	}
	else if (asked_owner != NULL &&
	         g_ascii_strcasecmp(owner, asked_owner) != 0)
	{
		g_autofree gchar *shown = NULL;
		g_autofree gchar *shown_asked = NULL;

		shown = gctl_repo_for_message(owner, name);
		shown_asked = gctl_arg_for_message(asked_owner);
		g_printerr("error: the repository WAS created, but as '%s' "
		           "and not under '%s'.%s%s\n",
		           shown, shown_asked,
		           pending != NULL ? " Not done: " : "",
		           pending != NULL ? pending : "");
		return NULL;
	}

	created = gctl_forge_context_new(
		gctl_forge_context_get_forge_type(context),
		gctl_forge_context_get_remote_url(context),
		owner, name,
		gctl_forge_context_get_host(context));
	gctl_forge_context_set_api_base(
		created, gctl_forge_context_get_api_base(context));
	return created;
}

/*
 * repo_clone_created:
 * @app: the #GctlApp instance
 * @created: the context of the new repository
 * @use_ssh: clone over SSH instead of HTTPS
 * @branch: (nullable): the default branch
 *
 * Clones the new repository into the current directory.  An empty
 * repository gets git's own init.defaultBranch, so HEAD is pointed at
 * @branch for the first commit to land there.
 *
 * Returns: %FALSE after printing why there is no clone
 */
static gboolean
repo_clone_created(
	GctlApp          *app,
	GctlForgeContext *created,
	gboolean          use_ssh,
	const gchar      *branch
){
	g_autofree gchar *url = NULL;
	g_autofree gchar *shown_url = NULL;
	g_autofree gchar *ref = NULL;
	g_autoptr(GSubprocess) clone_proc = NULL;
	g_autoptr(GSubprocess) head_proc = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *repo;

	repo = gctl_forge_context_get_repo_name(created);
	if (gctl_forge_context_get_host(created) == NULL)
	{
		g_printerr("warning: could not determine clone URL: the forge "
		           "has no default_host\n");
		return FALSE;
	}
	url = gctl_cmd_build_clone_url(
		gctl_app_get_config(app),
		gctl_forge_context_get_forge_type(created),
		gctl_forge_context_get_host(created),
		gctl_forge_context_get_owner(created), repo, use_ssh);

	/* the host is the config's, which may be written as a URL */
	shown_url = gctl_arg_for_message(url);
	if (gctl_app_get_dry_run(app))
	{
		g_print("[dry-run] 'git' 'clone' '%s'\n", shown_url);
		return TRUE;
	}

	g_printerr("Cloning %s...\n", shown_url);
	clone_proc = g_subprocess_new(
		G_SUBPROCESS_FLAGS_NONE, &error, "git", "clone", url, NULL);
	if (clone_proc == NULL)
	{
		g_printerr("error: the repository WAS created, but git clone "
		           "could not be started: %s\n", error->message);
		return FALSE;
	}

	/*
	 * Stop here on failure: ./REPO may be another repository that was
	 * already there, or a directory of the current checkout, and its
	 * HEAD is not ours to move.
	 */
	if (!g_subprocess_wait_check(clone_proc, NULL, NULL))
	{
		g_printerr("error: clone failed; the repository WAS created\n");
		return FALSE;
	}

	if (branch == NULL)
		return TRUE;
	ref = g_strdup_printf("refs/heads/%s", branch);
	head_proc = g_subprocess_new(
		G_SUBPROCESS_FLAGS_STDERR_SILENCE |
		G_SUBPROCESS_FLAGS_STDOUT_SILENCE,
		NULL, "git", "-C", repo, "symbolic-ref", "HEAD", ref, NULL);
	if (head_proc != NULL)
		g_subprocess_wait(head_proc, NULL, NULL);
	return TRUE;
}

/**
 * cmd_repo_create:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo create [owner/]<name>".  Parses --private,
 * --description, --clone, --mirror-to, and --token-* options.
 *
 * The steps after creation (default branch, visibility, push mirrors,
 * clone) all act on the one context repo_created_context() returns.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_create(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GctlForgeContext) created = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GString) pending = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo_name = NULL;
	gsize after_visibility;
	GctlForge *forge = NULL;
	const gchar *branch;
	gboolean sent_owner;
	gboolean is_private = FALSE;
	gboolean is_public = FALSE;
	gchar *description = NULL;
	gchar *default_branch = NULL;
	gboolean clone_after = FALSE;
	gboolean clone_ssh = FALSE;
	gboolean sync_on_commit = FALSE;
	gint ret;

	/* Reset mirror-to statics for safety */
	opt_mirror_to = NULL;
	opt_mirror_branches = NULL;
	g_clear_pointer(&mirror_branch_filter, g_free);
	opt_token_github = NULL;
	opt_token_gitlab = NULL;
	opt_token_forgejo = NULL;
	opt_token_gitea = NULL;

	GOptionEntry entries[] = {
		{ "private", 'p', 0, G_OPTION_ARG_NONE, &is_private,
		  "Create as private repository", NULL },
		{ "public", 0, 0, G_OPTION_ARG_NONE, &is_public,
		  "Create as public repository", NULL },
		{ "description", 'd', 0, G_OPTION_ARG_STRING, &description,
		  "Repository description", "DESC" },
		{ "default-branch", 'b', 0, G_OPTION_ARG_STRING, &default_branch,
		  "Default branch name (default: from config or forge default)",
		  "BRANCH" },
		{ "clone", 'c', 0, G_OPTION_ARG_NONE, &clone_after,
		  "Clone the repo after creating (HTTPS)", NULL },
		{ "clone-ssh", 0, 0, G_OPTION_ARG_NONE, &clone_ssh,
		  "Clone the repo after creating (SSH)", NULL },
		{ "mirror-to", 0, 0, G_OPTION_ARG_STRING_ARRAY, &opt_mirror_to,
		  "Push mirror to this URL after creation (repeatable)", "URL" },
		{ "mirror-branches", 0, 0, G_OPTION_ARG_STRING_ARRAY,
		  &opt_mirror_branches,
		  "Only mirror these branches; comma-separated, globs allowed "
		  "(e.g. 'master,fix/*'). Default: all branches", "LIST" },
		{ "sync-on-commit", 0, 0, G_OPTION_ARG_NONE, &sync_on_commit,
		  "Sync mirrors on every push", NULL },
		{ "token-github", 0, 0, G_OPTION_ARG_STRING, &opt_token_github,
		  "GitHub token for mirror destination", "TOKEN" },
		{ "token-gitlab", 0, 0, G_OPTION_ARG_STRING, &opt_token_gitlab,
		  "GitLab token for mirror destination", "TOKEN" },
		{ "token-forgejo", 0, 0, G_OPTION_ARG_STRING, &opt_token_forgejo,
		  "Forgejo token for mirror destination", "TOKEN" },
		{ "token-gitea", 0, 0, G_OPTION_ARG_STRING, &opt_token_gitea,
		  "Gitea token for mirror destination", "TOKEN" },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[owner/]<name> - create a repository", entries))
	{
		return 1;
	}

	if (argc < 2)
	{
		g_printerr("error: repository name required\n");
		g_printerr("Usage: gitctl repo create [owner/]<name> "
		           "[options]\n");
		return 1;
	}

	if (argc > 2)
	{
		repo_print_extra("repository", argv[2]);
		return 1;
	}

	if (!repo_create_target(app, argv[1], &owner, &repo_name))
		return 1;
	ret = 1;
	if (!repo_check_mirror_hosts(app, opt_mirror_to))
		goto out;

	/* Collapse every --mirror-branches occurrence into one filter */
	mirror_branch_filter = gctl_cmd_normalize_branch_filter(
	    opt_mirror_branches);

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	g_hash_table_insert(params, g_strdup("name"), g_strdup(repo_name));

	if (is_private)
		g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));
	if (is_public)
		g_hash_table_insert(params, g_strdup("public"), g_strdup("true"));

	if (description != NULL)
		g_hash_table_insert(params, g_strdup("description"),
		                    g_strdup(description));

	/*
	 * Default branch: --default-branch overrides config, which
	 * overrides the forge's default (usually "main").
	 */
	branch = default_branch;
	if (branch == NULL)
		branch = gctl_config_get_default_branch(
			gctl_app_get_config(app));

	/*
	 * The request path takes the owner from the context, so it goes
	 * on the resolver; left alone, that would be the checkout's.
	 */
	sent_owner = gctl_cmd_owner_is_org(owner);
	if (sent_owner)
	{
		g_hash_table_insert(params, g_strdup("owner"),
		                    g_strdup(owner));
		gctl_context_resolver_set_forced_repo(
			gctl_app_get_resolver(app), owner, repo_name);
	}

	context = gctl_cmd_resolve_context(app, &forge);
	if (context == NULL ||
	    !gctl_cmd_check_host_token(app,
	                               gctl_forge_context_get_forge_type(context),
	                               gctl_forge_context_get_host(context)))
		goto out;
	if (opt_mirror_to != NULL &&
	    !gctl_cmd_check_push_mirrors(
	        gctl_forge_context_get_forge_type(context),
	        opt_mirror_branches, "--mirror-branches"))
		goto out;

	result = gctl_cmd_send_verb(app, forge, context,
		GCTL_RESOURCE_KIND_REPO, GCTL_VERB_CREATE, params);
	if (result == NULL)
	{
		if (sent_owner)
			repo_note_owner_is_org(owner,
				"leave the owner out, or set GITCTL_USER to it");
		goto out;
	}

	/* the steps left; with none, only an owner asked for is checked */
	pending = g_string_new(NULL);
	if (branch != NULL)
		g_string_append(pending, ", default branch");
	if (is_public || is_private)
		g_string_append(pending, ", visibility");
	after_visibility = pending->len;
	if (opt_mirror_to != NULL)
		g_string_append(pending, ", push mirrors");
	if (clone_after || clone_ssh)
		g_string_append(pending, ", clone");

	/* with steps left or an owner, the check below says more */
	if (pending->len == 0 && owner == NULL &&
	    !gctl_cmd_check_change_answer(result))
		goto out;
	if (!gctl_app_get_dry_run(app))
		gctl_cmd_print_change_answer(app, forge,
			GCTL_RESOURCE_KIND_REPO, result);
	if (pending->len == 0 &&
	    (owner == NULL || gctl_app_get_dry_run(app)))
	{
		ret = 0;
		goto out;
	}

	created = repo_created_context(app, context, result, owner,
	                               sent_owner, repo_name,
	                               pending->len > 0 ? pending->str + 2
	                                                : NULL);
	if (created == NULL)
		goto out;
	ret = 0;

	/*
	 * The default branch is a separate edit once the repository exists.
	 * GitHub refuses it while there is no such branch, so only one that
	 * was asked for on the command line makes the command fail.
	 */
	if (branch != NULL)
	{
		g_autoptr(GHashTable) edit_params = NULL;
		g_autoptr(GctlCommandResult) edit_result = NULL;
		g_autoptr(GError) edit_error = NULL;

		edit_params = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, g_free);
		g_hash_table_insert(edit_params, g_strdup("default_branch"),
		                    g_strdup(branch));
		edit_result = gctl_cmd_forge_call(app, forge, created,
			GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT,
			edit_params, &edit_error);
		if (edit_result == NULL ||
		    gctl_command_result_get_exit_code(edit_result) != 0)
		{
			g_autofree gchar *shown = NULL;
			const gchar *reason;

			reason = edit_result != NULL
				? gctl_command_result_get_stderr(edit_result)
				: edit_error != NULL ? edit_error->message : NULL;
			shown = gctl_arg_for_message(branch);
			g_printerr("%s: the repository WAS created, but its "
			           "default branch was not set to '%s': %s\n",
			           default_branch != NULL ? "error" : "warning",
			           shown, reason != NULL && reason[0] != '\0'
			               ? reason : "the forge refused it");
			if (default_branch != NULL)
				ret = 1;
		}
	}

	/*
	 * The create request only says "private"; --public relies on the
	 * forge's default, which may still be private.
	 */
	if ((is_public || is_private) &&
	    !repo_ensure_created_visibility(
	        app, forge, created, is_private,
	        pending->len > after_visibility
	            ? pending->str + after_visibility + 2 : NULL))
	{
		ret = 1;
		goto out;
	}

	if (!repo_setup_mirrors(app, opt_mirror_to, created, sync_on_commit,
	                        is_private, is_public, mirror_branch_filter,
	                        TRUE))
		ret = 1;

	if ((clone_after || clone_ssh) &&
	    !repo_clone_created(app, created, clone_ssh, branch))
		ret = 1;

out:
	g_free(description);
	g_free(default_branch);
	g_strfreev(opt_mirror_to);
	g_strfreev(opt_mirror_branches);
	g_clear_pointer(&mirror_branch_filter, g_free);
	g_free(opt_token_github);
	g_free(opt_token_gitlab);
	g_free(opt_token_forgejo);
	g_free(opt_token_gitea);

	/* Reset statics */
	opt_mirror_to = NULL;
	opt_mirror_branches = NULL;
	opt_token_github = NULL;
	opt_token_gitlab = NULL;
	opt_token_forgejo = NULL;
	opt_token_gitea = NULL;

	return ret;
}

/* ── repo edit ────────────────────────────────────────────────────────── */

/**
 * cmd_repo_edit:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo edit [owner/repo] [options]".  Edits repository
 * settings such as visibility, description, default branch, and feature
 * toggles, of the current checkout's repository without an argument.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_edit(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gchar *description = NULL;
	gchar *visibility = NULL;
	gchar *default_branch = NULL;
	gchar *homepage = NULL;
	gboolean enable_issues = FALSE;
	gboolean disable_issues = FALSE;
	gboolean enable_wiki = FALSE;
	gboolean disable_wiki = FALSE;
	gboolean enable_projects = FALSE;
	gboolean disable_projects = FALSE;
	gboolean archive = FALSE;
	gboolean unarchive = FALSE;
	gint ret;

	GOptionEntry entries[] = {
		{ "description", 'd', 0, G_OPTION_ARG_STRING, &description,
		  "Repository description", "DESC" },
		{ "visibility", 0, 0, G_OPTION_ARG_STRING, &visibility,
		  "Visibility: public, private, or internal", "VIS" },
		{ "default-branch", 0, 0, G_OPTION_ARG_STRING, &default_branch,
		  "Default branch name", "BRANCH" },
		{ "homepage", 0, 0, G_OPTION_ARG_STRING, &homepage,
		  "Repository homepage URL", "URL" },
		{ "enable-issues", 0, 0, G_OPTION_ARG_NONE, &enable_issues,
		  "Enable issues", NULL },
		{ "disable-issues", 0, 0, G_OPTION_ARG_NONE, &disable_issues,
		  "Disable issues", NULL },
		{ "enable-wiki", 0, 0, G_OPTION_ARG_NONE, &enable_wiki,
		  "Enable wiki", NULL },
		{ "disable-wiki", 0, 0, G_OPTION_ARG_NONE, &disable_wiki,
		  "Disable wiki", NULL },
		{ "enable-projects", 0, 0, G_OPTION_ARG_NONE, &enable_projects,
		  "Enable projects", NULL },
		{ "disable-projects", 0, 0, G_OPTION_ARG_NONE, &disable_projects,
		  "Disable projects", NULL },
		{ "archive", 0, 0, G_OPTION_ARG_NONE, &archive,
		  "Archive the repository", NULL },
		{ "unarchive", 0, 0, G_OPTION_ARG_NONE, &unarchive,
		  "Unarchive the repository", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[owner/repo] - edit repository settings", entries))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, FALSE))
		return 1;

	/* At least one option must be specified */
	if (description == NULL && visibility == NULL &&
	    default_branch == NULL && homepage == NULL &&
	    !enable_issues && !disable_issues &&
	    !enable_wiki && !disable_wiki &&
	    !enable_projects && !disable_projects &&
	    !archive && !unarchive)
	{
		g_printerr("error: at least one setting must be specified\n");
		g_printerr("Usage: gitctl repo edit [owner/repo] [options]\n");
		g_printerr("  -d, --description DESC    Set description\n");
		g_printerr("  --visibility VIS          Set public/private/internal\n");
		g_printerr("  --default-branch BRANCH   Set default branch\n");
		g_printerr("  --homepage URL            Set homepage URL\n");
		g_printerr("  --enable-issues           Enable issues\n");
		g_printerr("  --disable-issues          Disable issues\n");
		g_printerr("  --enable-wiki             Enable wiki\n");
		g_printerr("  --disable-wiki            Disable wiki\n");
		g_printerr("  --enable-projects         Enable projects\n");
		g_printerr("  --disable-projects        Disable projects\n");
		g_printerr("  --archive                 Archive the repository\n");
		g_printerr("  --unarchive               Unarchive the repository\n");
		return 1;
	}

	if ((enable_issues && disable_issues) ||
	    (enable_wiki && disable_wiki) ||
	    (enable_projects && disable_projects) || (archive && unarchive))
	{
		g_printerr("error: --enable-... and --disable-... of the same "
		           "feature, or --archive and --unarchive, exclude each "
		           "other\n");
		g_free(description);
		g_free(visibility);
		g_free(default_branch);
		g_free(homepage);
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	if (description != NULL)
		g_hash_table_insert(params, g_strdup("description"),
		                    g_strdup(description));
	if (visibility != NULL)
		g_hash_table_insert(params, g_strdup("visibility"),
		                    g_strdup(visibility));
	if (default_branch != NULL)
		g_hash_table_insert(params, g_strdup("default_branch"),
		                    g_strdup(default_branch));
	if (homepage != NULL)
		g_hash_table_insert(params, g_strdup("homepage"),
		                    g_strdup(homepage));
	if (enable_issues)
		g_hash_table_insert(params, g_strdup("enable_issues"),
		                    g_strdup("true"));
	if (disable_issues)
		g_hash_table_insert(params, g_strdup("enable_issues"),
		                    g_strdup("false"));
	if (enable_wiki)
		g_hash_table_insert(params, g_strdup("enable_wiki"),
		                    g_strdup("true"));
	if (disable_wiki)
		g_hash_table_insert(params, g_strdup("enable_wiki"),
		                    g_strdup("false"));
	if (enable_projects)
		g_hash_table_insert(params, g_strdup("enable_projects"),
		                    g_strdup("true"));
	if (disable_projects)
		g_hash_table_insert(params, g_strdup("enable_projects"),
		                    g_strdup("false"));
	if (archive)
		g_hash_table_insert(params, g_strdup("archive"),
		                    g_strdup("true"));
	if (unarchive)
		g_hash_table_insert(params, g_strdup("archive"),
		                    g_strdup("false"));

	ret = gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                            GCTL_VERB_EDIT, NULL, params);

	g_free(description);
	g_free(visibility);
	g_free(default_branch);
	g_free(homepage);

	return ret;
}

/* ── repo fork ───────────────────────────────────────────────────────── */

/**
 * cmd_repo_fork:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo fork <owner/repo>".
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_fork(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<owner/repo> - fork a repository", NULL))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, TRUE))
		return 1;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                             GCTL_VERB_FORK, NULL, params);
}

/* ── repo clone ──────────────────────────────────────────────────────── */

/**
 * cmd_repo_clone:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo clone <owner/repo>".
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_clone(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<owner/repo> - clone a repository", NULL))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, TRUE))
		return 1;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                             GCTL_VERB_CLONE, NULL, params);
}

/* ── repo delete ─────────────────────────────────────────────────────── */

/**
 * cmd_repo_delete:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo delete <owner/repo>".  Requires --yes / -y
 * to confirm the destructive operation (skipped in --dry-run mode).
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_delete(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	gboolean opt_yes = FALSE;

	GOptionEntry entries[] = {
		{ "yes", 'y', 0, G_OPTION_ARG_NONE, &opt_yes,
		  "Skip confirmation prompt (DANGEROUS)", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<owner/repo> - delete a repository", entries))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, TRUE))
		return 1;

	/* Require explicit --yes unless running in dry-run mode */
	if (!opt_yes && !gctl_app_get_dry_run(app))
	{
		g_autofree gchar *shown = NULL;
		const gchar *owner;
		const gchar *repo;

		/* name what the request would be built from, not the argument */
		gctl_context_resolver_get_forced_repo(
			gctl_app_get_resolver(app), &owner, &repo);
		shown = gctl_repo_for_message(owner, repo);
		g_printerr("warning: this will PERMANENTLY delete repository '%s'\n",
		           shown);
		g_printerr("Run with --yes to confirm, or --dry-run to preview.\n");
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	if (opt_yes)
		g_hash_table_insert(params, g_strdup("confirm"), g_strdup("true"));

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                             GCTL_VERB_DELETE, NULL, params);
}

/* ── repo browse ─────────────────────────────────────────────────────── */

/**
 * cmd_repo_browse:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo browse [owner/repo]".  Opens the repository in
 * the browser, the current checkout's without an argument.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_browse(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[owner/repo] - open a repository in the browser", NULL))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, FALSE))
		return 1;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                             GCTL_VERB_BROWSE, NULL, params);
}

/* ── repo star ───────────────────────────────────────────────────────── */

/**
 * cmd_repo_star:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo star [owner/repo]".  Stars the specified
 * repository, or the current repository if no argument is given.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_star(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[owner/repo] - star a repository", NULL))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, FALSE))
		return 1;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                             GCTL_VERB_STAR, NULL, params);
}

/* ── repo unstar ─────────────────────────────────────────────────────── */

/**
 * cmd_repo_unstar:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo unstar [owner/repo]".  Removes the star from
 * the specified repository, or the current repository if no argument
 * is given.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_unstar(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[owner/repo] - unstar a repository", NULL))
	{
		return 1;
	}

	if (!repo_select_target(app, argc, argv, FALSE))
		return 1;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_REPO,
	                             GCTL_VERB_UNSTAR, NULL, params);
}

/* ── repo migrate ────────────────────────────────────────────────────── */

/* Static option variables for the migrate verb */
static gchar *opt_migrate_to_forge = NULL;
static gchar *opt_migrate_name = NULL;
static gchar *opt_migrate_owner = NULL;
static gboolean opt_migrate_private = FALSE;
static gboolean opt_migrate_public = FALSE;
static gchar *opt_migrate_include = NULL;
static gchar *opt_migrate_service = NULL;
static gchar *opt_migrate_token_src = NULL;
static gboolean opt_migrate_mirror = FALSE;
static gboolean opt_migrate_mirror_back = FALSE;
static gboolean opt_migrate_sync_on_commit = FALSE;
static gchar **opt_migrate_mirror_to = NULL;
static gboolean opt_migrate_mass = FALSE;

/**
 * infer_service_from_forge:
 * @forge_type: the #GctlForgeType of the source forge
 *
 * Maps a forge type to the service name expected by migration CLIs
 * (e.g. forgejo/gitea --service flag).
 *
 * Returns: (transfer none): the service string, or "git" as fallback
 */
static const gchar *
infer_service_from_forge(GctlForgeType forge_type)
{
	switch (forge_type)
	{
		case GCTL_FORGE_TYPE_GITHUB:  return "github";
		case GCTL_FORGE_TYPE_GITLAB:  return "gitlab";
		case GCTL_FORGE_TYPE_FORGEJO: return "forgejo";
		case GCTL_FORGE_TYPE_GITEA:   return "gitea";
		default:                      return "git";
	}
}

/* ── repo migrate: natively, on Forgejo and Gitea ────────────────────── */

/* a forge answers when the copy is done, which can take long */
#define MIGRATE_TIMEOUT_SECONDS (3600)

/* repositories asked for at once; no forge has a lower limit than this */
#define MIGRATE_PAGE_SIZE "50"

/* far more pages than an owner has: the forge ignores the page then */
#define MIGRATE_MAX_PAGES (1000)

/*
 * MigrateSource:
 * @forge_type: the forge of @host, or unknown
 * @host: the source's host
 * @owner: the owner or nested namespace there
 * @base: scheme, host and port of its clone URLs
 * @user: (nullable): the user name in the source URL
 * @password: (nullable): the password in the source URL
 * @token: (nullable): --token, or the token the config has for @base
 * @service: what the destination takes the source for
 * @user_url: whether @base is the user's URL, and not made of an ssh one
 * @clone_url: (nullable): the user's URL of the one repository, without
 *     user info; a plain git server may know no other spelling
 * @no_token: whether there is no credential for @host at all
 *
 * What one or all migrations of a run have in common.
 */
typedef struct {
	GctlForgeType  forge_type;
	gchar         *host;
	gchar         *owner;
	gchar         *base;
	gchar         *user;
	gchar         *password;
	gchar         *token;
	const gchar   *service;
	gboolean       user_url;
	gchar         *clone_url;
	gboolean       no_token;
} MigrateSource;

static void
migrate_source_clear(MigrateSource *source)
{
	g_free(source->host);
	g_free(source->owner);
	g_free(source->base);
	g_free(source->user);
	g_free(source->password);
	g_free(source->token);
	g_free(source->clone_url);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(MigrateSource, migrate_source_clear)

/* a repository that --mass-migrate found */
typedef struct {
	gchar    *name;
	gboolean  is_public;
} MassRepo;

static void
mass_repo_free(gpointer data)
{
	MassRepo *repo = (MassRepo *)data;

	g_free(repo->name);
	g_free(repo);
}

/*
 * migrate_is_native:
 * @forge_type: the destination
 *
 * Returns: whether that forge copies a repository itself
 */
static gboolean
migrate_is_native(GctlForgeType forge_type)
{
	return forge_type == GCTL_FORGE_TYPE_FORGEJO ||
		forge_type == GCTL_FORGE_TYPE_GITEA;
}

/*
 * migrate_check_options:
 * @dest: the destination forge
 *
 * Refuses what would be left out without a word.  A forge takes a
 * service it does not know for plain git, and GitHub and GitLab have no
 * request that copies a repository from anywhere.
 *
 * Returns: %FALSE after printing the error
 */
static gboolean
migrate_check_options(GctlForgeType dest)
{
	static const gchar * const items[] = {
		"all", "lfs", "wiki", "issues", "prs", "milestones", "labels",
		"releases", NULL
	};
	static const gchar * const forgejo_services[] = {
		"git", "github", "gitlab", "forgejo", "gitea", "gogs", "onedev",
		"gitbucket", "codebase", "pagure", "bitbucketdc", NULL
	};
	static const gchar * const gitea_services[] = {
		"git", "github", "gitlab", "forgejo", "gitea", "gogs", "onedev",
		"gitbucket", "codebase", "codecommit", "bitbucketserver",
		"bitbucket", NULL
	};
	const gchar * const *services;
	g_auto(GStrv) wanted = NULL;
	guint i;

	if (!migrate_is_native(dest))
	{
		const gchar *option;

		option = opt_migrate_mass ? "--mass-migrate"
			: opt_migrate_include != NULL ? "--include"
			: opt_migrate_service != NULL ? "--service"
			: opt_migrate_token_src != NULL ? "--token"
			: opt_migrate_mirror ? "--mirror" : NULL;
		if (option == NULL)
			return TRUE;
		g_printerr("error: %s needs a destination that copies the "
		           "repository itself: --to forgejo or --to gitea. On "
		           "%s gitctl can only create an empty one\n", option,
		           gctl_forge_type_to_string(dest));
		return FALSE;
	}

	services = dest == GCTL_FORGE_TYPE_GITEA
		? gitea_services : forgejo_services;
	if (opt_migrate_service != NULL &&
	    !g_strv_contains(services, opt_migrate_service))
	{
		g_autofree gchar *shown = NULL;
		g_autofree gchar *known = NULL;

		shown = gctl_arg_for_message(opt_migrate_service);
		known = g_strjoinv(", ", (gchar **)services);
		g_printerr("error: unknown --service '%s'; %s knows %s\n",
		           shown, gctl_forge_type_to_string(dest), known);
		return FALSE;
	}

	wanted = g_strsplit(opt_migrate_include != NULL
		? opt_migrate_include : "", ",", -1);
	for (i = 0; wanted[i] != NULL; i++)
	{
		g_strstrip(wanted[i]);
		if (!g_strv_contains(items, wanted[i]))
		{
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(wanted[i]);
			g_printerr("error: unknown --include item '%s'; give "
			           "all, or some of lfs, wiki, issues, prs, "
			           "milestones, labels, releases\n", shown);
			return FALSE;
		}
	}

	if (opt_migrate_mirror && opt_migrate_mirror_back)
	{
		g_printerr("error: --mirror and --mirror-back together would "
		           "copy in both directions; give one of them\n");
		return FALSE;
	}
	return TRUE;
}

/*
 * migrate_check_service:
 * @service: the service of the source
 *
 * Plain git has no issues and the like, and the forge would not say
 * that it copied none.
 *
 * Returns: %FALSE after printing the error
 */
static gboolean
migrate_check_service(const gchar *service)
{
	g_auto(GStrv) wanted = NULL;
	guint i;

	if (opt_migrate_include == NULL || g_strcmp0(service, "git") != 0)
		return TRUE;
	wanted = g_strsplit(opt_migrate_include, ",", -1);
	for (i = 0; wanted[i] != NULL; i++)
	{
		g_strstrip(wanted[i]);
		if (g_strcmp0(wanted[i], "lfs") == 0 ||
		    g_strcmp0(wanted[i], "wiki") == 0)
			continue;
		g_printerr("error: --include %s needs to know what software the "
		           "source runs, and its host is not in the config; "
		           "give --service\n", wanted[i]);
		return FALSE;
	}
	return TRUE;
}

/*
 * migrate_source_init:
 * @source: (out caller-allocates): what to fill in
 * @app: the #GctlApp instance
 * @url: the source URL
 * @forge_type: the forge of @host
 * @host: the source's host
 * @owner: the owner there
 * @repo: (nullable): the repository, or %NULL for all of them
 *
 * Reads how the destination gets at the source.  The token goes to the
 * destination, which sends it to the source, so the rule is that of a
 * mirror's password (VENTURE #953).  An ssh URL becomes the https one:
 * the destination has no key.
 *
 * Returns: %FALSE after printing the error
 */
static gboolean
migrate_source_init(
	MigrateSource *source,
	GctlApp       *app,
	const gchar   *url,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *owner,
	const gchar   *repo
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *problem = NULL;
	g_autofree gchar *shown_host = NULL;
	g_autofree gchar *prefix = NULL;
	const gchar *scheme;

	source->forge_type = forge_type;
	source->host = g_strdup(host);
	source->owner = g_strdup(owner);
	source->service = opt_migrate_service != NULL ? opt_migrate_service
		: infer_service_from_forge(forge_type);
	if (!migrate_check_service(source->service))
		return FALSE;

	/* the scp form is no URI */
	uri = g_uri_parse(url, G_URI_FLAGS_HAS_PASSWORD, NULL);
	scheme = uri != NULL && strstr(url, "://") != NULL
		? g_uri_get_scheme(uri) : "ssh";
	shown_host = gctl_arg_for_message(host);
	if (g_ascii_strcasecmp(scheme, "http") != 0 &&
	    g_ascii_strcasecmp(scheme, "https") != 0)
	{
		g_autofree gchar *web = NULL;
		gchar *end;

		if (forge_type == GCTL_FORGE_TYPE_UNKNOWN || repo == NULL)
		{
			g_printerr("error: the destination cannot use ssh; give "
			           "the https URL of the source on %s\n",
			           shown_host);
			return FALSE;
		}
		/* ssh_host is only the ssh name of the server */
		g_free(source->host);
		source->host = g_strdup(gctl_config_get_server_name(
			gctl_app_get_config(app), forge_type, host));
		web = gctl_cmd_build_clone_url(gctl_app_get_config(app),
			forge_type, source->host, owner, repo, FALSE);
		end = strstr(web, "://");
		end = end != NULL ? strchr(end + 3, '/') : NULL;
		if (end != NULL)
			*end = '\0';
		source->base = (gchar *)g_steal_pointer(&web);
	}
	else
	{
		g_autofree gchar *lower = NULL;
		g_autofree gchar *literal = NULL;
		const gchar *path;
		const gchar *name;

		/* @host can be HOST:PORT */
		name = g_uri_get_host(uri);
		lower = g_ascii_strdown(scheme, -1);
		if (strchr(name, ':') != NULL)
			literal = g_strdup_printf("[%s]", name);
		source->base = g_uri_get_port(uri) >= 0
			? g_strdup_printf("%s://%s:%d", lower,
			                  literal != NULL ? literal : name,
			                  g_uri_get_port(uri))
			: g_strdup_printf("%s://%s", lower,
			                  literal != NULL ? literal : name);
		path = strchr(strstr(url, "://") + 3, '/');
		if (repo != NULL && path != NULL)
			source->clone_url = g_strconcat(source->base, path,
			                                NULL);
		source->user_url = TRUE;
		source->user = g_strdup(g_uri_get_user(uri));
		source->password = g_strdup(g_uri_get_password(uri));
	}

	/* the pages, and so the clone URLs, can be below a path */
	prefix = gctl_config_dup_web_prefix(gctl_app_get_config(app),
		forge_type, source->host);
	if (prefix != NULL)
	{
		gchar *base;

		base = g_strconcat(source->base, "/", prefix, NULL);
		g_free(source->base);
		source->base = base;
	}

	if (opt_migrate_token_src != NULL)
	{
		source->token = g_strdup(opt_migrate_token_src);
		return TRUE;
	}
	/* a token that cannot be read stops here, needed or not */
	if (!gctl_cmd_choose_host_token(app, forge_type, source->host,
	                                &source->token))
		return FALSE;
	if (source->token == NULL)
	{
		source->no_token = source->password == NULL;
		return TRUE;
	}
	/* as the user wrote it; for ssh, the https address made of it */
	problem = source->password != NULL
		? g_strdup("the URL has a password of its own")
		: gctl_cmd_check_password_url(app, forge_type,
			source->user_url ? url : source->base, source->host);
	if (problem != NULL)
	{
		g_printerr("note: the destination gets no token for the source: "
		           "%s. To send one all the same, give it with "
		           "--token.\n", problem);
		g_clear_pointer(&source->token, g_free);
	}
	return TRUE;
}

/*
 * migrate_read_source:
 * @app: the #GctlApp instance
 * @context: the source
 * @start: %TRUE before the requests to the source, %FALSE after them
 *
 * gitctl's own requests to the source use --token too.  Only those: the
 * destination may be on the same server, with another account.
 */
static void
migrate_read_source(
	GctlApp          *app,
	GctlForgeContext *context,
	gboolean          start
){
	g_autofree gchar *base = NULL;

	if (opt_migrate_token_src == NULL)
		return;
	base = g_strdup(gctl_forge_context_get_api_base(context));
	if (base == NULL)
		base = gctl_api_default_base(
			gctl_forge_context_get_forge_type(context),
			gctl_forge_context_get_host(context));
	gctl_http_client_set_given_token(gctl_app_get_http_client(app), base,
		start && base != NULL ? opt_migrate_token_src : NULL);
}

/*
 * migrate_source_visibility:
 * @app: the #GctlApp instance
 * @source: the source
 * @repo: the repository there
 * @out_reason: (out) (transfer full) (nullable): why it is not known
 *
 * Returns: the visibility of the source, unknown if its forge cannot be
 *     asked
 */
static GctlRepoVisibility
migrate_source_visibility(
	GctlApp              *app,
	const MigrateSource  *source,
	const gchar          *repo,
	gchar               **out_reason
){
	g_autoptr(GctlForgeContext) context = NULL;
	g_autofree gchar *problem = NULL;
	GctlForge *forge;
	GctlRepoVisibility visibility;

	*out_reason = NULL;
	forge = source->forge_type != GCTL_FORGE_TYPE_UNKNOWN
		? gctl_module_manager_find_forge(
			gctl_app_get_module_manager(app), source->forge_type)
		: NULL;
	if (forge == NULL ||
	    !gctl_cmd_host_has_address(gctl_app_get_config(app),
	                               source->forge_type, source->host))
	{
		*out_reason = g_strdup("the config does not say where the API "
			"of its host is");
		return GCTL_REPO_VISIBILITY_UNKNOWN;
	}
	problem = gctl_cmd_check_url_port(app, source->forge_type,
	                                  source->base, source->host);
	if (problem != NULL)
	{
		*out_reason = (gchar *)g_steal_pointer(&problem);
		return GCTL_REPO_VISIBILITY_UNKNOWN;
	}

	context = gctl_cmd_repo_context_new(app, source->forge_type, NULL,
		source->owner, repo, source->host);
	migrate_read_source(app, context, TRUE);
	visibility = gctl_cmd_get_repo_visibility(app, forge, context,
	                                          out_reason);
	migrate_read_source(app, context, FALSE);
	return visibility;
}

/*
 * migrate_response_visibility:
 * @result: the forge's answer to the migration
 * @forge_type: the forge
 *
 * Returns: the visibility of the new repository in it
 */
static GctlRepoVisibility
migrate_response_visibility(
	const GctlCommandResult *result,
	GctlForgeType            forge_type
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	const gchar *text;

	parser = json_parser_new();
	text = gctl_command_result_get_stdout(result);
	if (text == NULL ||
	    !json_parser_load_from_data(parser, text, -1, NULL))
		return GCTL_REPO_VISIBILITY_UNKNOWN;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return GCTL_REPO_VISIBILITY_UNKNOWN;
	return gctl_cmd_visibility_of_repo(json_node_get_object(root),
	                                   forge_type);
}

/*
 * migrate_reads_hidden:
 *
 * With --include and --token the copy can have what a public source
 * shows only to some: confidential issues, or a feature that is for
 * members.  Without a token the destination sees what everybody sees.
 *
 * Returns: whether the copy of a public source may have such items
 */
static gboolean
migrate_reads_hidden(void)
{
	return opt_migrate_include != NULL && opt_migrate_token_src != NULL;
}

/*
 * migrate_one:
 * @app: the #GctlApp instance
 * @forge: the destination's module
 * @source: the source
 * @source_repo: the repository there
 * @source_public: whether everybody can read it
 * @dest_owner: the owner on the destination
 * @dest_repo: the name on the destination
 * @make_private: whether the copy has to be private
 *
 * Has the destination copy one repository.  Its answer comes after the
 * copy, so a private one is created private; the answer is checked all
 * the same, and a forge that did otherwise is asked to change it.
 *
 * A source that everybody can read needs no token, and gets none unless
 * migrate_reads_hidden().
 *
 * Returns: (transfer full) (nullable): the new repository, or %NULL after
 *     printing the error
 */
static GctlForgeContext *
migrate_one(
	GctlApp             *app,
	GctlForge           *forge,
	const MigrateSource *source,
	const gchar         *source_repo,
	gboolean             source_public,
	const gchar         *dest_owner,
	const gchar         *dest_repo,
	gboolean             make_private
){
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GctlForgeContext) created = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GString) pending = NULL;
	g_autofree gchar *shown_host = NULL;
	GctlHttpClient *client;
	GctlForgeType forge_type;
	GctlRepoVisibility visibility;
	const gchar *host;
	const gchar *token;
	gint timeout;

	forge_type = gctl_forge_get_forge_type(forge);
	host = gctl_config_get_default_host(gctl_app_get_config(app),
	                                    forge_type);
	/* the config's, which may be written as a URL */
	shown_host = gctl_arg_for_message(host != NULL ? host
		: gctl_forge_type_to_string(forge_type));
	context = gctl_cmd_repo_context_new(app, forge_type, NULL, dest_owner,
	                                    dest_repo, host);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("clone_addr"),
		source->clone_url != NULL ? g_strdup(source->clone_url)
		: g_strdup_printf("%s/%s/%s.git", source->base,
		                  source->owner, source_repo));
	g_hash_table_insert(params, g_strdup("name"), g_strdup(dest_repo));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup(dest_owner));
	g_hash_table_insert(params, g_strdup("service"),
	                    g_strdup(source->service));
	if (make_private)
		g_hash_table_insert(params, g_strdup("private"),
		                    g_strdup("true"));
	if (opt_migrate_mirror)
		g_hash_table_insert(params, g_strdup("mirror"),
		                    g_strdup("true"));
	if (opt_migrate_include != NULL)
		g_hash_table_insert(params, g_strdup("include"),
		                    g_strdup(opt_migrate_include));
	token = !source_public || migrate_reads_hidden()
		? source->token : NULL;
	if (token != NULL)
	{
		g_printerr("note: %s gets the token for %s, to read the "
		           "source\n", shown_host, source->host);
		g_hash_table_insert(params, g_strdup("source_token"),
		                    g_strdup(token));
	}
	else if (!source_public && source->no_token)
		gctl_cmd_note_api_token(app, source->forge_type,
		                        source->host, "give --token");
	if (source->user != NULL)
		g_hash_table_insert(params, g_strdup("source_user"),
		                    g_strdup(source->user));
	if (source->password != NULL)
		g_hash_table_insert(params, g_strdup("source_password"),
		                    g_strdup(source->password));

	client = gctl_app_get_http_client(app);
	timeout = gctl_http_client_get_timeout(client);
	gctl_http_client_set_timeout(client, MIGRATE_TIMEOUT_SECONDS);
	result = gctl_cmd_send_verb(app, forge, context,
		GCTL_RESOURCE_KIND_REPO, GCTL_VERB_MIGRATE, params);
	gctl_http_client_set_timeout(client, timeout);
	if (result == NULL)
	{
		g_autofree gchar *shown = NULL;

		shown = gctl_repo_for_message(dest_owner, dest_repo);
		g_printerr("note: '%s' was not migrated. The owner must exist "
		           "on %s (--owner names another), and %s must be able "
		           "to reach the source.\n", shown, shown_host,
		           shown_host);
		return NULL;
	}

	pending = g_string_new("visibility");
	if (opt_migrate_mirror_back)
		g_string_append(pending, ", mirror back");
	if (opt_migrate_mirror_to != NULL)
		g_string_append(pending, ", push mirrors");
	created = repo_created_context(app, context, result, dest_owner, TRUE,
	                               dest_repo, pending->str);
	if (created == NULL)
		return NULL;
	if (gctl_app_get_dry_run(app))
		return (GctlForgeContext *)g_steal_pointer(&created);

	visibility = migrate_response_visibility(result, forge_type);
	if ((make_private && visibility != GCTL_REPO_VISIBILITY_PRIVATE) ||
	    (!make_private && opt_migrate_public &&
	     visibility != GCTL_REPO_VISIBILITY_PUBLIC))
	{
		if (!repo_ensure_created_visibility(app, forge, created,
		        make_private, pending->len > strlen("visibility")
		            ? pending->str + strlen("visibility, ") : NULL))
		{
			g_printerr("error: the code is there already: make the "
			           "repository private or delete it\n");
			return NULL;
		}
	}
	return (GctlForgeContext *)g_steal_pointer(&created);
}

/*
 * migrate_check_dest_owner:
 * @owner: the owner on Forgejo or Gitea
 *
 * Returns: %FALSE, after printing the error, if it is a nested group
 */
static gboolean
migrate_check_dest_owner(const gchar *owner)
{
	g_autofree gchar *shown = NULL;

	if (strchr(owner, '/') == NULL)
		return TRUE;
	shown = gctl_arg_for_message(owner);
	g_printerr("error: the destination has no nested groups like '%s'; "
	           "give --owner\n", shown);
	return FALSE;
}

/*
 * mass_name_is_plain:
 * @name: (nullable): a repository name from the source forge
 *
 * It becomes a part of URLs, so it may not change where they lead.
 *
 * Returns: whether @name can be used
 */
static gboolean
mass_name_is_plain(const gchar *name)
{
	const gchar *p;

	if (name == NULL || *name == '\0' || g_strcmp0(name, ".") == 0 ||
	    g_strcmp0(name, "..") == 0)
		return FALSE;
	for (p = name; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_' && *p != '-')
			return FALSE;
	}
	return TRUE;
}

/*
 * mass_add_page:
 * @text: a page of the source forge's list
 * @source: the source
 * @seen: every owner and name of the pages before
 * @repos: (element-type MassRepo): where to add those of the owner
 * @out_new: (out): how many entries were not in @seen
 *
 * A list can have the repositories of others: those shared with a
 * group, or the user is a collaborator of.
 *
 * Returns: %FALSE after printing the error if @text is no such list
 */
static gboolean
mass_add_page(
	const gchar         *text,
	const MigrateSource *source,
	GHashTable          *seen,
	GPtrArray           *repos,
	guint               *out_new
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonArray *list;
	gboolean gitlab;
	guint i;

	*out_new = 0;
	gitlab = source->forge_type == GCTL_FORGE_TYPE_GITLAB;
	parser = json_parser_new();
	root = text != NULL &&
		json_parser_load_from_data(parser, text, -1, NULL)
		? json_parser_get_root(parser) : NULL;
	if (root == NULL || !JSON_NODE_HOLDS_ARRAY(root))
	{
		g_printerr("error: the answer of %s is not a list of "
		           "repositories\n", source->host);
		return FALSE;
	}

	list = json_node_get_array(root);
	for (i = 0; i < json_array_get_length(list); i++)
	{
		JsonNode *node;
		JsonObject *obj;
		JsonObject *owner_obj;
		MassRepo *repo;
		const gchar *owner;
		const gchar *name;

		node = json_array_get_element(list, i);
		obj = JSON_NODE_HOLDS_OBJECT(node)
			? json_node_get_object(node) : NULL;
		owner_obj = obj != NULL
			? json_object_member(obj, gitlab ? "namespace" : "owner")
			: NULL;
		owner = json_string_member(owner_obj,
		                           gitlab ? "full_path" : "login");
		name = json_string_member(obj, gitlab ? "path" : "name");
		if (owner == NULL || !mass_name_is_plain(name))
		{
			g_printerr("error: the list of %s has a repository "
			           "without a usable owner and name\n",
			           source->host);
			return FALSE;
		}
		if (!g_hash_table_add(seen,
		                      g_strdup_printf("%s/%s", owner, name)))
			continue;
		(*out_new)++;
		if (g_ascii_strcasecmp(owner, source->owner) != 0)
			continue;
		repo = g_new0(MassRepo, 1);
		repo->name = g_strdup(name);
		repo->is_public = gctl_cmd_visibility_of_repo(
			obj, source->forge_type) == GCTL_REPO_VISIBILITY_PUBLIC;
		g_ptr_array_add(repos, repo);
	}
	return TRUE;
}

/*
 * mass_list:
 * @app: the #GctlApp instance
 * @source: the source
 * @context: its owner, for the requests
 * @own: whether to list what the token's account has, which includes
 *     its private repositories, instead of what the owner shows
 *
 * Every page is read before anything is migrated.  The end is a page
 * with nothing new on it: forges differ in how long a page may be.
 *
 * Returns: (transfer full) (nullable) (element-type MassRepo): the
 *     owner's repositories, or %NULL after printing the error
 */
static GPtrArray *
mass_list(
	GctlApp             *app,
	const MigrateSource *source,
	GctlForgeContext    *context,
	gboolean             own
){
	g_autoptr(GPtrArray) repos = NULL;
	g_autoptr(GHashTable) seen = NULL;
	GctlForge *forge;
	guint page;
	gboolean is_user;

	forge = gctl_module_manager_find_forge(
		gctl_app_get_module_manager(app), source->forge_type);
	if (forge == NULL)
	{
		g_printerr("error: no module available for %s\n",
		           gctl_forge_type_to_string(source->forge_type));
		return NULL;
	}
	repos = g_ptr_array_new_with_free_func(mass_repo_free);
	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

	/* GitLab has two lists, and a name does not tell which is right */
	is_user = FALSE;
	if (source->forge_type == GCTL_FORGE_TYPE_GITLAB &&
	    strchr(source->owner, '/') == NULL)
	{
		is_user = !gctl_cmd_owner_is_org(source->owner);
		if (!is_user && !gctl_app_get_dry_run(app))
		{
			g_autoptr(GHashTable) params = NULL;
			g_autoptr(GctlCommandResult) result = NULL;
			GctlHttpAnswer answer;

			params = g_hash_table_new(g_str_hash, g_str_equal);
			g_hash_table_insert(params, (gpointer)"owner",
			                    source->owner);
			result = gctl_cmd_forge_call_for_answer(app, forge,
				context, GCTL_RESOURCE_KIND_REPO,
				GCTL_VERB_LIST, params, &answer, NULL);
			is_user = result != NULL && answer.status == 404;
		}
	}

	for (page = 1; page <= MIGRATE_MAX_PAGES; page++)
	{
		g_autoptr(GHashTable) params = NULL;
		g_autoptr(GctlCommandResult) result = NULL;
		guint n_new;

		params = g_hash_table_new_full(
			g_str_hash, g_str_equal, g_free, g_free);
		if (!own)
			g_hash_table_insert(params, g_strdup("owner"),
			                    g_strdup(source->owner));
		if (is_user)
			g_hash_table_insert(params, g_strdup("is_user"),
			                    g_strdup("true"));
		g_hash_table_insert(params, g_strdup("limit"),
		                    g_strdup(MIGRATE_PAGE_SIZE));
		g_hash_table_insert(params, g_strdup("page"),
		                    g_strdup_printf("%u", page));
		result = gctl_cmd_send_verb(app, forge, context,
			GCTL_RESOURCE_KIND_REPO, GCTL_VERB_LIST, params);
		if (result == NULL)
			return NULL;
		if (gctl_app_get_dry_run(app))
			return (GPtrArray *)g_steal_pointer(&repos);
		if (!mass_add_page(gctl_command_result_get_stdout(result),
		                   source, seen, repos, &n_new))
			return NULL;
		if (n_new == 0)
			return (GPtrArray *)g_steal_pointer(&repos);
	}

	g_printerr("error: the list of %s does not end\n", source->host);
	return NULL;
}

/*
 * mass_is_own:
 * @app: the #GctlApp instance
 * @context: the source's owner, for the request
 * @owner: that owner
 *
 * GITCTL_USER can name several accounts, and the token is of one.  The
 * list of its repositories has only a few of another account's.
 *
 * Returns: %FALSE if the token is known to be of another account than
 *     @owner
 */
static gboolean
mass_is_own(
	GctlApp          *app,
	GctlForgeContext *context,
	const gchar      *owner
){
	g_autoptr(GctlHttpRequest) request = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(JsonParser) parser = NULL;
	GctlForgeType forge_type;
	JsonNode *root;
	const gchar *text;
	const gchar *login;

	if (gctl_app_get_dry_run(app))
		return TRUE;
	forge_type = gctl_forge_context_get_forge_type(context);
	request = gctl_api_make_request(forge_type, context, "GET", "/user",
	                                NULL, NULL);
	result = gctl_http_client_send(gctl_app_get_http_client(app), request,
	                               forge_type, NULL);
	/* the token may not be allowed to ask */
	if (result == NULL || gctl_command_result_get_exit_code(result) != 0)
		return TRUE;

	parser = json_parser_new();
	text = gctl_command_result_get_stdout(result);
	root = text != NULL &&
		json_parser_load_from_data(parser, text, -1, NULL)
		? json_parser_get_root(parser) : NULL;
	login = root != NULL && JSON_NODE_HOLDS_OBJECT(root)
		? json_string_member(json_node_get_object(root), "login") : NULL;
	return login == NULL || g_ascii_strcasecmp(login, owner) == 0;
}

/*
 * mass_mirror_urls:
 * @repo: a repository name
 *
 * For --mass-migrate, --mirror-to names an owner: each repository is
 * mirrored to the one of its name there.
 *
 * Returns: (transfer full) (nullable): the --mirror-to URLs for @repo
 */
static gchar **
mass_mirror_urls(const gchar *repo)
{
	g_autoptr(GPtrArray) urls = NULL;
	guint i;

	if (opt_migrate_mirror_to == NULL)
		return NULL;
	urls = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; opt_migrate_mirror_to[i] != NULL; i++)
	{
		const gchar *url = opt_migrate_mirror_to[i];

		g_ptr_array_add(urls, g_strdup_printf("%s%s%s", url,
			g_str_has_suffix(url, "/") ? "" : "/", repo));
	}
	g_ptr_array_add(urls, NULL);
	return (gchar **)g_ptr_array_free(
		(GPtrArray *)g_steal_pointer(&urls), FALSE);
}

/*
 * cmd_repo_mass_migrate:
 * @app: the #GctlApp instance
 * @source_url: the URL of a user, organization or group
 * @dest_forge: the destination's module, Forgejo or Gitea
 *
 * Migrates every repository of an owner.  Without --private or --public
 * a copy is private unless the source is known to be public.  One that
 * fails does not stop the others.
 *
 * Returns: 0 on success, 1 if anything failed
 */
static gint
cmd_repo_mass_migrate(
	GctlApp     *app,
	const gchar *source_url,
	GctlForge   *dest_forge
){
	g_auto(MigrateSource) source = { 0 };
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GPtrArray) repos = NULL;
	g_auto(GStrv) parts = NULL;
	g_auto(GStrv) sample_urls = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *back_token = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *problem = NULL;
	g_autoptr(GctlForgeContext) context = NULL;
	GctlForgeType source_type;
	const gchar *dest_owner;
	const gchar *dest_name;
	guint n_parts;
	guint n_done;
	guint i;
	gboolean own;
	gint ret;

	if (opt_migrate_name != NULL)
	{
		g_printerr("error: --name is for one repository; "
		           "--mass-migrate keeps the names\n");
		return 1;
	}
	if (!repo_parse_owner_url(app, source_url, GCTL_FORGE_TYPE_UNKNOWN,
	                          &source_type, &host, &owner))
		return 1;

	uri = g_uri_parse(source_url, G_URI_FLAGS_ENCODED_PATH, NULL);
	if (g_uri_get_userinfo(uri) != NULL ||
	    (g_ascii_strcasecmp(g_uri_get_scheme(uri), "https") != 0 &&
	     g_ascii_strcasecmp(g_uri_get_scheme(uri), "http") != 0))
	{
		g_printerr("error: --mass-migrate needs a plain "
		           "https://HOST/OWNER; give a token with --token\n");
		return 1;
	}
	/* a repository's URL is no order to copy all those next to it */
	prefix = gctl_config_dup_web_prefix(gctl_app_get_config(app),
		source_type, host);
	parts = g_strsplit(gctl_skip_path_prefix(g_uri_get_path(uri), prefix),
		"/", -1);
	for (i = 0, n_parts = 0; parts[i] != NULL; i++)
		n_parts += parts[i][0] != '\0';
	if (n_parts > 1 && source_type != GCTL_FORGE_TYPE_GITLAB)
	{
		g_printerr("error: --mass-migrate expects the URL of a user or "
		           "organization and not of a repository: "
		           "https://%s/OWNER\n", host);
		return 1;
	}

	dest_owner = opt_migrate_owner != NULL ? opt_migrate_owner : owner;
	if (!migrate_check_dest_owner(dest_owner))
		return 1;

	/* no request before every token and address is known to be usable */
	if (!migrate_source_init(&source, app, source_url, source_type, host,
	                         owner, NULL))
		return 1;
	if (opt_migrate_mirror_back &&
	    !gctl_cmd_choose_mirror_password(app, source_type, host,
	        source.base, "add the mirror with 'mirror add --token' and not "
	        "with --mirror-back", &back_token))
		return 1;
	/* the list has to be that of the server in the URL */
	problem = gctl_cmd_check_url_port(app, source_type, source.base, host);
	if (problem != NULL)
	{
		g_printerr("error: cannot list the repositories on %s: %s\n",
		           host, problem);
		return 1;
	}
	sample_urls = mass_mirror_urls("repo");
	for (i = 0; sample_urls != NULL && sample_urls[i] != NULL; i++)
	{
		g_autofree gchar *to_host = NULL;
		g_autofree gchar *to_owner = NULL;
		g_autofree gchar *to_repo = NULL;
		g_autofree gchar *shown = NULL;

		if (gctl_cmd_parse_forge_url(app, sample_urls[i], &to_host,
		                              &to_owner, &to_repo))
			continue;
		shown = gctl_url_for_message(opt_migrate_mirror_to[i]);
		g_printerr("error: --mirror-to '%s' names no owner; with "
		           "--mass-migrate give https://HOST/OWNER\n", shown);
		return 1;
	}
	if (!gctl_cmd_check_host_token(app,
	        gctl_forge_get_forge_type(dest_forge),
	        gctl_config_get_default_host(gctl_app_get_config(app),
	            gctl_forge_get_forge_type(dest_forge))) ||
	    !repo_check_mirror_hosts(app, sample_urls))
		return 1;

	/*
	 * Only the list of the token's own account has private ones on
	 * GitHub.  GITCTL_USER may be another account's name there.
	 */
	own = source.token != NULL && !gctl_cmd_owner_is_org(owner) &&
		source_type != GCTL_FORGE_TYPE_GITLAB;
	context = gctl_cmd_repo_context_new(app, source_type, NULL, owner,
	                                    NULL, host);
	migrate_read_source(app, context, TRUE);
	own = own && mass_is_own(app, context, owner);
	repos = mass_list(app, &source, context, own);
	if (repos != NULL && repos->len == 0 && own &&
	    !gctl_app_get_dry_run(app))
	{
		g_clear_pointer(&repos, g_ptr_array_unref);
		own = FALSE;
		repos = mass_list(app, &source, context, FALSE);
	}
	migrate_read_source(app, context, FALSE);
	if (repos == NULL)
		return 1;
	if (!own && source_type == GCTL_FORGE_TYPE_GITHUB)
		g_printerr("note: GitHub lists only the public repositories of "
		           "'%s'; migrate a private one by its own URL. If it "
		           "is your account, set GITCTL_USER to it.\n", owner);

	dest_name = gctl_forge_type_to_string(
		gctl_forge_get_forge_type(dest_forge));
	if (gctl_app_get_dry_run(app))
	{
		g_printerr("note: [dry-run] would migrate each repository of "
		           "%s on %s to %s on %s\n", owner, host, dest_owner,
		           dest_name);
		return 0;
	}
	if (repos->len == 0)
	{
		g_printerr("note: no repositories of %s found on %s\n", owner,
		           host);
		return 0;
	}

	n_done = 0;
	ret = 0;
	for (i = 0; i < repos->len; i++)
	{
		g_autoptr(GctlForgeContext) created = NULL;
		g_auto(GStrv) urls = NULL;
		MassRepo *repo;
		gboolean make_private;

		repo = (MassRepo *)g_ptr_array_index(repos, i);
		make_private = opt_migrate_private ||
			(!opt_migrate_public &&
			 (!repo->is_public || migrate_reads_hidden()));
		g_printerr("[%u/%u] %s (%s)\n", i + 1, repos->len, repo->name,
		           make_private ? "private" : "public");
		created = migrate_one(app, dest_forge, &source, repo->name,
			repo->is_public, dest_owner, repo->name, make_private);
		if (created == NULL)
		{
			ret = 1;
			continue;
		}
		n_done++;

		if (opt_migrate_mirror_back)
		{
			g_autofree gchar *back_url = NULL;

			back_url = g_strdup_printf("%s/%s/%s.git", source.base,
				source.owner, repo->name);
			if (!repo_add_push_mirror(app, created, back_url,
			                          source.owner, back_token,
			                          opt_migrate_sync_on_commit,
			                          mirror_branch_filter))
				ret = 1;
		}
		/* a private repository's mirror has to be private too */
		urls = mass_mirror_urls(repo->name);
		if (!repo_setup_mirrors(app, urls, created,
		                        opt_migrate_sync_on_commit,
		                        make_private, opt_migrate_public,
		                        mirror_branch_filter, FALSE))
			ret = 1;
	}

	g_printerr("note: migrated %u of %u repositories\n", n_done,
	           repos->len);
	return ret;
}

/*
 * cmd_repo_migrate_native:
 * @app: the #GctlApp instance
 * @source_url: the source URL
 * @source_type: the forge of @source_host
 * @source_host: its host
 * @source_owner: its owner
 * @source_repo: its name
 * @dest_forge: the destination's module, Forgejo or Gitea
 * @dest_owner: the owner on the destination
 * @dest_repo: the name on the destination
 *
 * Has the destination copy the source, and adds the push mirrors.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_migrate_native(
	GctlApp       *app,
	const gchar   *source_url,
	GctlForgeType  source_type,
	const gchar   *source_host,
	const gchar   *source_owner,
	const gchar   *source_repo,
	GctlForge     *dest_forge,
	const gchar   *dest_owner,
	const gchar   *dest_repo
){
	g_auto(MigrateSource) source = { 0 };
	g_autoptr(GctlForgeContext) created = NULL;
	g_autofree gchar *back_token = NULL;
	g_autofree gchar *shown_repo = NULL;
	GctlForgeType dest_type;
	const gchar *dest_host;
	gboolean source_public;
	gboolean has_back;
	gboolean make_private;

	dest_type = gctl_forge_get_forge_type(dest_forge);
	dest_host = gctl_config_get_default_host(gctl_app_get_config(app),
	                                         dest_type);
	if (!migrate_check_dest_owner(dest_owner) ||
	    !migrate_source_init(&source, app, source_url, source_type,
	                         source_host, source_owner, source_repo))
		return 1;
	if (opt_migrate_mirror_back &&
	    !gctl_cmd_choose_mirror_password(app, source_type, source_host,
	        source_url, "add the mirror with 'mirror add --token' and not "
	        "with --mirror-back", &back_token))
		return 1;
	if (!gctl_cmd_check_host_token(app, dest_type, dest_host) ||
	    !repo_check_mirror_hosts(app, opt_migrate_mirror_to))
		return 1;

	/*
	 * A copy must not show what the source hides.  With --public or
	 * --private the answer still says whether a token is needed: one that
	 * is not could bring confidential issues into the copy.
	 */
	source_public = FALSE;
	make_private = opt_migrate_private;
	if (opt_migrate_private || opt_migrate_public)
	{
		g_autofree gchar *reason = NULL;

		if (source.token != NULL && opt_migrate_token_src == NULL)
			source_public = migrate_source_visibility(app, &source,
				source_repo, &reason) ==
				GCTL_REPO_VISIBILITY_PUBLIC;
	}
	else
	{
		g_autofree gchar *reason = NULL;

		source_public = migrate_source_visibility(app, &source,
			source_repo, &reason) == GCTL_REPO_VISIBILITY_PUBLIC;
		make_private = !source_public || migrate_reads_hidden();
		if (make_private && gctl_app_get_dry_run(app))
			g_printerr("note: the copy is private, as shown here, "
			           "unless the source is public\n");
		else if (source_public && make_private)
			g_printerr("note: the copy will be private: with "
			           "--token, --include can read what the source "
			           "hides. --public makes it public.\n");
		else if (make_private)
			g_printerr("note: the copy will be private: the source "
			           "is not known to be public%s%s. --public "
			           "makes it public.\n",
			           reason != NULL ? ": " : "",
			           reason != NULL ? reason : "");
	}

	created = migrate_one(app, dest_forge, &source, source_repo,
		source_public, dest_owner, dest_repo, make_private);
	if (created == NULL)
		return 1;
	shown_repo = gctl_repo_for_message(
		gctl_forge_context_get_owner(created),
		gctl_forge_context_get_repo_name(created));
	if (!gctl_app_get_dry_run(app))
	{
		g_autofree gchar *shown_host = NULL;

		shown_host = gctl_arg_for_message(dest_host);
		g_printerr("note: migrated to %s on %s\n", shown_repo,
		           shown_host);
	}

	has_back = !opt_migrate_mirror_back ||
		repo_add_push_mirror(app, created, source_url, source_owner,
		                     back_token, opt_migrate_sync_on_commit,
		                     mirror_branch_filter);
	/* a private repository's mirror has to be private too */
	return repo_setup_mirrors(app, opt_migrate_mirror_to, created,
	                          opt_migrate_sync_on_commit, make_private,
	                          opt_migrate_public, mirror_branch_filter,
	                          FALSE) &&
		has_back ? 0 : 1;
}

/**
 * cmd_repo_migrate:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl repo migrate <source-url> --to <forge> [options]".
 *
 * Migrates a repository from one forge to another.  Forgejo and Gitea
 * copy it themselves (POST /repos/migrate).  For GitHub and GitLab a
 * blank repository is created, and the commands that copy the source
 * into it are printed.
 *
 * When --mass-migrate is specified and the source URL points to an
 * org/user (not a specific repo), all repos in that org are migrated.
 *
 * Optionally sets up push mirrors back to the source (--mirror-back)
 * and to additional destinations (--mirror-to).
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_repo_migrate(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	GctlConfig *config;
	GctlModuleManager *mm;
	GctlForgeType dest_forge_type;
	GctlForgeType source_forge_type;
	GctlForge *dest_forge;
	const gchar *source_url;
	g_autofree gchar *shown_source = NULL;
	g_autofree gchar *shown_name = NULL;
	const gchar *dest_owner;
	const gchar *dest_host;
	g_autofree gchar *repo_name = NULL;
	g_autofree gchar *source_host = NULL;
	g_autofree gchar *source_owner = NULL;
	g_autofree gchar *source_repo = NULL;
	g_autofree gchar *inferred_service = NULL;
	gboolean verbose;
	gint ret;

	/* Reset statics for safety */
	opt_migrate_to_forge = NULL;
	opt_migrate_name = NULL;
	opt_migrate_owner = NULL;
	opt_migrate_private = FALSE;
	opt_migrate_public = FALSE;
	opt_migrate_include = NULL;
	opt_migrate_service = NULL;
	opt_migrate_token_src = NULL;
	opt_migrate_mirror = FALSE;
	opt_migrate_mirror_back = FALSE;
	opt_migrate_sync_on_commit = FALSE;
	opt_migrate_mirror_to = NULL;
	opt_mirror_branches = NULL;
	g_clear_pointer(&mirror_branch_filter, g_free);
	opt_migrate_mass = FALSE;

	GOptionEntry entries[] = {
		{ "to", 't', 0, G_OPTION_ARG_STRING, &opt_migrate_to_forge,
		  "Destination forge type (github, gitlab, forgejo, gitea)",
		  "FORGE" },
		{ "name", 'n', 0, G_OPTION_ARG_STRING, &opt_migrate_name,
		  "Repository name on destination (default: source repo name)",
		  "NAME" },
		{ "owner", 'o', 0, G_OPTION_ARG_STRING, &opt_migrate_owner,
		  "Owner on destination (default: source owner / authenticated user)",
		  "OWNER" },
		{ "private", 'p', 0, G_OPTION_ARG_NONE, &opt_migrate_private,
		  "Create as private repository", NULL },
		{ "public", 0, 0, G_OPTION_ARG_NONE, &opt_migrate_public,
		  "Create as public repository", NULL },
		{ "include", 'i', 0, G_OPTION_ARG_STRING, &opt_migrate_include,
		  "Items to include: all, or comma-separated list "
		  "(lfs,wiki,issues,prs,milestones,labels,releases); "
		  "default: git data only", "ITEMS" },
		{ "service", 's', 0, G_OPTION_ARG_STRING, &opt_migrate_service,
		  "Source service type (git, github, gitlab, forgejo, gitea)",
		  "TYPE" },
		{ "token", 0, 0, G_OPTION_ARG_STRING, &opt_migrate_token_src,
		  "Authentication token for accessing the source repository",
		  "TOKEN" },
		{ "mirror", 'm', 0, G_OPTION_ARG_NONE, &opt_migrate_mirror,
		  "Create as a mirror (pull mirror) instead of a one-time "
		  "migration", NULL },
		{ "mirror-back", 0, 0, G_OPTION_ARG_NONE,
		  &opt_migrate_mirror_back,
		  "Set up push mirror from destination back to source after "
		  "migration", NULL },
		{ "mirror-to", 0, 0, G_OPTION_ARG_STRING_ARRAY,
		  &opt_migrate_mirror_to,
		  "Set up push mirror to this URL after migration (repeatable)",
		  "URL" },
		{ "mirror-branches", 0, 0, G_OPTION_ARG_STRING_ARRAY,
		  &opt_mirror_branches,
		  "Only mirror these branches; comma-separated, globs allowed "
		  "(e.g. 'master,fix/*'). Default: all branches", "LIST" },
		{ "sync-on-commit", 0, 0, G_OPTION_ARG_NONE,
		  &opt_migrate_sync_on_commit,
		  "Sync mirrors on every push", NULL },
		{ "token-github", 0, 0, G_OPTION_ARG_STRING, &opt_token_github,
		  "GitHub token for mirror destination", "TOKEN" },
		{ "token-gitlab", 0, 0, G_OPTION_ARG_STRING, &opt_token_gitlab,
		  "GitLab token for mirror destination", "TOKEN" },
		{ "token-forgejo", 0, 0, G_OPTION_ARG_STRING, &opt_token_forgejo,
		  "Forgejo token for mirror destination", "TOKEN" },
		{ "token-gitea", 0, 0, G_OPTION_ARG_STRING, &opt_token_gitea,
		  "Gitea token for mirror destination", "TOKEN" },
		{ "mass-migrate", 0, 0, G_OPTION_ARG_NONE, &opt_migrate_mass,
		  "Migrate ALL repos from a user/org (source URL must be an "
		  "org/user URL, not a specific repo)", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<source-url> --to <forge> - migrate a repository", entries))
	{
		ret = 1;
		goto cleanup;
	}

	/* Collapse every --mirror-branches occurrence into one filter */
	mirror_branch_filter = gctl_cmd_normalize_branch_filter(
	    opt_mirror_branches);

	/* Validate required arguments */
	if (argc < 2)
	{
		g_printerr("error: source repository URL required\n");
		g_printerr("Usage: gitctl repo migrate <source-url> "
		           "--to <forge> [options]\n");
		ret = 1;
		goto cleanup;
	}

	if (opt_migrate_to_forge == NULL)
	{
		g_printerr("error: --to <forge> is required\n");
		g_printerr("Usage: gitctl repo migrate <source-url> "
		           "--to <forge> [options]\n");
		ret = 1;
		goto cleanup;
	}

	if (argc > 2)
	{
		repo_print_extra("source URL", argv[2]);
		ret = 1;
		goto cleanup;
	}

	source_url = argv[1];
	shown_source = gctl_url_for_message(source_url);
	config = gctl_app_get_config(app);
	mm = gctl_app_get_module_manager(app);
	verbose = gctl_app_get_verbose(app);

	/* Determine destination forge type */
	dest_forge_type = gctl_forge_type_from_string(opt_migrate_to_forge);
	if (dest_forge_type == GCTL_FORGE_TYPE_UNKNOWN)
	{
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(opt_migrate_to_forge);
		g_printerr("error: unknown forge type '%s'\n", shown);
		g_printerr("Supported: github, gitlab, forgejo, gitea\n");
		ret = 1;
		goto cleanup;
	}

	/* Find the destination forge module */
	dest_forge = gctl_module_manager_find_forge(mm, dest_forge_type);
	if (dest_forge == NULL)
	{
		g_printerr("error: no module available for %s\n",
		           gctl_forge_type_to_string(dest_forge_type));
		ret = 1;
		goto cleanup;
	}

	if ((opt_migrate_sync_on_commit || opt_mirror_branches != NULL) &&
	    !opt_migrate_mirror_back && opt_migrate_mirror_to == NULL)
		g_printerr("warning: %s is for a push mirror, and there is "
		           "none without --mirror-back or --mirror-to\n",
		           opt_migrate_sync_on_commit ? "--sync-on-commit"
		                                      : "--mirror-branches");
	if (!migrate_check_options(dest_forge_type) ||
	    ((opt_migrate_mirror_back || opt_migrate_mirror_to != NULL) &&
	     !gctl_cmd_check_push_mirrors(dest_forge_type,
	         opt_mirror_branches, "--mirror-branches")))
	{
		ret = 1;
		goto cleanup;
	}
	if (opt_migrate_mirror_back && !migrate_is_native(dest_forge_type))
	{
		g_printerr("error: --mirror-back is not possible with --to %s: "
		           "the new repository is blank, and a mirror of it "
		           "would delete the branches and tags of the source. "
		           "Push to the new repository first, and then use "
		           "'mirror add'\n",
		           gctl_forge_type_to_string(dest_forge_type));
		ret = 1;
		goto cleanup;
	}
	if (opt_migrate_mass)
	{
		ret = cmd_repo_mass_migrate(app, source_url, dest_forge);
		goto cleanup;
	}

	/* Parse the source URL to extract host, owner, repo name */
	if (!gctl_cmd_parse_forge_url(app, source_url, &source_host,
	                               &source_owner, &source_repo))
	{
		g_printerr("error: could not parse source URL '%s': %s\n",
		           shown_source, GCTL_CMD_MIRROR_URL_RULE);
		ret = 1;
		goto cleanup;
	}

	/* Determine the repository name on the destination */
	if (opt_migrate_name != NULL)
		repo_name = g_strdup(opt_migrate_name);
	else
		repo_name = g_strdup(source_repo);

	if (repo_name == NULL || repo_name[0] == '\0')
	{
		g_printerr("error: could not determine repository name; "
		           "use --name to specify it\n");
		ret = 1;
		goto cleanup;
	}

	/* --name may be any word */
	shown_name = gctl_arg_for_message(repo_name);

	/*
	 * Determine the owner on the destination.  Defaults to the
	 * source URL's owner, which preserves org-to-org migrations.
	 * Override with --owner if the destination org is different.
	 * source_owner is only for the source from here on.
	 */
	dest_owner = (opt_migrate_owner != NULL)
		? opt_migrate_owner : source_owner;

	/* Detect source forge type from the hostname in config */
	source_forge_type = gctl_config_get_forge_for_host(config,
	                                                   source_host);

	/* Infer --service from source forge type if not provided */
	if (opt_migrate_service == NULL && source_forge_type !=
	    GCTL_FORGE_TYPE_UNKNOWN)
	{
		inferred_service = g_strdup(
		    infer_service_from_forge(source_forge_type));
	}

	/* Get destination host and CLI path from config */
	dest_host = gctl_config_get_default_host(config, dest_forge_type);

	if (verbose)
	{
		g_autofree gchar *shown_service = NULL;

		shown_service = gctl_arg_for_message(
			opt_migrate_service != NULL ? opt_migrate_service
			: inferred_service != NULL ? inferred_service
			: "(auto)");
		g_printerr("note: migrating %s -> %s (repo: %s)\n",
		           shown_source,
		           gctl_forge_type_to_string(dest_forge_type),
		           shown_name);
		g_printerr("note: source forge: %s, service: %s\n",
		           gctl_forge_type_to_string(source_forge_type),
		           shown_service);
	}

	if (migrate_is_native(dest_forge_type))
	{
		ret = cmd_repo_migrate_native(app, source_url,
			source_forge_type, source_host, source_owner,
			source_repo, dest_forge, dest_owner, repo_name);
		goto cleanup;
	}

	if (!gctl_cmd_check_host_token(app, dest_forge_type, dest_host) ||
	    !repo_check_mirror_hosts(app, opt_migrate_mirror_to))
	{
		ret = 1;
		goto cleanup;
	}

	/*
	 * GitHub and GitLab have no request for this: create a blank
	 * repository and let the user push to it.
	 */
	{
		g_autoptr(GctlForgeContext) dest_context = NULL;
		g_autoptr(GctlForgeContext) created = NULL;
		g_autoptr(GHashTable) create_params = NULL;
		g_autoptr(GctlCommandResult) create_result = NULL;
		g_autoptr(GString) pending = NULL;
		gboolean sent_owner;
		gsize after_visibility;

		ret = 1;
		sent_owner = gctl_cmd_owner_is_org(dest_owner);
		dest_context = gctl_cmd_repo_context_new(
		    app, dest_forge_type,
		    NULL,           /* remote_url: not yet known */
		    dest_owner,
		    repo_name,
		    dest_host);

		g_printerr("note: %s does not support native migration; "
		           "creating blank repo and using clone+push\n",
		           gctl_forge_type_to_string(dest_forge_type));

		create_params = g_hash_table_new_full(
		    g_str_hash, g_str_equal, g_free, g_free);
		g_hash_table_insert(create_params, g_strdup("name"),
		                    g_strdup(repo_name));
		if (sent_owner)
			g_hash_table_insert(create_params, g_strdup("owner"),
			                    g_strdup(dest_owner));
		if (opt_migrate_private)
			g_hash_table_insert(create_params,
			                    g_strdup("private"),
			                    g_strdup("true"));
		if (opt_migrate_public)
			g_hash_table_insert(create_params,
			                    g_strdup("public"),
			                    g_strdup("true"));

		create_result = gctl_cmd_send_verb(
		    app, dest_forge, dest_context,
		    GCTL_RESOURCE_KIND_REPO, GCTL_VERB_CREATE,
		    create_params);
		if (create_result == NULL)
		{
			if (sent_owner)
				repo_note_owner_is_org(dest_owner,
					"set GITCTL_USER to it; for another "
					"owner than the source's use --owner");
			goto cleanup;
		}

		/*
		 * Every later step acts on the repository the forge says
		 * it created, as in repo create (VENTURE #942).
		 */
		pending = g_string_new(NULL);
		if (opt_migrate_private || opt_migrate_public)
			g_string_append(pending, "visibility, ");
		after_visibility = pending->len;
		if (opt_migrate_mirror_to != NULL)
			g_string_append(pending, "push mirrors, ");
		g_string_append(pending, "clone and push");
		created = repo_created_context(app, dest_context,
		                               create_result, dest_owner,
		                               sent_owner, repo_name,
		                               pending->str);
		if (created == NULL)
			goto cleanup;

		/* Ensure visibility matches --public/--private. */
		if ((opt_migrate_private || opt_migrate_public) &&
		    !repo_ensure_created_visibility(
		        app, dest_forge, created, opt_migrate_private,
		        pending->str + after_visibility))
			goto cleanup;
		ret = 0;

		/*
		 * Now clone from source and push to destination.
		 * Build: git clone --bare <source-url> /tmp/repo.git
		 *        cd /tmp/repo.git
		 *        git push --mirror <dest-url>
		 *
		 * For simplicity in a first pass, print instructions
		 * for the user to finish the migration manually.
		 */
		g_printerr("note: blank repo created on %s. To "
		           "complete migration, run:\n",
		           gctl_forge_type_to_string(dest_forge_type));
		g_printerr("  git clone --bare %s /tmp/%s.git\n",
		           shown_source, shown_name);
		g_printerr("  cd /tmp/%s.git\n", shown_name);
		g_printerr("  git push --mirror <dest-remote-url>\n");
		g_printerr("  rm -rf /tmp/%s.git\n", shown_name);
		if (!opt_migrate_private && !opt_migrate_public)
			g_printerr("note: the new repository has the default "
			           "visibility of the forge, which is public on "
			           "GitHub. Make sure of it before you push a "
			           "private source, or use --private\n");

		/* --mirror-to: push mirrors to additional destinations */
		if (!repo_setup_mirrors(app, opt_migrate_mirror_to, created,
		                        opt_migrate_sync_on_commit,
		                        opt_migrate_private,
		                        opt_migrate_public,
		                        mirror_branch_filter, TRUE))
			ret = 1;
	}

cleanup:
	g_free(opt_migrate_to_forge);
	g_free(opt_migrate_name);
	g_free(opt_migrate_owner);
	g_free(opt_migrate_include);
	g_free(opt_migrate_service);
	g_free(opt_migrate_token_src);
	g_strfreev(opt_migrate_mirror_to);
	g_strfreev(opt_mirror_branches);
	g_clear_pointer(&mirror_branch_filter, g_free);
	g_free(opt_token_github);
	g_free(opt_token_gitlab);
	g_free(opt_token_forgejo);
	g_free(opt_token_gitea);

	opt_migrate_to_forge = NULL;
	opt_migrate_name = NULL;
	opt_migrate_owner = NULL;
	opt_migrate_include = NULL;
	opt_migrate_service = NULL;
	opt_migrate_token_src = NULL;
	opt_migrate_mirror_to = NULL;
	opt_mirror_branches = NULL;
	opt_token_github = NULL;
	opt_token_gitlab = NULL;
	opt_token_forgejo = NULL;
	opt_token_gitea = NULL;

	return ret;
}

/* ── Main entry point ────────────────────────────────────────────────── */

/**
 * gctl_cmd_repo:
 * @app: the #GctlApp instance
 * @argc: argument count (verb + verb-specific args)
 * @argv: (array length=argc): argument vector, where argv[0] is the verb
 *
 * Main entry point for the "repo" command.  Extracts the verb from
 * argv[0], looks it up in the dispatch table, and delegates to the
 * appropriate verb handler.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_repo(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	const GctlVerbEntry *entry;
	const gchar *verb_name;

	if (argc < 1)
	{
		print_usage();
		return 0;
	}

	/* Handle --help / -h before verb lookup */
	if (g_strcmp0(argv[0], "--help") == 0 ||
	    g_strcmp0(argv[0], "-h") == 0)
	{
		print_usage();
		return 0;
	}

	verb_name = argv[0];

	/*
	 * "gitctl repo mirror ..." delegates to the mirror command handler.
	 * This provides a natural way to manage mirrors via the repo noun:
	 *   gitctl repo mirror list
	 *   gitctl repo mirror add --url <url>
	 *   gitctl repo mirror sync
	 */
	if (g_strcmp0(verb_name, "mirror") == 0)
		return gctl_cmd_mirror(app, argc - 1, argv + 1);

	entry = gctl_cmd_find_verb(repo_verbs, N_REPO_VERBS, verb_name);

	if (entry == NULL)
	{
		gctl_cmd_print_unknown_verb("repo", verb_name);
		print_usage();
		return 1;
	}

	switch (entry->verb)
	{
		case GCTL_VERB_LIST:
			return cmd_repo_list(app, argc, argv);
		case GCTL_VERB_GET:
			return cmd_repo_get(app, argc, argv);
		case GCTL_VERB_CREATE:
			return cmd_repo_create(app, argc, argv);
		case GCTL_VERB_EDIT:
			return cmd_repo_edit(app, argc, argv);
		case GCTL_VERB_FORK:
			return cmd_repo_fork(app, argc, argv);
		case GCTL_VERB_CLONE:
			return cmd_repo_clone(app, argc, argv);
		case GCTL_VERB_DELETE:
			return cmd_repo_delete(app, argc, argv);
		case GCTL_VERB_BROWSE:
			return cmd_repo_browse(app, argc, argv);
		case GCTL_VERB_STAR:
			return cmd_repo_star(app, argc, argv);
		case GCTL_VERB_UNSTAR:
			return cmd_repo_unstar(app, argc, argv);
		case GCTL_VERB_MIGRATE:
			return cmd_repo_migrate(app, argc, argv);
		default:
			g_printerr("error: verb '%s' not implemented for repo\n",
			           verb_name);
			return 1;
	}
}
