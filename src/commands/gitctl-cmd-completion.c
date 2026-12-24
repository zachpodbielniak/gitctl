/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-cmd-completion.c - Shell completion script generation */

/*
 * What the script offers is not written down here: each noun and verb is
 * called for its help, and the shared code hands over the tables that it
 * would print (gctl_cmd_completion_take_verbs() and _take_options()).
 */

#define GCTL_COMPILATION
#include "gitctl.h"
#include "commands/gitctl-cmd-common-private.h"
#include "core/gitctl-config-private.h"
#include "core/gitctl-redact-private.h"

#include <string.h>

/* ── The program's tables ────────────────────────────────────────────── */

static const GctlCommand  *program_commands = NULL;
static const GOptionEntry *program_early = NULL;
static const GOptionEntry *program_globals = NULL;

void
gctl_cmd_completion_set_program(
	const GctlCommand  *commands,
	const GOptionEntry *early,
	const GOptionEntry *globals
){
	program_commands = commands;
	program_early = early;
	program_globals = globals;
}

/* ── Values of options ───────────────────────────────────────────────── */

#define FORGES "github gitlab forgejo gitea"
#define FILES  "@files"

/*
 * OptionValues:
 * @noun: the noun, or %NULL for a global option
 * @verb: the verb, or %NULL
 * @option: the long name
 * @values: the words to offer, or FILES for file names
 */
typedef struct {
	const gchar *noun;
	const gchar *verb;
	const gchar *option;
	const gchar *values;
} OptionValues;

static const OptionValues option_values[] = {
	{ NULL, NULL, "output", "table json yaml csv" },
	{ NULL, NULL, "forge", FORGES },
	{ NULL, NULL, "config", FILES },
	{ "pr", "list", "state", "open closed merged all" },
	{ "pr", "merge", "method", "merge rebase squash" },
	{ "issue", "list", "state", "open closed all" },
	{ "ci", "list", "state", "success failure running all" },
	{ "mirror", "add", "direction", "push pull" },
	{ "repo", "list", "visibility", "public private all" },
	{ "repo", "list", "sort", "name created updated stars" },
	{ "repo", "edit", "visibility", "public private internal" },
	{ "repo", "migrate", "to", FORGES },
	{ "repo", "migrate", "service", "git " FORGES },
	{ "repo", "migrate", "include",
	  "all lfs wiki issues prs milestones labels releases" },
	{ "webhook", "create", "content-type", "json form" }
};

/*
 * find_values:
 * @noun: (nullable): the noun, or %NULL for a global option
 * @verb: (nullable): the verb
 * @option: the long name of an option
 *
 * Returns: (nullable): what to offer for its value, or %NULL
 */
static const gchar *
find_values(
	const gchar *noun,
	const gchar *verb,
	const gchar *option
){
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(option_values); i++) {
		if (g_strcmp0(option_values[i].noun, noun) == 0 &&
		    g_strcmp0(option_values[i].verb, verb) == 0 &&
		    g_strcmp0(option_values[i].option, option) == 0)
			return option_values[i].values;
	}
	return NULL;
}

/* ── Taking the tables ───────────────────────────────────────────────── */

/*
 * Capture:
 * @active: whether a noun is being asked for its tables
 * @verbs: (nullable): its verbs, once taken
 * @switches: the options without a value, each with a space before it
 * @valued: the options with a value, likewise
 * @noun: the noun
 * @verb: the verb
 * @values: the lines of _gitctl_values() so far
 */
typedef struct {
	gboolean      active;
	GPtrArray    *verbs;
	GString      *switches;
	GString      *valued;
	const gchar  *noun;
	const gchar  *verb;
	GString      *values;
} Capture;

static Capture capture;

gboolean
gctl_cmd_completion_take_verbs(
	const GctlVerbEntry *table,
	gsize                n_entries
){
	gsize i;

	if (!capture.active)
		return FALSE;
	for (i = 0; i < n_entries; i++)
		g_ptr_array_add(capture.verbs, (gpointer)table[i].name);
	return TRUE;
}

/*
 * takes_value:
 * @entry: an option
 *
 * Returns: %TRUE if a value has to follow @entry
 */
static gboolean
takes_value(const GOptionEntry *entry)
{
	return entry->arg != G_OPTION_ARG_NONE &&
	       entry->arg != G_OPTION_ARG_CALLBACK;
}

/*
 * find_entry:
 * @entries: (array zero-terminated=1) (nullable): options
 * @name: (nullable): a long name
 * @letter: a short one, or '\0'
 *
 * Returns: (nullable): the option that has one of the names
 */
static const GOptionEntry *
find_entry(
	const GOptionEntry *entries,
	const gchar        *name,
	gchar               letter
){
	const GOptionEntry *e;

	for (e = entries; e != NULL && e->long_name != NULL; e++) {
		if (g_strcmp0(e->long_name, name) == 0 ||
		    (letter != '\0' && e->short_name == letter))
			return e;
	}
	return NULL;
}

/*
 * add_options:
 * @entries: (array zero-terminated=1) (nullable): options
 * @own: (array zero-terminated=1) (nullable): the verb's own options,
 *     whose names @entries cannot have; see gctl_cmd_verb_globals_group()
 *
 * Adds @entries to the lists of the capture.
 */
static void
add_options(
	const GOptionEntry *entries,
	const GOptionEntry *own
){
	const GOptionEntry *e;

	for (e = entries; e != NULL && e->long_name != NULL; e++) {
		GString *list;

		if ((e->flags & G_OPTION_FLAG_HIDDEN) != 0 ||
		    find_entry(own, e->long_name, '\0') != NULL)
			continue;
		list = takes_value(e) ? capture.valued : capture.switches;
		g_string_append_printf(list, " --%s", e->long_name);
		if (e->short_name != '\0' &&
		    find_entry(own, NULL, e->short_name) == NULL)
			g_string_append_printf(list, " -%c", e->short_name);
	}
}

/*
 * add_values:
 * @noun: (nullable): the noun, or %NULL for the global options
 * @verb: (nullable): the verb
 * @entries: (array zero-terminated=1) (nullable): the options
 *
 * Adds a line for each option whose values are known.  One that has
 * taken a name from a global option gets a line without values.
 */
static void
add_values(
	const gchar        *noun,
	const gchar        *verb,
	const GOptionEntry *entries
){
	g_autofree gchar *where = NULL;
	const GOptionEntry *e;

	where = noun != NULL ? g_strdup_printf("'%s %s", noun, verb)
	                     : g_strdup("*'");
	for (e = entries; e != NULL && e->long_name != NULL; e++) {
		const gchar *values;

		if (!takes_value(e))
			continue;
		values = find_values(noun, verb, e->long_name);
		if (values == NULL &&
		    (noun == NULL || find_entry(program_globals, e->long_name,
		                                e->short_name) == NULL))
			continue;
		g_string_append_printf(capture.values, "\t\t%s --%s'",
			where, e->long_name);
		if (e->short_name != '\0')
			g_string_append_printf(capture.values, "|%s -%c'",
				where, e->short_name);
		g_string_append_printf(capture.values, ") values='%s' ;;\n",
			values != NULL ? values : "");
	}
}

gboolean
gctl_cmd_completion_take_options(
	const GOptionEntry *entries
){
	if (!capture.active)
		return FALSE;
	add_options(entries, NULL);
	add_options(program_globals, entries);
	add_values(capture.noun, capture.verb, entries);
	return TRUE;
}

/* A GPrintFunc: a noun can have more to say than its tables. */
static void
print_nothing(const gchar *text)
{
	(void)text;
}

/*
 * ask:
 * @app: the #GctlApp
 * @command: the noun
 * @argc: the number of arguments
 * @first: (nullable): the first argument
 * @second: (nullable): the second one
 *
 * Calls the noun with those arguments, for what it hands over.
 */
static void
ask(
	GctlApp           *app,
	const GctlCommand *command,
	gint               argc,
	const gchar       *first,
	const gchar       *second
){
	GPrintFunc print;
	GPrintFunc print_error;
	gchar *argv[3];

	argv[0] = (gchar *)first;
	argv[1] = (gchar *)second;
	argv[2] = NULL;
	g_string_truncate(capture.switches, 0);
	g_string_truncate(capture.valued, 0);
	print = g_set_print_handler(print_nothing);
	print_error = g_set_printerr_handler(print_nothing);
	capture.active = TRUE;
	command->handler(app, argc, argv);
	capture.active = FALSE;
	g_set_print_handler(print);
	g_set_printerr_handler(print_error);
}

/* ── The script ──────────────────────────────────────────────────────── */

/*
 * add_spec:
 * @out: the lines of _gitctl_spec()
 * @pattern: the pattern for "NOUN VERB"
 * @verbs: the words that can stand there, or ""
 *
 * Adds the line for the options in the capture.
 */
static void
add_spec(
	GString     *out,
	const gchar *pattern,
	const gchar *verbs
){
	g_string_append_printf(out,
		"\t\t%s)\n"
		"\t\t\tverbs='%s'\n"
		"\t\t\tswitches='--help -h%s'\n"
		"\t\t\tvalued='%s' ;;\n",
		pattern, verbs, capture.switches->str,
		capture.valued->str + (capture.valued->len > 0 ? 1 : 0));
}

/*
 * add_noun:
 * @app: the #GctlApp
 * @command: the noun
 * @out: the lines of _gitctl_spec()
 *
 * Adds the noun and each of its verbs.
 */
static void
add_noun(
	GctlApp           *app,
	const GctlCommand *command,
	GString           *out
){
	g_autofree gchar *pattern = NULL;
	g_autofree gchar *verbs = NULL;
	guint i;

	capture.noun = command->name;
	capture.verb = "";
	g_ptr_array_set_size(capture.verbs, 0);

	/* these have no verbs, so their options stand behind the noun */
	if (command->handler == gctl_cmd_completion ||
	    command->handler == gctl_cmd_api ||
	    command->handler == gctl_cmd_status) {
		const gchar *words = "";

		pattern = g_strdup_printf("'%s '*", command->name);
		if (command->handler == gctl_cmd_api) {
			words = "GET POST PUT PATCH DELETE";
			ask(app, command, 1, "GET", NULL);
		} else if (command->handler == gctl_cmd_status) {
			ask(app, command, 0, NULL, NULL);
		} else {
			/* it reads no options but --help */
			words = "bash";
			g_string_truncate(capture.switches, 0);
			g_string_truncate(capture.valued, 0);
		}
		add_spec(out, pattern, words);
		return;
	}

	ask(app, command, 1, "--help", NULL);
	g_ptr_array_add(capture.verbs, NULL);
	verbs = g_strjoinv(" ", (gchar **)capture.verbs->pdata);
	pattern = g_strdup_printf("'%s '", command->name);
	add_spec(out, pattern, verbs);

	for (i = 0; g_ptr_array_index(capture.verbs, i) != NULL; i++) {
		g_autofree gchar *both = NULL;

		capture.verb = g_ptr_array_index(capture.verbs, i);
		ask(app, command, 2, capture.verb, "--help");
		both = g_strdup_printf("'%s %s'", command->name, capture.verb);
		add_spec(out, both, "");
	}
}

/*
 * is_plain_word:
 * @word: (nullable): a word
 *
 * Returns: %TRUE if @word means nothing special to a shell, and is no
 *     option.  compgen -W expands its list, so nothing else may get in.
 */
static gboolean
is_plain_word(const gchar *word)
{
	return word != NULL && g_ascii_isalnum(*word) &&
	       word[strspn(word, G_CSET_A_2_Z G_CSET_a_2_z G_CSET_DIGITS
	                   "_-.+@")] == '\0';
}

/*
 * skip_globals:
 * @words: (array zero-terminated=1): the words of an alias
 *
 * Returns: the index of the first one behind the global options
 */
static guint
skip_globals(gchar **words)
{
	guint i;

	for (i = 0; words[i] != NULL && words[i][0] == '-'; i++) {
		const GOptionEntry *entry = NULL;
		const gchar *p;

		if (words[i][1] == '-') {
			entry = find_entry(program_globals, words[i] + 2, '\0');
			if (entry == NULL || !takes_value(entry))
				continue;
		} else {
			/* a value can follow its letter in the same word */
			for (p = words[i] + 1; *p != '\0'; p++) {
				entry = find_entry(program_globals, NULL, *p);
				if (entry != NULL && takes_value(entry))
					break;
			}
			if (*p == '\0' || p[1] != '\0')
				continue;
		}
		if (words[i + 1] != NULL)
			i++;
	}
	return i;
}

/*
 * add_aliases:
 * @config: the #GctlConfig
 * @names: the words for the place of a noun
 *
 * Adds each alias to @names.  Only its noun and its verb get into the
 * script: the rest of an alias can have a token in it.
 *
 * Returns: (transfer full): the lines of _gitctl_alias()
 */
static gchar *
add_aliases(
	GctlConfig *config,
	GString    *names
){
	g_auto(GStrv) aliases = NULL;
	GString *out;
	guint i;

	out = g_string_new(NULL);
	aliases = gctl_config_list_aliases(config);
	for (i = 0; aliases[i] != NULL; i++) {
		g_auto(GStrv) words = NULL;
		const GctlCommand *command;
		guint first;

		if (!is_plain_word(aliases[i]) ||
		    !gctl_config_split_alias(config, aliases[i], &words, NULL))
			continue;
		first = skip_globals(words);
		for (command = program_commands; command->name != NULL;
		     command++) {
			if (g_strcmp0(command->name, words[first]) == 0)
				break;
		}
		if (command->name == NULL)
			continue;
		g_string_append_printf(names, " %s", aliases[i]);
		g_string_append_printf(out, "\t\t'%s') noun='%s' verb='%s' ;;\n",
			aliases[i], command->name,
			is_plain_word(words[first + 1]) ? words[first + 1] : "");
	}
	return g_string_free(out, FALSE);
}

/* the part of the script that does not depend on the tables */
static const gchar script_functions[] =
	"# Whether $1 is one of the options in ${switches} and ${valued}.  If\n"
	"# the next word is its value, ${want} is the option.\n"
	"_gitctl_option() {\n"
	"\tlocal i letter\n"
	"\twant=''\n"
	"\tcase \"$1\" in\n"
	"\t\t--*=*) return 0 ;;\n"
	"\t\t--*)\n"
	"\t\t\tif [[ \" ${valued} \" == *\" $1 \"* ]]; then\n"
	"\t\t\t\twant=\"$1\"\n"
	"\t\t\t\treturn 0\n"
	"\t\t\tfi\n"
	"\t\t\t[[ \" ${switches} \" == *\" $1 \"* ]]\n"
	"\t\t\treturn\n"
	"\t\t\t;;\n"
	"\tesac\n"
	"\tfor ((i = 1; i < ${#1}; i++)); do\n"
	"\t\tletter=\"-${1:i:1}\"\n"
	"\t\tif [[ \" ${valued} \" == *\" ${letter} \"* ]]; then\n"
	"\t\t\t((i == ${#1} - 1)) && want=\"${letter}\"\n"
	"\t\t\treturn 0\n"
	"\t\tfi\n"
	"\t\t[[ \" ${switches} \" == *\" ${letter} \"* ]] || return 1\n"
	"\tdone\n"
	"\treturn 0\n"
	"}\n"
	"\n"
	"_gitctl() {\n"
	"\tlocal cur line rest word option i\n"
	"\tlocal noun='' verb='' want='' prefix='' only_words=''\n"
	"\tlocal verbs switches valued values\n"
	"\tlocal -a words=()\n"
	"\tCOMPREPLY=()\n"
	"\n"
	"\t# readline splits at '=' and ':' too; put such words together again\n"
	"\tline=\"${COMP_LINE:0:COMP_POINT}\"\n"
	"\tfor ((i = 0; i <= COMP_CWORD; i++)); do\n"
	"\t\trest=\"${line#\"${line%%[![:space:]]*}\"}\"\n"
	"\t\tword=\"${COMP_WORDS[i]}\"\n"
	"\t\t((i == COMP_CWORD)) && word=\"${rest}\"\n"
	"\t\tif ((i > 0)) && [[ \"${rest}\" == \"${line}\" ]]; then\n"
	"\t\t\twords[${#words[@]}-1]+=\"${word}\"\n"
	"\t\telse\n"
	"\t\t\twords+=(\"${word}\")\n"
	"\t\tfi\n"
	"\t\tline=\"${rest#\"${word}\"}\"\n"
	"\tdone\n"
	"\t((${#words[@]} > 1)) || return\n"
	"\tcur=\"${words[${#words[@]}-1]}\"\n"
	"\n"
	"\t# Find the noun and the verb\n"
	"\t_gitctl_spec '' ''\n"
	"\tfor word in \"${words[@]:1:${#words[@]}-2}\"; do\n"
	"\t\tif [[ -n \"${want}\" ]]; then\n"
	"\t\t\twant=''\n"
	"\t\t\tcontinue\n"
	"\t\tfi\n"
	"\t\tif [[ \"${word}\" == -- ]]; then\n"
	"\t\t\tonly_words=1\n"
	"\t\t\tcontinue\n"
	"\t\tfi\n"
	"\t\tif [[ -z \"${only_words}\" && \"${word}\" == -* ]]; then\n"
	"\t\t\t_gitctl_option \"${word}\"\n"
	"\t\t\tcontinue\n"
	"\t\tfi\n"
	"\t\tif [[ -z \"${noun}\" ]]; then\n"
	"\t\t\tnoun=\"${word}\"\n"
	"\t\t\t_gitctl_alias \"${noun}\"\n"
	"\t\telif [[ -z \"${verb}\" ]]; then\n"
	"\t\t\tverb=\"${word}\"\n"
	"\t\telse\n"
	"\t\t\tcontinue\n"
	"\t\tfi\n"
	"\t\t_gitctl_spec \"${noun}\" \"${verb}\"\n"
	"\tdone\n"
	"\n"
	"\t# What can stand here: a value, an option, or a noun or verb\n"
	"\toption=\"${want}\"\n"
	"\tif [[ -z \"${option}${only_words}\" && \"${cur}\" == --*=* ]]; then\n"
	"\t\toption=\"${cur%%=*}\"\n"
	"\t\t[[ \" ${valued} \" == *\" ${option} \"* ]] || return\n"
	"\t\tcur=\"${cur#*=}\"\n"
	"\t\t# readline replaces what is behind the '=', if that is a break\n"
	"\t\t[[ \"${COMP_WORDBREAKS}\" == *=* ]] || prefix=\"${option}=\"\n"
	"\tfi\n"
	"\tif [[ -n \"${option}\" ]]; then\n"
	"\t\t_gitctl_values \"${noun} ${verb} ${option}\"\n"
	"\t\tif [[ \"${values}\" == " FILES " ]]; then\n"
	"\t\t\tcompopt -o filenames 2>/dev/null\n"
	"\t\t\tmapfile -t COMPREPLY < <(compgen -P \"${prefix}\" -f -- \"${cur}\")\n"
	"\t\telse\n"
	"\t\t\tmapfile -t COMPREPLY < <(compgen -P \"${prefix}\" -W \"${values}\" -- \"${cur}\")\n"
	"\t\tfi\n"
	"\t\treturn\n"
	"\tfi\n"
	"\t[[ -n \"${verb}\" ]] && verbs=''\n"
	"\t[[ -n \"${only_words}\" ]] && switches='' valued=''\n"
	"\tmapfile -t COMPREPLY < <(compgen -W \"${verbs} ${switches} ${valued}\" -- \"${cur}\")\n"
	"}\n"
	"\n"
	"complete -F _gitctl gitctl\n";

/*
 * print_bash_completion:
 * @app: the #GctlApp
 *
 * Prints the script for bash.
 */
static void
print_bash_completion(GctlApp *app)
{
	g_autoptr(GString) nouns = NULL;
	g_autoptr(GString) specs = NULL;
	g_autoptr(GString) start = NULL;
	g_autofree gchar *aliases = NULL;
	const GctlCommand *command;

	capture.verbs = g_ptr_array_new();
	capture.switches = g_string_new(NULL);
	capture.valued = g_string_new(NULL);
	capture.values = g_string_new(NULL);

	/* each noun, and what goes in the place of a noun */
	nouns = g_string_new(NULL);
	specs = g_string_new(NULL);
	for (command = program_commands; command->name != NULL; command++) {
		g_string_append_printf(nouns, "%s%s",
			nouns->len > 0 ? " " : "", command->name);
		add_noun(app, command, specs);
	}
	aliases = add_aliases(gctl_app_get_config(app), nouns);
	add_values(NULL, NULL, program_globals);

	start = g_string_new(NULL);
	g_string_truncate(capture.switches, 0);
	g_string_truncate(capture.valued, 0);
	add_options(program_early, NULL);
	add_spec(start, "' '", nouns->str);

	g_print("# gitctl bash completion\n"
	        "# Add to ~/.bashrc: eval \"$(gitctl completion bash)\"\n"
	        "\n"
	        "# What can follow the noun $1 and the verb $2\n"
	        "_gitctl_spec() {\n"
	        "\tverbs='' switches='' valued=''\n"
	        "\tcase \"$1 $2\" in\n"
	        "%s%s"
	        "\tesac\n"
	        "}\n"
	        "\n", start->str, specs->str);
	g_print("# The values of an option; $1 is \"NOUN VERB OPTION\"\n"
	        "_gitctl_values() {\n"
	        "\tvalues=''\n"
	        "\tcase \"$1\" in\n"
	        "%s"
	        "\tesac\n"
	        "}\n"
	        "\n", capture.values->str);
	g_print("# The noun and the verb of an alias\n"
	        "_gitctl_alias() {\n"
	        "\tcase \"$1\" in\n"
	        "%s"
	        "\tesac\n"
	        "}\n"
	        "\n", aliases);
	g_print("%s", script_functions);

	g_ptr_array_unref(capture.verbs);
	g_string_free(capture.switches, TRUE);
	g_string_free(capture.valued, TRUE);
	g_string_free(capture.values, TRUE);
	memset(&capture, 0, sizeof capture);
}

static void
print_usage(void)
{
	g_printerr("Usage: gitctl completion <shell>\n\n");
	g_printerr("Supported shells:\n");
	g_printerr("  bash	Generate bash completion script\n");
	g_printerr("\nExample:\n");
	g_printerr("  eval \"$(gitctl completion bash)\"\n");
}

gint
gctl_cmd_completion(
	GctlApp  *app,
	gint	  argc,
	gchar   **argv
){
	g_autofree gchar *shown = NULL;

	if (argc < 1 ||
		g_strcmp0(argv[0], "--help") == 0 ||
		g_strcmp0(argv[0], "-h") == 0)
	{
		print_usage();
		return (argc < 1) ? 1 : 0;
	}

	if (g_ascii_strcasecmp(argv[0], "bash") == 0 &&
		program_commands != NULL)
	{
		print_bash_completion(app);
		return 0;
	}

	shown = gctl_arg_for_message(argv[0]);
	g_printerr("error: unsupported shell '%s'\n", shown);
	g_printerr("Supported: bash\n");
	return 1;
}
