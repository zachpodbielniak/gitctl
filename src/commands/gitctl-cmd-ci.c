/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-ci.c - CI/pipeline command handler
 *
 * Implements the "ci" command with verb dispatch for: list, get,
 * log, and browse.
 *
 * Maps to: gh run list, glab ci list, fj actions list (API fallback),
 * tea (API fallback).
 */

#define GCTL_COMPILATION

#include <string.h>

#include "commands/gitctl-cmd-common-private.h"

#include <json-glib/json-glib.h>
#include "commands/gitctl-cmd-ci.h"

/* ── Verb dispatch table ─────────────────────────────────────────────── */

static const GctlVerbEntry ci_verbs[] = {
	{ "list",   "List recent workflow/pipeline runs",  GCTL_VERB_LIST   },
	{ "get",    "View a specific run",                 GCTL_VERB_GET    },
	{ "log",    "View run logs",                       GCTL_VERB_LOG    },
	{ "browse", "Open run in browser",                 GCTL_VERB_BROWSE },
};

static const gsize N_CI_VERBS = G_N_ELEMENTS(ci_verbs);

/* ── Usage printer ───────────────────────────────────────────────────── */

/**
 * print_usage:
 *
 * Prints the usage summary for the "ci" command, listing all
 * available verbs and their descriptions.
 */
static void
print_usage(void)
{
	gctl_cmd_print_verb_table("ci", ci_verbs, N_CI_VERBS);
}

/* ── ci list ─────────────────────────────────────────────────────────── */

/**
 * cmd_ci_list:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl ci list".  Parses --limit and --state options.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_ci_list(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	gint limit = 20;
	gchar *state = NULL;
	gboolean use_pager = FALSE;
	gint ret;

	GOptionEntry entries[] = {
		{ "limit", 'l', 0, G_OPTION_ARG_INT, &limit,
		  "Maximum number of results (default: 20)", "N" },
		{ "state", 's', 0, G_OPTION_ARG_STRING, &state,
		  "Filter by state (success/failure/running/all)", "STATE" },
		{ "pager", 0, 0, G_OPTION_ARG_NONE, &use_pager,
		  "Pipe output through $PAGER", NULL },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "- list CI runs", entries))
	{
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	{
		gchar *limit_str;

		limit_str = g_strdup_printf("%d", limit);
		g_hash_table_insert(params, g_strdup("limit"), limit_str);
	}

	if (state != NULL)
		g_hash_table_insert(params, g_strdup("state"), g_strdup(state));

	if (use_pager)
		g_hash_table_insert(params, g_strdup("pager"), g_strdup("true"));

	ret = gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_CI,
	                            GCTL_VERB_LIST, NULL, params);

	g_free(state);

	return ret;
}

/* ── ci get ──────────────────────────────────────────────────────────── */

/**
 * cmd_ci_get:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl ci get <id>".  Views a specific workflow/pipeline run.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_ci_get(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	const gchar *run_id;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<id> - view a CI run", NULL))
	{
		return 1;
	}

	if (argc < 2)
	{
		g_printerr("error: run ID required\n");
		g_printerr("Usage: gitctl ci get <id>\n");
		return 1;
	}

	run_id = argv[1];
	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_CI,
	                             GCTL_VERB_GET, run_id, params);
}

/* ── ci log ──────────────────────────────────────────────────────────── */

/*
 * job_text:
 * @job: a job
 * @name: a member
 *
 * Returns: (transfer none) (nullable): its text, or %NULL
 */
static const gchar *
job_text(
	JsonObject  *job,
	const gchar *name
){
	JsonNode *node;

	node = json_object_get_member(job, name);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING ||
	    json_node_get_string(node)[0] == '\0')
		return NULL;
	return json_node_get_string(node);
}

/*
 * compare_jobs:
 * @a: a #JsonNode with a job
 * @b: another
 *
 * A #GCompareFunc for the order in which they were made.
 */
static gint
compare_jobs(
	gconstpointer a,
	gconstpointer b
){
	gint64 x;
	gint64 y;

	x = json_object_get_int_member_with_default(
		json_node_get_object(*(JsonNode * const *)a), "id", 0);
	y = json_object_get_int_member_with_default(
		json_node_get_object(*(JsonNode * const *)b), "id", 0);
	return x < y ? -1 : x > y;
}

/*
 * print_job_log:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the repository
 * @job_id: the id of a job
 * @name: the name of the job, for messages
 * @is_one_of_many: whether to print @name above the log, and a line break
 *     after a log that does not end in one
 * @was_cancelled: whether the job was cancelled, maybe before it began: it
 *     is no error then if there is no log
 *
 * Returns: 0 on success, 1 on error
 */
static gint
print_job_log(
	GctlApp          *app,
	GctlForge        *forge,
	GctlForgeContext *context,
	const gchar      *job_id,
	const gchar      *name,
	gboolean          is_one_of_many,
	gboolean          was_cancelled
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) request = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	GctlHttpPage page;
	const gchar *text;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("number"), g_strdup(job_id));
	memset(&page, 0, sizeof page);
	if (gctl_cmd_check_target(context, GCTL_RESOURCE_KIND_CI, GCTL_VERB_LOG,
	                          params, &error))
		request = gctl_forge_build_request(forge,
			GCTL_RESOURCE_KIND_CI, GCTL_VERB_LOG, context, params,
			&error);
	if (request != NULL)
		result = gctl_http_client_send_for_page(
			gctl_app_get_http_client(app), request,
			gctl_forge_get_forge_type(forge), &page, &error);

	if (was_cancelled && result != NULL && page.status == 404) {
		g_printerr("note: no log of the job '%s': it was cancelled\n",
		           name);
		return 0;
	}
	if (is_one_of_many)
		g_print("==> %s <==\n", name);
	if (result == NULL) {
		g_printerr("error: %s\n", error->message);
		return 1;
	}
	if (gctl_command_result_get_exit_code(result) != 0) {
		text = gctl_command_result_get_stderr(result);
		g_printerr("error: %s\n", text != NULL && text[0] != '\0'
			? text : "the log could not be read");
		return 1;
	}
	gctl_output_write_answer(gctl_command_result_get_stdout_bytes(result),
	                         gctl_command_result_get_stdout(result));
	text = gctl_command_result_get_stdout(result);
	if (is_one_of_many && text != NULL && text[0] != '\0' &&
	    !g_str_has_suffix(text, "\n"))
		g_print("\n");
	return 0;
}

/*
 * print_run_logs:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the repository
 * @run_id: the id of a run
 *
 * The log of a whole run is a ZIP archive, or GitLab has none, so this
 * prints the log of each of its jobs.
 *
 * Returns: 0 on success, 1 if a log could not be read
 */
static gint
print_run_logs(
	GctlApp          *app,
	GctlForge        *forge,
	GctlForgeContext *context,
	const gchar      *run_id
){
	/* the states of a job that has not begun, or never will */
	static const gchar * const without_log[] = {
		"queued", "pending", "waiting", "blocked", "requested",
		"skipped", "created", "manual", "scheduled", "preparing",
		"waiting_for_resource", NULL
	};
	g_autoptr(GPtrArray) jobs = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *endpoint = NULL;
	gint status;
	guint i;

	id = gctl_api_percent_encode(run_id);
	endpoint = g_strdup_printf(
		gctl_forge_get_forge_type(forge) == GCTL_FORGE_TYPE_GITLAB
			? "/projects/{project}/pipelines/%s/jobs"
			: "/repos/{owner}/{repo}/actions/runs/%s/jobs", id);
	jobs = gctl_cmd_fetch_endpoint(app, forge, context, endpoint, &error);
	if (jobs == NULL) {
		g_printerr("error: could not list the jobs of the run: %s\n",
		           error->message);
		return 1;
	}
	if (gctl_app_get_dry_run(app)) {
		g_printerr("note: a request for the log of each job follows\n");
		return 0;
	}

	for (i = jobs->len; i > 0; i--) {
		if (!JSON_NODE_HOLDS_OBJECT(
		        (JsonNode *)g_ptr_array_index(jobs, i - 1)))
			g_ptr_array_remove_index(jobs, i - 1);
	}
	g_ptr_array_sort(jobs, compare_jobs);
	if (jobs->len == 0)
		g_printerr("note: the run has no jobs\n");

	status = 0;
	for (i = 0; i < jobs->len; i++) {
		g_autofree gchar *shown = NULL;
		g_autofree gchar *job_id = NULL;
		const gchar *name;
		const gchar *state;
		JsonObject *job;

		job = json_node_get_object(
			(JsonNode *)g_ptr_array_index(jobs, i));
		name = job_text(job, "name");
		shown = gctl_text_for_terminal(name != NULL ? name : "?", FALSE);
		state = job_text(job, "conclusion");
		if (state == NULL)
			state = job_text(job, "status");
		if (state != NULL && g_strv_contains(without_log, state)) {
			g_printerr("note: no log of the job '%s': it is %s\n",
			           shown, state);
			continue;
		}
		job_id = g_strdup_printf("%" G_GINT64_FORMAT,
			json_object_get_int_member_with_default(job, "id", 0));
		if (print_job_log(app, forge, context, job_id, shown,
		                  jobs->len > 1,
		                  g_strcmp0(state, "cancelled") == 0 ||
		                  g_strcmp0(state, "canceled") == 0) != 0)
			status = 1;
	}
	return status;
}

/**
 * cmd_ci_log:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl ci log <id>": prints the logs of the jobs of a run, or
 * with --job that of one job.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_ci_log(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *job_id = NULL;
	GctlForge *forge;

	GOptionEntry entries[] = {
		{ "job", 'j', 0, G_OPTION_ARG_STRING, &job_id,
		  "Only the log of the job with this id", "JOB_ID" },
		{ NULL }
	};

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<id> - view the logs of a CI run", entries))
	{
		return 1;
	}

	if ((argc < 2) == (job_id == NULL))
	{
		g_printerr("error: %s\n", job_id == NULL
			? "run ID required"
			: "give the ID of a run or --job, not both");
		g_printerr("Usage: gitctl ci log <id>\n"
		           "       gitctl ci log --job <job id>\n");
		return 1;
	}

	context = gctl_cmd_resolve_context(app, &forge);
	if (context == NULL)
		return 1;
	params = g_hash_table_new(g_str_hash, g_str_equal);
	g_hash_table_insert(params, (gpointer)"number",
		job_id != NULL ? job_id : argv[1]);
	if (!gctl_cmd_check_target(context, GCTL_RESOURCE_KIND_CI,
	        GCTL_VERB_LOG, params, &error)) {
		g_printerr("error: %s\n", error->message);
		return 1;
	}

	return job_id != NULL
		? print_job_log(app, forge, context, job_id, NULL, FALSE, FALSE)
		: print_run_logs(app, forge, context, argv[1]);
}

/* ── ci browse ───────────────────────────────────────────────────────── */

/**
 * cmd_ci_browse:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl ci browse [id]".  Opens a run in the browser.
 * The run ID is optional; if omitted, opens the CI overview page.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_ci_browse(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GHashTable) params = NULL;
	const gchar *run_id;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "[id] - open a CI run in the browser", NULL))
	{
		return 1;
	}

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);

	run_id = (argc >= 2) ? argv[1] : NULL;

	return gctl_cmd_execute_verb(app, GCTL_RESOURCE_KIND_CI,
	                             GCTL_VERB_BROWSE, run_id, params);
}

/* ── Main entry point ────────────────────────────────────────────────── */

/**
 * gctl_cmd_ci:
 * @app: the #GctlApp instance
 * @argc: argument count (verb + verb-specific args)
 * @argv: (array length=argc): argument vector, where argv[0] is the verb
 *
 * Main entry point for the "ci" command.  Extracts the verb from
 * argv[0], looks it up in the dispatch table, and delegates to the
 * appropriate verb handler.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_ci(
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
	entry = gctl_cmd_find_verb(ci_verbs, N_CI_VERBS, verb_name);

	if (entry == NULL)
	{
		gctl_cmd_print_unknown_verb("ci", verb_name);
		print_usage();
		return 1;
	}

	switch (entry->verb)
	{
		case GCTL_VERB_LIST:
			return cmd_ci_list(app, argc, argv);
		case GCTL_VERB_GET:
			return cmd_ci_get(app, argc, argv);
		case GCTL_VERB_LOG:
			return cmd_ci_log(app, argc, argv);
		case GCTL_VERB_BROWSE:
			return cmd_ci_browse(app, argc, argv);
		default:
			g_printerr("error: verb '%s' not implemented for ci\n",
			           verb_name);
			return 1;
	}
}
