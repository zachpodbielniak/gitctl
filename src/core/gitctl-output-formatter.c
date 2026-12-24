/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-output-formatter.c - Multi-format resource output rendering */

#define GCTL_COMPILATION
#include "gitctl.h"
#include "core/gitctl-output-private.h"

#include <json-glib/json-glib.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <sys/ioctl.h>

/* ── Private structure ────────────────────────────────────────────── */

struct _GctlOutputFormatter
{
	GObject parent_instance;

	GctlOutputFormat  format;
	gboolean          colorize;
};

G_DEFINE_TYPE(GctlOutputFormatter, gctl_output_formatter, G_TYPE_OBJECT)

/* ── GObject vfuncs ───────────────────────────────────────────────── */

static void
gctl_output_formatter_class_init(GctlOutputFormatterClass *klass)
{
	/* No special finalize needed — no heap fields beyond GObject */
	(void)klass;
}

static void
gctl_output_formatter_init(GctlOutputFormatter *self)
{
	self->format   = GCTL_OUTPUT_FORMAT_TABLE;
	self->colorize = isatty(STDOUT_FILENO) ? TRUE : FALSE;
}

/* ── ANSI color helpers ───────────────────────────────────────────── */

#define ANSI_RESET  "\033[0m"
#define ANSI_BOLD   "\033[1m"
#define ANSI_GREEN  "\033[32m"
#define ANSI_RED    "\033[31m"
#define ANSI_YELLOW "\033[33m"
#define ANSI_CYAN   "\033[36m"

/*
 * state_color:
 * @state: the resource state string (e.g. "open", "closed", "merged")
 * @colorize: whether color output is enabled
 *
 * Returns an ANSI color prefix appropriate for the given state.
 */
static const gchar *
state_color(
	const gchar *state,
	gboolean     colorize
){
	if (!colorize || state == NULL)
		return "";

	if (g_ascii_strcasecmp(state, "open") == 0)
		return ANSI_GREEN;
	if (g_ascii_strcasecmp(state, "closed") == 0)
		return ANSI_RED;
	if (g_ascii_strcasecmp(state, "merged") == 0)
		return ANSI_YELLOW;

	return "";
}

/* ── CSV quoting helper ───────────────────────────────────────────── */

/*
 * A field with a comma, a double quote or a line break (LF or CR) is
 * wrapped in double quotes, and double quotes in it are doubled.
 */
gchar *
gctl_csv_quote(const gchar *value)
{
	GString *buf;

	if (value == NULL)
		return g_strdup("");

	if (strpbrk(value, ",\"\n\r") == NULL)
		return g_strdup(value);

	buf = g_string_new("\"");
	while (*value != '\0') {
		if (*value == '"')
			g_string_append_c(buf, '"');
		g_string_append_c(buf, *value);
		value++;
	}
	g_string_append_c(buf, '"');

	return g_string_free(buf, FALSE);
}

/* ── Table formatting ─────────────────────────────────────────────── */

/*
 * get_columns_for_kind:
 * @kind: the resource kind
 * @n_cols: (out): number of columns returned
 *
 * Returns a static array of column header strings appropriate for
 * the given resource kind.
 */
static const gchar **
get_columns_for_kind(
	GctlResourceKind  kind,
	guint            *n_cols
){
	static const gchar *pr_cols[]           = { "#", "TITLE", "STATE", "AUTHOR", NULL };
	static const gchar *issue_cols[]       = { "#", "TITLE", "STATE", "AUTHOR", NULL };
	static const gchar *repo_cols[]        = { "NAME", "DESCRIPTION", "VISIBILITY", NULL };
	static const gchar *release_cols[]     = { "TAG", "TITLE", "DATE", NULL };
	static const gchar *mirror_cols[]      = { "ID", "URL", "DIRECTION", "INTERVAL", "BRANCHES", NULL };
	static const gchar *ci_cols[]          = { "ID", "TITLE", "STATUS", "BRANCH", NULL };
	static const gchar *commit_cols[]      = { "SHA", "MESSAGE", "AUTHOR", "DATE", NULL };
	static const gchar *label_cols[]       = { "NAME", "COLOR", "DESCRIPTION", NULL };
	static const gchar *notification_cols[] = { "ID", "TYPE", "TITLE", "REPO", NULL };
	static const gchar *key_cols[]         = { "ID", "TITLE", "FINGERPRINT", NULL };
	static const gchar *webhook_cols[]     = { "ID", "URL", "EVENTS", "ACTIVE", NULL };

	switch (kind) {
	case GCTL_RESOURCE_KIND_PR:
		*n_cols = 4;
		return pr_cols;
	case GCTL_RESOURCE_KIND_ISSUE:
		*n_cols = 4;
		return issue_cols;
	case GCTL_RESOURCE_KIND_REPO:
		*n_cols = 3;
		return repo_cols;
	case GCTL_RESOURCE_KIND_RELEASE:
		*n_cols = 3;
		return release_cols;
	case GCTL_RESOURCE_KIND_MIRROR:
		*n_cols = 5;
		return mirror_cols;
	case GCTL_RESOURCE_KIND_CI:
		*n_cols = 4;
		return ci_cols;
	case GCTL_RESOURCE_KIND_COMMIT:
		*n_cols = 4;
		return commit_cols;
	case GCTL_RESOURCE_KIND_LABEL:
		*n_cols = 3;
		return label_cols;
	case GCTL_RESOURCE_KIND_NOTIFICATION:
		*n_cols = 4;
		return notification_cols;
	case GCTL_RESOURCE_KIND_KEY:
		*n_cols = 3;
		return key_cols;
	case GCTL_RESOURCE_KIND_WEBHOOK:
		*n_cols = 4;
		return webhook_cols;
	default:
		*n_cols = 4;
		return pr_cols;
	}
}

/*
 * get_resource_field:
 * @resource: a #GctlResource
 * @kind: the resource kind
 * @col: the column index
 *
 * Extracts the field value for a given column of a resource.  The
 * returned string is owned by the resource and must not be freed.
 *
 * Returns: (transfer none): the field value string, or ""
 */
static const gchar *
get_resource_field(
	GctlResource     *resource,
	GctlResourceKind  kind,
	guint             col
){
	switch (kind) {
	case GCTL_RESOURCE_KIND_PR:
	case GCTL_RESOURCE_KIND_ISSUE:
		switch (col) {
		case 0: {
			/*
			 * Convert the numeric identifier to a string.  We use a
			 * thread-local static buffer so the returned pointer stays
			 * valid until the next call from the same thread.
			 */
			static _Thread_local gchar num_buf[32];

			g_snprintf(num_buf, sizeof(num_buf), "#%" G_GINT64_FORMAT,
			           gctl_resource_get_number(resource));
			return num_buf;
		}
		case 1: return gctl_resource_get_title(resource);
		case 2: return gctl_resource_get_state(resource);
		case 3: return gctl_resource_get_author(resource);
		}
		break;
	case GCTL_RESOURCE_KIND_REPO:
		switch (col) {
		case 0: return gctl_resource_get_title(resource);
		case 1: {
			const gchar *desc;

			desc = gctl_resource_get_description(resource);
			return desc ? desc : "";
		}
		case 2: {
			const gchar *vis;

			/* Visibility is stored in state by the parsers */
			vis = gctl_resource_get_state(resource);
			return vis ? vis : "";
		}
		}
		break;
	case GCTL_RESOURCE_KIND_RELEASE:
		switch (col) {
		case 0: {
			const gchar *tag;

			tag = gctl_resource_get_extra(resource, "tag");
			return tag ? tag : "";
		}
		case 1: return gctl_resource_get_title(resource);
		case 2: return gctl_resource_get_created_at(resource);
		}
		break;
	case GCTL_RESOURCE_KIND_MIRROR:
		switch (col) {
		case 0: {
			const gchar *id;

			id = gctl_resource_get_extra(resource, "mirror_id");
			return id ? id : "";
		}
		case 1: return gctl_resource_get_url(resource);
		case 2: {
			const gchar *dir;

			dir = gctl_resource_get_extra(resource, "direction");
			return dir ? dir : "push";
		}
		case 3: {
			const gchar *interval;

			interval = gctl_resource_get_extra(resource, "interval");
			return interval ? interval : "";
		}
		case 4: {
			const gchar *branches;

			/*
			 * Parsers report "(all)" for an unset filter, so an
			 * empty cell here means the forge told us nothing.
			 */
			branches = gctl_resource_get_extra(resource,
			                                   "branch_filter");
			return branches ? branches : "";
		}
		}
		break;

	case GCTL_RESOURCE_KIND_CI:
		switch (col) {
		case 0: {
			/* CI run ID from extra table or resource number */
			const gchar *id;

			id = gctl_resource_get_extra(resource, "run_id");
			if (id != NULL)
				return id;

			/* Fall back to resource number */
			if (gctl_resource_get_number(resource) >= 0) {
				static _Thread_local gchar ci_buf[32];

				g_snprintf(ci_buf, sizeof(ci_buf), "%" G_GINT64_FORMAT,
				           gctl_resource_get_number(resource));
				return ci_buf;
			}
			return "";
		}
		case 1: return gctl_resource_get_title(resource);
		case 2: {
			/* Status or conclusion from extra, or state */
			const gchar *status;

			status = gctl_resource_get_extra(resource, "status");
			if (status != NULL)
				return status;
			return gctl_resource_get_state(resource)
				? gctl_resource_get_state(resource) : "";
		}
		case 3: {
			const gchar *branch;

			branch = gctl_resource_get_extra(resource, "branch");
			return branch ? branch : "";
		}
		}
		break;

	case GCTL_RESOURCE_KIND_COMMIT:
		switch (col) {
		case 0: {
			const gchar *sha;

			sha = gctl_resource_get_extra(resource, "sha");
			return sha ? sha : "";
		}
		case 1: return gctl_resource_get_title(resource);
		case 2: return gctl_resource_get_author(resource)
			? gctl_resource_get_author(resource) : "";
		case 3: return gctl_resource_get_created_at(resource)
			? gctl_resource_get_created_at(resource) : "";
		}
		break;

	case GCTL_RESOURCE_KIND_LABEL:
		switch (col) {
		case 0: return gctl_resource_get_title(resource);
		case 1: {
			const gchar *color;

			color = gctl_resource_get_extra(resource, "color");
			return color ? color : "";
		}
		case 2: {
			const gchar *desc;

			desc = gctl_resource_get_description(resource);
			return desc ? desc : "";
		}
		}
		break;

	case GCTL_RESOURCE_KIND_NOTIFICATION:
		switch (col) {
		case 0: {
			const gchar *id;

			id = gctl_resource_get_extra(resource, "notification_id");
			if (id != NULL)
				return id;

			if (gctl_resource_get_number(resource) >= 0) {
				static _Thread_local gchar notif_buf[32];

				g_snprintf(notif_buf, sizeof(notif_buf), "%" G_GINT64_FORMAT,
				           gctl_resource_get_number(resource));
				return notif_buf;
			}
			return "";
		}
		case 1: {
			const gchar *type;

			type = gctl_resource_get_extra(resource, "subject_type");
			return type ? type : "";
		}
		case 2: return gctl_resource_get_title(resource);
		case 3: {
			const gchar *repo;

			repo = gctl_resource_get_extra(resource, "repo");
			return repo ? repo : "";
		}
		}
		break;

	case GCTL_RESOURCE_KIND_KEY:
		switch (col) {
		case 0: {
			const gchar *id;

			id = gctl_resource_get_extra(resource, "key_id");
			if (id != NULL)
				return id;

			if (gctl_resource_get_number(resource) >= 0) {
				static _Thread_local gchar key_buf[32];

				g_snprintf(key_buf, sizeof(key_buf), "%" G_GINT64_FORMAT,
				           gctl_resource_get_number(resource));
				return key_buf;
			}
			return "";
		}
		case 1: return gctl_resource_get_title(resource);
		case 2: {
			const gchar *fp;

			fp = gctl_resource_get_extra(resource, "fingerprint");
			return fp ? fp : "";
		}
		}
		break;

	case GCTL_RESOURCE_KIND_WEBHOOK:
		switch (col) {
		case 0: {
			const gchar *id;

			id = gctl_resource_get_extra(resource, "webhook_id");
			if (id != NULL)
				return id;

			if (gctl_resource_get_number(resource) >= 0) {
				static _Thread_local gchar hook_buf[32];

				g_snprintf(hook_buf, sizeof(hook_buf), "%" G_GINT64_FORMAT,
				           gctl_resource_get_number(resource));
				return hook_buf;
			}
			return "";
		}
		case 1: return gctl_resource_get_url(resource);
		case 2: {
			const gchar *events;

			events = gctl_resource_get_extra(resource, "events");
			return events ? events : "";
		}
		case 3: {
			const gchar *active;

			active = gctl_resource_get_extra(resource, "active");
			return active ? active : "";
		}
		}
		break;
	}

	return "";
}

/*
 * get_terminal_width:
 *
 * Returns the terminal width in columns, 80 if the terminal does not tell
 * it, or 0 if stdout is no terminal: a program that reads a table, such as
 * grep, needs all of it.
 */
static guint
get_terminal_width(void)
{
	struct winsize ws;

	if (!isatty(STDOUT_FILENO))
		return 0;
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
		return (guint)ws.ws_col;

	return 80;
}

/*
 * char_width:
 * @c: a character
 *
 * Returns: the number of terminal columns that @c takes
 */
static guint
char_width(gunichar c)
{
	if (g_unichar_iszerowidth(c))
		return 0;
	return g_unichar_iswide(c) ? 2 : 1;
}

/*
 * text_width:
 * @text: a text in UTF-8 without control characters
 *
 * Returns: the number of terminal columns that @text takes
 */
static guint
text_width(const gchar *text)
{
	guint width;

	width = 0;
	for (; *text != '\0'; text = g_utf8_next_char(text))
		width += char_width(g_utf8_get_char(text));
	return width;
}

/* A column is not cut to less than this */
#define MIN_CUT_WIDTH (10)

/*
 * column_is_id:
 * @header: the header of a column
 *
 * Returns: %TRUE if the column has what names the resource in a command
 */
static gboolean
column_is_id(const gchar *header)
{
	return strcmp(header, "#") == 0 || strcmp(header, "ID") == 0;
}

/*
 * append_cell:
 * @buf: the row
 * @text: the text of the cell
 * @width: the width of the column
 * @pad: whether to add spaces up to @width
 *
 * Appends @text.  A longer text is cut between
 * two characters and ends with an ellipsis.  Accents and other marks stay
 * with the character before them.
 */
static void
append_cell(
	GString     *buf,
	const gchar *text,
	guint        width,
	gboolean     pad
){
	guint used;

	used = text_width(text);
	if (used <= width) {
		g_string_append(buf, text);
	} else {
		const gchar *p;

		used = 0;
		for (p = text; *p != '\0'; p = g_utf8_next_char(p)) {
			guint w;

			w = char_width(g_utf8_get_char(p));
			if (used + w > width - 1)
				break;
			used += w;
		}
		g_string_append_len(buf, text, (gssize)(p - text));
		g_string_append(buf, "\xe2\x80\xa6");
		used++;
	}

	for (; pad && used < width; used++)
		g_string_append_c(buf, ' ');
}

/*
 * fit_columns:
 * @widths: (array length=n_cols): the widths of the columns, changed
 * @headers: (array length=n_cols): their headers
 * @n_cols: the number of columns
 * @available: the width for all of them, without the space between
 *
 * Makes the widest column narrower, and the next one too once both are as
 * wide, until they fit.  A number or an id is of no use without its end,
 * so its column stays; the others keep the width of their header and ten
 * characters.  Where that is not enough the table is too wide.
 */
static void
fit_columns(
	guint        *widths,
	const gchar **headers,
	guint         n_cols,
	guint         available
){
	guint total;
	guint j;

	/* no column needs more, and the loop below goes by one */
	total = 0;
	for (j = 0; j < n_cols; j++) {
		if (!column_is_id(headers[j]))
			widths[j] = MIN(widths[j], MAX(available,
				MAX((guint)strlen(headers[j]), MIN_CUT_WIDTH)));
		total += widths[j];
	}

	for (; total > available; total--) {
		guint widest;

		widest = n_cols;
		for (j = 0; j < n_cols; j++) {
			if (!column_is_id(headers[j]) &&
			    widths[j] > MIN_CUT_WIDTH &&
			    widths[j] > strlen(headers[j]) &&
			    (widest == n_cols || widths[j] > widths[widest]))
				widest = j;
		}
		if (widest == n_cols)
			break;
		widths[widest]--;
	}
}

/*
 * format_as_table:
 * @self: the formatter
 * @resources: array of #GctlResource pointers
 *
 * Renders the resources as a padded, column-aligned table.  The cells go
 * through gctl_text_for_terminal(), so none of them can move the cursor
 * or start a line.
 *
 * Returns: (transfer full): the table string
 */
static gchar *
format_as_table(
	GctlOutputFormatter  *self,
	GPtrArray            *resources
){
	GString *buf;
	g_autoptr(GPtrArray) cells = NULL;
	const gchar **headers;
	guint n_cols;
	guint *widths;
	guint i;
	guint j;
	GctlResourceKind kind;
	guint term_width;
	guint spacing;

	if (resources->len == 0)
		return g_strdup("(no results)\n");

	/* Determine columns from the first resource's kind */
	kind    = gctl_resource_get_kind((GctlResource *)g_ptr_array_index(resources, 0));
	headers = get_columns_for_kind(kind, &n_cols);

	/* Calculate natural column widths from data */
	widths = g_new0(guint, n_cols);
	for (j = 0; j < n_cols; j++)
		widths[j] = (guint)strlen(headers[j]);

	cells = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < resources->len; i++) {
		GctlResource *res;

		res = (GctlResource *)g_ptr_array_index(resources, i);
		for (j = 0; j < n_cols; j++) {
			gchar *cell;

			cell = gctl_text_for_terminal(
				get_resource_field(res, kind, j), FALSE);
			g_ptr_array_add(cells, cell);
			widths[j] = MAX(widths[j], text_width(cell));
		}
	}

	/* Fit the columns to a terminal; a file or a pipe has no width */
	term_width = get_terminal_width();
	spacing = 2 * (n_cols - 1);
	if (term_width > 0)
		fit_columns(widths, headers, n_cols,
			term_width > spacing ? term_width - spacing : 0);

	buf = g_string_new(NULL);

	/* Header line */
	for (j = 0; j < n_cols; j++) {
		if (j > 0)
			g_string_append(buf, "  ");
		if (self->colorize)
			g_string_append(buf, ANSI_BOLD);
		if (j == n_cols - 1)
			g_string_append(buf, headers[j]);
		else
			g_string_append_printf(buf, "%-*s", (gint)widths[j], headers[j]);
		if (self->colorize)
			g_string_append(buf, ANSI_RESET);
	}
	g_string_append_c(buf, '\n');

	/* Data rows */
	for (i = 0; i < resources->len; i++) {
		for (j = 0; j < n_cols; j++) {
			const gchar *cell;
			const gchar *color;

			cell = (const gchar *)g_ptr_array_index(
				cells, i * n_cols + j);

			/* The state of a PR or an issue has a color */
			color = "";
			if (j == 2 &&
			    (kind == GCTL_RESOURCE_KIND_PR ||
			     kind == GCTL_RESOURCE_KIND_ISSUE))
				color = state_color(cell, self->colorize);

			if (j > 0)
				g_string_append(buf, "  ");
			g_string_append(buf, color);
			/* no spaces at the end of a line */
			append_cell(buf, cell, widths[j], j < n_cols - 1);
			if (*color != '\0')
				g_string_append(buf, ANSI_RESET);
		}
		g_string_append_c(buf, '\n');
	}

	g_free(widths);

	return g_string_free(buf, FALSE);
}

/* ── YAML scalars ─────────────────────────────────────────────────── */

/*
 * yaml_needs_escape:
 * @c: a character
 *
 * Returns: %TRUE for a character that a YAML text cannot have, or that a
 *     reader takes for a line break or a byte order mark.  Only a
 *     double-quoted scalar can name it.
 */
static gboolean
yaml_needs_escape(gunichar c)
{
	return c < 0x20 || (c >= 0x7f && c < 0xa0) ||
	       c == 0x2028 || c == 0x2029 || c == 0xfeff ||
	       c == 0xfffe || c == 0xffff;
}

/*
 * yaml_is_other_type:
 * @value: a string that is not empty
 *
 * A reader takes some plain scalars for a null, a boolean, a number, a
 * date or a merge key.  Which ones depends on the version of YAML: "no"
 * and "1:30" are a boolean and a number only in 1.1.  This is what any of
 * them does, and some strings more that look like a number.
 *
 * Returns: %TRUE if @value has to be quoted to stay a string
 */
static gboolean
yaml_is_other_type(const gchar *value)
{
	static const gchar *words[] = {
		"~", "null", "true", "false", "yes", "no", "on", "off",
		"y", "n", "=", "<<", ".inf", "+.inf", "-.inf", ".nan", NULL
	};
	guint i;

	for (i = 0; words[i] != NULL; i++) {
		if (g_ascii_strcasecmp(value, words[i]) == 0)
			return TRUE;
	}

	/* 12, 0x1f, 0o17, 1_000, 1e5, 1:30, 2026-01-31T10:00:00.5Z */
	if (strchr("0123456789+-.", value[0]) == NULL)
		return FALSE;
	return strspn(value, "0123456789abcdefABCDEFxXoOtTzZ_+-.: ") ==
	       strlen(value);
}

/*
 * Plain where that is safe, else in single quotes (a quote in it is
 * doubled).  Only a value with a character that needs an escape is
 * written in double quotes.
 */
gchar *
gctl_yaml_scalar(const gchar *value)
{
	static const gchar *indicators = "-?:,[]{}#&*!|>'\"%@`";
	g_autofree gchar *valid = NULL;
	GString *buf;
	const gchar *p;
	gsize len;
	gboolean needs_escape;
	gboolean needs_quote;

	if (value == NULL || *value == '\0')
		return g_strdup("''");

	/* YAML has no way to write a byte that is not UTF-8 */
	valid = g_utf8_make_valid(value, -1);

	needs_escape = FALSE;
	for (p = valid; *p != '\0' && !needs_escape; p = g_utf8_next_char(p))
		needs_escape = yaml_needs_escape(g_utf8_get_char(p));

	if (needs_escape) {
		buf = g_string_new("\"");

		for (p = valid; *p != '\0'; p = g_utf8_next_char(p)) {
			gunichar c;

			c = g_utf8_get_char(p);
			if (c == '\\' || c == '"')
				g_string_append_printf(buf, "\\%c", (gchar)c);
			else if (c == '\n')
				g_string_append(buf, "\\n");
			else if (c == '\r')
				g_string_append(buf, "\\r");
			else if (c == '\t')
				g_string_append(buf, "\\t");
			else if (yaml_needs_escape(c))
				g_string_append_printf(buf, "\\u%04X",
				                       (guint)c);
			else
				g_string_append_unichar(buf, c);
		}

		g_string_append_c(buf, '"');
		return g_string_free(buf, FALSE);
	}

	/*
	 * A plain scalar breaks on a leading indicator character, on
	 * surrounding spaces, on a comment marker, and on any ": " or
	 * trailing ":" that would read as a mapping.
	 */
	len = strlen(valid);
	needs_quote =
		strchr(indicators, valid[0]) != NULL ||
		valid[0] == ' ' ||
		valid[len - 1] == ' ' ||
		valid[len - 1] == ':' ||
		strstr(valid, ": ") != NULL ||
		strstr(valid, " #") != NULL ||
		yaml_is_other_type(valid);

	if (!needs_quote)
		return g_steal_pointer(&valid);

	buf = g_string_new("'");

	for (p = valid; *p != '\0'; p++) {
		if (*p == '\'')
			g_string_append_c(buf, '\'');
		g_string_append_c(buf, *p);
	}

	g_string_append_c(buf, '\'');

	return g_string_free(buf, FALSE);
}

/*
 * append_yaml_field:
 * @buf: the document
 * @indent: spaces before the key
 * @key: the key
 * @value: (nullable): the value; %NULL leaves the field out
 */
static void
append_yaml_field(
	GString     *buf,
	const gchar *indent,
	const gchar *key,
	const gchar *value
){
	g_autofree gchar *shown_key = NULL;
	g_autofree gchar *shown_value = NULL;

	if (value == NULL)
		return;

	shown_key = gctl_yaml_scalar(key);
	shown_value = gctl_yaml_scalar(value);
	g_string_append_printf(buf, "%s%s: %s\n",
	                       indent, shown_key, shown_value);
}

/* ── JSON formatting ──────────────────────────────────────────────── */

/*
 * sorted_extra_keys:
 * @resource: the resource to inspect
 *
 * Returns the resource's extra-field keys in a stable (sorted) order so
 * that JSON and YAML output does not shuffle between runs, since the
 * extras live in a hash table.
 *
 * Returns: (transfer container) (element-type utf8) (nullable): the
 *     keys, or %NULL when the resource carries no extras
 */
static GList *
sorted_extra_keys(GctlResource *resource)
{
	GHashTable *extras;
	GList *keys;

	extras = gctl_resource_get_extra_table(resource);
	if (extras == NULL || g_hash_table_size(extras) == 0)
		return NULL;

	keys = g_hash_table_get_keys(extras);

	return g_list_sort(keys, (GCompareFunc)g_strcmp0);
}

/*
 * escape_c1:
 * @json: (transfer full): a JSON text
 *
 * json-glib escapes the control characters up to U+001F, but a terminal
 * obeys those from U+0080 to U+009F too.  They are only in strings.
 *
 * Returns: (transfer full): the same data without them
 */
static gchar *
escape_c1(gchar *json)
{
	GString *out;
	const gchar *p;

	out = g_string_sized_new(strlen(json));
	for (p = json; *p != '\0'; p++) {
		/* in UTF-8 they are C2 80 to C2 9F */
		if ((guchar)p[0] == 0xc2 && (guchar)p[1] >= 0x80 &&
		    (guchar)p[1] < 0xa0) {
			p++;
			g_string_append_printf(out, "\\u%04x",
				(guint)(guchar)*p);
		} else {
			g_string_append_c(out, *p);
		}
	}
	g_free(json);
	return g_string_free(out, FALSE);
}

/*
 * format_as_json:
 * @resources: array of #GctlResource pointers
 *
 * Builds a JSON array of resource objects using json-glib.
 *
 * Returns: (transfer full): the JSON string
 */
static gchar *
format_as_json(GPtrArray *resources)
{
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	gchar *json_str;
	guint i;

	builder = json_builder_new();

	json_builder_begin_array(builder);
	for (i = 0; i < resources->len; i++) {
		GctlResource *res;

		res = (GctlResource *)g_ptr_array_index(resources, i);

		json_builder_begin_object(builder);

		json_builder_set_member_name(builder, "kind");
		json_builder_add_string_value(builder,
			gctl_resource_kind_to_string(gctl_resource_get_kind(res)));

		if (gctl_resource_get_number(res) >= 0) {
			json_builder_set_member_name(builder, "number");
			json_builder_add_int_value(builder,
				gctl_resource_get_number(res));
		}

		json_builder_set_member_name(builder, "title");
		json_builder_add_string_value(builder,
			gctl_resource_get_title(res) ? gctl_resource_get_title(res) : "");

		if (gctl_resource_get_state(res) != NULL) {
			json_builder_set_member_name(builder, "state");
			json_builder_add_string_value(builder,
				gctl_resource_get_state(res));
		}

		if (gctl_resource_get_author(res) != NULL) {
			json_builder_set_member_name(builder, "author");
			json_builder_add_string_value(builder,
				gctl_resource_get_author(res));
		}

		if (gctl_resource_get_description(res) != NULL) {
			json_builder_set_member_name(builder, "description");
			json_builder_add_string_value(builder,
				gctl_resource_get_description(res));
		}

		if (gctl_resource_get_url(res) != NULL) {
			json_builder_set_member_name(builder, "url");
			json_builder_add_string_value(builder,
				gctl_resource_get_url(res));
		}

		if (gctl_resource_get_created_at(res) != NULL) {
			json_builder_set_member_name(builder, "created_at");
			json_builder_add_string_value(builder,
				gctl_resource_get_created_at(res));
		}

		if (gctl_resource_get_updated_at(res) != NULL) {
			json_builder_set_member_name(builder, "updated_at");
			json_builder_add_string_value(builder,
				gctl_resource_get_updated_at(res));
		}

		/*
		 * Forge-specific fields (a mirror's interval and branch
		 * filter, a CI run's branch, and so on) live in the extras
		 * table.  They are nested under "extra" so the top-level
		 * shape stays the same for existing consumers.
		 */
		{
			g_autoptr(GList) keys = NULL;
			GList *it;

			keys = sorted_extra_keys(res);

			if (keys != NULL) {
				json_builder_set_member_name(builder, "extra");
				json_builder_begin_object(builder);

				for (it = keys; it != NULL; it = it->next) {
					const gchar *key = (const gchar *)it->data;

					json_builder_set_member_name(builder, key);
					json_builder_add_string_value(builder,
						gctl_resource_get_extra(res, key));
				}

				json_builder_end_object(builder);
			}
		}

		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);

	root = json_builder_get_root(builder);

	gen = json_generator_new();
	json_generator_set_pretty(gen, TRUE);
	json_generator_set_indent(gen, 2);
	json_generator_set_root(gen, root);

	json_str = json_generator_to_data(gen, NULL);

	return escape_c1(json_str);
}

/* ── YAML formatting ──────────────────────────────────────────────── */

/*
 * format_as_yaml:
 * @resources: array of #GctlResource pointers
 *
 * Renders each resource as a YAML document, separated by "---", with the
 * fields of format_as_json() in the same order.
 *
 * Returns: (transfer full): the YAML string
 */
static gchar *
format_as_yaml(GPtrArray *resources)
{
	GString *buf;
	guint i;

	buf = g_string_new(NULL);

	for (i = 0; i < resources->len; i++) {
		GctlResource *res;
		const gchar *title;

		res = (GctlResource *)g_ptr_array_index(resources, i);

		if (i > 0)
			g_string_append(buf, "---\n");

		g_string_append_printf(buf, "kind: %s\n",
			gctl_resource_kind_to_string(gctl_resource_get_kind(res)));

		if (gctl_resource_get_number(res) >= 0) {
			g_string_append_printf(buf, "number: %" G_GINT64_FORMAT "\n",
				gctl_resource_get_number(res));
		}

		title = gctl_resource_get_title(res);
		append_yaml_field(buf, "", "title", title != NULL ? title : "");
		append_yaml_field(buf, "", "state",
			gctl_resource_get_state(res));
		append_yaml_field(buf, "", "author",
			gctl_resource_get_author(res));
		append_yaml_field(buf, "", "description",
			gctl_resource_get_description(res));
		append_yaml_field(buf, "", "url",
			gctl_resource_get_url(res));
		append_yaml_field(buf, "", "created_at",
			gctl_resource_get_created_at(res));
		append_yaml_field(buf, "", "updated_at",
			gctl_resource_get_updated_at(res));

		/* Forge-specific fields, nested to match the JSON shape */
		{
			g_autoptr(GList) keys = NULL;
			GList *it;

			keys = sorted_extra_keys(res);

			if (keys != NULL) {
				g_string_append(buf, "extra:\n");

				for (it = keys; it != NULL; it = it->next) {
					const gchar *key = (const gchar *)it->data;

					append_yaml_field(buf, "  ", key,
						gctl_resource_get_extra(res, key));
				}
			}
		}
	}

	return g_string_free(buf, FALSE);
}

/* ── CSV formatting ───────────────────────────────────────────────── */

/*
 * format_as_csv:
 * @kind: the resource kind, which gives the columns
 * @resources: array of #GctlResource pointers
 *
 * Renders resources as CSV with a header row.  Fields are properly
 * quoted when they contain commas, double quotes, or newlines.
 *
 * Returns: (transfer full): the CSV string
 */
static gchar *
format_as_csv(
	GctlResourceKind  kind,
	GPtrArray        *resources
){
	GString *buf;
	guint n_cols;
	const gchar **headers;
	guint i;
	guint j;

	headers = get_columns_for_kind(kind, &n_cols);

	buf = g_string_new(NULL);

	/* Header row */
	for (j = 0; j < n_cols; j++) {
		g_autofree gchar *q = NULL;

		if (j > 0)
			g_string_append_c(buf, ',');
		q = gctl_csv_quote(headers[j]);
		g_string_append(buf, q);
	}
	g_string_append_c(buf, '\n');

	/* Data rows */
	for (i = 0; i < resources->len; i++) {
		GctlResource *res;

		res = (GctlResource *)g_ptr_array_index(resources, i);
		for (j = 0; j < n_cols; j++) {
			const gchar *val;
			g_autofree gchar *q = NULL;

			if (j > 0)
				g_string_append_c(buf, ',');
			val = get_resource_field(res, kind, j);
			q = gctl_csv_quote(val);
			g_string_append(buf, q);
		}
		g_string_append_c(buf, '\n');
	}

	return g_string_free(buf, FALSE);
}

/* ── Public API ───────────────────────────────────────────────────── */

GctlOutputFormatter *
gctl_output_formatter_new(GctlOutputFormat format)
{
	GctlOutputFormatter *self;

	self = (GctlOutputFormatter *)g_object_new(
		GCTL_TYPE_OUTPUT_FORMATTER, NULL);
	self->format = format;

	return self;
}

void
gctl_output_formatter_set_format(
	GctlOutputFormatter  *self,
	GctlOutputFormat      format
){
	g_return_if_fail(GCTL_IS_OUTPUT_FORMATTER(self));

	self->format = format;
}

GctlOutputFormat
gctl_output_formatter_get_format(GctlOutputFormatter *self)
{
	g_return_val_if_fail(GCTL_IS_OUTPUT_FORMATTER(self),
	                     GCTL_OUTPUT_FORMAT_TABLE);

	return self->format;
}

gchar *
gctl_output_formatter_format_resources(
	GctlOutputFormatter  *self,
	GPtrArray            *resources
){
	g_return_val_if_fail(GCTL_IS_OUTPUT_FORMATTER(self), NULL);
	g_return_val_if_fail(resources != NULL, NULL);

	/* Without a resource the kind is not known, and so no CSV header */
	if (resources->len == 0) {
		if (self->format == GCTL_OUTPUT_FORMAT_CSV)
			return g_strdup("");
		return gctl_output_formatter_format_list(
			self, GCTL_RESOURCE_KIND_PR, resources);
	}

	return gctl_output_formatter_format_list(self,
		gctl_resource_get_kind(
			(GctlResource *)g_ptr_array_index(resources, 0)),
		resources);
}

gchar *
gctl_output_formatter_format_list(
	GctlOutputFormatter  *self,
	GctlResourceKind      kind,
	GPtrArray            *resources
){
	g_return_val_if_fail(GCTL_IS_OUTPUT_FORMATTER(self), NULL);
	g_return_val_if_fail(resources != NULL, NULL);

	switch (self->format) {
	case GCTL_OUTPUT_FORMAT_TABLE:
		return format_as_table(self, resources);
	case GCTL_OUTPUT_FORMAT_JSON:
		return format_as_json(resources);
	case GCTL_OUTPUT_FORMAT_YAML:
		return format_as_yaml(resources);
	case GCTL_OUTPUT_FORMAT_CSV:
		return format_as_csv(kind, resources);
	default:
		return format_as_table(self, resources);
	}
}

gchar *
gctl_output_formatter_format_resource(
	GctlOutputFormatter  *self,
	GctlResource         *resource
){
	g_autoptr(GPtrArray) arr = NULL;

	g_return_val_if_fail(GCTL_IS_OUTPUT_FORMATTER(self), NULL);
	g_return_val_if_fail(resource != NULL, NULL);

	/* Wrap the single resource in a temporary array */
	arr = g_ptr_array_new();
	g_ptr_array_add(arr, resource);

	return gctl_output_formatter_format_resources(self, arr);
}

/*
 * print_text:
 * @self: the formatter
 * @text: resources in the format of @self
 */
static void
print_text(
	GctlOutputFormatter *self,
	const gchar         *text
){
	gctl_output_set_data(self->format != GCTL_OUTPUT_FORMAT_TABLE);
	g_print("%s", text);
	gctl_output_set_data(FALSE);
}

void
gctl_output_formatter_print_resources(
	GctlOutputFormatter  *self,
	GPtrArray            *resources
){
	g_autofree gchar *output = NULL;

	g_return_if_fail(GCTL_IS_OUTPUT_FORMATTER(self));
	g_return_if_fail(resources != NULL);

	output = gctl_output_formatter_format_resources(self, resources);
	print_text(self, output);
}

void
gctl_output_formatter_print_list(
	GctlOutputFormatter  *self,
	GctlResourceKind      kind,
	GPtrArray            *resources
){
	g_autofree gchar *output = NULL;

	g_return_if_fail(GCTL_IS_OUTPUT_FORMATTER(self));
	g_return_if_fail(resources != NULL);

	output = gctl_output_formatter_format_list(self, kind, resources);
	print_text(self, output);
}

void
gctl_output_formatter_print_resource(
	GctlOutputFormatter  *self,
	GctlResource         *resource
){
	g_autofree gchar *output = NULL;

	g_return_if_fail(GCTL_IS_OUTPUT_FORMATTER(self));
	g_return_if_fail(resource != NULL);

	output = gctl_output_formatter_format_resource(self, resource);
	print_text(self, output);
}
