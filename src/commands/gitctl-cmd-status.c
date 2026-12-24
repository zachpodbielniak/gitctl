/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-status.c - Repository status command handler
 *
 * Implements the "status" command which shows an overview of the current
 * repository: detected forge type and host, owner/repo, open PRs count,
 * open issues count, and recent activity summary.
 *
 * This does NOT follow the noun-verb pattern.  It resolves the forge
 * context and runs sub-queries (pr list, issue list) to gather counts.
 */

#define GCTL_COMPILATION

#include <string.h>

#include "commands/gitctl-cmd-common-private.h"
#include "commands/gitctl-cmd-status.h"

/* The number of commits under "Recent Activity" */
#define RECENT_COMMITS (5)

/* ── Usage printer ───────────────────────────────────────────────────── */

/**
 * print_usage:
 *
 * Prints the usage summary for the "status" command.
 */
static void
print_usage(void)
{
	g_printerr("Usage: gitctl status [global options]\n\n");
	g_printerr("Show an overview of the current repository:\n");
	g_printerr("  - Detected forge type and host\n");
	g_printerr("  - Repository owner/name\n");
	g_printerr("  - Open pull request count\n");
	g_printerr("  - Open issue count\n");
	g_printerr("  - Recent activity summary\n");
	g_printerr("\nWith -o json, yaml or csv the same as data.\n");
}

/* ── Count helper ────────────────────────────────────────────────────── */

/**
 * count_open_resources:
 * @app: the #GctlApp instance
 * @kind: the resource kind to count (PR or ISSUE)
 * @forge: the #GctlForge module
 * @context: the resolved #GctlForgeContext
 *
 * Reads the whole list, as not every forge says how long it is.
 *
 * Returns: the number of open resources, or -1 on error
 */
static gint
count_open_resources(
	GctlApp          *app,
	GctlResourceKind  kind,
	GctlForge        *forge,
	GctlForgeContext *context
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GPtrArray) resources = NULL;
	g_autoptr(GError) error = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("state"), g_strdup("open"));

	resources = gctl_cmd_fetch_list(app, forge, context, kind, params,
	                                &error);
	if (resources == NULL)
		g_printerr("error: could not count the open %ss: %s\n",
			kind == GCTL_RESOURCE_KIND_PR ? "pull request" : "issue",
			error != NULL ? error->message : "unknown error");
	return resources != NULL ? (gint)resources->len : -1;
}

/*
 * is_checkout:
 * @context: the context, whose repository is one from --repo
 *
 * Returns: whether that is the repository of the checkout's remote
 */
static gboolean
is_checkout(GctlForgeContext *context)
{
	g_autofree gchar *host = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	const gchar *url;

	url = gctl_forge_context_get_remote_url(context);
	return url != NULL &&
	       gctl_cmd_parse_mirror_url(url, &host, &owner, &repo) &&
	       g_ascii_strcasecmp(owner,
	           gctl_forge_context_get_owner(context)) == 0 &&
	       g_ascii_strcasecmp(repo,
	           gctl_forge_context_get_repo_name(context)) == 0;
}

/* ── Output ──────────────────────────────────────────────────────────── */

/*
 * StatusReport:
 * @forge: the type of the forge
 * @host: its host
 * @repository: OWNER/REPO
 * @have_module: whether the forge could be asked
 * @open_prs: the number of open pull requests, or -1 if not known
 * @open_issues: the number of open issues, or -1 if not known
 * @commits: (nullable) (element-type GctlResource): the last commits, or
 *     %NULL if they cannot be read
 *
 * What the command found out, for every output format.
 */
typedef struct {
	const gchar *forge;
	const gchar *host;
	const gchar *repository;
	gboolean     have_module;
	gint         open_prs;
	gint         open_issues;
	GPtrArray   *commits;
} StatusReport;

/*
 * print_count:
 * @label: the label, padded
 * @report: the report
 * @count: the count, or -1
 * @dry_run: whether nothing was asked
 */
static void
print_count(
	const gchar        *label,
	const StatusReport *report,
	gint                count,
	gboolean            dry_run
){
	if (!report->have_module)
		g_print("  %s (forge CLI not available)\n", label);
	else if (dry_run)
		/* nothing was asked, so 0 would be made up */
		g_print("  %s (dry run)\n", label);
	else if (count >= 0)
		g_print("  %s %d\n", label, count);
	else
		g_print("  %s (unavailable)\n", label);
}

/*
 * print_recent_activity:
 * @report: the report
 *
 * Prints one line for each of the last commits.
 */
static void
print_recent_activity(const StatusReport *report)
{
	guint i;

	if (report->commits == NULL) {
		g_print("  (unable to retrieve recent commits)\n");
		return;
	}
	if (report->commits->len == 0)
		g_print("  (no commits)\n");

	for (i = 0; i < report->commits->len; i++) {
		GctlResource *commit;
		g_autofree gchar *subject = NULL;

		commit = (GctlResource *)g_ptr_array_index(report->commits, i);
		subject = gctl_text_for_terminal(
			gctl_resource_get_title(commit), FALSE);
		g_print("%s %s (%s)\n",
		        gctl_resource_get_extra(commit, "sha"), subject,
		        gctl_resource_get_created_at(commit));
	}
}

/*
 * add_count:
 * @builder: a builder inside of an object
 * @key: the member
 * @count: the count; -1 is written as null
 */
static void
add_count(
	JsonBuilder *builder,
	const gchar *key,
	gint         count
){
	json_builder_set_member_name(builder, key);
	if (count >= 0)
		json_builder_add_int_value(builder, count);
	else
		json_builder_add_null_value(builder);
}

/*
 * add_string:
 * @builder: a builder inside of an object
 * @key: the member
 * @value: (nullable): its value
 */
static void
add_string(
	JsonBuilder *builder,
	const gchar *key,
	const gchar *value
){
	json_builder_set_member_name(builder, key);
	json_builder_add_string_value(builder, value != NULL ? value : "");
}

/*
 * print_json:
 * @report: the report
 *
 * Prints one object.  All keys are always there; what is not known is
 * null.
 */
static void
print_json(const StatusReport *report)
{
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;
	guint i;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	add_string(builder, "forge", report->forge);
	add_string(builder, "host", report->host);
	add_string(builder, "repository", report->repository);
	add_count(builder, "open_prs", report->open_prs);
	add_count(builder, "open_issues", report->open_issues);

	json_builder_set_member_name(builder, "recent_commits");
	if (report->commits == NULL) {
		json_builder_add_null_value(builder);
	} else {
		json_builder_begin_array(builder);
		for (i = 0; i < report->commits->len; i++) {
			GctlResource *commit;

			commit = (GctlResource *)g_ptr_array_index(
				report->commits, i);
			json_builder_begin_object(builder);
			add_string(builder, "sha",
				gctl_resource_get_extra(commit, "sha"));
			add_string(builder, "title",
				gctl_resource_get_title(commit));
			add_string(builder, "author",
				gctl_resource_get_author(commit));
			add_string(builder, "created_at",
				gctl_resource_get_created_at(commit));
			json_builder_end_object(builder);
		}
		json_builder_end_array(builder);
	}
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	gen = json_generator_new();
	json_generator_set_pretty(gen, TRUE);
	json_generator_set_indent(gen, 2);
	json_generator_set_root(gen, root);
	text = json_generator_to_data(gen, NULL);
	g_print("%s\n", text);
}

/*
 * print_yaml_field:
 * @prefix: what stands before the key
 * @key: the key
 * @value: (nullable): its value
 */
static void
print_yaml_field(
	const gchar *prefix,
	const gchar *key,
	const gchar *value
){
	g_autofree gchar *scalar = NULL;

	scalar = gctl_yaml_scalar(value);
	g_print("%s%s: %s\n", prefix, key, scalar);
}

/*
 * print_yaml:
 * @report: the report
 *
 * Prints the mapping of print_json().
 */
static void
print_yaml(const StatusReport *report)
{
	guint i;

	print_yaml_field("", "forge", report->forge);
	print_yaml_field("", "host", report->host);
	print_yaml_field("", "repository", report->repository);
	if (report->open_prs >= 0)
		g_print("open_prs: %d\n", report->open_prs);
	else
		g_print("open_prs: null\n");
	if (report->open_issues >= 0)
		g_print("open_issues: %d\n", report->open_issues);
	else
		g_print("open_issues: null\n");

	if (report->commits == NULL) {
		g_print("recent_commits: null\n");
		return;
	}
	if (report->commits->len == 0) {
		g_print("recent_commits: []\n");
		return;
	}
	g_print("recent_commits:\n");
	for (i = 0; i < report->commits->len; i++) {
		GctlResource *commit;

		commit = (GctlResource *)g_ptr_array_index(report->commits, i);
		print_yaml_field("  - ", "sha",
			gctl_resource_get_extra(commit, "sha"));
		print_yaml_field("    ", "title",
			gctl_resource_get_title(commit));
		print_yaml_field("    ", "author",
			gctl_resource_get_author(commit));
		print_yaml_field("    ", "created_at",
			gctl_resource_get_created_at(commit));
	}
}

/*
 * print_csv:
 * @report: the report
 *
 * Prints a header and one row.  The commits do not fit in a row and are
 * left out; a count that is not known is empty.
 */
static void
print_csv(const StatusReport *report)
{
	g_autofree gchar *host = NULL;
	g_autofree gchar *repository = NULL;
	g_autofree gchar *prs = NULL;
	g_autofree gchar *issues = NULL;

	host = gctl_csv_quote(report->host);
	repository = gctl_csv_quote(report->repository);
	if (report->open_prs >= 0)
		prs = g_strdup_printf("%d", report->open_prs);
	if (report->open_issues >= 0)
		issues = g_strdup_printf("%d", report->open_issues);

	g_print("FORGE,HOST,REPOSITORY,OPEN_PRS,OPEN_ISSUES\n");
	g_print("%s,%s,%s,%s,%s\n", report->forge, host, repository,
	        prs != NULL ? prs : "", issues != NULL ? issues : "");
}

/* ── Main entry point ────────────────────────────────────────────────── */

/**
 * gctl_cmd_status:
 * @app: the #GctlApp instance
 * @argc: argument count
 * @argv: (array length=argc): argument vector
 *
 * Main entry point for the "status" command.  Resolves the forge
 * context, gathers PR/issue counts, and prints a summary.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_status(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	GctlContextResolver *resolver;
	GctlConfig *config;
	GctlModuleManager *module_manager;
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;
	const gchar *default_remote;
	g_autofree gchar *owner_repo = NULL;
	g_autofree gchar *shown_host = NULL;
	g_autofree gchar *shown_repo = NULL;
	g_autofree gchar **words = NULL;
	gint n_words;
	g_autoptr(GPtrArray) commits = NULL;
	StatusReport report;
	GctlOutputFormat format;
	gboolean dry_run;

	/* Handle --help / -h */
	if (argc >= 1 &&
	    (g_strcmp0(argv[0], "--help") == 0 ||
	     g_strcmp0(argv[0], "-h") == 0))
	{
		print_usage();
		return 0;
	}

	/*
	 * Only the global options may follow the noun.  They have to be
	 * read before anything is resolved: --config and --forge say which
	 * server is asked, and --dry-run that none is (VENTURE #993).
	 */
	n_words = argc + 1;
	words = g_new0(gchar *, n_words + 1);
	words[0] = (gchar *)"status";
	memcpy(words + 1, argv, (gsize)argc * sizeof(gchar *));
	if (!gctl_cmd_parse_verb_options(&n_words, &words,
	        "- show an overview of the repository", NULL))
		return 1;
	if (n_words > 1)
	{
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(words[1]);
		g_printerr("error: status takes no argument, but '%s' was "
		           "given\n", shown);
		return 1;
	}

	/* Retrieve subsystems */
	resolver = gctl_app_get_resolver(app);
	config = gctl_app_get_config(app);
	module_manager = gctl_app_get_module_manager(app);

	if (resolver == NULL || config == NULL || module_manager == NULL)
	{
		g_printerr("error: application not properly initialized\n");
		return 1;
	}

	/* Resolve forge context */
	default_remote = gctl_config_get_default_remote(config);
	context = gctl_context_resolver_resolve(resolver, default_remote, &error);

	if (context == NULL)
	{
		g_printerr("error: failed to resolve forge context: %s\n",
		           error ? error->message : "unknown error");
		return 1;
	}

	/* Find the forge module */
	forge = gctl_module_manager_find_forge(module_manager,
	                                       gctl_forge_context_get_forge_type(context));

	owner_repo = gctl_forge_context_get_owner_repo(context);
	shown_host = gctl_arg_for_message(
		gctl_forge_context_get_host(context));
	shown_repo = gctl_arg_for_message(owner_repo);

	report.forge = gctl_forge_type_to_string(
		gctl_forge_context_get_forge_type(context));
	report.host = shown_host;
	report.repository = shown_repo;
	report.have_module = forge != NULL;
	report.open_prs = -1;
	report.open_issues = -1;

	format = gctl_app_get_output_format(app);
	dry_run = gctl_app_get_dry_run(app);

	/* The text comes piece by piece, as the forge may need its time */
	if (format == GCTL_OUTPUT_FORMAT_TABLE) {
		g_print("Repository Status\n");
		g_print("─────────────────────────────────────\n");
		g_print("  Forge:      %s\n", report.forge);
		g_print("  Host:       %s\n", report.host);
		g_print("  Repository: %s\n", report.repository);
	}

	/* Gather counts when the forge's module is loaded */
	if (forge != NULL) {
		report.open_prs = count_open_resources(
			app, GCTL_RESOURCE_KIND_PR, forge, context);
		report.open_issues = count_open_resources(
			app, GCTL_RESOURCE_KIND_ISSUE, forge, context);
	}

	if (format == GCTL_OUTPUT_FORMAT_TABLE) {
		print_count("Open PRs:  ", &report, report.open_prs, dry_run);
		print_count("Open Issues:", &report, report.open_issues,
		            dry_run);
		g_print("\nRecent Activity\n");
		g_print("─────────────────────────────────────\n");
	}

	/* git has the commits of the checkout only */
	if (!gctl_context_resolver_get_forced_repo(resolver, NULL, NULL) ||
	    is_checkout(context))
		commits = gctl_cmd_load_commits(app, RECENT_COMMITS, NULL,
		                                NULL);
	report.commits = commits;

	/* A dry run has shown its requests and has no data */
	if (dry_run)
		return 0;

	gctl_output_set_data(format != GCTL_OUTPUT_FORMAT_TABLE);
	switch (format) {
	case GCTL_OUTPUT_FORMAT_JSON:
		print_json(&report);
		break;
	case GCTL_OUTPUT_FORMAT_YAML:
		print_yaml(&report);
		break;
	case GCTL_OUTPUT_FORMAT_CSV:
		print_csv(&report);
		break;
	case GCTL_OUTPUT_FORMAT_TABLE:
	default:
		print_recent_activity(&report);
		break;
	}
	gctl_output_set_data(FALSE);

	/* the reason is on stderr */
	return forge != NULL && report.open_prs >= 0 && report.open_issues >= 0
		? 0 : 1;
}
