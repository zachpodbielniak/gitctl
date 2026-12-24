/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-config.c - Configuration management command handler
 *
 * Implements the "config" command with verb dispatch for: list, get,
 * and set.
 *
 * Unlike other command handlers, config operates on the local gitctl
 * configuration file and does NOT go through the forge interface.
 *
 * Supported operations:
 * - "list" prints the settings of the table below
 * - "get" prints one of them
 * - "set" checks a value and writes it to the configuration file, with
 *   everything else in the file left as it is
 */

#define GCTL_COMPILATION

#include "commands/gitctl-cmd-common-private.h"
#include "commands/gitctl-cmd-config.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <yaml.h>
#include <yaml-glib.h>

/* ── Verb dispatch table ─────────────────────────────────────────────── */

static const GctlVerbEntry config_verbs[] = {
	{ "list", "Show the settings that get and set know", GCTL_VERB_LIST },
	{ "get",  "Get a configuration value",            GCTL_VERB_GET  },
	{ "set",  "Set a configuration value",            GCTL_VERB_EDIT },
};

static const gsize N_CONFIG_VERBS = G_N_ELEMENTS(config_verbs);

/* ── Usage printer ───────────────────────────────────────────────────── */

/**
 * print_usage:
 *
 * Prints the usage summary for the "config" command, listing all
 * available verbs and their descriptions.
 */
static void
print_usage(void)
{
	gctl_cmd_print_verb_table("config", config_verbs, N_CONFIG_VERBS);
}

/* ── Known configuration keys ────────────────────────────────────────── */

typedef enum {
	SETTING_OUTPUT,
	SETTING_REMOTE,
	SETTING_BRANCH,
	SETTING_FORGE
} SettingId;

/*
 * Setting:
 * @name: the name that "config list" prints
 * @yaml_key: the top-level key in the file, which is a name as well
 * @help: what it is
 */
typedef struct {
	SettingId    id;
	const gchar *name;
	const gchar *yaml_key;
	const gchar *help;
} Setting;

static const Setting settings[] = {
	{ SETTING_OUTPUT, "output.format", "output",
	  "Output format (table/json/yaml/csv)" },
	{ SETTING_REMOTE, "default.remote", "remote",
	  "Default git remote name" },
	{ SETTING_BRANCH, "default.branch", "default_branch",
	  "Default branch of a new repository" },
	{ SETTING_FORGE, "default.forge", "default_forge",
	  "Default forge type (github/gitlab/forgejo/gitea)" }
};

/*
 * find_setting:
 * @key: a key from the command line
 *
 * Returns: (nullable): the setting with one of its names, or %NULL
 *     after an error message
 */
static const Setting *
find_setting(const gchar *key)
{
	g_autofree gchar *shown = NULL;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(settings); i++) {
		if (g_strcmp0(key, settings[i].name) == 0 ||
		    g_strcmp0(key, settings[i].yaml_key) == 0)
			return &settings[i];
	}
	shown = gctl_arg_for_message(key);
	g_printerr("error: unknown configuration key '%s'\n\n", shown);
	return NULL;
}

/*
 * print_keys:
 *
 * Lists the keys on stderr, after an error.
 */
static void
print_keys(void)
{
	gsize i;

	g_printerr("Available keys (either name):\n");
	for (i = 0; i < G_N_ELEMENTS(settings); i++)
		g_printerr("  %-15s %-15s %s\n", settings[i].name,
		           settings[i].yaml_key, settings[i].help);
}

/*
 * config_format_name:
 * @fmt: a #GctlOutputFormat
 *
 * Returns: (transfer none): the format name
 */
static const gchar *
config_format_name(GctlOutputFormat fmt)
{
	switch (fmt)
	{
		case GCTL_OUTPUT_FORMAT_TABLE: return "table";
		case GCTL_OUTPUT_FORMAT_JSON:  return "json";
		case GCTL_OUTPUT_FORMAT_YAML:  return "yaml";
		case GCTL_OUTPUT_FORMAT_CSV:   return "csv";
		default:                       return "unknown";
	}
}

/*
 * quote_value:
 * @value: a string in UTF-8
 *
 * A plain word stays as it is.  Anything that YAML could read as
 * something else, such as "a: b", "x # y" or "yes", gets double quotes.
 *
 * Returns: (transfer full): @value as a YAML scalar on one line
 */
static gchar *
quote_value(const gchar *value)
{
	static const gchar * const words[] = {
		"true", "false", "yes", "no", "on", "off", "null", "y", "n",
		NULL
	};
	g_autofree gchar *lower = NULL;
	GString *out;
	const gchar *p;

	lower = g_ascii_strdown(value, -1);
	p = value;
	while (*p != '\0' &&
	       (g_ascii_isalnum(*p) || strchr("_-./", *p) != NULL))
		p++;
	if (*p == '\0' && g_ascii_isalpha(value[0]) &&
	    !g_strv_contains(words, lower))
		return g_strdup(value);

	out = g_string_new("\"");
	for (p = value; *p != '\0'; p = g_utf8_next_char(p)) {
		gunichar c;

		c = g_utf8_get_char(p);
		if (c == '"' || c == '\\')
			g_string_append_printf(out, "\\%c", (gchar)c);
		else if (g_unichar_isgraph(c) || c == ' ')
			g_string_append_unichar(out, c);
		else
			g_string_append_printf(out, "\\U%08X", (guint)c);
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

/*
 * setting_value:
 * @config: the #GctlConfig instance
 * @setting: which one
 *
 * Returns: (transfer full) (nullable): the value to show, or %NULL if it
 *     is not set
 */
static gchar *
setting_value(
	GctlConfig    *config,
	const Setting *setting
){
	const gchar *value = NULL;

	switch (setting->id) {
	case SETTING_OUTPUT:
		value = config_format_name(
			gctl_config_get_default_output_format(config));
		break;
	case SETTING_REMOTE:
		value = gctl_config_get_default_remote(config);
		break;
	case SETTING_BRANCH:
		value = gctl_config_get_default_branch(config);
		break;
	case SETTING_FORGE:
		value = gctl_forge_type_to_string(
			gctl_config_get_default_forge(config));
		break;
	}

	/* a remote's name, but git takes a URL as well */
	return gctl_arg_for_message(value);
}

/* whether -o is on the command line, see gctl_cmd_config_set_format_given() */
static gboolean format_given = FALSE;

void
gctl_cmd_config_set_format_given(void)
{
	format_given = TRUE;
}

/*
 * csv_field:
 * @value: a value
 *
 * Returns: (transfer full): @value as one field of a CSV row
 */
static gchar *
csv_field(const gchar *value)
{
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *doubled = NULL;

	if (strpbrk(value, ",\"\r\n") == NULL)
		return g_strdup(value);
	parts = g_strsplit(value, "\"", -1);
	doubled = g_strjoinv("\"\"", parts);
	return g_strconcat("\"", doubled, "\"", NULL);
}

/*
 * print_settings:
 * @app: the #GctlApp instance
 * @first: (array length=n_settings): the settings to print
 * @n_settings: how many
 * @name: (nullable): the name for the only one, or %NULL for the first
 *     name of each
 *
 * Prints "NAME = VALUE" lines to stdout.  With `-o json` or `-o yaml` on
 * the command line it is one object with a member for each setting, and
 * null for one that is not set; with `-o csv` a row for each.  The format
 * from the environment or a file is for resources: it does not change
 * what a script reads here.
 */
static void
print_settings(
	GctlApp       *app,
	const Setting *first,
	gsize          n_settings,
	const gchar   *name
){
	g_autoptr(GString) out = NULL;
	GctlOutputFormat format;
	gsize i;

	format = format_given ? gctl_app_get_output_format(app)
	                      : GCTL_OUTPUT_FORMAT_TABLE;
	out = g_string_new(format == GCTL_OUTPUT_FORMAT_CSV ? "KEY,VALUE\n" :
	                   format == GCTL_OUTPUT_FORMAT_JSON ? "{\n" : "");
	for (i = 0; i < n_settings; i++) {
		g_autofree gchar *value = NULL;
		g_autofree gchar *text = NULL;
		const gchar *key;

		key = name != NULL ? name : first[i].name;
		value = setting_value(gctl_app_get_config(app), &first[i]);
		switch (format) {
		case GCTL_OUTPUT_FORMAT_JSON:
			text = gctl_api_json_escape(value);
			g_string_append_printf(out,
				value != NULL ? "  \"%s\": \"%s\"%s\n"
				              : "  \"%s\": null%s%s\n",
				key, text, i + 1 < n_settings ? "," : "");
			break;
		case GCTL_OUTPUT_FORMAT_YAML:
			text = value != NULL ? quote_value(value)
			                     : g_strdup("null");
			g_string_append_printf(out, "%s: %s\n", key, text);
			break;
		case GCTL_OUTPUT_FORMAT_CSV:
			text = csv_field(value != NULL ? value : "");
			g_string_append_printf(out, "%s,%s\n", key, text);
			break;
		default:
			g_string_append_printf(out, "%s = %s\n", key,
				value != NULL ? value : "(unset)");
			break;
		}
	}
	if (format == GCTL_OUTPUT_FORMAT_JSON)
		g_string_append(out, "}\n");
	/* data is UTF-8 in every locale */
	gctl_output_set_data(format != GCTL_OUTPUT_FORMAT_TABLE);
	g_print("%s", out->str);
	gctl_output_set_data(FALSE);
}

/* ── config list ─────────────────────────────────────────────────────── */

/**
 * cmd_config_list:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl config list".  Prints every setting to stdout.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_config_list(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	GctlConfig *config;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "- list configuration values", NULL))
	{
		return 1;
	}

	config = gctl_app_get_config(app);

	if (config == NULL)
	{
		g_printerr("error: application not properly initialized\n");
		return 1;
	}

	print_settings(app, settings, G_N_ELEMENTS(settings), NULL);

	return 0;
}

/* ── config get ──────────────────────────────────────────────────────── */

/**
 * cmd_config_get:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl config get <key>".  Prints the value for a single
 * configuration key.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_config_get(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	GctlConfig *config;
	const Setting *setting;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<key> - get a configuration value", NULL))
	{
		return 1;
	}

	if (argc < 2)
	{
		g_printerr("error: configuration key required\n");
		g_printerr("Usage: gitctl config get <key>\n\n");
		print_keys();
		return 1;
	}

	config = gctl_app_get_config(app);

	if (config == NULL)
	{
		g_printerr("error: application not properly initialized\n");
		return 1;
	}

	setting = find_setting(argv[1]);
	if (setting == NULL)
	{
		print_keys();
		return 1;
	}

	print_settings(app, setting, 1, argv[1]);
	return 0;
}

/* ── config set ──────────────────────────────────────────────────────── */

/*
 * config_parse_output_format:
 * @value: the string value to parse
 *
 * Parses an output format string. Returns -1 if invalid.
 *
 * Returns: the format enum value, or -1
 */
static gint
config_parse_output_format(const gchar *value)
{
	if (g_ascii_strcasecmp(value, "table") == 0)
		return (gint)GCTL_OUTPUT_FORMAT_TABLE;
	if (g_ascii_strcasecmp(value, "json") == 0)
		return (gint)GCTL_OUTPUT_FORMAT_JSON;
	if (g_ascii_strcasecmp(value, "yaml") == 0)
		return (gint)GCTL_OUTPUT_FORMAT_YAML;
	if (g_ascii_strcasecmp(value, "csv") == 0)
		return (gint)GCTL_OUTPUT_FORMAT_CSV;
	return -1;
}

/*
 * canonical_value:
 * @setting: the setting to change
 * @value: its new value, from the command line
 *
 * Returns: (transfer none) (nullable): the value as the file is to have
 *     it, or %NULL after an error message
 */
static const gchar *
canonical_value(
	const Setting *setting,
	const gchar   *value
){
	g_autofree gchar *shown = NULL;
	GctlForgeType forge_type;
	gint format;

	/* a key without a value is one that is not there */
	if (value[strspn(value, " \t\r\n")] == '\0') {
		g_printerr("error: %s needs a value; to go back to the "
		           "default, remove '%s' from the configuration "
		           "file\n", setting->name, setting->yaml_key);
		return NULL;
	}
	if (!g_utf8_validate(value, -1, NULL)) {
		g_printerr("error: the value for %s is not valid UTF-8\n",
		           setting->name);
		return NULL;
	}

	shown = gctl_arg_for_message(value);
	switch (setting->id) {
	case SETTING_OUTPUT:
		format = config_parse_output_format(value);
		if (format >= 0)
			return config_format_name((GctlOutputFormat)format);
		g_printerr("error: invalid output format '%s'\n", shown);
		g_printerr("Valid values: table, json, yaml, csv\n");
		return NULL;
	case SETTING_FORGE:
		forge_type = gctl_forge_type_from_string(value);
		if (forge_type != GCTL_FORGE_TYPE_UNKNOWN)
			return gctl_forge_type_to_string(forge_type);
		g_printerr("error: unknown forge type '%s'\n", shown);
		g_printerr("Valid values: github, gitlab, forgejo, gitea\n");
		return NULL;
	default:
		return value;
	}
}

/*
 * insert_at:
 * @text: the text of the file
 * @start: the first character to replace, counted as libyaml does
 * @end: the character after the last one to replace
 * @with: what to put there
 *
 * Returns: (transfer full): the new text
 */
static gchar *
insert_at(
	const gchar *text,
	gsize        start,
	gsize        end,
	const gchar *with
){
	const gchar *from;
	const gchar *to;
	GString *out;

	from = g_utf8_offset_to_pointer(text, (glong)start);
	to = g_utf8_offset_to_pointer(from, (glong)(end - start));
	out = g_string_new_len(text, from - text);
	g_string_append(out, with);
	g_string_append(out, to);
	return g_string_free(out, FALSE);
}

/*
 * edit_text:
 * @text: the text of the file, valid UTF-8 without a byte order mark
 * @key: the top-level key to set
 * @quoted: its new value, as YAML
 *
 * libyaml tells where the value of @key stands, so that a key of the same
 * name in a nested block, a quoted text or a comment is not touched.  If
 * the key is not there, it goes to the end of the top-level mapping.
 * The result is not checked here; see check_edit().
 *
 * Returns: (transfer full) (nullable): the new text, or %NULL if @text
 *     cannot be parsed or its top level is no mapping
 */
static gchar *
edit_text(
	const gchar *text,
	const gchar *key,
	const gchar *quoted
){
	g_autofree gchar *line = NULL;
	yaml_parser_t parser;
	yaml_document_t document;
	yaml_node_t *root;
	yaml_node_t *value;
	yaml_node_pair_t *pair;
	gchar *edited;

	if (!yaml_parser_initialize(&parser))
		return NULL;
	yaml_parser_set_encoding(&parser, YAML_UTF8_ENCODING);
	yaml_parser_set_input_string(&parser, (const guchar *)text,
	                             strlen(text));
	if (!yaml_parser_load(&parser, &document)) {
		yaml_parser_delete(&parser);
		return NULL;
	}

	edited = NULL;
	value = NULL;
	root = yaml_document_get_root_node(&document);
	if (root == NULL) {
		/* only comments: a new file */
		edited = g_strdup_printf("%s%s%s: %s\n", text,
			*text == '\0' || g_str_has_suffix(text, "\n")
				? "" : "\n", key, quoted);
		goto done;
	}
	if (root->type != YAML_MAPPING_NODE)
		goto done;

	/* of a key that is there twice, the last one counts */
	for (pair = root->data.mapping.pairs.start;
	     pair < root->data.mapping.pairs.top; pair++) {
		yaml_node_t *name;

		name = yaml_document_get_node(&document, pair->key);
		if (name->type == YAML_SCALAR_NODE &&
		    g_strcmp0((const gchar *)name->data.scalar.value, key) == 0)
			value = yaml_document_get_node(&document, pair->value);
	}

	if (value != NULL) {
		gboolean missing;
		gboolean block;

		/* "key:" has a value of no length, right behind the colon */
		missing = value->start_mark.index == value->end_mark.index;
		/* "key: |" has one that ends with its last line */
		block = value->type == YAML_SCALAR_NODE &&
			(value->data.scalar.style == YAML_LITERAL_SCALAR_STYLE ||
			 value->data.scalar.style == YAML_FOLDED_SCALAR_STYLE);
		line = g_strconcat(missing ? " " : "", quoted,
			block ? "\n" : "", NULL);
		edited = insert_at(text, value->start_mark.index,
			value->end_mark.index, line);
	} else if (root->data.mapping.style == YAML_FLOW_MAPPING_STYLE) {
		/* right behind the '{' */
		line = g_strdup_printf("%s: %s%s", key, quoted,
			root->data.mapping.pairs.start <
			root->data.mapping.pairs.top ? ", " : "");
		edited = insert_at(text, root->start_mark.index + 1,
			root->start_mark.index + 1, line);
	} else {
		const gchar *end;

		/* before a "..." too, and as far in as the other keys */
		end = g_utf8_offset_to_pointer(text,
			(glong)root->end_mark.index);
		line = g_strdup_printf("%s%*s%s: %s\n",
			end > text && end[-1] != '\n' ? "\n" : "",
			(gint)root->start_mark.column, "", key, quoted);
		edited = insert_at(text, root->end_mark.index,
			root->end_mark.index, line);
	}

done:
	yaml_document_delete(&document);
	yaml_parser_delete(&parser);
	return edited;
}

/*
 * parse_mapping:
 * @text: the text of a configuration file
 *
 * Reads @text as gctl_config_load() does.
 *
 * Returns: (transfer full) (nullable): a parser whose root is a mapping
 *     or %NULL for no content; %NULL if @text is not such a file
 */
static YamlParser *
parse_mapping(const gchar *text)
{
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	YamlNode *root;

	/* yaml-glib reads the error it has set, so it needs a place */
	parser = yaml_parser_new_immutable();
	if (!yaml_parser_load_from_data(parser, text, -1, &error) ||
	    yaml_parser_get_n_documents(parser) > 1)
		return NULL;
	root = yaml_parser_get_root(parser);
	if (root != NULL && yaml_node_get_mapping(root) == NULL)
		return NULL;
	return (YamlParser *)g_steal_pointer(&parser);
}

/*
 * check_edit:
 * @before: the text of the file
 * @after: (nullable): the text it is to get
 * @key: the key that was set
 * @value: its new value
 *
 * Returns: %TRUE if @after has @value for @key and everything else as in
 *     @before
 */
static gboolean
check_edit(
	const gchar *before,
	const gchar *after,
	const gchar *key,
	const gchar *value
){
	g_autoptr(YamlParser) old_parser = NULL;
	g_autoptr(YamlParser) new_parser = NULL;
	YamlMapping *old_map;
	YamlMapping *new_map;
	YamlNode *root;
	guint n_others;
	guint i;

	if (after == NULL)
		return FALSE;
	old_parser = parse_mapping(before);
	new_parser = parse_mapping(after);
	if (old_parser == NULL || new_parser == NULL)
		return FALSE;

	root = yaml_parser_get_root(new_parser);
	new_map = root != NULL ? yaml_node_get_mapping(root) : NULL;
	if (new_map == NULL || !yaml_mapping_has_member(new_map, key) ||
	    g_strcmp0(yaml_mapping_get_string_member(new_map, key), value) != 0)
		return FALSE;

	root = yaml_parser_get_root(old_parser);
	old_map = root != NULL ? yaml_node_get_mapping(root) : NULL;
	n_others = 0;
	for (i = 0; old_map != NULL && i < yaml_mapping_get_size(old_map);
	     i++) {
		const gchar *name;

		name = yaml_mapping_get_key(old_map, i);
		if (g_strcmp0(name, key) == 0)
			continue;
		n_others++;
		if (!yaml_mapping_has_member(new_map, name) ||
		    !yaml_node_equal(yaml_mapping_get_value(old_map, i),
		                     yaml_mapping_get_member(new_map, name)))
			return FALSE;
	}
	return yaml_mapping_get_size(new_map) == n_others + 1;
}

/*
 * follow_links:
 * @path: a file name
 * @error: (nullable): return location for a #GError
 *
 * The file that is behind a symbolic link is the one to write; GNU Stow
 * and the like keep the real one elsewhere.  It need not be there.
 *
 * Returns: (transfer full) (nullable): a name that is not a symbolic
 *     link, or %NULL with @error set
 */
static gchar *
follow_links(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *current = NULL;
	guint i;

	current = g_strdup(path);
	for (i = 0; i < 40; i++) {
		g_autofree gchar *target = NULL;
		g_autofree gchar *dir = NULL;
		gchar *next;

		/* anything but a link is an error here */
		target = g_file_read_link(current, NULL);
		if (target == NULL)
			return (gchar *)g_steal_pointer(&current);
		dir = g_path_get_dirname(current);
		next = g_path_is_absolute(target)
			? g_strdup(target)
			: g_build_filename(dir, target, NULL);
		g_free(current);
		current = next;
	}
	g_set_error_literal(error, G_FILE_ERROR, G_FILE_ERROR_LOOP,
	                    "too many symbolic links");
	return NULL;
}

/*
 * write_file:
 * @path: the file, not a symbolic link
 * @text: its new text
 * @mode: its mode, or -1 if it is a new file
 * @error: (nullable): return location for a #GError
 *
 * Replaces @path in one step: a reader sees the old text or the new one,
 * also after a crash.
 *
 * Returns: %TRUE on success
 */
static gboolean
write_file(
	const gchar  *path,
	const gchar  *text,
	gint          mode,
	GError      **error
){
	g_autofree gchar *temp = NULL;
	gsize left;
	gint fd;
	gint saved;

	if (mode < 0)
		return g_file_set_contents(path, text, -1, error);

	/* beside it, so that rename() can do it */
	temp = g_strconcat(path, ".XXXXXX", NULL);
	fd = g_mkstemp_full(temp, O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0) {
		saved = errno;
		g_set_error_literal(error, G_FILE_ERROR,
			g_file_error_from_errno(saved), g_strerror(saved));
		return FALSE;
	}

	for (left = strlen(text); left > 0; ) {
		gssize n;

		n = write(fd, text, left);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			break;
		text += n;
		left -= (gsize)n;
	}

	/* the umask has no part in it, unlike with open() */
	if (left > 0 || fchmod(fd, (mode_t)mode) != 0 || fsync(fd) != 0) {
		saved = errno;
		close(fd);
	} else if (close(fd) != 0 || g_rename(temp, path) != 0)
		saved = errno;
	else
		return TRUE;

	g_unlink(temp);
	g_set_error_literal(error, G_FILE_ERROR,
		g_file_error_from_errno(saved), g_strerror(saved));
	return FALSE;
}

/*
 * cmd_config_set:
 * @app: the #GctlApp instance
 * @argc: remaining argument count after verb
 * @argv: remaining argument vector after verb
 *
 * Handles "gitctl config set <key> <value>".  The value is checked and
 * put in the configuration file that was loaded last.  The file is left
 * alone if the edit would change anything else in it, and with
 * --dry-run.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
cmd_config_set(
	GctlApp  *app,
	gint      argc,
	gchar   **argv
){
	GctlConfig *config;
	const Setting *setting;
	const gchar *config_path;
	const gchar *value;
	g_autofree gchar *default_path = NULL;
	g_autofree gchar *real_path = NULL;
	g_autofree gchar *shown_path = NULL;
	g_autofree gchar *shown_value = NULL;
	g_autofree gchar *config_dir = NULL;
	g_autofree gchar *contents = NULL;
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *new_contents = NULL;
	g_autoptr(GError) error = NULL;
	GStatBuf info;
	gsize length;
	gint mode;
	gint lock_fd;
	gint i;

	if (!gctl_cmd_parse_verb_options(&argc, &argv,
	        "<key> <value> - set a configuration value", NULL))
	{
		return 1;
	}

	/* GOption leaves a "--" in front of a word such as "-x" */
	for (i = 1; i < argc; i++)
	{
		if (g_strcmp0(argv[i], "--") == 0)
		{
			for (argc--; i < argc; i++)
				argv[i] = argv[i + 1];
			break;
		}
	}

	if (argc > 3)
	{
		g_printerr("error: only one value is set; put quotes around "
		           "one with a space\n");
		return 1;
	}
	if (argc < 3)
	{
		g_printerr("error: key and value required\n");
		g_printerr("Usage: gitctl config set <key> <value>\n\n");
		print_keys();
		return 1;
	}

	config = gctl_app_get_config(app);
	if (config == NULL)
	{
		g_printerr("error: application not properly initialized\n");
		return 1;
	}

	setting = find_setting(argv[1]);
	if (setting == NULL)
	{
		print_keys();
		return 1;
	}
	value = canonical_value(setting, argv[2]);
	if (value == NULL)
		return 1;

	/*
	 * Determine the config file path.  Use the path that was loaded
	 * during initialisation; fall back to the XDG default location
	 * if no file was loaded (e.g. fresh install).
	 */
	config_path = gctl_config_get_config_path(config);
	if (config_path == NULL)
	{
		default_path = g_build_filename(
			g_get_user_config_dir(), "gitctl", "config.yaml", NULL);
		config_path = default_path;
	}
	shown_path = gctl_arg_for_message(config_path);

	real_path = follow_links(config_path, &error);
	if (real_path == NULL)
	{
		g_printerr("error: could not write '%s': %s\n",
		           shown_path, error->message);
		return 1;
	}

	/*
	 * Another gitctl may be setting something else: what it writes
	 * between the read and the write here would be lost.  The file is
	 * replaced, so the lock is on the directory, which has to be there
	 * for that.  It ends with gitctl.
	 */
	config_dir = g_path_get_dirname(real_path);
	if (!gctl_app_get_dry_run(app) &&
	    g_mkdir_with_parents(config_dir, 0755) != 0)
	{
		g_printerr("error: could not create config directory '%s'\n",
		           config_dir);
		return 1;
	}
	lock_fd = open(config_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (lock_fd >= 0)
		flock(lock_fd, LOCK_EX);

	/* Read it, and refuse what cannot be replaced, such as a pipe */
	mode = -1;
	if (g_stat(config_path, &info) == 0)
	{
		if (!S_ISREG(info.st_mode))
		{
			g_printerr("error: '%s' is not a regular file, so it "
			           "cannot be changed\n", shown_path);
			return 1;
		}
		mode = (gint)(info.st_mode & 07777);
		if (!g_file_get_contents(config_path, &contents, &length,
		                         &error))
		{
			g_printerr("error: could not read '%s': %s\n",
			           shown_path, error->message);
			return 1;
		}
		if (!g_utf8_validate(contents, (gssize)length, NULL))
		{
			g_printerr("error: '%s' is not in UTF-8, so it is not "
			           "changed\n", shown_path);
			return 1;
		}
	}
	else
	{
		contents = g_strdup("# gitctl configuration\n");
	}

	/* Make the new text, and see that nothing else comes out changed */
	quoted = quote_value(value);
	new_contents = edit_text(contents, setting->yaml_key, quoted);
	if (!check_edit(contents, new_contents, setting->yaml_key, value))
	{
		g_printerr("error: could not set '%s' in '%s' without a change "
		           "to something else, so the file is left as it is; "
		           "edit it by hand\n", setting->yaml_key, shown_path);
		return 1;
	}

	shown_value = gctl_arg_for_message(value);
	if (gctl_app_get_dry_run(app))
	{
		g_print("[dry-run] would set '%s: %s' in '%s'\n",
		        setting->yaml_key, shown_value, shown_path);
		return 0;
	}

	if (!write_file(real_path, new_contents, mode, &error))
	{
		g_printerr("error: could not write '%s': %s\n",
		           shown_path, error->message);
		return 1;
	}

	g_print("%s = %s\n", argv[1], shown_value);
	return 0;
}

/* ── Main entry point ────────────────────────────────────────────────── */

/**
 * gctl_cmd_config:
 * @app: the #GctlApp instance
 * @argc: argument count (verb + verb-specific args)
 * @argv: (array length=argc): argument vector, where argv[0] is the verb
 *
 * Main entry point for the "config" command.  Extracts the verb from
 * argv[0], looks it up in the dispatch table, and delegates to the
 * appropriate verb handler.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_config(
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
	entry = gctl_cmd_find_verb(config_verbs, N_CONFIG_VERBS, verb_name);

	if (entry == NULL)
	{
		gctl_cmd_print_unknown_verb("config", verb_name);
		print_usage();
		return 1;
	}

	/*
	 * Config uses GCTL_VERB_EDIT for "set" since there's no
	 * dedicated SET verb in the enum.  We dispatch based on the
	 * verb entry name rather than the enum value for clarity.
	 */
	if (g_strcmp0(entry->name, "list") == 0)
		return cmd_config_list(app, argc, argv);
	else if (g_strcmp0(entry->name, "get") == 0)
		return cmd_config_get(app, argc, argv);
	else if (g_strcmp0(entry->name, "set") == 0)
		return cmd_config_set(app, argc, argv);

	g_printerr("error: verb '%s' not implemented for config\n", verb_name);
	return 1;
}
