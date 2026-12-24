/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-api.c - Raw API passthrough command handler
 *
 * Implements the "api" command which does NOT use the verb dispatch
 * pattern.  Instead it passes a raw HTTP method and endpoint through
 * to the forge CLI's API interface.
 *
 * Usage: gitctl api <METHOD> <endpoint> [--body JSON]
 *
 * Supported methods: GET, POST, PUT, PATCH, DELETE
 */

#define GCTL_COMPILATION

#include "commands/gitctl-cmd-common-private.h"
#include "commands/gitctl-cmd-api.h"

#include <string.h>

/* ── Supported HTTP methods ──────────────────────────────────────────── */

/**
 * VALID_HTTP_METHODS:
 *
 * NULL-terminated list of HTTP methods accepted by the api command.
 */
static const gchar *VALID_HTTP_METHODS[] = {
	"GET", "POST", "PUT", "PATCH", "DELETE", NULL
};

/**
 * is_valid_method:
 * @method: the HTTP method string to validate
 *
 * Checks whether @method is a recognized HTTP method.  Comparison
 * is case-insensitive.
 *
 * Returns: %TRUE if @method is valid
 */
static gboolean
is_valid_method(const gchar *method)
{
	gsize i;

	for (i = 0; VALID_HTTP_METHODS[i] != NULL; i++)
	{
		if (g_ascii_strcasecmp(method, VALID_HTTP_METHODS[i]) == 0)
			return TRUE;
	}

	return FALSE;
}

/*
 * api_check_endpoint:
 * @endpoint: the endpoint as it was typed
 * @context: the forge context that fills in its placeholders
 *
 * Refuses an endpoint that would be sent as another one: a placeholder
 * without a value is an empty part of the path, and a '#' ends the path
 * (VENTURE #1004).  A whole URL would be appended to that of the API, and
 * a '%' that encodes nothing makes no URL at all.
 *
 * Returns: %FALSE after an error message
 */
static gboolean
api_check_endpoint(
	const gchar      *endpoint,
	GctlForgeContext *context
){
	static const gchar * const never[] = {
		"{number}", "{tag}", "{mirror_id}"
	};
	const gchar *percent;
	gsize i;

	if (strchr(endpoint, '#') != NULL)
	{
		g_printerr("error: a '#' ends the path of a URL, so the rest "
		           "of the endpoint would not be sent; write it as "
		           "%%23\n");
		return FALSE;
	}

	if (g_ascii_strncasecmp(endpoint, "http://", 7) == 0 ||
	    g_ascii_strncasecmp(endpoint, "https://", 8) == 0)
	{
		g_printerr("error: the endpoint is a path of the API and not a "
		           "whole URL; give what follows the address of the "
		           "API, such as /user\n");
		return FALSE;
	}

	for (percent = strchr(endpoint, '%'); percent != NULL;
	     percent = strchr(percent + 1, '%'))
	{
		if (g_ascii_isxdigit(percent[1]) &&
		    g_ascii_isxdigit(percent[2]) &&
		    strncmp(percent, "%00", 3) != 0)
			continue;
		g_printerr("error: a '%%' in the endpoint has to begin an "
		           "encoded character other than %%00; write a "
		           "literal one as %%25\n");
		return FALSE;
	}

	for (i = 0; i < G_N_ELEMENTS(never); i++)
	{
		if (strstr(endpoint, never[i]) == NULL)
			continue;
		g_printerr("error: the api command has no value for %s; "
		           "write it into the endpoint\n", never[i]);
		return FALSE;
	}

	if ((strstr(endpoint, "{owner}") != NULL ||
	     strstr(endpoint, "{repo}") != NULL ||
	     strstr(endpoint, "{project}") != NULL) &&
	    (gctl_forge_context_get_owner(context) == NULL ||
	     gctl_forge_context_get_repo_name(context) == NULL))
	{
		g_printerr("error: the endpoint asks for a repository, but "
		           "none was given and this is not a checkout of one; "
		           "name it with --repo owner/repo\n");
		return FALSE;
	}

	return TRUE;
}

/* ── Usage printer ───────────────────────────────────────────────────── */

/**
 * print_usage:
 *
 * Prints the usage summary for the "api" command.
 */
static void
print_usage(void)
{
	g_printerr("Usage: gitctl api <METHOD> <endpoint> [--body JSON]\n\n");
	g_printerr("Make a raw API request to the detected forge.\n\n");
	g_printerr("Methods: GET, POST, PUT, PATCH, DELETE\n\n");
	g_printerr("Examples:\n");
	g_printerr("  gitctl api GET /repos/{owner}/{repo}/pulls\n");
	g_printerr("  gitctl api POST /repos/{owner}/{repo}/issues "
	           "--body '{\"title\":\"Bug\"}'\n");
}

/* ── Main entry point ────────────────────────────────────────────────── */

/**
 * gctl_cmd_api:
 * @app: the #GctlApp instance
 * @argc: argument count
 * @argv: (array length=argc): argument vector, where argv[0] is the HTTP
 *     method and argv[1] is the API endpoint
 *
 * Main entry point for the "api" command.  Parses the HTTP method and
 * endpoint from positional arguments, optional --body from options,
 * then builds an API argv via gctl_forge_build_api_argv(), executes it,
 * and prints the raw output.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_api(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	GctlContextResolver *resolver;
	GctlModuleManager *module_manager;
	GctlConfig *config;
	GctlForge *forge;
	g_autofree gchar **argv_with_program_name = NULL;
	gint argc_with_program_name;
	gchar *body = NULL;
	g_autofree gchar *method = NULL;
	const gchar *endpoint;
	const gchar *default_remote;

	GOptionEntry entries[] = {
		{ "body", 'b', 0, G_OPTION_ARG_STRING, &body,
		  "JSON request body", "JSON" },
		{ NULL }
	};

	/* Handle --help / -h before option parsing */
	if (argc >= 1 &&
	    (g_strcmp0(argv[0], "--help") == 0 ||
	     g_strcmp0(argv[0], "-h") == 0))
	{
		print_usage();
		return 0;
	}

	argc_with_program_name = argc + 1;
	argv_with_program_name = g_new0(gchar *, argc_with_program_name + 1);
	argv_with_program_name[0] = (gchar *)"api";
	memcpy(argv_with_program_name + 1, argv, (gsize)argc * sizeof(gchar *));

	if (!gctl_cmd_parse_verb_options(&argc_with_program_name,
	        &argv_with_program_name,
	        "<METHOD> <endpoint> - raw API call", entries))
	{
		g_free(body);
		return 1;
	}

	if (argc_with_program_name < 3)
	{
		g_printerr("error: HTTP method and endpoint required\n\n");
		print_usage();
		g_free(body);
		return 1;
	}

	/* HTTP methods are case-sensitive on the wire */
	method = g_ascii_strup(argv_with_program_name[1], -1);
	endpoint = argv_with_program_name[2];

	/* Validate the HTTP method */
	if (!is_valid_method(method))
	{
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(argv_with_program_name[1]);
		g_printerr("error: invalid HTTP method '%s'\n", shown);
		g_printerr("Valid methods: GET, POST, PUT, PATCH, DELETE\n");
		g_free(body);
		return 1;
	}

	/* Get subsystems from app */
	resolver = gctl_app_get_resolver(app);
	module_manager = gctl_app_get_module_manager(app);
	config = gctl_app_get_config(app);

	if (resolver == NULL ||
	    module_manager == NULL || config == NULL)
	{
		g_printerr("error: application not properly initialized\n");
		g_free(body);
		return 1;
	}

	/* Resolve forge context */
	default_remote = gctl_config_get_default_remote(config);
	context = gctl_context_resolver_resolve(resolver, default_remote, &error);

	if (context == NULL)
	{
		g_printerr("error: failed to resolve forge context: %s\n",
		           error->message);
		g_free(body);
		return 1;
	}

	/* Find the forge module */
	forge = gctl_module_manager_find_forge(
	    module_manager,
	    gctl_forge_context_get_forge_type(context));

	if (forge == NULL)
	{
		g_printerr("error: no forge module available for %s\n",
		           gctl_forge_type_to_string(
		               gctl_forge_context_get_forge_type(context)));
		g_free(body);
		return 1;
	}

	if (!api_check_endpoint(endpoint, context))
	{
		g_free(body);
		return 1;
	}

	result = gctl_cmd_api_call(
		app, forge, context, method, endpoint, body, &error);
	g_free(body);

	if (result == NULL)
	{
		g_printerr("error: failed to execute API command: %s\n",
		           error->message);
		return 1;
	}

	/* Print raw output */
	if (gctl_command_result_get_exit_code(result) != 0)
	{
		const gchar *stderr_text;

		stderr_text = gctl_command_result_get_stderr(result);
		if (stderr_text != NULL && stderr_text[0] != '\0')
			g_printerr("error: %s\n", stderr_text);
		else
			g_printerr("error: API call exited with status %d\n",
			           gctl_command_result_get_exit_code(result));
		return 1;
	}

	gctl_output_write_answer(gctl_command_result_get_stdout_bytes(result),
	                         gctl_command_result_get_stdout(result));

	return 0;
}
