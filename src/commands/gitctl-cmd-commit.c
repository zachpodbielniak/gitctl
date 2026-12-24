/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-commit.c - Commit viewing command handler
 *
 * Implements the "commit" command with verb dispatch for: list and get.
 *
 * This handler bypasses the forge entirely and uses local git directly,
 * since commits are always available locally.
 *
 * - list: runs "git log --format=..." via executor
 * - get:  runs "git show --stat <sha>" via executor
 */

#define GCTL_COMPILATION

#include <string.h>

#include "commands/gitctl-cmd-common-private.h"
#include "commands/gitctl-cmd-commit.h"

/* ── Verb dispatch table ─────────────────────────────────────────────── */

static const GctlVerbEntry commit_verbs[] = {
	{ "list",  "List recent commits",      GCTL_VERB_LIST },
	{ "get",   "View a specific commit",   GCTL_VERB_GET  },
};

static const gsize N_COMMIT_VERBS = G_N_ELEMENTS(commit_verbs);

/* ── Usage printer ───────────────────────────────────────────────────── */

/**
 * print_usage:
 *
 * Prints the usage summary for the "commit" command, listing all
 * available verbs and their descriptions.
 */
static void
print_usage(void)
{
	gctl_cmd_print_verb_table("commit", commit_verbs, N_COMMIT_VERBS);
}

/*
 * note_repo:
 * @app: the #GctlApp instance
 *
 * These verbs ask git, which knows the checkout only.
 */
static void
note_repo(GctlApp *app)
{
	if (gctl_context_resolver_get_forced_repo(
	        gctl_app_get_resolver(app), NULL, NULL))
		g_printerr("note: the commits are those of the checkout; "
		           "--repo and GITCTL_REPO have no effect on them\n");
}

/* ── Reading commits ─────────────────────────────────────────────────── */

/* The lines that git prints for one commit */
#define LINES_PER_COMMIT (4)

GPtrArray *
gctl_cmd_load_commits(
	GctlApp      *app,
	gint          limit,
	const gchar  *branch,
	GError      **error
){
	GctlExecutor *executor;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GPtrArray) commits = NULL;
	g_autoptr(GPtrArray) git_argv = NULL;
	g_autofree gchar *limit_arg = NULL;
	g_auto(GStrv) lines = NULL;
	const gchar *stdout_text;
	guint i;

	executor = gctl_app_get_executor(app);
	if (executor == NULL) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_GENERAL,
			"application not properly initialized");
		return NULL;
	}

	/*
	 * One line for each field.  A subject can have any other separator
	 * in it, but no field can have a newline: git folds those of a
	 * subject, and an author ends at one.
	 */
	limit_arg = g_strdup_printf("-n%d", limit);
	git_argv = g_ptr_array_new();
	g_ptr_array_add(git_argv, (gpointer)"git");
	g_ptr_array_add(git_argv, (gpointer)"log");
	g_ptr_array_add(git_argv, (gpointer)"--no-show-signature");
	g_ptr_array_add(git_argv, (gpointer)"--encoding=UTF-8");
	if (gctl_app_get_output_format(app) == GCTL_OUTPUT_FORMAT_TABLE)
		g_ptr_array_add(git_argv,
			(gpointer)"--format=%h%n%ar%n%an%n%s");
	else
		g_ptr_array_add(git_argv,
			(gpointer)"--format=%H%n%aI%n%an%n%s");
	g_ptr_array_add(git_argv, limit_arg);
	if (branch != NULL) {
		/* a revision, also if a file or an option has its name */
		g_ptr_array_add(git_argv, (gpointer)"--end-of-options");
		g_ptr_array_add(git_argv, (gpointer)branch);
		g_ptr_array_add(git_argv, (gpointer)"--");
	}
	g_ptr_array_add(git_argv, NULL);

	result = gctl_executor_run(executor,
		(const gchar * const *)git_argv->pdata, error);
	if (result == NULL) {
		g_prefix_error(error, "failed to run git log: ");
		return NULL;
	}

	if (gctl_command_result_get_exit_code(result) != 0) {
		g_autofree gchar *stderr_text = NULL;

		stderr_text = g_strdup(gctl_command_result_get_stderr(result));
		if (stderr_text != NULL && *g_strchomp(stderr_text) != '\0')
			g_set_error_literal(error, GCTL_ERROR,
				GCTL_ERROR_GENERAL, stderr_text);
		else
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_GENERAL,
				"git log failed with status %d",
				gctl_command_result_get_exit_code(result));
		return NULL;
	}

	commits = g_ptr_array_new_with_free_func(
		(GDestroyNotify)gctl_resource_free);
	stdout_text = gctl_command_result_get_stdout(result);
	lines = g_strsplit(stdout_text != NULL ? stdout_text : "", "\n", -1);

	/* The last line ends with a newline too, so one empty line is left */
	for (i = 0; i + LINES_PER_COMMIT < g_strv_length(lines);
	     i += LINES_PER_COMMIT)
	{
		GctlResource *commit;

		commit = gctl_resource_new(GCTL_RESOURCE_KIND_COMMIT);
		/* a commit has no number */
		gctl_resource_set_number(commit, -1);
		gctl_resource_set_extra(commit, "sha", lines[i]);
		gctl_resource_set_created_at(commit, lines[i + 1]);
		gctl_resource_set_author(commit, lines[i + 2]);
		gctl_resource_set_title(commit, lines[i + 3]);
		g_ptr_array_add(commits, commit);
	}

	return (GPtrArray *)g_steal_pointer(&commits);
}

/* ── commit list ─────────────────────────────────────────────────────── */

/**
 * cmd_commit_list:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl commit list".  Parses --limit, --branch and --pager,
 * and prints the commits in the output format that was asked for.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_commit_list(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) commits = NULL;
	g_autofree gchar *branch = NULL;
	gint limit = 20;
	gboolean use_pager = FALSE;

	GOptionEntry entries[] = {
		{ "limit", 'l', 0, G_OPTION_ARG_INT, &limit,
		  "Maximum number of commits (default: 20)", "N" },
		{ "branch", 'b', 0, G_OPTION_ARG_STRING, &branch,
		  "Branch to list commits from", "BRANCH" },
		{ "pager", 0, 0, G_OPTION_ARG_NONE, &use_pager,
		  "Pipe output through $PAGER", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "- list recent commits", entries))
	{
		return 1;
	}

	note_repo(app);
	/* git takes a negative number for no limit */
	if (limit < 1)
	{
		g_printerr("error: --limit must be 1 or more\n");
		return 1;
	}

	if (use_pager)
		gctl_output_use_pager();

	commits = gctl_cmd_load_commits(app, limit, branch, &error);
	if (commits == NULL) {
		g_printerr("error: %s\n", error->message);
		return 1;
	}

	/* nothing was read, so an empty list would be made up */
	if (gctl_app_get_dry_run(app))
		return 0;

	gctl_output_formatter_print_list(gctl_app_get_formatter(app),
		GCTL_RESOURCE_KIND_COMMIT, commits);
	return 0;
}

/* ── commit get ──────────────────────────────────────────────────────── */

/**
 * cmd_commit_get:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl commit get <sha>".  Runs "git show --stat <sha>"
 * and prints the output, with the control characters of the message
 * written out.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_commit_get(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	GctlExecutor *executor;
	g_autoptr(GError) error = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	const gchar *sha;
	const gchar *stdout_text;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<sha> - view a commit", NULL))
	{
		return 1;
	}

	note_repo(app);
	if (argc < 2)
	{
		g_printerr("error: commit SHA required\n");
		g_printerr("Usage: gitctl commit get <sha>\n");
		return 1;
	}

	sha = argv[1];

	executor = gctl_app_get_executor(app);
	if (executor == NULL)
	{
		g_printerr("error: application not properly initialized\n");
		return 1;
	}

	{
		const gchar *git_argv[] = {
			"git", "show", "--no-color", "--stat",
			"--encoding=UTF-8",
			"--end-of-options", sha, "--", NULL
		};

		result = gctl_executor_run(executor, git_argv, &error);
	}

	if (result == NULL)
	{
		g_printerr("error: failed to run git show: %s\n",
		           error ? error->message : "unknown error");
		return 1;
	}

	if (gctl_command_result_get_exit_code(result) != 0)
	{
		const gchar *stderr_text;

		stderr_text = gctl_command_result_get_stderr(result);
		if (stderr_text != NULL && stderr_text[0] != '\0')
			g_printerr("error: %s\n", stderr_text);
		else
			g_printerr("error: git show failed with status %d\n",
			           gctl_command_result_get_exit_code(result));
		return 1;
	}

	stdout_text = gctl_command_result_get_stdout(result);
	if (stdout_text != NULL && stdout_text[0] != '\0') {
		g_autofree gchar *shown = NULL;

		shown = gctl_text_for_terminal(stdout_text, TRUE);
		g_print("%s", shown);
	}

	return 0;
}

/* ── Main entry point ────────────────────────────────────────────────── */

/**
 * gctl_cmd_commit:
 * @app: the #GctlApp instance
 * @argc: argument count (verb + verb-specific args)
 * @argv: (array length=argc): argument vector, where argv[0] is the verb
 *
 * Main entry point for the "commit" command.  Extracts the verb from
 * argv[0], looks it up in the dispatch table, and delegates to the
 * appropriate verb handler.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_commit(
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
	entry = gctl_cmd_find_verb(commit_verbs, N_COMMIT_VERBS, verb_name);

	if (entry == NULL)
	{
		gctl_cmd_print_unknown_verb("commit", verb_name);
		print_usage();
		return 1;
	}

	switch (entry->verb)
	{
		case GCTL_VERB_LIST:
			return cmd_commit_list(app, argc, argv);
		case GCTL_VERB_GET:
			return cmd_commit_get(app, argc, argv);
		default:
			g_printerr("error: verb '%s' not implemented for commit\n",
			           verb_name);
			return 1;
	}
}
