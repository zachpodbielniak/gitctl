/*
 * main.c - gitctl entry point
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Provides the command-line interface for gitctl. Uses GOptionContext
 * for global argument parsing and dispatches to noun-specific handlers.
 *
 * Usage: gitctl [global-options] <noun> <verb> [args] [flags]
 */

#define GCTL_COMPILATION

#include <fcntl.h>
#include <glib.h>
#include <glib-object.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gitctl-types.h"
#include "gitctl-enums.h"
#include "gitctl-error.h"
#include "gitctl-version.h"
#include "core/gitctl-app.h"
#include "core/gitctl-output-private.h"
#include "core/gitctl-config.h"
#include "core/gitctl-config-private.h"
#include "core/gitctl-context-resolver.h"
#include "core/gitctl-remote-url-private.h"
#include "commands/gitctl-cmd-common-private.h"
#include "commands/gitctl-cmd-pr.h"
#include "commands/gitctl-cmd-issue.h"
#include "commands/gitctl-cmd-repo.h"
#include "commands/gitctl-cmd-release.h"
#include "commands/gitctl-cmd-mirror.h"
#include "commands/gitctl-cmd-api.h"
#include "commands/gitctl-cmd-config.h"
#include "commands/gitctl-cmd-completion.h"
#include "commands/gitctl-cmd-status.h"
#include "commands/gitctl-cmd-ci.h"
#include "commands/gitctl-cmd-commit.h"
#include "commands/gitctl-cmd-label.h"
#include "commands/gitctl-cmd-notification.h"
#include "commands/gitctl-cmd-key.h"
#include "commands/gitctl-cmd-webhook.h"

/* ===== License text ===== */

static const gchar *license_text =
	"gitctl " GCTL_VERSION "\n"
	"Copyright (C) 2026 Zach Podbielniak\n"
	"\n"
	"This program is free software: you can redistribute it and/or modify\n"
	"it under the terms of the GNU Affero General Public License as published by\n"
	"the Free Software Foundation, either version 3 of the License, or\n"
	"(at your option) any later version.\n"
	"\n"
	"This program is distributed in the hope that it will be useful,\n"
	"but WITHOUT ANY WARRANTY; without even the implied warranty of\n"
	"MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the\n"
	"GNU Affero General Public License for more details.\n"
	"\n"
	"You should have received a copy of the GNU Affero General Public License\n"
	"along with this program.  If not, see <https://www.gnu.org/licenses/>.\n";

/* ===== Global options ===== */

static gboolean opt_version = FALSE;
static gboolean opt_license = FALSE;
/*
 * GctlGlobalOptions:
 *
 * The global options as one parse read them.  The program's parse
 * (before the noun) fills early_opts; a verb's parse (after the noun)
 * fills late_opts, which is applied and cleared after each verb parse.
 */
typedef struct {
	gboolean  dry_run;
	gboolean  verbose;
	gchar    *output;
	gboolean  output_from_env;	/* @output came from GITCTL_OUTPUT */
	gchar    *forge;
	gchar    *remote;
	gchar    *config;
	gboolean  config_from_env;	/* @config came from GITCTL_CONFIG */
	gchar    *repo;
	gboolean  repo_from_env;	/* @repo came from GITCTL_REPO */
} GctlGlobalOptions;

static gint parse_output_format(const gchar *name);

static GctlGlobalOptions early_opts;
static GctlGlobalOptions late_opts;

/*
 * What the command line or the environment chose so far.  A file that
 * is loaded later must not replace it, wherever --config stands.
 */
static gboolean  output_chosen = FALSE;
static gchar    *remote_chosen = NULL;

/*
 * GLOBAL_ENTRIES:
 * @opts: the #GctlGlobalOptions the entries store into
 *
 * The global option table, shared by the program's parse and every
 * verb's parse.  --version and --license are only read before the
 * noun.  --config is a file name: its bytes are not converted from the
 * locale's character set, or the name would be another file's.
 */
#define GLOBAL_ENTRIES(opts) \
	{ \
		"dry-run", 'n', 0, G_OPTION_ARG_NONE, &(opts).dry_run, \
		"Show commands without executing", NULL \
	}, \
	{ \
		"verbose", 0, 0, G_OPTION_ARG_NONE, &(opts).verbose, \
		"Enable verbose output", NULL \
	}, \
	{ \
		"output", 'o', 0, G_OPTION_ARG_STRING, &(opts).output, \
		"Output format (table, json, yaml, csv)", "FORMAT" \
	}, \
	{ \
		"forge", 'f', 0, G_OPTION_ARG_STRING, &(opts).forge, \
		"Force forge type (github, gitlab, forgejo, gitea)", "TYPE" \
	}, \
	{ \
		"remote", 'r', 0, G_OPTION_ARG_STRING, &(opts).remote, \
		"Git remote to use (default: origin)", "NAME" \
	}, \
	{ \
		"config", 'c', 0, G_OPTION_ARG_FILENAME, &(opts).config, \
		"Configuration file path", "PATH" \
	}, \
	{ \
		"repo", 'R', 0, G_OPTION_ARG_STRING, &(opts).repo, \
		"Override repository (owner/repo)", "OWNER/REPO" \
	}

static GOptionEntry global_entries[] = {
	{
		"version", 'v', 0, G_OPTION_ARG_NONE, &opt_version,
		"Show version", NULL
	},
	{
		"license", 0, 0, G_OPTION_ARG_NONE, &opt_license,
		"Show license (AGPLv3)", NULL
	},
	GLOBAL_ENTRIES(early_opts),
	{ NULL }
};

static GOptionEntry verb_global_entries[] = {
	GLOBAL_ENTRIES(late_opts),
	{ NULL }
};

/*
 * global_options_clear:
 * @opts: the options to reset
 *
 * Frees the strings of @opts and resets every member.
 */
static void
global_options_clear(
	GctlGlobalOptions *opts
){
	g_free(opts->output);
	g_free(opts->forge);
	g_free(opts->remote);
	g_free(opts->config);
	g_free(opts->repo);
	memset(opts, 0, sizeof(*opts));
}

/*
 * has_parent_component:
 * @path: a file name
 *
 * Returns: %TRUE if a component of @path is "..", but not for a name
 *     such as "a..b"
 */
static gboolean
has_parent_component(const gchar *path)
{
	g_auto(GStrv) parts = NULL;

	parts = g_strsplit(path, G_DIR_SEPARATOR_S, -1);
	return g_strv_contains((const gchar * const *)parts, "..");
}

/*
 * config_is_loaded:
 * @config: the #GctlConfig
 * @path: a configuration file
 *
 * Whether @path is the file that @config loaded last, such as the
 * default file.  A file that is good by itself can be refused on top of
 * itself, and its values would replace those of options in between.
 * Only the last one counts: on top of another file it says something
 * again.  The names are compared, without a look at the file system, so
 * a symbolic link is another file.
 *
 * A name with ".." in it is never the same: the kernel follows a
 * symbolic link before it goes up, so LINK/../FILE can be a file
 * elsewhere, while g_canonicalize_filename() only shortens the text.
 * The file is then loaded again, which at worst is an error.
 *
 * Returns: %TRUE if @path need not be loaded
 */
static gboolean
config_is_loaded(
	GctlConfig  *config,
	const gchar *path
){
	g_autofree gchar *loaded = NULL;
	g_autofree gchar *wanted = NULL;

	/* "" names no file, but would become the working directory */
	if (gctl_config_get_config_path(config) == NULL || *path == '\0')
		return FALSE;
	if (has_parent_component(path) ||
	    has_parent_component(gctl_config_get_config_path(config)))
		return FALSE;

	loaded = g_canonicalize_filename(
		gctl_config_get_config_path(config), NULL);
	wanted = g_canonicalize_filename(path, NULL);
	return g_strcmp0(loaded, wanted) == 0;
}

/*
 * apply_global_options:
 * @app: the initialized #GctlApp
 * @opts: the options one parse read
 * @error: (nullable): return location for a #GError
 *
 * Applies every option set in @opts to @app; unset ones are left
 * alone, so a later parse only changes what it names.
 *
 * Returns: %TRUE on success, %FALSE with @error set
 */
static gboolean
apply_global_options(
	GctlApp            *app,
	GctlGlobalOptions  *opts,
	GError            **error
){
	/* switches */
	if (opts->dry_run)
		gctl_app_set_dry_run(app, TRUE);
	if (opts->verbose)
		gctl_app_set_verbose(app, TRUE);

	/* --output: forwarded to the formatter even after initialize */
	if (opts->output != NULL) {
		gint fmt;

		fmt = parse_output_format(opts->output);
		if (fmt < 0) {
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(opts->output);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
			            "unknown output format '%s' "
			            "(valid: table, json, yaml, csv)",
			            shown);
			return FALSE;
		}
		gctl_app_set_output_format(app, (GctlOutputFormat)fmt);
		output_chosen = TRUE;
		gctl_cmd_set_output_chosen();
		if (!opts->output_from_env)
			gctl_cmd_config_set_format_given();
	}

	/*
	 * --config: a file that is there but cannot be used is an error.
	 * Without it the command would go to the server of an earlier file
	 * or to a built-in one, with a token that is not for it.  A file
	 * that does not exist is only a warning.
	 */
	if (opts->config != NULL &&
	    !config_is_loaded(gctl_app_get_config(app), opts->config)) {
		GctlConfig *config;
		g_autoptr(GError) cfg_err = NULL;

		config = gctl_app_get_config(app);
		if (!gctl_config_load(config, opts->config, &cfg_err)) {
			g_autofree gchar *shown = NULL;
			g_autofree gchar *said = NULL;
			const gchar *hint = "";

			shown = gctl_arg_for_message(opts->config);
			said = gctl_text_hide_arg(cfg_err->message,
			                          opts->config);
			/* it may be /dev/null, or cut short */
			if (g_error_matches(cfg_err, GCTL_ERROR,
			                    GCTL_ERROR_CONFIG_EMPTY))
				hint = opts->config_from_env
					? "; unset GITCTL_CONFIG, or write "
					  "{} in a file that is to say nothing"
					: "; leave --config out, or write "
					  "{} in a file that is to say nothing";
			g_set_error(error, cfg_err->domain, cfg_err->code,
			            "%s: failed to load config '%s': %s%s",
			            opts->config_from_env
			                ? "GITCTL_CONFIG" : "--config",
			            shown, said, hint);
			return FALSE;
		}
	}

	/* the file's "output", unless an option or a variable says more */
	if (!output_chosen)
		gctl_app_set_output_format(app,
			gctl_config_get_default_output_format(
				gctl_app_get_config(app)));

	/* --remote, also one of an earlier parse: the file has its own */
	if (opts->remote != NULL) {
		g_free(remote_chosen);
		remote_chosen = g_strdup(opts->remote);
	}
	if (remote_chosen != NULL)
		gctl_config_set_default_remote(gctl_app_get_config(app),
		                               remote_chosen);

	/* --forge forces the forge type on the resolver */
	if (opts->forge != NULL) {
		GctlForgeType forge_type;

		forge_type = gctl_forge_type_from_string(opts->forge);
		if (forge_type == GCTL_FORGE_TYPE_UNKNOWN) {
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(opts->forge);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
			            "unknown forge type '%s' "
			            "(valid: github, gitlab, forgejo, gitea)",
			            shown);
			return FALSE;
		}
		gctl_context_resolver_set_forced_forge(
			gctl_app_get_resolver(app), forge_type);
	}

	/*
	 * --repo overrides owner/repo on the resolver.  Nested
	 * namespaces (group/sub/repo) keep everything before the last
	 * slash as the owner, matching remote URL parsing.
	 */
	if (opts->repo != NULL) {
		g_autofree gchar *owner = NULL;
		g_autofree gchar *repo = NULL;

		if (!gctl_parse_repo_slug(opts->repo, &owner, &repo, error)) {
			g_prefix_error(error, "%s: ",
			               opts->repo_from_env ? "GITCTL_REPO"
			                                   : "--repo");
			return FALSE;
		}
		gctl_context_resolver_set_forced_repo(
			gctl_app_get_resolver(app), owner, repo);
	}

	return TRUE;
}

/*
 * apply_late_global_options:
 * @user_data: the #GctlApp
 * @error: (nullable): return location for a #GError
 *
 * The #GctlCmdGlobalsApplyFunc run after each verb parse: applies the
 * global options written after the noun, then clears them so a second
 * parse does not apply them again.
 *
 * Returns: %TRUE on success
 */
static gboolean
apply_late_global_options(
	gpointer   user_data,
	GError   **error
){
	gboolean ok;

	ok = apply_global_options((GctlApp *)user_data, &late_opts, error);
	global_options_clear(&late_opts);
	return ok;
}

/* ===== Aliases ===== */

/*
 * expand_alias:
 * @app: the initialized #GctlApp
 * @name: the name of an alias
 * @argc: how many arguments follow it on the command line
 * @argv: (array length=argc): those arguments
 * @error: (nullable): return location for a #GError
 *
 * Puts the words of an alias in the place of its name.  Global options
 * at their start are applied, as they are before a noun.
 *
 * Returns: (transfer full) (nullable): the noun, the other words of the
 *     alias and @argv, or %NULL with @error set
 */
static gchar **
expand_alias(
	GctlApp      *app,
	const gchar  *name,
	gint          argc,
	gchar       **argv,
	GError      **error
){
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) parse_error = NULL;
	g_autoptr(GPtrArray) all = NULL;
	g_autofree gchar *shown_name = NULL;
	g_auto(GStrv) words = NULL;
	gint i;

	shown_name = gctl_arg_for_message(name);
	if (!gctl_config_split_alias(gctl_app_get_config(app), name, &words,
	                             error))
		return NULL;

	if (gctl_app_get_verbose(app)) {
		g_autofree gchar *shown_value = NULL;

		shown_value = gctl_words_for_message(gctl_config_get_alias(
			gctl_app_get_config(app), name));
		g_printerr("alias: %s -> %s\n", shown_name, shown_value);
	}

	/* the parser takes the first word for the name of the program */
	all = g_ptr_array_new_with_free_func(g_free);
	g_ptr_array_add(all, g_strdup("gitctl"));
	for (i = 0; words[i] != NULL; i++)
		g_ptr_array_add(all, g_strdup(words[i]));
	g_ptr_array_add(all, NULL);
	g_strfreev(words);
	words = (gchar **)g_ptr_array_free(
		(GPtrArray *)g_steal_pointer(&all), FALSE);

	context = g_option_context_new(NULL);
	g_option_context_add_main_entries(context, verb_global_entries, NULL);
	g_option_context_set_strict_posix(context, TRUE);
	g_option_context_set_help_enabled(context, FALSE);
	if (!g_option_context_parse_strv(context, &words, &parse_error)) {
		g_autofree gchar *shown = NULL;

		shown = gctl_option_error_for_message(parse_error->message,
		                                      words);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		            "alias '%s': %s", shown_name, shown);
		return NULL;
	}
	if (!apply_late_global_options(app, error)) {
		g_prefix_error(error, "alias '%s': ", shown_name);
		return NULL;
	}
	if (words[1] == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		            "alias '%s' has no command", shown_name);
		return NULL;
	}

	all = g_ptr_array_new_with_free_func(g_free);
	for (i = 1; words[i] != NULL; i++)
		g_ptr_array_add(all, g_strdup(words[i]));
	for (i = 0; i < argc; i++)
		g_ptr_array_add(all, g_strdup(argv[i]));
	g_ptr_array_add(all, NULL);
	return (gchar **)g_ptr_array_free(
		(GPtrArray *)g_steal_pointer(&all), FALSE);
}

/* ===== Command dispatch table ===== */

static const GctlCommand commands[] = {
	{ "pr",      "Manage pull requests",       gctl_cmd_pr      },
	{ "issue",   "Manage issues",              gctl_cmd_issue   },
	{ "repo",    "Manage repositories",        gctl_cmd_repo    },
	{ "release", "Manage releases",            gctl_cmd_release },
	{ "mirror",  "Manage repository mirrors",  gctl_cmd_mirror  },
	{ "api",     "Make raw API requests",      gctl_cmd_api     },
	{ "config",  "Manage configuration",       gctl_cmd_config  },
	{ "completion", "Generate shell completions", gctl_cmd_completion },
	{ "status",       "Show repository overview",     gctl_cmd_status       },
	{ "ci",           "Manage CI pipelines",          gctl_cmd_ci           },
	{ "commit",       "View commits",                 gctl_cmd_commit       },
	{ "label",        "Manage labels",                gctl_cmd_label        },
	{ "notification", "Manage notifications",         gctl_cmd_notification },
	{ "key",          "Manage SSH/deploy keys",       gctl_cmd_key          },
	{ "webhook",      "Manage webhooks",              gctl_cmd_webhook      },
	{ NULL, NULL, NULL }
};

/* ===== Help output ===== */

static void
print_usage(void)
{
	const GctlCommand *cmd;

	g_print("Usage: gitctl [options] <command> <verb> [args]\n");
	g_print("\n");
	g_print("A kubectl-like CLI for managing git repositories across forges.\n");
	g_print("Supports GitHub, GitLab, Forgejo and Gitea through their REST APIs.\n");
	g_print("\n");
	g_print("Commands:\n");

	for (cmd = commands; cmd->name != NULL; cmd++) {
		g_print("  %-12s %s\n", cmd->name, cmd->description);
	}

	g_print("\n");
	g_print("Global options:\n");
	g_print("  -h, --help              Show help\n");
	g_print("  -v, --version           Show version\n");
	g_print("  --license               Show license (AGPLv3)\n");
	g_print("  -n, --dry-run           Show commands without executing\n");
	g_print("  --verbose               Enable verbose output\n");
	g_print("  -o, --output FORMAT     Output format (table, json, yaml, csv)\n");
	g_print("  -f, --forge TYPE        Force forge (github, gitlab, forgejo, gitea)\n");
	g_print("  -r, --remote NAME       Git remote (default: origin)\n");
	g_print("  -c, --config PATH       Config file path\n");
	g_print("  -R, --repo OWNER/REPO   Override repository (owner/repo)\n");
	g_print("\n");
	g_print("Environment variables (over the config, under CLI flags):\n");
	g_print("  GITCTL_CONFIG               Configuration file path\n");
	g_print("  GITCTL_FORGE                Force forge type\n");
	g_print("  GITCTL_REMOTE               Git remote name\n");
	g_print("  GITCTL_OUTPUT               Output format\n");
	g_print("  GITCTL_REPO                 Override repository (owner/repo)\n");
	g_print("\n");
	g_print("Examples:\n");
	g_print("  gitctl pr list                           List open pull requests\n");
	g_print("  gitctl pr get 123                        View PR #123\n");
	g_print("  gitctl pr create --title \"Fix bug\"       Create a pull request\n");
	g_print("  gitctl issue list --state closed          List closed issues\n");
	g_print("  gitctl repo create myproject --private    Create a private repo\n");
	g_print("  gitctl --dry-run pr merge 123             Show merge command\n");
	g_print("  gitctl -o json pr list                    List PRs as JSON\n");
	g_print("  gitctl -f gitlab pr list                  Force GitLab forge\n");
	g_print("  gitctl api GET /repos/{owner}/{repo}      Raw API request\n");
	g_print("  GITCTL_FORGE=gitlab gitctl pr list        Use env var for forge\n");
	g_print("\n");
	g_print("Run 'gitctl <command> --help' for command-specific help.\n");
}

/**
 * parse_output_format:
 * @name: the output format string
 *
 * Parses an output format name into the enum value.
 *
 * Returns: the format, or -1 if invalid
 */
static gint
parse_output_format(const gchar *name)
{
	if (name == NULL) return -1;
	if (g_ascii_strcasecmp(name, "table") == 0) return GCTL_OUTPUT_FORMAT_TABLE;
	if (g_ascii_strcasecmp(name, "json") == 0)  return GCTL_OUTPUT_FORMAT_JSON;
	if (g_ascii_strcasecmp(name, "yaml") == 0)  return GCTL_OUTPUT_FORMAT_YAML;
	if (g_ascii_strcasecmp(name, "csv") == 0)   return GCTL_OUTPUT_FORMAT_CSV;
	return -1;
}

/*
 * convert_piece:
 * @converter: an open converter
 * @text: (nullable): one character in UTF-8, or %NULL to end the shift
 *     state and get what the converter still holds
 * @len: the length of @text
 * @out: where the converted bytes go.  Also a refusal can write some: a
 *     character that the converter held back until now
 *
 * Returns: %FALSE if the character set does not have the character
 */
static gboolean
convert_piece(
	GIConv       converter,
	const gchar *text,
	gsize        len,
	GString     *out
){
	gchar buffer[64];
	gchar *in;
	gchar *next;
	gsize left;
	gsize result;

	in = (gchar *)text;
	next = buffer;
	left = sizeof buffer;
	result = g_iconv(converter, text != NULL ? &in : NULL, &len,
		&next, &left);
	g_string_append_len(out, buffer, next - buffer);
	return result != (gsize)-1;
}

/*
 * convert_for_console:
 * @text: a text in UTF-8
 * @charset: the character set of the console
 *
 * Does what g_convert_with_fallback() does with "?" as the fallback.
 * That one needs 14 s and more for 2 MB of characters that @charset does
 * not have, and @text can be a big answer of a forge.
 *
 * Returns: (transfer full) (nullable): @text in @charset, or %NULL if it
 *     cannot be converted
 */
static gchar *
convert_for_console(
	const gchar *text,
	const gchar *charset
){
	GString *out;
	GIConv converter;
	const gchar *p;

	if (!g_utf8_validate(text, -1, NULL))
		return NULL;
	converter = g_iconv_open(charset, "UTF-8");
	if (converter == (GIConv)-1)
		return NULL;

	/*
	 * One character at a time: at each one that is refused iconv() drops
	 * what it has converted ahead, some thousand characters.
	 */
	out = g_string_sized_new(strlen(text));
	for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
		if (convert_piece(converter, p,
		    (gsize)(g_utf8_next_char(p) - p), out))
			continue;
		/*
		 * The '?' goes through the converter too: it ends a two-byte
		 * mode first where the character set has one.
		 */
		convert_piece(converter, "?", 1, out);
	}

	/* some character sets end with a sequence of their own */
	convert_piece(converter, NULL, 0, out);
	g_iconv_close(converter);
	return g_string_free(out, FALSE);
}

/*
 * print_error_text:
 * @text: what g_printerr() was given
 *
 * The last thing before stderr: no URL leaves with its user info, also
 * where it stands in a word that has no reason to be one, such as a name
 * or an owner.  g_printerr() converts to the locale's charset by itself,
 * but not for a handler.
 */
static void
print_error_text(const gchar *text)
{
	g_autofree gchar *shown = NULL;
	g_autofree gchar *converted = NULL;
	const gchar *charset;

	shown = gctl_text_for_message(text, FALSE);
	/* an error answer of a server can have anything in it */
	if (isatty(STDERR_FILENO)) {
		gchar *safe;

		safe = gctl_text_for_terminal(shown, TRUE);
		g_free(shown);
		shown = safe;
	}
	if (!g_get_console_charset(&charset))
		converted = convert_for_console(shown, charset);
	fputs(converted != NULL ? converted : shown, stderr);
	fflush(stderr);
}

/*
 * print_output_text:
 * @text: what g_print() was given
 *
 * g_print() does not tell of an error, so the output goes through
 * gctl_output_write(), which remembers it.  As for g_printerr(), the
 * handler has to convert to the locale's charset.  JSON, YAML and CSV are
 * for a program and stay UTF-8.
 */
static void
print_output_text(const gchar *text)
{
	g_autofree gchar *converted = NULL;
	const gchar *shown;
	const gchar *charset;

	if (!gctl_output_is_data() && !g_get_console_charset(&charset))
		converted = convert_for_console(text, charset);
	shown = converted != NULL ? converted : text;
	gctl_output_write(shown, strlen(shown));
}

/*
 * finish_at_exit:
 *
 * For the ways out that do not return to main(): GOption ends the
 * program itself after the help of a verb.
 */
static void
finish_at_exit(void)
{
	gint status;

	status = gctl_output_finish(0);
	if (status != 0)
		_exit(status);
}

/*
 * env_or_null:
 * @name: an environment variable
 *
 * Returns: (transfer full) (nullable): its value; empty is unset
 */
static gchar *
env_or_null(const gchar *name)
{
	const gchar *value;

	value = g_getenv(name);
	return value != NULL && value[0] != '\0' ? g_strdup(value) : NULL;
}

/*
 * run_command_line:
 * @argc: the argument count of main()
 * @argv: the arguments of main()
 *
 * Returns: the exit status, without regard to whether the output could be
 *     written
 */
static gint
run_command_line(
	gint    argc,
	gchar **argv
){
	g_autoptr(GOptionContext) context = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GctlApp) app = NULL;
	g_auto(GStrv) expanded = NULL;
	g_autofree gchar **expanded_argv = NULL;
	const GctlCommand *cmd;
	const gchar *command_name;
	gint i;
	gint sub_argc;
	gchar **sub_argv;

	/*
	 * Parse the global options written before the noun.  Strict POSIX
	 * mode stops at the first non-option argument (the noun): what
	 * follows is the verb's, and only the verb's parser knows which
	 * of its options take a value.  Read past the noun, a value such
	 * as `-b '-dash'` was taken for a cluster of global short flags.
	 * Global options after the noun are read by the verb's parser
	 * (gctl_cmd_set_verb_globals() below).  --help is handled by
	 * hand.
	 */
	context = g_option_context_new("<command> [verb] [args]");
	g_option_context_set_summary(context,
		"kubectl-like CLI for managing git repositories across forges");
	g_option_context_add_main_entries(context, global_entries, NULL);
	g_option_context_set_ignore_unknown_options(context, TRUE);
	g_option_context_set_strict_posix(context, TRUE);
	g_option_context_set_help_enabled(context, FALSE);

	if (!g_option_context_parse(context, &argc, &argv, &error)) {
		g_autofree gchar *shown = NULL;

		shown = gctl_option_error_for_message(error->message, argv);
		g_printerr("Error: %s\n", shown);
		g_printerr("Run 'gitctl --help' for usage.\n");
		return 1;
	}

	/* Environment variable defaults (CLI flags override) */
	if (early_opts.config == NULL) {
		early_opts.config = g_strdup(g_getenv("GITCTL_CONFIG"));
		/* empty is unset, as for GITCTL_HOST_* */
		if (early_opts.config != NULL && early_opts.config[0] == '\0')
			g_clear_pointer(&early_opts.config, g_free);
		early_opts.config_from_env = TRUE;
	}
	if (early_opts.forge == NULL)
		early_opts.forge = env_or_null("GITCTL_FORGE");
	if (early_opts.remote == NULL)
		early_opts.remote = g_strdup(g_getenv("GITCTL_REMOTE"));
	/* an empty variable is unset; `--remote ''` gets here too */
	if (early_opts.remote != NULL && early_opts.remote[0] == '\0')
		g_clear_pointer(&early_opts.remote, g_free);
	if (early_opts.output == NULL) {
		early_opts.output = env_or_null("GITCTL_OUTPUT");
		early_opts.output_from_env = TRUE;
	}
	if (early_opts.repo == NULL) {
		early_opts.repo = env_or_null("GITCTL_REPO");
		early_opts.repo_from_env = TRUE;
	}

	/* Handle --version */
	if (opt_version) {
		g_print("gitctl %s\n", GCTL_VERSION);
		return 0;
	}

	/* Handle --license */
	if (opt_license) {
		g_print("%s", license_text);
		return 0;
	}

	/* After GOptionContext parsing, remaining args are in argv[1..argc-1].
	 * The first remaining arg is the command name. */
	if (argc < 2) {
		print_usage();
		return 0;
	}

	command_name = argv[1];

	/* Check for --help / -h as first argument */
	if (g_strcmp0(command_name, "--help") == 0 ||
	    g_strcmp0(command_name, "-h") == 0) {
		print_usage();
		return 0;
	}

	/* Create and initialize the app (before command lookup, for alias support) */
	app = gctl_app_new();

	/* Switches that matter while the app initializes */
	if (early_opts.dry_run)
		gctl_app_set_dry_run(app, TRUE);
	if (early_opts.verbose)
		gctl_app_set_verbose(app, TRUE);

	/* Initialize the app (loads config, modules, etc.) */
	if (!gctl_app_initialize(app, &error)) {
		g_printerr("Error: initialization failed: %s\n", error->message);
		return 1;
	}

	/* Apply the global options read before the noun (and env) */
	if (!apply_global_options(app, &early_opts, &error)) {
		g_printerr("Error: %s\n", error->message);
		return 1;
	}
	global_options_clear(&early_opts);

	/* Every verb's parser also reads the global options */
	gctl_cmd_set_verb_globals(verb_global_entries,
	                          apply_late_global_options, app);
	gctl_cmd_completion_set_program(commands, global_entries,
	                                verb_global_entries);

	sub_argc = argc - 2;
	sub_argv = argv + 2;

	/*
	 * Alias expansion: the config with the aliases is loaded by now, and
	 * the command is looked up after it.
	 *
	 * Example: alias "prl" = "pr list"
	 * User runs:  gitctl prl --state closed
	 * Expands to: gitctl pr list --state closed
	 */
	if (gctl_config_get_alias(gctl_app_get_config(app),
	                          command_name) != NULL) {
		expanded = expand_alias(app, command_name, sub_argc, sub_argv,
		                        &error);
		if (expanded == NULL) {
			g_printerr("Error: %s\n", error->message);
			return 1;
		}
		/* a handler may move its arguments, so it gets its own array */
		expanded_argv = g_new0(gchar *, g_strv_length(expanded) + 1);
		memcpy(expanded_argv, expanded,
		       g_strv_length(expanded) * sizeof(gchar *));
		command_name = expanded_argv[0];
		sub_argc = (gint)g_strv_length(expanded) - 1;
		sub_argv = expanded_argv + 1;
	}

	/* Look up the command (after alias expansion) */
	cmd = NULL;
	for (i = 0; commands[i].name != NULL; i++) {
		if (g_strcmp0(commands[i].name, command_name) == 0) {
			cmd = &commands[i];
			break;
		}
	}

	if (cmd == NULL) {
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(command_name);
		g_printerr("Error: unknown command '%s'\n", shown);
		g_printerr("Run 'gitctl --help' for a list of commands.\n");
		return 1;
	}

	/*
	 * SIGINT and SIGTERM end the program at once, as they do by default:
	 * a request that was not sent yet must not follow after a Ctrl-C.
	 */
	return cmd->handler(app, sub_argc, sub_argv);
}

int
main(
	int     argc,
	char  **argv
){
	gint fd;

	/*
	 * Take the character set from the user's locale before any
	 * option is parsed.  GOption converts string values from the
	 * locale charset to UTF-8; left at the "C" locale that charset
	 * is ASCII and every multibyte character (an em dash in a
	 * comment body) fails with "Invalid byte sequence".
	 */
	setlocale(LC_ALL, "");

	/*
	 * The next file or socket must not get the number of a stream that
	 * is closed, as the output would go there.  Reading only: writing
	 * to it stays an error.
	 */
	do {
		fd = open("/dev/null", O_RDONLY);
	} while (fd >= 0 && fd <= STDERR_FILENO);
	if (fd >= 0)
		close(fd);

	g_set_printerr_handler(print_error_text);
	g_set_print_handler(print_output_text);

	/*
	 * A reader that goes away must not end gitctl in the middle of its
	 * requests.  libsoup's sockets set this too, but only once there is
	 * one.  GLib gives the programs it starts the default back.
	 */
	signal(SIGPIPE, SIG_IGN);
	atexit(finish_at_exit);

	return gctl_output_finish(run_command_line(argc, argv));
}
