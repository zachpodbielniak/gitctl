/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-mirror.c - Mirror command handler
 *
 * Implements the "mirror" command with verb dispatch for: list, add,
 * remove, sync, and get.
 *
 * The "add" verb constructs a JSON body for the forge API and
 * creates the destination repository first, unless --no-create-repo is
 * given.
 *
 * All verbs parse their options and delegate to gctl_cmd_execute_verb().
 */

#define GCTL_COMPILATION

#include <string.h>
#include <json-glib/json-glib.h>

#include "commands/gitctl-cmd-common-private.h"
#include "commands/gitctl-cmd-mirror.h"

/* ── Verb dispatch table ─────────────────────────────────────────────── */

static const GctlVerbEntry mirror_verbs[] = {
	{ "list",   "List configured mirrors",         GCTL_VERB_LIST   },
	{ "add",    "Add a new mirror",                GCTL_VERB_CREATE },
	{ "remove", "Remove a mirror",                 GCTL_VERB_DELETE },
	{ "sync",   "Trigger mirror synchronization",  GCTL_VERB_SYNC   },
	{ "get",    "Show mirror details",             GCTL_VERB_GET    },
};

static const gsize N_MIRROR_VERBS = G_N_ELEMENTS(mirror_verbs);

/* ── Usage printer ───────────────────────────────────────────────────── */

/**
 * print_usage:
 *
 * Prints the usage summary for the "mirror" command, listing all
 * available verbs and their descriptions.
 */
static void
print_usage(void)
{
	gctl_cmd_print_verb_table("mirror", mirror_verbs, N_MIRROR_VERBS);
}

/* ── mirror list ─────────────────────────────────────────────────────── */

/**
 * cmd_mirror_list:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl mirror list".  No special arguments.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_mirror_list(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	gboolean use_pager = FALSE;

	GOptionEntry entries[] = {
		{ "pager", 0, 0, G_OPTION_ARG_NONE, &use_pager,
		  "Pipe output through $PAGER", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "- list configured mirrors", entries))
	{
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	if (use_pager)
		g_hash_table_insert(params, g_strdup("pager"), g_strdup("true"));

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_MIRROR,
	                             GCTL_VERB_LIST, NULL, params);
}

/* ── mirror add ──────────────────────────────────────────────────────── */

/*
 * prepare_destination:
 * @app: the #GctlApp instance
 * @url: the --url
 * @host: (nullable): its host, or %NULL if it could not be parsed
 * @owner: (nullable): its owner or nested namespace
 * @repo: (nullable): its repository name
 * @visibility: what the repository has to be
 * @is_explicit: whether --private was given
 * @source: the repository to mirror from
 *
 * Creates the destination of a mirror and sees to its visibility.
 *
 * A host that is in no forge's hosts cannot be asked.  That is an error
 * with --private; if only the source is private it is a warning.  Where
 * the forge is known, or the URL does not even say which host it is, a
 * destination that has to be private and cannot be checked is an error.
 *
 * Returns: %FALSE after printing the error if there must be no mirror
 */
static gboolean
prepare_destination(
	GctlApp            *app,
	const gchar        *url,
	const gchar        *host,
	const gchar        *owner,
	const gchar        *repo,
	GctlDestVisibility  visibility,
	gboolean            is_explicit,
	GctlForgeContext   *source
){
	GctlForgeType forge_type;
	GctlForge *forge;
	gboolean needs_private;

	needs_private = visibility == GCTL_DEST_VISIBILITY_PRIVATE ||
		visibility == GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW;
	if (host == NULL)
	{
		g_autofree gchar *shown_url = NULL;

		if (!needs_private)
			return TRUE;
		shown_url = gctl_url_for_message(url);
		g_printerr("error: cannot check that '%s' is private: the "
		           "URL does not name a host, an owner and a "
		           "repository. No mirror to it was added. Use "
		           "--no-create-repo to add it without a check\n",
		           shown_url);
		return FALSE;
	}

	forge_type = gctl_config_get_forge_for_host(
		gctl_app_get_config(app), host);
	if (forge_type == GCTL_FORGE_TYPE_UNKNOWN)
	{
		if (!needs_private)
			return TRUE;
		if (!is_explicit)
		{
			g_printerr("warning: cannot check that %s/%s on %s is "
			           "private, as the source may be: the host is "
			           "in no forges.<name>.hosts of the config. "
			           "Adding the mirror anyway\n",
			           owner, repo, host);
			return TRUE;
		}
		g_printerr("error: cannot check that %s/%s on %s is private: "
		           "unknown forge. No mirror to it was added. Add the "
		           "host to forges.<name>.hosts in the config, or use "
		           "--no-create-repo to add it without a check\n",
		           owner, repo, host);
		return FALSE;
	}

	forge = gctl_module_manager_find_forge(
		gctl_app_get_module_manager(app), forge_type);
	if (forge == NULL)
	{
		if (!needs_private)
			return TRUE;
		g_printerr("error: cannot check that %s/%s on %s is private: "
		           "no module for %s. No mirror to it was added\n",
		           owner, repo, host,
		           gctl_forge_type_to_string(forge_type));
		return FALSE;
	}

	return gctl_cmd_prepare_mirror_destination(
		app, forge, url, host, owner, repo, visibility,
		source, FALSE);
}

/**
 * cmd_mirror_add:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl mirror add --url <url> [options]".  Builds a JSON
 * request body and creates the destination repository first, unless
 * --no-create-repo is given.  A destination that has to be private gets
 * the mirror only after its forge confirmed that it is.
 *
 * --branches restricts the mirror to a set of branch names and glob
 * patterns (Forgejo's branch filter), e.g. --branches 'master,hotfix*'.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_mirror_add(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GError) error = NULL;
	GctlExecutor *executor;
	GctlContextResolver *resolver;
	GctlModuleManager *module_manager;
	GctlConfig *config;
	g_autoptr(GctlForgeContext) context = NULL;
	GctlForgeType source_forge_type;
	const gchar *default_remote;
	gchar **mirror_urls = NULL;
	gchar **opt_branches = NULL;
	g_autofree gchar *branch_filter = NULL;
	gchar *direction = NULL;
	gchar *interval = NULL;
	gboolean sync_on_commit = FALSE;
	gchar *opt_token = NULL;
	gchar *opt_username = NULL;
	gboolean skip_create_repo = FALSE;
	gboolean opt_private = FALSE;
	gboolean opt_public = FALSE;
	gboolean is_dry_run;
	gboolean is_interval_given;
	GctlDestVisibility visibility;
	gint ret;
	gint url_idx;

	GOptionEntry entries[] = {
		{ "url", 'u', 0, G_OPTION_ARG_STRING_ARRAY, &mirror_urls,
		  "Remote repository URL (repeatable)", "URL" },
		{ "direction", 'd', 0, G_OPTION_ARG_STRING, &direction,
		  "Mirror direction: only push (default)", "DIR" },
		{ "interval", 'i', 0, G_OPTION_ARG_STRING, &interval,
		  "Sync interval (default: 8h0m0s)", "INTERVAL" },
		{ "sync-on-commit", 0, 0, G_OPTION_ARG_NONE, &sync_on_commit,
		  "Sync on every push", NULL },
		{ "branches", 'b', 0, G_OPTION_ARG_STRING_ARRAY, &opt_branches,
		  "Only mirror these branches; comma-separated, globs allowed "
		  "(e.g. 'master,fix/*'). Repeatable. Default: all branches",
		  "LIST" },
		{ "token", 't', 0, G_OPTION_ARG_STRING, &opt_token,
		  "Auth token override for all destinations", "TOKEN" },
		{ "username", 0, 0, G_OPTION_ARG_STRING, &opt_username,
		  "Username override for all destinations", "USER" },
		{ "no-create-repo", 0, 0, G_OPTION_ARG_NONE, &skip_create_repo,
		  "Do not create, change or check the destination repo", NULL },
		{ "private", 'p', 0, G_OPTION_ARG_NONE, &opt_private,
		  "Destination must be private (default: match source)", NULL },
		{ "public", 0, 0, G_OPTION_ARG_NONE, &opt_public,
		  "Destination is made public (default: match source)", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "- add a new mirror", entries))
	{
		ret = 1;
		goto out;
	}

	if (mirror_urls == NULL || mirror_urls[0] == NULL)
	{
		g_printerr("error: --url is required (may be repeated)\n");
		g_printerr("Usage: gitctl mirror add --url <url> [--url <url2>] "
		           "[--branches 'master,fix/*'] [options]\n");
		ret = 1;
		goto out;
	}

	/* No forge here has a request that adds a pull mirror to a repository */
	if (direction != NULL && strcmp(direction, "push") != 0)
	{
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(direction);
		g_printerr("error: --direction '%s' is not possible: only push "
		           "mirrors can be added. 'repo migrate --mirror' makes "
		           "a new repository that pulls\n", shown);
		ret = 1;
		goto out;
	}

	/* Apply defaults */
	is_interval_given = interval != NULL;
	if (interval == NULL)
		interval = g_strdup("8h0m0s");

	/*
	 * Collapse every --branches occurrence into one comma-separated
	 * filter.  NULL means "mirror all branches", which is the forge
	 * default when the field is omitted entirely.
	 */
	branch_filter = gctl_cmd_normalize_branch_filter(opt_branches);

	/* Resolve the source forge context */
	executor = gctl_app_get_executor(app);
	resolver = gctl_app_get_resolver(app);
	module_manager = gctl_app_get_module_manager(app);
	config = gctl_app_get_config(app);
	default_remote = gctl_config_get_default_remote(config);

	context = gctl_context_resolver_resolve(resolver, default_remote, &error);
	if (context == NULL)
	{
		g_printerr("error: failed to resolve forge context: %s\n",
		           error ? error->message : "unknown error");
		ret = 1;
		goto out;
	}

	source_forge_type = gctl_forge_context_get_forge_type(context);
	if (!gctl_cmd_check_push_mirrors(source_forge_type, opt_branches,
	                                 "--branches"))
	{
		ret = 1;
		goto out;
	}
	if (gctl_forge_context_get_owner(context) == NULL ||
	    gctl_forge_context_get_repo_name(context) == NULL)
	{
		g_printerr("error: no repository given to mirror from: name it "
		           "with --repo OWNER/REPO, or run gitctl in its "
		           "checkout\n");
		ret = 1;
		goto out;
	}
	if (is_interval_given && source_forge_type == GCTL_FORGE_TYPE_GITLAB)
		g_printerr("warning: GitLab mirrors after a push and has no "
		           "interval; --interval will be ignored\n");

	/*
	 * A token that cannot be used stops the command before its first
	 * request.  A destination gets requests when its repository is
	 * created, and its token is the mirror's password unless --token
	 * gives one.
	 */
	if (!gctl_cmd_check_host_token(app, source_forge_type,
	        gctl_forge_context_get_host(context)))
	{
		ret = 1;
		goto out;
	}
	for (url_idx = 0; mirror_urls[url_idx] != NULL; url_idx++)
	{
		g_autofree gchar *host = NULL;
		g_autofree gchar *owner = NULL;
		g_autofree gchar *repo = NULL;
		GctlForgeType host_forge;

		if (opt_username != NULL && opt_token == NULL &&
		    gctl_cmd_url_has_password(mirror_urls[url_idx]))
		{
			g_printerr("error: --username would replace the login "
			           "in the --url; give --token with it, or "
			           "leave it out\n");
			ret = 1;
			goto out;
		}
		if (!gctl_cmd_parse_forge_url(app, mirror_urls[url_idx],
		                               &host, &owner, &repo))
			continue;

		host_forge = gctl_config_get_forge_for_host(config, host);
		if ((!skip_create_repo &&
		     !gctl_cmd_check_host_token(app, host_forge, host)) ||
		    (opt_token == NULL &&
		     !gctl_cmd_check_mirror_password(app, host_forge, host,
		                                     mirror_urls[url_idx])))
		{
			ret = 1;
			goto out;
		}
	}

	is_dry_run = gctl_executor_get_dry_run(executor);

	/* Nothing below looks at a destination that is not created */
	if (skip_create_repo && opt_private)
		g_printerr("warning: with --no-create-repo gitctl does not "
		           "check the destination: --private has no effect, "
		           "and the repository may be public\n");

	/*
	 * What the destination has to be, unless --no-create-repo leaves it
	 * alone: private with --private (it wins over --public) and when the
	 * source is not known to be public, else public.  Only the options
	 * may change a repository that exists.
	 */
	visibility = opt_private ? GCTL_DEST_VISIBILITY_PRIVATE
		: GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW;
	if (!skip_create_repo && !opt_private && opt_public)
	{
		visibility = GCTL_DEST_VISIBILITY_PUBLIC;
	}
	else if (!skip_create_repo && !opt_private)
	{
		g_autofree gchar *reason = NULL;
		GctlForge *src_forge;

		src_forge = gctl_module_manager_find_forge(
			module_manager, source_forge_type);
		if (src_forge != NULL &&
		    gctl_cmd_get_repo_visibility(
		        app, src_forge, context, &reason) ==
		    GCTL_REPO_VISIBILITY_PUBLIC)
			visibility = GCTL_DEST_VISIBILITY_PUBLIC_IF_NEW;

		if (reason != NULL && !gctl_app_get_dry_run(app))
			g_printerr("warning: could not read the visibility of "
			           "the source (%s); the destination has to be "
			           "private\n", reason);
		else if (gctl_app_get_verbose(app))
			g_printerr("note: source repo is %s, mirrored repos "
			           "will match\n",
			           visibility == GCTL_DEST_VISIBILITY_PUBLIC_IF_NEW
			               ? "public" : "not public");
	}

	/*
	 * Process each --url.  For each URL:
	 * 1. Auto-detect username + token from the destination
	 * 2. Create the destination repo and see to its visibility
	 *    (not with --no-create-repo)
	 * 3. Add the push mirror
	 * A destination that is refused does not stop the ones after it.
	 */
	ret = 0;
	gctl_cmd_collect_change_answers();
	for (url_idx = 0; mirror_urls[url_idx] != NULL; url_idx++)
	{
		const gchar *cur_url;
		g_autofree gchar *dest_host = NULL;
		g_autofree gchar *dest_owner = NULL;
		g_autofree gchar *dest_repo = NULL;
		g_autofree gchar *auto_username = NULL;
		g_autofree gchar *auto_token = NULL;
		const gchar *use_username;
		const gchar *use_token;
		g_autofree gchar *body = NULL;
		g_autoptr(GHashTable) params = NULL;
		gint url_ret;

		cur_url = mirror_urls[url_idx];

		/*
		 * Auto-detect username and token from the destination URL.
		 * Explicit --token/--username override the auto-detected values.
		 */
		if (gctl_cmd_parse_forge_url(app, cur_url, &dest_host,
		                              &dest_owner, &dest_repo))
		{
			auto_username = g_strdup(dest_owner);

			if (opt_token == NULL &&
			    !gctl_cmd_choose_mirror_password(app,
			        gctl_config_get_forge_for_host(config, dest_host),
			        dest_host, cur_url, "give it with --token",
			        &auto_token))
			{
				ret = 1;
				goto out;
			}
		}

		use_username = (opt_username != NULL) ? opt_username : auto_username;
		use_token = (opt_token != NULL) ? opt_token : auto_token;

		/* the default; --no-create-repo skips it */
		if (!skip_create_repo &&
		    !prepare_destination(app, cur_url, dest_host, dest_owner,
		                         dest_repo, visibility, opt_private,
		                         context))
		{
			ret = 1;
			continue;
		}

		/* Build the push mirror JSON body */
		body = gctl_cmd_build_push_mirror_body(source_forge_type, cur_url,
		                              use_username, use_token,
		                              interval, sync_on_commit,
		                              branch_filter, is_dry_run);

		if (body == NULL)
		{
			g_printerr("error: push mirrors not supported for %s\n",
			           gctl_forge_type_to_string(source_forge_type));
			ret = 1;
			goto out;
		}

		params = g_hash_table_new_full(g_str_hash, g_str_equal,
		                               g_free, g_free);
		g_hash_table_insert(params, g_strdup("body"), g_strdup(body));

		url_ret = gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_MIRROR,
		                                GCTL_VERB_CREATE, NULL, params);

		if (url_ret != 0)
			ret = url_ret;
	}

out:
	gctl_cmd_print_collected_answers(app, GCTL_RESOURCE_KIND_MIRROR);
	g_strfreev(mirror_urls);
	g_strfreev(opt_branches);
	g_free(direction);
	g_free(interval);
	g_free(opt_token);
	g_free(opt_username);

	return ret;
}

/* ── mirror remove ───────────────────────────────────────────────────── */

/**
 * cmd_mirror_remove:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl mirror remove <mirror-id>".  Requires --yes / -y
 * to confirm the destructive operation (skipped in --dry-run mode).
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_mirror_remove(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *mirror_id;
	gboolean opt_yes = FALSE;

	GOptionEntry entries[] = {
		{ "yes", 'y', 0, G_OPTION_ARG_NONE, &opt_yes,
		  "Skip confirmation prompt (DANGEROUS)", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<mirror-id> - remove a mirror", entries))
	{
		return 1;
	}

	if (argc < 2)
	{
		g_printerr("error: mirror identifier required\n");
		g_printerr("Usage: gitctl mirror remove [--yes] <mirror-id>\n");
		return 1;
	}

	mirror_id = argv[1];

	/* Require explicit --yes unless running in dry-run mode */
	if (!opt_yes && !gctl_app_get_dry_run(app))
	{
		gctl_cmd_print_permanent("remove mirror", mirror_id);
		g_printerr("Run with --yes to confirm, or --dry-run to preview.\n");
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("mirror_id"), g_strdup(mirror_id));

	if (opt_yes)
		g_hash_table_insert(params, g_strdup("confirm"), g_strdup("true"));

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_MIRROR,
	                             GCTL_VERB_DELETE, NULL, params);
}

/* ── mirror sync ─────────────────────────────────────────────────────── */

/**
 * cmd_mirror_sync:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl mirror sync [<mirror-id>]".  Forgejo and Gitea sync
 * all mirrors in one request and cannot sync a single one; GitLab only
 * has a request for a single one.  The wrong form is an error.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_mirror_sync(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) context = NULL;
	GctlForge *forge;
	GctlForgeType forge_type;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[mirror-id] - sync mirrors", NULL))
	{
		return 1;
	}

	context = gctl_cmd_resolve_context(app, &forge);
	if (context == NULL)
		return 1;
	forge_type = gctl_forge_context_get_forge_type(context);
	if (argc < 2 && forge_type == GCTL_FORGE_TYPE_GITLAB)
	{
		g_printerr("error: GitLab syncs one mirror at a time: give the "
		           "id that 'gitctl mirror list' shows\n");
		return 1;
	}
	if (argc >= 2 && (forge_type == GCTL_FORGE_TYPE_FORGEJO ||
	                  forge_type == GCTL_FORGE_TYPE_GITEA))
	{
		g_printerr("error: %s can only sync all mirrors of a "
		           "repository at once: leave the id out\n",
		           gctl_forge_type_to_string(forge_type));
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	if (argc >= 2)
		g_hash_table_insert(params, g_strdup("mirror_id"),
		                    g_strdup(argv[1]));

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_MIRROR,
	                             GCTL_VERB_SYNC, NULL, params);
}

/* ── mirror get ──────────────────────────────────────────────────────── */

/**
 * cmd_mirror_get:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl mirror get <mirror-id>".
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_mirror_get(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	const gchar *mirror_id;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<mirror-id> - view a mirror", NULL))
	{
		return 1;
	}

	if (argc < 2)
	{
		g_printerr("error: mirror identifier required\n");
		g_printerr("Usage: gitctl mirror get <mirror-id>\n");
		return 1;
	}

	mirror_id = argv[1];
	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("mirror_id"), g_strdup(mirror_id));

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_MIRROR,
	                             GCTL_VERB_GET, mirror_id, params);
}

/* ── Main entry point ────────────────────────────────────────────────── */

/**
 * gctl_cmd_mirror:
 * @app: the #GctlApp instance
 * @argc: argument count (verb + verb-specific args)
 * @argv: (array length=argc): argument vector, where argv[0] is the verb
 *
 * Main entry point for the "mirror" command.  Extracts the verb from
 * argv[0], looks it up in the dispatch table, and delegates to the
 * appropriate verb handler.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_mirror(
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
	entry = gctl_cmd_find_verb(mirror_verbs, N_MIRROR_VERBS, verb_name);

	if (entry == NULL)
	{
		gctl_cmd_print_unknown_verb("mirror", verb_name);
		print_usage();
		return 1;
	}

	switch (entry->verb)
	{
		case GCTL_VERB_LIST:
			return cmd_mirror_list(app, argc, argv);
		case GCTL_VERB_CREATE:
			return cmd_mirror_add(app, argc, argv);
		case GCTL_VERB_DELETE:
			return cmd_mirror_remove(app, argc, argv);
		case GCTL_VERB_SYNC:
			return cmd_mirror_sync(app, argc, argv);
		case GCTL_VERB_GET:
			return cmd_mirror_get(app, argc, argv);
		default:
			g_printerr("error: verb '%s' not implemented for mirror\n",
			           verb_name);
			return 1;
	}
}
