/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-common-private.h - Shared inline helper for command handlers
 *
 * This private header provides the execute_verb() function that all
 * command handlers use to dispatch an operation through the forge
 * interface.  It is included by each gitctl-cmd-*.c file and compiled
 * as a static inline to avoid link-time symbol collisions.
 *
 * This header is NOT part of the public API.
 */

#ifndef GCTL_CMD_COMMON_PRIVATE_H
#define GCTL_CMD_COMMON_PRIVATE_H

#include <glib.h>
#include <glib-object.h>
#include <json-glib/json-glib.h>
#include <unistd.h>

/* We need GCTL_COMPILATION so we can include internal headers directly */
#ifndef GCTL_COMPILATION
#define GCTL_COMPILATION
#endif

#include "gitctl-types.h"
#include "gitctl-enums.h"
#include "gitctl-error.h"
#include "core/gitctl-app.h"
#include "core/gitctl-executor.h"
#include "core/gitctl-http-client.h"
#include "core/gitctl-http-redirect-private.h"
#include "core/gitctl-redact-private.h"
#include "core/gitctl-context-resolver.h"
#include "core/gitctl-config.h"
#include "core/gitctl-api-util.h"
#include "core/gitctl-output-formatter.h"
#include "core/gitctl-output-private.h"
#include "boxed/gitctl-command-result.h"
#include "boxed/gitctl-forge-context.h"
#include "boxed/gitctl-resource.h"
#include "boxed/gitctl-http-request.h"
#include "interfaces/gitctl-forge.h"
#include "module/gitctl-module-manager.h"

/**
 * Destructive verb safety:
 *
 * All command handlers for destructive verbs (GCTL_VERB_DELETE and
 * similar remove operations) MUST require an explicit --yes / -y
 * flag from the user before proceeding.  Without it, the handler
 * prints a warning and returns 1 (unless --dry-run is active, in
 * which case the operation always proceeds since nothing executes).
 *
 * When --yes is supplied, the handler inserts a "confirm" key with
 * value "true" into the params hash table.  Forge modules MUST
 * check for this key before appending "--yes" to the CLI argv —
 * this prevents the forge CLI from auto-confirming without the
 * user's explicit consent.
 */

/**
 * GctlVerbEntry:
 * @name: the verb string (e.g. "list", "get")
 * @description: a short human-readable description for usage output
 * @verb: the #GctlVerb enum value
 *
 * A single entry in a command handler's verb dispatch table.
 */
typedef struct
{
	const gchar *name;
	const gchar *description;
	GctlVerb     verb;
} GctlVerbEntry;

/**
 * gctl_cmd_find_verb:
 * @table: (array length=n_entries): the verb dispatch table
 * @n_entries: number of entries in @table
 * @name: the verb string to search for
 *
 * Searches @table for a verb entry matching @name.
 *
 * Returns: (nullable): pointer to the matching #GctlVerbEntry, or %NULL
 */
static inline const GctlVerbEntry *
gctl_cmd_find_verb(
	const GctlVerbEntry *table,
	gsize                n_entries,
	const gchar         *name
){
	gsize i;

	if (name == NULL)
		return NULL;

	for (i = 0; i < n_entries; i++)
	{
		if (g_strcmp0(table[i].name, name) == 0)
			return &table[i];
	}

	return NULL;
}

/*
 * GctlCommand:
 * @name: the noun
 * @description: a short description for the usage output
 * @handler: runs the noun
 *
 * An entry of the program's table of nouns, which ends with a %NULL name.
 */
typedef struct
{
	const gchar *name;
	const gchar *description;
	gint       (*handler)(GctlApp *app, gint argc, gchar **argv);
} GctlCommand;

/*
 * gctl_cmd_completion_set_program:
 * @commands: the table of nouns
 * @early: (array zero-terminated=1): the options read before the noun
 * @globals: (array zero-terminated=1): the ones a verb also takes
 *
 * Tells "gitctl completion" what there is.  The arrays must last.
 */
void
gctl_cmd_completion_set_program(
	const GctlCommand  *commands,
	const GOptionEntry *early,
	const GOptionEntry *globals
);

/*
 * gctl_cmd_completion_take_verbs:
 * gctl_cmd_completion_take_options:
 *
 * "gitctl completion" calls each noun for its help and takes the tables
 * here, so what it offers is what the noun and its verbs read.  A command
 * must not do anything before it has parsed its options.
 *
 * Returns: %TRUE if the table was taken, and the command must return
 *     without a word; %FALSE in a normal run
 */
gboolean
gctl_cmd_completion_take_verbs(
	const GctlVerbEntry *table,
	gsize                n_entries
);

gboolean
gctl_cmd_completion_take_options(
	const GOptionEntry *entries
);

/**
 * gctl_cmd_print_verb_table:
 * @noun: the command noun (e.g. "pr", "issue")
 * @table: (array length=n_entries): the verb dispatch table
 * @n_entries: number of entries in @table
 *
 * Prints a usage summary listing all available verbs for a command noun.
 */
static inline void
gctl_cmd_print_verb_table(
	const gchar         *noun,
	const GctlVerbEntry *table,
	gsize                n_entries
){
	gsize i;

	if (gctl_cmd_completion_take_verbs(table, n_entries))
		return;

	g_printerr("Usage: gitctl %s <verb> [options]\n\n", noun);
	g_printerr("Available verbs:\n");

	for (i = 0; i < n_entries; i++)
	{
		g_printerr("  %-14s %s\n", table[i].name, table[i].description);
	}

	g_printerr("\nRun 'gitctl %s <verb> --help' for verb-specific options.\n",
	           noun);
}

/*
 * gctl_cmd_print_unknown_verb:
 * @noun: the command noun
 * @verb_name: what was given as its verb
 *
 * The error for a verb that @noun does not have.
 */
static inline void
gctl_cmd_print_unknown_verb(
	const gchar *noun,
	const gchar *verb_name
){
	g_autofree gchar *shown = NULL;

	shown = gctl_arg_for_message(verb_name);
	g_printerr("error: unknown verb '%s' for %s command\n", shown, noun);
}

/*
 * gctl_cmd_print_permanent:
 * @action: what is done to what, e.g. "delete webhook"
 * @id: the identifier from the command line
 *
 * The warning before a destructive verb that was given without --yes.
 */
static inline void
gctl_cmd_print_permanent(
	const gchar *action,
	const gchar *id
){
	g_autofree gchar *shown = NULL;

	shown = gctl_arg_for_message(id);
	g_printerr("warning: this will PERMANENTLY %s '%s'\n", action, shown);
}

/*
 * gctl_cmd_config_set_format_given:
 *
 * Says that the output format is from an option on the command line.  Only
 * then do `config list` and `config get` use it.
 */
void
gctl_cmd_config_set_format_given(void);

/**
 * GctlCmdGlobalsApplyFunc:
 * @user_data: the data given to gctl_cmd_set_verb_globals()
 * @error: (nullable): return location for a #GError
 *
 * Applies the global options a verb's parser has just read (those
 * written after the noun) to the running app.
 *
 * Returns: %TRUE on success, %FALSE with @error set
 */
typedef gboolean (*GctlCmdGlobalsApplyFunc)(
	gpointer   user_data,
	GError   **error
);

/**
 * gctl_cmd_set_verb_globals:
 * @entries: (array zero-terminated=1) (nullable): the global options a
 *     verb also accepts; the array must outlive every verb parse
 * @apply: (nullable): applies what a verb parse stored through @entries
 * @user_data: passed to @apply
 *
 * Registers the global options for every verb's option parser.  The
 * program's own parse stops at the noun, so a global option written
 * after the noun is read by the verb, which knows which of its own
 * options take a value (so `-b '-text'` stays the body).
 */
void
gctl_cmd_set_verb_globals(
	const GOptionEntry      *entries,
	GctlCmdGlobalsApplyFunc  apply,
	gpointer                 user_data
);

/**
 * gctl_cmd_verb_globals_group:
 * @verb_entries: (array zero-terminated=1) (nullable): the verb's options
 *
 * Builds a "Global Options" group from the registered global options.
 * A global option whose long name the verb also uses is left out; one
 * whose short letter the verb also uses keeps only its long name, so
 * the verb's own option wins (`release create -n` is --notes).
 *
 * Returns: (transfer full) (nullable): the group, or %NULL when no
 *     global options are registered
 */
GOptionGroup *
gctl_cmd_verb_globals_group(
	const GOptionEntry *verb_entries
);

/**
 * gctl_cmd_apply_verb_globals:
 * @error: (nullable): return location for a #GError
 *
 * Runs the registered apply function after a verb parse.
 *
 * Returns: %TRUE on success or when nothing is registered
 */
gboolean
gctl_cmd_apply_verb_globals(
	GError **error
);

/*
 * gctl_cmd_check_positionals:
 * @argc: (inout): the argument count a verb's parse left
 * @argv: the arguments, with the verb first
 * @usage: the verb's parameter string, such as "<number> - close it"
 *
 * Counts what @usage names before its " - ", and refuses an argument
 * beyond that: a verb would ignore it, and `pr close 7 8` closed one of
 * two (VENTURE #1004).  A "--" that GOption kept is removed: it is not an
 * argument.
 *
 * Returns: %FALSE, after an error message, if there is one too many
 */
gboolean
gctl_cmd_check_positionals(
	gint         *argc,
	gchar       **argv,
	const gchar  *usage
);

static inline gboolean
gctl_cmd_parse_verb_options(
	gint          *argc,
	gchar       ***argv,
	const gchar   *parameter_string,
	GOptionEntry  *entries
){
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) error = NULL;

	GOptionGroup *globals;

	if (gctl_cmd_completion_take_options(entries))
		return FALSE;

	context = g_option_context_new(parameter_string);
	if (entries != NULL)
		g_option_context_add_main_entries(context, entries, NULL);

	/*
	 * The global options are read here too, so they may follow the
	 * noun and verb, and so their letters never eat the value of a
	 * verb option.  The context owns the group.
	 */
	globals = gctl_cmd_verb_globals_group(entries);
	if (globals != NULL)
		g_option_context_add_group(context, globals);

	if (!g_option_context_parse(context, argc, argv, &error))
	{
		g_autofree gchar *shown = NULL;

		shown = gctl_option_error_for_message(error->message, *argv);
		g_printerr("error: %s\n", shown);
		return FALSE;
	}

	/* apply any global option this parse read */
	if (!gctl_cmd_apply_verb_globals(&error))
	{
		g_printerr("error: %s\n", error->message);
		return FALSE;
	}

	return gctl_cmd_check_positionals(argc, *argv, parameter_string);
}

/**
 * gctl_cmd_normalize_branch_filter:
 * @branches: (nullable) (array zero-terminated=1): raw --branches values as
 *     collected by #G_OPTION_ARG_STRING_ARRAY
 *
 * Normalizes the user-supplied branch filter into the single
 * comma-separated form Forgejo stores in a push mirror's
 * "branch_filter" field.
 *
 * The flag may be repeated and each occurrence may itself be a
 * comma-separated list, so "--branches master --branches 'hotfix*,dev'"
 * and "--branches 'master, hotfix*, dev'" both normalize to
 * "master,hotfix*".  Surrounding whitespace is trimmed and empty
 * entries are dropped, matching Forgejo's documented behaviour.
 * Patterns may contain slashes, as in a "fix" directory followed by
 * a wildcard.
 *
 * Returns: (transfer full) (nullable): the normalized filter, or %NULL
 *     when no usable branch pattern was supplied
 */
static inline gchar *
gctl_cmd_normalize_branch_filter(
	gchar **branches
){
	g_autoptr(GPtrArray) items = NULL;
	gint i;

	if (branches == NULL || branches[0] == NULL)
		return NULL;

	items = g_ptr_array_new_with_free_func(g_free);

	/* Flatten every occurrence of the flag into a single list */
	for (i = 0; branches[i] != NULL; i++)
	{
		g_auto(GStrv) parts = NULL;
		gint j;

		parts = g_strsplit(branches[i], ",", -1);

		for (j = 0; parts[j] != NULL; j++)
		{
			gchar *entry;

			entry = g_strstrip(parts[j]);
			if (*entry != '\0')
				g_ptr_array_add(items, g_strdup(entry));
		}
	}

	if (items->len == 0)
		return NULL;

	g_ptr_array_add(items, NULL);

	return g_strjoinv(",", (gchar **)items->pdata);
}

/**
 * gctl_cmd_branch_filter_to_regex:
 * @filter: (nullable): a normalized branch filter (see
 *     gctl_cmd_normalize_branch_filter())
 *
 * Translates a Forgejo-style glob branch filter into the anchored
 * regular expression GitLab expects in "mirror_branch_regex", since
 * GitLab matches branch names by regex rather than by glob.
 *
 * "master,hotfix*" becomes "^(master|hotfix.*)$".  Glob wildcards are
 * expanded ("*" to ".*", "?" to ".") and every other regex
 * metacharacter is escaped so branch names such as "release-1.0"
 * match literally.
 *
 * Returns: (transfer full) (nullable): a newly allocated regex, or
 *     %NULL when @filter is empty
 */
static inline gchar *
gctl_cmd_branch_filter_to_regex(
	const gchar *filter
){
	g_auto(GStrv) items = NULL;
	g_autoptr(GString) regex = NULL;
	guint n_patterns;
	gint i;

	if (filter == NULL || *filter == '\0')
		return NULL;

	items = g_strsplit(filter, ",", -1);
	regex = g_string_new("^(");
	n_patterns = 0;

	for (i = 0; items[i] != NULL; i++)
	{
		const gchar *p;

		if (items[i][0] == '\0')
			continue;

		if (n_patterns > 0)
			g_string_append_c(regex, '|');
		n_patterns++;

		for (p = items[i]; *p != '\0'; p++)
		{
			switch (*p)
			{
				/* Glob wildcards */
				case '*':
					g_string_append(regex, ".*");
					break;
				case '?':
					g_string_append_c(regex, '.');
					break;

				/* Regex metacharacters must match literally */
				case '.':
				case '+':
				case '(':
				case ')':
				case '[':
				case ']':
				case '{':
				case '}':
				case '^':
				case '$':
				case '|':
				case '\\':
					g_string_append_c(regex, '\\');
					g_string_append_c(regex, *p);
					break;

				default:
					g_string_append_c(regex, *p);
					break;
			}
		}
	}

	if (n_patterns == 0)
		return NULL;

	g_string_append(regex, ")$");

	return g_string_free(g_steal_pointer(&regex), FALSE);
}

/*
 * gctl_str_replace:
 * @haystack: the input string
 * @needle: the substring to find
 * @replacement: the replacement string
 *
 * Replaces all occurrences of @needle in @haystack with @replacement.
 *
 * Returns: (transfer full): a newly allocated string
 */
static inline gchar *
gctl_str_replace(
	const gchar *haystack,
	const gchar *needle,
	const gchar *replacement
){
	g_auto(GStrv) parts = NULL;
	parts = g_strsplit(haystack, needle, -1);
	return g_strjoinv(replacement, parts);
}

typedef struct
{
	GctlResourceKind  kind;
	GctlVerb          verb;
	const gchar      *method;
	const gchar      *endpoint;
} GctlApiFallbackEntry;

static const GctlApiFallbackEntry api_fallbacks[] = {
	/* PR operations */
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_LIST,
	  "GET", "/repos/{owner}/{repo}/pulls" },
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_GET,
	  "GET", "/repos/{owner}/{repo}/pulls/{number}" },
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_CREATE,
	  "POST", "/repos/{owner}/{repo}/pulls" },
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_CLOSE,
	  "PATCH", "/repos/{owner}/{repo}/pulls/{number}" },
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_REOPEN,
	  "PATCH", "/repos/{owner}/{repo}/pulls/{number}" },
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_MERGE,
	  "POST", "/repos/{owner}/{repo}/pulls/{number}/merge" },
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_COMMENT,
	  "POST", "/repos/{owner}/{repo}/issues/{number}/comments" },
	{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_REVIEW,
	  "POST", "/repos/{owner}/{repo}/pulls/{number}/reviews" },

	/* Issue operations */
	{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_LIST,
	  "GET", "/repos/{owner}/{repo}/issues" },
	{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_GET,
	  "GET", "/repos/{owner}/{repo}/issues/{number}" },
	{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_CREATE,
	  "POST", "/repos/{owner}/{repo}/issues" },
	{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_CLOSE,
	  "PATCH", "/repos/{owner}/{repo}/issues/{number}" },
	{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_REOPEN,
	  "PATCH", "/repos/{owner}/{repo}/issues/{number}" },
	{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_COMMENT,
	  "POST", "/repos/{owner}/{repo}/issues/{number}/comments" },

	/* Repo operations */
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_LIST,
	  "GET", "/user/repos" },
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_GET,
	  "GET", "/repos/{owner}/{repo}" },
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_CREATE,
	  "POST", "/user/repos" },
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_DELETE,
	  "DELETE", "/repos/{owner}/{repo}" },
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_FORK,
	  "POST", "/repos/{owner}/{repo}/forks" },
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT,
	  "PATCH", "/repos/{owner}/{repo}" },

	/* Release operations */
	{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_LIST,
	  "GET", "/repos/{owner}/{repo}/releases" },
	{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_GET,
	  "GET", "/repos/{owner}/{repo}/releases/{number}" },
	{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_CREATE,
	  "POST", "/repos/{owner}/{repo}/releases" },
	{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_DELETE,
	  "DELETE", "/repos/{owner}/{repo}/releases/{number}" },

	/* Mirror operations (push mirrors) */
	{ GCTL_RESOURCE_KIND_MIRROR, GCTL_VERB_LIST,
	  "GET", "/repos/{owner}/{repo}/push_mirrors" },
	{ GCTL_RESOURCE_KIND_MIRROR, GCTL_VERB_CREATE,
	  "POST", "/repos/{owner}/{repo}/push_mirrors" },
	{ GCTL_RESOURCE_KIND_MIRROR, GCTL_VERB_DELETE,
	  "DELETE", "/repos/{owner}/{repo}/push_mirrors/{mirror_id}" },
	{ GCTL_RESOURCE_KIND_MIRROR, GCTL_VERB_SYNC,
	  "POST", "/repos/{owner}/{repo}/push_mirrors-sync" },
	{ GCTL_RESOURCE_KIND_MIRROR, GCTL_VERB_GET,
	  "GET", "/repos/{owner}/{repo}/push_mirrors/{mirror_id}" },

	/* CI operations */
	{ GCTL_RESOURCE_KIND_CI, GCTL_VERB_LIST,
	  "GET", "/repos/{owner}/{repo}/actions/runs" },
	{ GCTL_RESOURCE_KIND_CI, GCTL_VERB_GET,
	  "GET", "/repos/{owner}/{repo}/actions/runs/{number}" },

	/* Label operations */
	{ GCTL_RESOURCE_KIND_LABEL, GCTL_VERB_LIST,
	  "GET", "/repos/{owner}/{repo}/labels" },
	{ GCTL_RESOURCE_KIND_LABEL, GCTL_VERB_CREATE,
	  "POST", "/repos/{owner}/{repo}/labels" },
	{ GCTL_RESOURCE_KIND_LABEL, GCTL_VERB_DELETE,
	  "DELETE", "/repos/{owner}/{repo}/labels/{number}" },

	/* Notification operations */
	{ GCTL_RESOURCE_KIND_NOTIFICATION, GCTL_VERB_LIST,
	  "GET", "/notifications" },
	{ GCTL_RESOURCE_KIND_NOTIFICATION, GCTL_VERB_READ,
	  "PUT", "/notifications" },

	/* Key operations */
	{ GCTL_RESOURCE_KIND_KEY, GCTL_VERB_LIST,
	  "GET", "/user/keys" },
	{ GCTL_RESOURCE_KIND_KEY, GCTL_VERB_CREATE,
	  "POST", "/user/keys" },
	{ GCTL_RESOURCE_KIND_KEY, GCTL_VERB_DELETE,
	  "DELETE", "/user/keys/{number}" },

	/* Webhook operations */
	{ GCTL_RESOURCE_KIND_WEBHOOK, GCTL_VERB_LIST,
	  "GET", "/repos/{owner}/{repo}/hooks" },
	{ GCTL_RESOURCE_KIND_WEBHOOK, GCTL_VERB_GET,
	  "GET", "/repos/{owner}/{repo}/hooks/{number}" },
	{ GCTL_RESOURCE_KIND_WEBHOOK, GCTL_VERB_CREATE,
	  "POST", "/repos/{owner}/{repo}/hooks" },
	{ GCTL_RESOURCE_KIND_WEBHOOK, GCTL_VERB_DELETE,
	  "DELETE", "/repos/{owner}/{repo}/hooks/{number}" },

	/* Repo star */
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_STAR,
	  "PUT", "/user/starred/{owner}/{repo}" },
	{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_UNSTAR,
	  "DELETE", "/user/starred/{owner}/{repo}" },
};

static inline const GctlApiFallbackEntry *
gctl_cmd_find_api_fallback(
	GctlResourceKind kind,
	GctlVerb         verb
){
	gsize i;
	for (i = 0; i < G_N_ELEMENTS(api_fallbacks); i++) {
		if (api_fallbacks[i].kind == kind &&
		    api_fallbacks[i].verb == verb)
			return &api_fallbacks[i];
	}
	return NULL;
}

static inline gchar *
gctl_cmd_expand_endpoint(
	const gchar      *tmpl,
	GctlForgeContext *context,
	GHashTable       *params
){
	g_autofree gchar *s1 = NULL;
	g_autofree gchar *s2 = NULL;
	g_autofree gchar *s3 = NULL;
	gchar *result;
	const gchar *number;
	const gchar *mirror_id;

	s1 = gctl_str_replace(tmpl, "{owner}",
	                       gctl_forge_context_get_owner(context));
	s2 = gctl_str_replace(s1, "{repo}",
	                       gctl_forge_context_get_repo_name(context));

	number = (params != NULL)
		? (const gchar *)g_hash_table_lookup(params, "number")
		: NULL;

	if (number != NULL)
		s3 = gctl_str_replace(s2, "{number}", number);
	else
		s3 = g_strdup(s2);

	mirror_id = (params != NULL)
		? (const gchar *)g_hash_table_lookup(params, "mirror_id")
		: NULL;

	if (mirror_id != NULL && strstr(s3, "{mirror_id}") != NULL)
		result = gctl_str_replace(s3, "{mirror_id}", mirror_id);
	else
		result = g_strdup(s3);

	return result;
}

/*
 * gctl_cmd_load_commits:
 * @app: the #GctlApp instance
 * @limit: the most commits to read
 * @branch: (nullable): the revision to start at, or %NULL for HEAD
 * @error: return location for a #GError
 *
 * Reads commits of the local repository with `git log`.  Each is a
 * resource of kind %GCTL_RESOURCE_KIND_COMMIT.  For the table format its
 * hash is short and its date relative ("2 days ago"); for the others the
 * hash is complete and the date is ISO 8601.  In a dry run the command is
 * printed and the list is empty.
 *
 * Returns: (transfer full) (nullable) (element-type GctlResource): the
 *     commits, or %NULL on error
 */
GPtrArray *
gctl_cmd_load_commits(
	GctlApp      *app,
	gint          limit,
	const gchar  *branch,
	GError      **error
);

static inline GctlCommandResult *
gctl_cmd_api_call(
	GctlApp          *app,
	GctlForge        *forge,
	GctlForgeContext *context,
	const gchar      *method,
	const gchar      *endpoint,
	const gchar      *body,
	GError          **error
){
	g_autoptr(GctlHttpRequest) req = NULL;
	GctlHttpClient *http;

	http = gctl_app_get_http_client(app);
	if (http == NULL) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_GENERAL,
			"application not properly initialized");
		return NULL;
	}

	req = gctl_forge_build_api_request(
		forge, method, endpoint, body, context, error);
	if (req == NULL)
		return NULL;

	return gctl_http_client_send(
		http, req, gctl_forge_get_forge_type(forge), error);
}

/**
 * gctl_cmd_add_namespace_id:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the context the create request will be sent with
 * @params: (nullable): the repo create params; the function adds
 *     "namespace_id"
 * @error: (nullable): return location for a #GError
 *
 * Prepares a repo create.  GitLab takes the group of a new project only
 * as a numeric id, so when @params names an owner its namespace is
 * looked up first, with `GET /namespaces/{url-encoded full path}`.  That
 * answers for a user's namespace as well as for a group.  Other forges,
 * and a create without an owner, need nothing and send nothing.
 *
 * A dry run has no answer: the id is then a placeholder, and a note
 * says so.
 *
 * Returns: %TRUE when the create may go ahead, %FALSE with @error set
 *     when the namespace is unknown or the answer has no usable id
 */
gboolean
gctl_cmd_add_namespace_id(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GHashTable        *params,
	GError           **error
);

/*
 * gctl_cmd_check_target:
 *
 * See gitctl-cmd-dispatch.c.
 */
gboolean
gctl_cmd_check_target(
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	GHashTable        *params,
	GError           **error
);

/*
 * gctl_cmd_fetch_list:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the forge context
 * @kind: what to list
 * @params: the filters, the order ("sort") and "limit"; without a limit
 *     the list is complete.  "limit" and "page" are changed
 * @error: return location for a #GError
 *
 * Reads as many pages as the list needs.  Filters and orders that the
 * forge does not know are applied here, before the list is cut to the
 * limit.  In a dry run the request for the first page is shown.
 *
 * Returns: (transfer full) (nullable) (element-type GctlResource): the
 *     list, empty in a dry run, or %NULL with @error set: also if only a
 *     later page failed, or if the answer is no list
 */
GPtrArray *
gctl_cmd_fetch_list(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GHashTable        *params,
	GError           **error
);

/*
 * gctl_cmd_check_change_answer:
 * @result: the answer to a request that changes something
 *
 * A forge answers it with JSON or with nothing.
 *
 * Returns: %FALSE after an error message if the answer is anything else
 */
gboolean
gctl_cmd_check_change_answer(const GctlCommandResult *result);

/*
 * gctl_cmd_set_output_chosen:
 *
 * Notes that the user gave --output or GITCTL_OUTPUT.  The "output" of a
 * configuration file is only the default for lists and `get`.
 */
void
gctl_cmd_set_output_chosen(void);

/*
 * gctl_cmd_collect_change_answers:
 *
 * With an --output, gctl_cmd_print_change_answer() keeps the resources from
 * here on for gctl_cmd_print_collected_answers(), so that the answers to
 * several requests are one list.
 */
void
gctl_cmd_collect_change_answers(void);

/*
 * gctl_cmd_print_collected_answers:
 * @app: the #GctlApp instance
 * @kind: the kind of what was changed
 *
 * Prints what gctl_cmd_collect_change_answers() has kept, if anything.
 */
void
gctl_cmd_print_collected_answers(
	GctlApp          *app,
	GctlResourceKind  kind
);

/*
 * gctl_cmd_print_change_answer:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @kind: the kind of what was changed
 * @result: the answer to the request
 *
 * With an --output the answer is printed as `get` prints a resource of
 * @kind.  Nothing goes to stdout then if it is empty or something else,
 * such as a comment.  Without --output it is printed as it came, but for
 * the "runners_token" of a GitLab project.  Checks nothing, see
 * gctl_cmd_check_change_answer(), and is not for a dry run.
 */
void
gctl_cmd_print_change_answer(
	GctlApp                 *app,
	GctlForge               *forge,
	GctlResourceKind         kind,
	const GctlCommandResult *result
);

/*
 * gctl_cmd_fetch_endpoint:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the forge context
 * @endpoint: the path of a list, without a query
 * @error: return location for a #GError
 *
 * Reads every page of a list that is no kind of its own.
 *
 * Returns: (transfer full) (nullable) (element-type JsonNode): the
 *     entries, none in a dry run, or %NULL with @error set
 */
GPtrArray *
gctl_cmd_fetch_endpoint(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	const gchar       *endpoint,
	GError           **error
);

/*
 * gctl_cmd_prepare_params:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the context the request will be sent with
 * @kind: resource kind
 * @verb: action
 * @params: (nullable): the request parameters, which this completes
 * @error: return location for a #GError
 *
 * Adds what the forge needs and the user did not give: the id of a
 * release, label or user that was named ("number", "label_ids",
 * "assignee_ids"), the colour of a label, the branches of a pull request.
 * Most requests need nothing.  In a dry run an id is a placeholder, and
 * a note says so.
 *
 * Returns: %FALSE with @error set if the request must not be sent
 */
gboolean
gctl_cmd_prepare_params(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	GHashTable        *params,
	GError           **error
);

/*
 * gctl_cmd_sets_labels_apart:
 * @forge: the forge module
 * @kind: resource kind
 * @verb: action
 * @params: (nullable): the prepared request parameters
 *
 * Returns: whether gctl_cmd_set_issue_labels() has to follow the request
 */
gboolean
gctl_cmd_sets_labels_apart(
	GctlForge        *forge,
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
);

/*
 * gctl_cmd_set_issue_labels:
 * @app: the #GctlApp instance
 * @forge: the module of Forgejo or Gitea
 * @context: the repository
 * @params: the prepared request parameters
 * @error: return location for a #GError
 *
 * Replaces the labels of an issue.
 *
 * Returns: (transfer full) (nullable): the answer
 */
GctlCommandResult *
gctl_cmd_set_issue_labels(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GHashTable        *params,
	GError           **error
);

gboolean
gctl_cmd_remote_is_context_repo(
	GctlConfig       *config,
	GctlForgeContext *context
);

/*
 * gctl_cmd_forge_call_for_answer:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the forge context
 * @kind: resource kind
 * @verb: action
 * @params: (nullable): request parameters
 * @answer: (out caller-allocates) (nullable): what is known of the answer
 * @error: (nullable): return location for a #GError
 *
 * Builds and sends one request; see gctl_http_client_send_for_answer().
 * With @answer it follows no redirect.
 *
 * Returns: (transfer full) (nullable): the result, or %NULL
 */
GctlCommandResult *
gctl_cmd_forge_call_for_answer(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	GHashTable        *params,
	GctlHttpAnswer    *answer,
	GError           **error
);

static inline GctlCommandResult *
gctl_cmd_forge_call(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	GHashTable        *params,
	GError           **error
){
	return gctl_cmd_forge_call_for_answer(
		app, forge, context, kind, verb, params, NULL, error);
}

/*
 * gctl_cmd_repo_context_new:
 * @app: the #GctlApp instance
 * @forge_type: the forge
 * @remote_url: (nullable): the remote URL, if there is one
 * @owner: (nullable): owner or nested namespace
 * @repo: (nullable): repository name
 * @host: (nullable): the forge's host
 *
 * A context for a repository that is not the resolver's.  Like the
 * resolver it takes the API address from the config (api_url), so that
 * the request reaches the server the config names for @host.
 *
 * Returns: (transfer full): the context
 */
GctlForgeContext *
gctl_cmd_repo_context_new(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *remote_url,
	const gchar   *owner,
	const gchar   *repo,
	const gchar   *host
);

/* why gctl_cmd_parse_mirror_url() refuses a URL, for the error message */
#define GCTL_CMD_MIRROR_URL_RULE \
	"give it as https://HOST/OWNER/REPO, ssh://HOST/OWNER/REPO or " \
	"[USER@]HOST:OWNER/REPO, with no query, fragment, '.' or '..', " \
	"no '%' in the path and none of []@:?# in the owner or name"

/*
 * gctl_cmd_parse_mirror_url:
 * @url: the URL of a mirror's destination, or of a repository to migrate
 * @out_host: (out) (transfer full): the hostname
 * @out_owner: (out) (transfer full): the owner or nested namespace
 * @out_repo: (out) (transfer full): the repository name, without ".git"
 *
 * Which repository on which forge git means by @url.  Only http, https
 * and ssh URLs, with the scheme in any case, and the scp form
 * ([user@]host:owner/repo) say that.  Everything else is refused: a path,
 * a file:// or git:// URL and a remote helper (ext::...), but also a
 * path that a server can read as another repository, with ".." or a
 * percent-encoded character in it, a query or fragment, a '[' or ']'
 * before the last '@', and any of "[]@:?#" in the owner or repository
 * name: http:/USER:PASSWORD@HOST/REPO would have a password there.
 *
 * Returns: %FALSE, with nothing set, if @url names no such repository
 */
gboolean
gctl_cmd_parse_mirror_url(
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo
);

/*
 * gctl_cmd_parse_forge_url:
 * @app: the #GctlApp instance
 * @url: a repository's URL
 * @out_host: (out) (transfer full): its host
 * @out_owner: (out) (transfer full): its owner or nested namespace
 * @out_repo: (out) (transfer full): its name
 *
 * Like gctl_cmd_parse_mirror_url(), but the path that the config's forge
 * is installed below is not a part of the owner.
 *
 * Returns: %TRUE if @url names a repository
 */
gboolean
gctl_cmd_parse_forge_url(
	GctlApp      *app,
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo
);

/*
 * gctl_cmd_host_has_address:
 * @config: the #GctlConfig
 * @forge_type: the forge of @host
 * @host: the host of a URL
 *
 * Whether the config gives a request for @host an address of @host.
 * The forge-level `api_url` is the server of the configured default_host
 * (and its ssh_host), also if GITCTL_HOST_* names another host.
 * gctl_config_get_api_url_for_host() gives it to every other host of the
 * forge too, but that server's "acme" is not the one the URL names
 * (VENTURE #947, #959).
 *
 * Returns: %FALSE if the request would go to the default_host's server
 */
gboolean
gctl_cmd_host_has_address(
	GctlConfig    *config,
	GctlForgeType  forge_type,
	const gchar   *host
);

/*
 * GctlRepoVisibility:
 *
 * What a forge says about who can see a repository.  Unknown is an
 * answer that does not say it.
 */
typedef enum {
	GCTL_REPO_VISIBILITY_UNKNOWN,
	GCTL_REPO_VISIBILITY_PUBLIC,
	GCTL_REPO_VISIBILITY_INTERNAL,
	GCTL_REPO_VISIBILITY_PRIVATE
} GctlRepoVisibility;

/*
 * gctl_cmd_visibility_of_repo:
 * @obj: (nullable): a repository as the forge's API describes it
 * @forge_type: the forge
 *
 * Returns: its visibility; unknown unless @obj clearly says it
 */
GctlRepoVisibility
gctl_cmd_visibility_of_repo(
	JsonObject    *obj,
	GctlForgeType  forge_type
);

/*
 * gctl_cmd_owner_is_org:
 * @owner: (nullable): the owner a repository is to be created under
 *
 * An owner sends the create to that organization or group.  The user's
 * own account is not one: it is where a request without an owner
 * creates.  GITCTL_USER has its name, or several with commas between
 * them if they differ from forge to forge.
 *
 * Returns: whether the create request must name @owner
 */
gboolean
gctl_cmd_owner_is_org(const gchar *owner);

/*
 * gctl_cmd_own_accounts:
 *
 * Returns: (transfer none): what GITCTL_USER has, or ""
 */
const gchar *
gctl_cmd_own_accounts(void);

/* see gitctl-cmd-dispatch.c; both return what is wrong, or %NULL */
gchar *
gctl_cmd_check_url_port(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *url,
	const gchar   *host
);

gchar *
gctl_cmd_check_password_url(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *url,
	const gchar   *host
);

/*
 * gctl_cmd_get_repo_visibility:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the repository
 * @out_reason: (out) (transfer full) (nullable): why it is not known, or
 *     %NULL if it is
 *
 * Asks the forge for the repository.  A redirect is not followed: what
 * it leads to is another repository, or another server.  An answer that
 * names another repository than @context says nothing about it either.
 *
 * Returns: the visibility; unknown in a dry run
 */
GctlRepoVisibility
gctl_cmd_get_repo_visibility(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	gchar            **out_reason
);

/*
 * gctl_cmd_ensure_repo_visibility:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the repository
 * @want_private: %TRUE for private, %FALSE for public
 * @out_reason: (out) (transfer full) (nullable): why it is not confirmed
 *
 * Asks the forge to change the visibility.  Only the visibility in the
 * forge's answer to that, or else to a GET after it, confirms it; a
 * status 200 alone does not.  Neither request follows a redirect.
 *
 * Returns: %TRUE if the forge confirmed it, and in a dry run
 */
gboolean
gctl_cmd_ensure_repo_visibility(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	gboolean           want_private,
	gchar            **out_reason
);

/*
 * GctlDestVisibility:
 * @GCTL_DEST_VISIBILITY_PRIVATE: private, or there is no mirror
 * @GCTL_DEST_VISIBILITY_PUBLIC: public, also if the repository exists
 * @GCTL_DEST_VISIBILITY_PUBLIC_IF_NEW: public if this creates it; a
 *     repository that exists, or may exist, is left alone
 *
 * @GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW: private, or there is no mirror;
 *     a repository that exists is only asked for, not changed
 *
 * What the destination of a push mirror has to be.
 */
typedef enum {
	GCTL_DEST_VISIBILITY_PRIVATE,
	GCTL_DEST_VISIBILITY_PUBLIC,
	GCTL_DEST_VISIBILITY_PUBLIC_IF_NEW,
	GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW
} GctlDestVisibility;

/*
 * gctl_cmd_prepare_mirror_destination:
 * @app: the #GctlApp instance
 * @forge: the destination's forge module
 * @url: the destination URL
 * @host: its host
 * @owner: its owner or nested namespace
 * @repo: its repository name
 * @visibility: what the repository has to be
 * @source: the repository to mirror from
 * @must_be_new: whether @source is known to be still empty
 *
 * A mirror of an empty repository would delete what the destination has.
 * If that was there before, @source is asked whether it is empty, unless
 * @must_be_new says so already, and there is no mirror then.
 *
 * Creates the destination of a push mirror and sees to its visibility.
 * If the config does not say that the API it names for @host is that of
 * @url, there is no request, whatever @visibility is.  A create that
 * fails is a warning, since the repository may exist.  A repository that
 * has to be private and is not confirmed to be is an error; any other
 * visibility that is not reached is a warning.
 *
 * Returns: %FALSE, after printing the error, if there must be no mirror
 */
gboolean
gctl_cmd_prepare_mirror_destination(
	GctlApp            *app,
	GctlForge          *forge,
	const gchar        *url,
	const gchar        *host,
	const gchar        *owner,
	const gchar        *repo,
	GctlDestVisibility  visibility,
	GctlForgeContext   *source,
	gboolean            must_be_new
);

/**
 * gctl_cmd_build_push_mirror_body:
 * @forge_type: the forge that does the pushing
 * @url: the remote mirror URL
 * @username: (nullable): authentication username
 * @token: (nullable): authentication token / password
 * @interval: the sync interval string (e.g. "8h0m0s")
 * @sync_on_commit: whether to sync on every push
 * @branch_filter: (nullable): comma-separated branch filter, e.g.
 *     "master,hotfix*"; %NULL mirrors every branch
 * @mask_token: if %TRUE, replaces the token with "***" (for dry-run)
 *
 * Builds the JSON request body that creates a push mirror:
 *
 * - Forgejo/Gitea: remote_address, remote_username, remote_password,
 *   interval, sync_on_commit and branch_filter
 * - GitLab: url with the credentials in it, enabled, and
 *   mirror_branch_regex for a branch filter, since GitLab matches by
 *   regex and not by glob.  It has no interval and mirrors after a push.
 *
 * Returns: (transfer full) (nullable): a JSON string, or %NULL if the
 *     forge type does not support push mirrors
 */
gchar *
gctl_cmd_build_push_mirror_body(
	GctlForgeType  forge_type,
	const gchar   *url,
	const gchar   *username,
	const gchar   *token,
	const gchar   *interval,
	gboolean       sync_on_commit,
	const gchar   *branch_filter,
	gboolean       mask_token
);

/**
 * gctl_cmd_check_push_mirrors:
 * @forge_type: the forge that is to do the pushing
 * @branches: (nullable) (array zero-terminated=1): the branch filter
 * @option: the name of the option @branches came from
 *
 * To be asked before the first request of a command that adds push
 * mirrors: nothing may be created or changed for a mirror that cannot
 * be (VENTURE #1005).  Warns of a filter that the forge has no field for.
 *
 * Returns: %FALSE after printing the error if there can be no mirror
 */
gboolean
gctl_cmd_check_push_mirrors(
	GctlForgeType  forge_type,
	gchar        **branches,
	const gchar   *option
);

/**
 * gctl_cmd_check_host_token:
 * @app: the #GctlApp instance
 * @forge_type: forge of @host
 * @host: (nullable): a host the command will send requests for
 *
 * Whether requests for @host have a usable token, or none at all.  A
 * command with several requests asks this for every host before the
 * first of them, so that a bad token_file stops it before it has changed
 * anything.  Prints the error, which names host and file.
 *
 * Returns: %FALSE if a request for @host would be refused for its token
 */
gboolean
gctl_cmd_check_host_token(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host
);

/**
 * gctl_cmd_url_has_password:
 * @url: the URL of a push mirror
 *
 * A login in an http or https URL is used as it is, instead of the token
 * that the config or the environment has for the host.
 *
 * Returns: whether @url has a user name and a password
 */
gboolean
gctl_cmd_url_has_password(const gchar *url);

/**
 * gctl_cmd_check_mirror_branches:
 * @forge_type: the forge of the mirrored repository
 * @params: the parameters of the request, with its "body"
 * @result: the answer to it
 *
 * GitLab ignores the branch filter without Premium, and then pushes the
 * branches that were to be left out.
 *
 * Returns: %FALSE after printing the error if the filter was sent and is
 *     not in the answer
 */
gboolean
gctl_cmd_check_mirror_branches(
	GctlForgeType            forge_type,
	GHashTable              *params,
	const GctlCommandResult *result
);

/**
 * gctl_cmd_check_mirror_password:
 * @app: the #GctlApp instance
 * @forge_type: forge of @host
 * @host: the host of @url
 * @url: the URL of a push mirror
 *
 * Whether gctl_cmd_choose_mirror_password() will succeed, to be asked
 * before the first request.  Prints the error but no notes.
 *
 * Returns: %FALSE if the token is for @url and cannot be used
 */
gboolean
gctl_cmd_check_mirror_password(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *url
);

/**
 * gctl_cmd_choose_mirror_password:
 * @app: the #GctlApp instance
 * @forge_type: forge of @host
 * @host: the host of @url
 * @url: the URL of a push mirror, which gctl_cmd_parse_mirror_url() took
 * @instead: how the user can give a token, to follow "To send one all
 *     the same, "
 * @out_token: (out) (transfer full) (nullable): the token, or %NULL for
 *     none
 *
 * Picks the password the source forge gets for @url.  It is the `token`
 * or `token_file` of @host's own `hosts` entry, else the forge's
 * environment variable if @host is the forge's default_host (or its
 * ssh_host), else none.  Command-line token options are the caller's.
 *
 * It is none as well, with a note that says why, if @url is not the
 * server the config knows @host as: another port than that of its API,
 * or http where the API is not (VENTURE #953).  An http URL without a
 * port is on port 80.
 *
 * Returns: %FALSE after printing the error if the token is for @url and
 *     cannot be used
 */
gboolean
gctl_cmd_choose_mirror_password(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *url,
	const gchar    *instead,
	gchar         **out_token
);

/*
 * gctl_cmd_note_api_token:
 * @app: the #GctlApp instance
 * @forge_type: forge of @host
 * @host: a host that no credential was found for
 * @option: how else the user can give one, after "or "
 *
 * The token under forges.NAME is for gitctl's own requests, and no other
 * server gets it.  Says so if there is one for @host, since a mirror or a
 * migration without a credential would fail later and elsewhere.
 *
 * Returns: whether there is such a token
 */
gboolean
gctl_cmd_note_api_token(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *option
);

/**
 * gctl_cmd_choose_host_token:
 * @app: the #GctlApp instance
 * @forge_type: forge of @host
 * @host: the host the credential is for
 * @out_token: (out) (transfer full) (nullable): the token, or %NULL for
 *     none
 *
 * Picks the credential of a migration's source.  It is the one
 * gctl_cmd_choose_mirror_password() has for @host, but whatever the URL
 * of the source is.  Do not use it for the password of a mirror.
 *
 * Returns: %FALSE after printing the error if the token that belongs to
 *     @host cannot be used
 */
gboolean
gctl_cmd_choose_host_token(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	gchar         **out_token
);

/**
 * gctl_cmd_build_clone_url:
 * @config: the configuration, for the forge's ssh_host
 * @forge_type: the forge
 * @host: the forge's HTTPS host
 * @owner: (nullable): owner or nested namespace
 * @repo: repository name
 * @use_ssh: %TRUE for an SSH URL, %FALSE for HTTPS
 *
 * Builds "https://HOST/OWNER/REPO.git" or "git@HOST:OWNER/REPO.git".
 * The SSH form uses the configured ssh_host when @host is the forge's
 * default host.
 *
 * Returns: (transfer full) (nullable): the clone URL
 */
gchar *
gctl_cmd_build_clone_url(
	GctlConfig     *config,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *owner,
	const gchar    *repo,
	gboolean        use_ssh
);

/**
 * gctl_cmd_resolve_context:
 * @app: the #GctlApp instance
 * @out_forge: (out) (transfer none): the forge module of the context
 *
 * Resolves the forge, host and repository a verb acts on from the
 * configured remote and the global options.  Prints the error on
 * failure.
 *
 * Returns: (transfer full) (nullable): the context, or %NULL
 */
GctlForgeContext *
gctl_cmd_resolve_context(
	GctlApp    *app,
	GctlForge **out_forge
);

/**
 * gctl_cmd_send_verb:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the forge context
 * @kind: resource kind
 * @verb: action
 * @params: (nullable): request parameters
 *
 * Sends one forge request.  A request that cannot be built or that the
 * forge refuses is printed as an error.
 *
 * Returns: (transfer full) (nullable): the successful result, or %NULL
 */
GctlCommandResult *
gctl_cmd_send_verb(
	GctlApp          *app,
	GctlForge        *forge,
	GctlForgeContext *context,
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
);

gint
gctl_cmd_execute_verb(
	GctlApp          *app,
	GctlResourceKind  kind,
	GctlVerb          verb,
	const gchar      *id,
	GHashTable       *params
);

#endif /* GCTL_CMD_COMMON_PRIVATE_H */
