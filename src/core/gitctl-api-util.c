/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-api-util.c - Shared REST URL, JSON body, and resource parsers */

#define GCTL_COMPILATION
#include "gitctl.h"
#include "core/gitctl-redact-private.h"

#include <json-glib/json-glib.h>
#include <string.h>

/**
 * gctl_api_param:
 * @params: (nullable): string-to-string table
 * @key: lookup key
 *
 * Returns: (transfer none) (nullable): the value, or %NULL
 */
const gchar *
gctl_api_param(
	GHashTable   *params,
	const gchar  *key
){
	if (params == NULL)
		return NULL;

	return (const gchar *)g_hash_table_lookup(params, key);
}

/**
 * gctl_api_percent_encode:
 * @value: (nullable): raw string
 *
 * Percent-encodes @value including slashes, for GitLab project paths.
 *
 * Returns: (transfer full): encoded string, empty when @value is %NULL
 */
gchar *
gctl_api_percent_encode(const gchar *value)
{
	if (value == NULL)
		return g_strdup("");

	return g_uri_escape_string(value, NULL, FALSE);
}

/**
 * gctl_str_replace:
 * @haystack: input
 * @needle: substring
 * @replacement: (nullable): replacement; %NULL becomes empty
 *
 * Returns: (transfer full): newly allocated string
 */
static gchar *
gctl_str_replace(
	const gchar *haystack,
	const gchar *needle,
	const gchar *replacement
){
	g_auto(GStrv) parts = NULL;

	parts = g_strsplit(haystack, needle, -1);
	return g_strjoinv(replacement != NULL ? replacement : "", parts);
}

/**
 * gctl_api_expand_path:
 * @tmpl: path template with {owner}, {repo}, {number}, {mirror_id}, {project}
 * @context: forge context
 * @params: (nullable): operation parameters
 *
 * Expands template variables.  {project} is the percent-encoded
 * owner/repo slug used by GitLab.  Missing values become empty
 * strings rather than the literal "(null)".
 *
 * Returns: (transfer full): the expanded path
 */
gchar *
gctl_api_expand_path(
	const gchar      *tmpl,
	GctlForgeContext *context,
	GHashTable       *params
){
	g_autofree gchar *s1 = NULL;
	g_autofree gchar *s2 = NULL;
	g_autofree gchar *s3 = NULL;
	g_autofree gchar *s4 = NULL;
	g_autofree gchar *project = NULL;
	g_autofree gchar *enc_owner = NULL;
	g_autofree gchar *enc_repo = NULL;
	const gchar *owner;
	const gchar *repo;
	const gchar *number;
	const gchar *mirror_id;
	const gchar *tag;
	gchar *result;

	g_return_val_if_fail(tmpl != NULL, NULL);

	owner = (context != NULL) ? gctl_forge_context_get_owner(context) : NULL;
	repo = (context != NULL) ? gctl_forge_context_get_repo_name(context) : NULL;

	if (owner == NULL)
		owner = gctl_api_param(params, "owner");
	if (repo == NULL)
		repo = gctl_api_param(params, "repo");
	if (repo == NULL)
		repo = gctl_api_param(params, "name");

	enc_owner = gctl_api_percent_encode(owner);
	enc_repo = gctl_api_percent_encode(repo);

	if (owner != NULL && repo != NULL) {
		g_autofree gchar *slug = NULL;

		slug = g_strdup_printf("%s/%s", owner, repo);
		project = gctl_api_percent_encode(slug);
	} else {
		project = g_strdup("");
	}

	s1 = gctl_str_replace(tmpl, "{owner}", enc_owner);
	s2 = gctl_str_replace(s1, "{repo}", enc_repo);
	s3 = gctl_str_replace(s2, "{project}", project);

	number = gctl_api_param(params, "number");
	if (number == NULL)
		number = gctl_api_param(params, "tag");
	{
		g_autofree gchar *enc_number = NULL;

		enc_number = gctl_api_percent_encode(number);
		s4 = gctl_str_replace(s3, "{number}", enc_number);
	}

	tag = gctl_api_param(params, "tag");
	{
		g_autofree gchar *s5 = NULL;
		g_autofree gchar *enc_tag = NULL;

		enc_tag = gctl_api_percent_encode(tag);
		s5 = gctl_str_replace(s4, "{tag}", enc_tag);
		g_free(s4);
		s4 = g_steal_pointer(&s5);
	}

	mirror_id = gctl_api_param(params, "mirror_id");
	{
		g_autofree gchar *enc_mirror = NULL;

		enc_mirror = gctl_api_percent_encode(mirror_id);
		result = gctl_str_replace(s4, "{mirror_id}", enc_mirror);
	}

	return result;
}

/**
 * gctl_api_url_join:
 * @base: API base such as https://api.github.com
 * @path: path beginning with /
 *
 * Joins @base and @path, stripping a trailing slash on @base.
 *
 * Returns: (transfer full): the full URL
 */
gchar *
gctl_api_url_join(
	const gchar *base,
	const gchar *path
){
	gsize len;

	g_return_val_if_fail(base != NULL, NULL);
	g_return_val_if_fail(path != NULL, NULL);

	len = strlen(base);
	while (len > 0 && base[len - 1] == '/')
		len--;

	if (path[0] == '/')
		return g_strdup_printf("%.*s%s", (gint)len, base, path);

	return g_strdup_printf("%.*s/%s", (gint)len, base, path);
}

/**
 * gctl_api_append_query:
 * @url: URL being built
 * @key: query key
 * @value: (nullable): query value; skipped when %NULL or empty
 *
 * Appends `?key=value` or `&key=value` with percent-encoded values.
 */
void
gctl_api_append_query(
	GString      *url,
	const gchar  *key,
	const gchar  *value
){
	g_autofree gchar *enc = NULL;
	gboolean has_query;

	g_return_if_fail(url != NULL);
	g_return_if_fail(key != NULL);

	if (value == NULL || value[0] == '\0')
		return;

	has_query = (strchr(url->str, '?') != NULL);
	enc = g_uri_escape_string(value, NULL, FALSE);
	g_string_append_c(url, has_query ? '&' : '?');
	g_string_append(url, key);
	g_string_append_c(url, '=');
	g_string_append(url, enc);
}

/**
 * gctl_api_json_escape:
 * @s: (nullable): raw UTF-8 string
 *
 * Escapes @s for use between the quotes of a JSON string: quotes,
 * backslashes and control characters are escaped, and UTF-8 is kept
 * as is.  Use this, not g_strescape(), which writes non-ASCII bytes
 * as octal escapes that are not valid JSON.
 *
 * Returns: (transfer full): the escaped string; empty for %NULL
 */
gchar *
gctl_api_json_escape(const gchar *s)
{
	GString *out;
	const guchar *p;

	out = g_string_new(NULL);
	if (s == NULL)
		return g_string_free(out, FALSE);

	for (p = (const guchar *)s; *p != '\0'; p++) {
		switch (*p) {
		case '"':
			g_string_append(out, "\\\"");
			break;
		case '\\':
			g_string_append(out, "\\\\");
			break;
		case '\n':
			g_string_append(out, "\\n");
			break;
		case '\r':
			g_string_append(out, "\\r");
			break;
		case '\t':
			g_string_append(out, "\\t");
			break;
		default:
			if (*p < 0x20)
				g_string_append_printf(out, "\\u%04x", (guint)*p);
			else
				g_string_append_c(out, (gchar)*p);
			break;
		}
	}

	return g_string_free(out, FALSE);
}

/*
 * json_boolean_keys:
 *
 * The API members that are booleans, among all the key lists handed to
 * gctl_api_json_object_from_params().  A new boolean member must be
 * added here, or it is sent as a string.
 */
static const gchar * const json_boolean_keys[] = {
	"draft",
	"prerelease",
	"private",
	"archived",
	"has_issues",
	"has_wiki",
	"has_projects",
	NULL
};

/**
 * gctl_api_json_object_from_params:
 * @params: (nullable): source table
 * @keys: (array zero-terminated=1) (nullable): keys to copy
 *
 * Builds a JSON object from selected @keys.  The JSON type of a member
 * follows its key, never the text of its value: `draft`, `prerelease`,
 * `private`, `archived`, `has_issues`, `has_wiki` and `has_projects`
 * are emitted as JSON booleans when their value is "true" or "false".
 * Every other key, and a boolean key with any other value, is emitted
 * as a string.  Internal keys (number, mirror_id, pager, confirm, body
 * when it is a full JSON object) are skipped unless listed.  Returns
 * %NULL when no keys produced a member.
 *
 * Returns: (transfer full) (nullable): JSON object text
 */
gchar *
gctl_api_json_object_from_params(
	GHashTable          *params,
	const gchar * const *keys
){
	GString *out;
	gboolean first;
	gint i;

	if (params == NULL || keys == NULL)
		return NULL;

	out = g_string_new("{");
	first = TRUE;

	for (i = 0; keys[i] != NULL; i++) {
		const gchar *val;
		g_autofree gchar *esc_key = NULL;

		val = gctl_api_param(params, keys[i]);
		if (val == NULL)
			continue;

		if (!first)
			g_string_append_c(out, ',');
		first = FALSE;

		esc_key = gctl_api_json_escape(keys[i]);
		if (g_strv_contains(json_boolean_keys, keys[i]) &&
		    (g_strcmp0(val, "true") == 0 || g_strcmp0(val, "false") == 0)) {
			g_string_append_printf(out, "\"%s\":%s", esc_key, val);
		} else {
			g_autofree gchar *esc_val = NULL;

			esc_val = gctl_api_json_escape(val);
			g_string_append_printf(out, "\"%s\":\"%s\"", esc_key, esc_val);
		}
	}

	if (first) {
		g_string_free(out, TRUE);
		return NULL;
	}

	g_string_append_c(out, '}');
	return g_string_free(out, FALSE);
}

gchar *
gctl_api_json_literal(const gchar *json)
{
	return g_strdup(json);
}

/**
 * gctl_api_clean_token:
 * @raw: (nullable): a token as the user gave it
 * @error: (nullable): return location for a #GError
 *
 * Removes whitespace around @raw, such as the newline at the end of a
 * file.  Whitespace or a control character inside it is an error: no
 * forge issues such a token, and a line break in one would end the HTTP
 * header it is sent in.  The error never carries the token.
 *
 * Returns: (transfer full) (nullable): the token; %NULL without @error
 *     if @raw is %NULL or blank; %NULL with @error (%GCTL_ERROR_AUTH) if
 *     it is not a token
 */
gchar *
gctl_api_clean_token(
	const gchar  *raw,
	GError      **error
){
	g_autofree gchar *token = NULL;
	const gchar *p;

	if (raw == NULL)
		return NULL;

	token = g_strstrip(g_strdup(raw));
	if (token[0] == '\0')
		return NULL;

	for (p = token; *p != '\0'; p++) {
		if (g_ascii_isspace(*p) || g_ascii_iscntrl(*p)) {
			g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_AUTH,
				"it contains whitespace or a control character");
			return NULL;
		}
	}

	return (gchar *)g_steal_pointer(&token);
}

/*
 * redact_string:
 * @text: a string value
 *
 * A value that is a URL, or has the form of one, loses its user info,
 * query and fragment.  In a longer text only user info is left out.
 *
 * Returns: (transfer full): the value to print
 */
static gchar *
redact_string(const gchar *text)
{
	const gchar *sep;

	sep = strstr(text, "://");
	if (strpbrk(text, " \t\r\n") == NULL ||
	    (sep != NULL && strcspn(text, " \t\r\n") > (gsize)(sep - text)))
		return gctl_arg_for_message(text);
	return gctl_text_for_message(text, FALSE);
}

/*
 * redact_node:
 * @node: a JSON node, changed in place
 * @hide_values: whether "data" and "value" are secrets here
 *
 * Replaces the value of every secret member below @node with "***", and
 * every other string by redact_string() of it.
 */
static void
redact_node(
	JsonNode *node,
	gboolean  hide_values
){
	if (JSON_NODE_HOLDS_OBJECT(node)) {
		JsonObject *obj;
		JsonObjectIter iter;
		const gchar *member;
		JsonNode *child;

		obj = json_node_get_object(node);

		/*
		 * The node of a secret is changed and not its member: to set
		 * a member that exists json-glib looks through all of them.
		 */
		json_object_iter_init(&iter, obj);
		while (json_object_iter_next(&iter, &member, &child)) {
			if ((gctl_name_is_secret(member) ||
			     (hide_values &&
			      (g_ascii_strcasecmp(member, "data") == 0 ||
			       g_str_has_suffix(member, "value")))) &&
			    !JSON_NODE_HOLDS_NULL(child))
				json_node_init_string(child, "***");
			else
				redact_node(child, hide_values);
		}
	} else if (JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *arr;
		guint i;

		arr = json_node_get_array(node);
		for (i = 0; i < json_array_get_length(arr); i++)
			redact_node(json_array_get_element(arr, i),
				hide_values);
	} else if (JSON_NODE_HOLDS_VALUE(node) &&
	           json_node_get_value_type(node) == G_TYPE_STRING) {
		g_autofree gchar *shown = NULL;

		shown = redact_string(json_node_get_string(node));
		if (g_strcmp0(shown, json_node_get_string(node)) != 0)
			json_node_set_string(node, shown);
	}
}

/*
 * redact_json:
 * @json: (nullable): a request body
 * @hide_values: whether "data" and "value" are secrets here
 *
 * Returns: (transfer full) (nullable): the text to print
 */
static gchar *
redact_json(
	const gchar *json,
	gboolean     hide_values
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(JsonGenerator) gen = NULL;
	JsonNode *root;

	if (json == NULL)
		return NULL;

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, -1, NULL)) {
		if (hide_values || gctl_name_is_secret(json))
			return g_strdup("(not JSON, and it may hold a secret: "
			                "not shown)");
		return gctl_text_for_message(json, TRUE);
	}

	/* %NULL for a body with no value in it */
	root = json_parser_get_root(parser);
	if (root == NULL)
		return g_strdup(json);
	redact_node(root, hide_values);

	gen = json_generator_new();
	json_generator_set_root(gen, root);
	return json_generator_to_data(gen, NULL);
}

/**
 * gctl_api_json_redact:
 * @json: (nullable): a request body
 *
 * Returns @json for printing.  The value of every member whose name
 * contains `secret`, `token`, `password` or the like, in any case and at any
 * depth, is replaced by "***".  A string that is a URL is returned
 * without its user info, query and fragment, and a URL inside a longer
 * string without its user info.
 *
 * JSON is always returned as parsed and serialized again, not as it came:
 * of a member that is there twice the parser keeps one, and the text
 * would still show the other.  In a body that is not JSON no member can be told from another: if it has one
 * of those words in it, nothing of it is returned.
 *
 * Returns: (transfer full) (nullable): the text to print
 */
gchar *
gctl_api_json_redact(const gchar *json)
{
	return redact_json(json, FALSE);
}

/**
 * gctl_api_json_redact_for_url:
 * @json: (nullable): a request body
 * @url: the address it is for
 *
 * Like gctl_api_json_redact().  In a request for the secrets or the
 * variables of a CI, "data" and "value" hold the secret.  The names are
 * too common to hide them everywhere.
 *
 * Returns: (transfer full) (nullable): the text to print
 */
gchar *
gctl_api_json_redact_for_url(
	const gchar *json,
	const gchar *url
){
	g_autofree gchar *decoded = NULL;
	g_autofree gchar *lower = NULL;

	decoded = g_uri_unescape_string(url, NULL);
	lower = g_ascii_strdown(decoded != NULL ? decoded : url, -1);
	return redact_json(json, strstr(lower, "/secrets") != NULL ||
	                         strstr(lower, "/variables") != NULL);
}

/**
 * gctl_api_webhook_json:
 * @params: the webhook create params: `url` (required), `events`
 *     (comma-separated, default "push"), `secret`, `content_type`
 *     (default "json")
 * @id_member: the member naming the hook kind ("name" on GitHub,
 *     "type" on Forgejo and Gitea)
 * @id_value: its value ("web", "forgejo", "gitea")
 *
 * Builds the GitHub-style webhook create body, an active hook with
 * its events and a config holding the url, content type and, when
 * given, the secret.
 *
 * Returns: (transfer full) (nullable): the body, %NULL without `url`
 */
gchar *
gctl_api_webhook_json(
	GHashTable   *params,
	const gchar  *id_member,
	const gchar  *id_value
){
	const gchar *url;
	const gchar *events;
	const gchar *secret;
	const gchar *content_type;
	g_autofree gchar *esc_url = NULL;
	g_autofree gchar *esc_type = NULL;
	g_autofree gchar *events_json = NULL;
	GString *out;

	url = gctl_api_param(params, "url");
	if (url == NULL)
		return NULL;
	events = gctl_api_param(params, "events");
	if (events == NULL)
		events = "push";
	secret = gctl_api_param(params, "secret");
	content_type = gctl_api_param(params, "content_type");
	if (content_type == NULL)
		content_type = "json";

	esc_url = gctl_api_json_escape(url);
	esc_type = gctl_api_json_escape(content_type);
	events_json = gctl_api_json_csv_array(events);

	/* id member, active, events */
	out = g_string_new("{");
	if (id_member != NULL && id_value != NULL) {
		g_autofree gchar *esc_member = NULL;
		g_autofree gchar *esc_value = NULL;

		esc_member = gctl_api_json_escape(id_member);
		esc_value = gctl_api_json_escape(id_value);
		g_string_append_printf(out, "\"%s\":\"%s\",",
			esc_member, esc_value);
	}
	g_string_append_printf(out, "\"active\":true,\"events\":%s,",
		events_json);

	/* config: url, content type, secret */
	g_string_append_printf(out,
		"\"config\":{\"url\":\"%s\",\"content_type\":\"%s\"",
		esc_url, esc_type);
	if (secret != NULL) {
		g_autofree gchar *esc_secret = NULL;

		esc_secret = gctl_api_json_escape(secret);
		g_string_append_printf(out, ",\"secret\":\"%s\"", esc_secret);
	}
	g_string_append(out, "}}");

	return g_string_free(out, FALSE);
}

/**
 * gctl_api_rename_params: (skip)
 * @params: (nullable): the source params
 * @names: pairs of our param name, then the forge API's
 * @n_names: the number of pairs
 * @keys: (out caller-allocates): at least @n_names + 1 slots; filled with
 *     the API names, %NULL-terminated, for
 *     gctl_api_json_object_from_params()
 *
 * Copies the params listed in @names under the names a forge's API uses.
 * The table borrows its strings from @params and @names, so it must not
 * outlive either.
 *
 * Returns: (transfer full): the renamed params
 */
GHashTable *
gctl_api_rename_params(
	GHashTable            *params,
	const gchar * const  (*names)[2],
	guint                  n_names,
	const gchar          **keys
){
	GHashTable *mapped;
	const gchar *val;
	guint i;

	mapped = g_hash_table_new(g_str_hash, g_str_equal);
	for (i = 0; i < n_names; i++) {
		keys[i] = names[i][1];
		val = gctl_api_param(params, names[i][0]);
		if (val != NULL)
			g_hash_table_insert(mapped, (gpointer)names[i][1],
			                    (gpointer)val);
	}
	keys[i] = NULL;

	return mapped;
}

/**
 * gctl_api_json_add_list:
 * @object: (transfer full) (nullable): a JSON object, or %NULL for none
 * @key: the member to add
 * @csv: (nullable): the elements, separated by commas; "" is an empty
 *     list, %NULL adds nothing
 * @as_numbers: write an element as a number if it is one
 *
 * Adds an array to an object that was built as text.
 *
 * Returns: (transfer full) (nullable): the object with the member
 */
gchar *
gctl_api_json_add_list(
	gchar        *object,
	const gchar  *key,
	const gchar  *csv,
	gboolean      as_numbers
){
	g_autofree gchar *old = object;
	g_autofree gchar *list = NULL;
	gsize len;

	if (csv == NULL)
		return (gchar *)g_steal_pointer(&old);

	if (as_numbers && strspn(csv, G_CSET_DIGITS ",") == strlen(csv))
		list = g_strdup_printf("[%s]", csv);
	else
		list = gctl_api_json_csv_array(csv);

	len = old != NULL ? strlen(old) : 0;
	if (len < 3)
		return g_strdup_printf("{\"%s\":%s}", key, list);
	return g_strdup_printf("%.*s,\"%s\":%s}", (gint)(len - 1), old, key,
	                       list);
}

/**
 * gctl_api_check_merge_method:
 * @forge_name: the forge's display name
 * @method: (nullable): what the user asked for
 * @methods: (array zero-terminated=1): what the forge has
 * @error: (nullable): return location for a #GError
 *
 * A method the forge does not have must not become its default: a merge
 * cannot be taken back (VENTURE #1006).
 *
 * Returns: %FALSE with @error set if the forge does not have @method
 */
gboolean
gctl_api_check_merge_method(
	const gchar         *forge_name,
	const gchar         *method,
	const gchar * const *methods,
	GError             **error
){
	g_autofree gchar *shown = NULL;
	g_autofree gchar *known = NULL;

	if (method == NULL || g_strv_contains(methods, method))
		return TRUE;
	shown = gctl_arg_for_message(method);
	known = g_strjoinv(", ", (gchar **)methods);
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		"unknown merge method '%s' (valid on %s: %s); nothing was "
		"merged", shown, forge_name, known);
	return FALSE;
}

/**
 * gctl_api_gitea_repo_edit_json:
 * @params: (nullable): the repo edit params: `description`,
 *     `default_branch`, `visibility` ("public" or "private"),
 *     `homepage`, `archive`, `enable_issues`, `enable_wiki`,
 *     `enable_projects`, or the API's own `private`
 * @forge_name: the forge's display name, for error messages
 * @error: (nullable): return location for a #GError
 *
 * Builds the `PATCH /repos/{owner}/{repo}` body for Forgejo and Gitea.
 * Their EditRepoOption has its own names (`private`, `website`,
 * `archived`, `has_issues`, `has_wiki`, `has_projects`), and the server
 * ignores a name it does not know and still answers 200, so a wrong one
 * would look like success.  For the same reason a visibility the forge
 * cannot express, and an edit that changes nothing, are errors.
 * `visibility` wins over `private` when both are given.
 *
 * Returns: (transfer full) (nullable): the body, or %NULL with @error set
 */
gchar *
gctl_api_gitea_repo_edit_json(
	GHashTable   *params,
	const gchar  *forge_name,
	GError      **error
){
	/* our param name, then the API's */
	static const gchar * const names[][2] = {
		{ "description",     "description" },
		{ "default_branch",  "default_branch" },
		{ "private",         "private" },
		{ "homepage",        "website" },
		{ "archive",         "archived" },
		{ "enable_issues",   "has_issues" },
		{ "enable_wiki",     "has_wiki" },
		{ "enable_projects", "has_projects" }
	};
	const gchar *keys[G_N_ELEMENTS(names) + 1];
	g_autoptr(GHashTable) mapped = NULL;
	const gchar *visibility;
	const gchar *val;
	gchar *body;

	g_return_val_if_fail(forge_name != NULL, NULL);

	mapped = gctl_api_rename_params(params, names, G_N_ELEMENTS(names),
	                                keys);

	/* visibility becomes the "private" boolean */
	visibility = gctl_api_param(params, "visibility");
	if (visibility != NULL) {
		if (g_strcmp0(visibility, "private") == 0) {
			val = "true";
		} else if (g_strcmp0(visibility, "public") == 0) {
			val = "false";
		} else if (g_strcmp0(visibility, "internal") == 0) {
			g_set_error(error, GCTL_ERROR,
				GCTL_ERROR_FORGE_UNSUPPORTED,
				"%s has no internal visibility for a "
				"repository; use public or private",
				forge_name);
			return NULL;
		} else {
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(visibility);
			g_set_error(error, GCTL_ERROR,
				GCTL_ERROR_INVALID_ARGS,
				"unknown visibility '%s' "
				"(valid on %s: public, private)",
				shown, forge_name);
			return NULL;
		}
		g_hash_table_insert(mapped, (gpointer)"private",
		                    (gpointer)val);
	}

	body = gctl_api_json_object_from_params(mapped, keys);
	if (body == NULL)
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
			"no repository setting that %s can change was given",
			forge_name);

	return body;
}

/**
 * gctl_api_gitea_migrate_json:
 * @params: `clone_addr`, `name`, `owner`, `service`, and as wanted
 *     `private` and `mirror` ("true"), `include` ("all" or a
 *     comma-separated list), `source_token`, `source_user` and
 *     `source_password`
 *
 * Builds the body of POST /repos/migrate, which is the same on Forgejo
 * and Gitea.  Git data alone is copied unless `include` names more.  A
 * name in it that is not known is left out; the caller has checked them.
 *
 * Returns: (transfer full): the body
 */
gchar *
gctl_api_gitea_migrate_json(GHashTable *params)
{
	/* our param or item name, then the API's */
	static const gchar * const texts[][2] = {
		{ "clone_addr",      "clone_addr" },
		{ "name",            "repo_name" },
		{ "owner",           "repo_owner" },
		{ "service",         "service" },
		{ "source_token",    "auth_token" },
		{ "source_user",     "auth_username" },
		{ "source_password", "auth_password" }
	};
	static const gchar * const items[][2] = {
		{ "lfs",        "lfs" },
		{ "wiki",       "wiki" },
		{ "issues",     "issues" },
		{ "prs",        "pull_requests" },
		{ "milestones", "milestones" },
		{ "labels",     "labels" },
		{ "releases",   "releases" }
	};
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_auto(GStrv) wanted = NULL;
	const gchar *include;
	guint i;

	builder = json_builder_new();
	json_builder_begin_object(builder);
	for (i = 0; i < G_N_ELEMENTS(texts); i++) {
		const gchar *value;

		value = gctl_api_param(params, texts[i][0]);
		if (value == NULL)
			continue;
		json_builder_set_member_name(builder, texts[i][1]);
		json_builder_add_string_value(builder, value);
	}

	/* said also if it is false: the forge's default may be another */
	json_builder_set_member_name(builder, "private");
	json_builder_add_boolean_value(builder, g_strcmp0(
		gctl_api_param(params, "private"), "true") == 0);
	json_builder_set_member_name(builder, "mirror");
	json_builder_add_boolean_value(builder, g_strcmp0(
		gctl_api_param(params, "mirror"), "true") == 0);

	include = gctl_api_param(params, "include");
	wanted = g_strsplit(include != NULL ? include : "", ",", -1);
	for (i = 0; wanted[i] != NULL; i++)
		g_strstrip(wanted[i]);
	for (i = 0; i < G_N_ELEMENTS(items); i++) {
		json_builder_set_member_name(builder, items[i][1]);
		json_builder_add_boolean_value(builder,
			g_strv_contains((const gchar * const *)wanted, "all") ||
			g_strv_contains((const gchar * const *)wanted,
				items[i][0]));
	}
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	gen = json_generator_new();
	json_generator_set_root(gen, root);
	return json_generator_to_data(gen, NULL);
}

/**
 * gctl_api_json_csv_array:
 * @csv: (nullable): comma-separated values, e.g. "push, pull_request"
 *
 * Builds a JSON array of strings from @csv.  Each item is trimmed and
 * escaped; empty items are dropped.
 *
 * Returns: (transfer full): the array text, "[]" for %NULL or no items
 */
gchar *
gctl_api_json_csv_array(const gchar *csv)
{
	g_auto(GStrv) parts = NULL;
	GString *out;
	gboolean first;
	gint i;

	out = g_string_new("[");
	if (csv == NULL) {
		g_string_append_c(out, ']');
		return g_string_free(out, FALSE);
	}

	parts = g_strsplit(csv, ",", -1);
	first = TRUE;
	for (i = 0; parts[i] != NULL; i++) {
		g_autofree gchar *esc = NULL;
		gchar *item;

		/* g_strstrip() trims in place */
		item = g_strstrip(parts[i]);
		if (item[0] == '\0')
			continue;

		if (!first)
			g_string_append_c(out, ',');
		first = FALSE;

		esc = gctl_api_json_escape(item);
		g_string_append_printf(out, "\"%s\"", esc);
	}

	g_string_append_c(out, ']');
	return g_string_free(out, FALSE);
}

/**
 * gctl_api_default_base:
 * @forge_type: forge
 * @host: (nullable): hostname from the git remote
 *
 * Returns the REST API origin for @forge_type.  github.com maps to
 * api.github.com; GitHub Enterprise uses https://HOST/api/v3.
 *
 * Returns: (transfer full): API base URL
 */
gchar *
gctl_api_default_base(
	GctlForgeType  forge_type,
	const gchar   *host
){
	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:
		if (host == NULL || host[0] == '\0' ||
		    g_ascii_strcasecmp(host, "github.com") == 0)
			return g_strdup("https://api.github.com");
		return g_strdup_printf("https://%s/api/v3", host);

	case GCTL_FORGE_TYPE_GITLAB:
		if (host == NULL || host[0] == '\0')
			host = "gitlab.com";
		return g_strdup_printf("https://%s/api/v4", host);

	case GCTL_FORGE_TYPE_FORGEJO:
	case GCTL_FORGE_TYPE_GITEA:
		if (host == NULL || host[0] == '\0')
			host = (forge_type == GCTL_FORGE_TYPE_FORGEJO)
				? "codeberg.org"
				: "gitea.com";
		return g_strdup_printf("https://%s/api/v1", host);

	default:
		if (host == NULL || host[0] == '\0')
			return g_strdup("https://api.github.com");
		return g_strdup_printf("https://%s", host);
	}
}

/* ── JSON node helpers ────────────────────────────────────────────── */

/*
 * json_member_is_set:
 *
 * Returns: %TRUE when @member is present and not JSON null.  Forgejo
 *     and Gitea send nullable members as null rather than leaving
 *     them out, so presence alone says nothing.
 */
static gboolean
json_member_is_set(
	JsonObject   *obj,
	const gchar  *member
){
	JsonNode *node;

	if (obj == NULL)
		return FALSE;

	node = json_object_get_member(obj, member);
	return node != NULL && !JSON_NODE_HOLDS_NULL(node);
}

static const gchar *
json_string_member(
	JsonObject   *obj,
	const gchar  *member
){
	JsonNode *node;

	if (obj == NULL || !json_object_has_member(obj, member))
		return NULL;

	node = json_object_get_member(obj, member);
	if (JSON_NODE_HOLDS_VALUE(node) &&
	    json_node_get_value_type(node) == G_TYPE_STRING)
		return json_node_get_string(node);

	return NULL;
}

static gint64
json_int_member(
	JsonObject   *obj,
	const gchar  *member
){
	JsonNode *node;

	if (obj == NULL || !json_object_has_member(obj, member))
		return 0;

	node = json_object_get_member(obj, member);
	if (JSON_NODE_HOLDS_VALUE(node))
		return json_node_get_int(node);

	return 0;
}

static gboolean
json_bool_member(
	JsonObject   *obj,
	const gchar  *member,
	gboolean     *out
){
	JsonNode *node;

	if (obj == NULL || !json_object_has_member(obj, member))
		return FALSE;

	node = json_object_get_member(obj, member);
	if (!JSON_NODE_HOLDS_VALUE(node))
		return FALSE;

	if (out != NULL)
		*out = json_node_get_boolean(node);
	return TRUE;
}

static JsonObject *
json_object_member(
	JsonObject   *obj,
	const gchar  *member
){
	JsonNode *node;

	if (obj == NULL || !json_object_has_member(obj, member))
		return NULL;

	node = json_object_get_member(obj, member);
	if (!JSON_NODE_HOLDS_OBJECT(node))
		return NULL;

	return json_node_get_object(node);
}

static const gchar *
nested_string(
	JsonObject   *obj,
	const gchar  *child,
	const gchar  *member
){
	JsonObject *inner;

	inner = json_object_member(obj, child);
	if (inner == NULL)
		return NULL;

	return json_string_member(inner, member);
}

static const gchar *
first_string(
	JsonObject          *obj,
	const gchar * const *names
){
	gint i;

	for (i = 0; names[i] != NULL; i++) {
		const gchar *val;

		val = json_string_member(obj, names[i]);
		if (val != NULL)
			return val;
	}

	return NULL;
}

/*
 * id_text:
 * @obj: a JSON object
 *
 * Returns: (transfer full) (nullable): its "id"; GitHub writes that of a
 *     notification as a string
 */
static gchar *
id_text(JsonObject *obj)
{
	const gchar *text;

	text = json_string_member(obj, "id");
	if (text != NULL)
		return g_strdup(text);
	if (!json_member_is_set(obj, "id"))
		return NULL;
	return g_strdup_printf("%" G_GINT64_FORMAT, json_int_member(obj, "id"));
}

/*
 * parse_people_and_state:
 * @res: the resource
 * @obj: the JSON object it comes from
 *
 * Sets the author and the state, which most kinds have.
 */
static void
parse_people_and_state(
	GctlResource *res,
	JsonObject   *obj
){
	static const gchar * const states[] = {
		"state", "status", "visibility", NULL
	};
	static const gchar * const people[] = {
		"user", "author", "actor", "trigger_user", NULL
	};
	const gchar *val;
	guint i;

	val = first_string(obj, states);
	if (val != NULL)
		gctl_resource_set_state(res, val);

	val = NULL;
	for (i = 0; val == NULL && people[i] != NULL; i++) {
		val = nested_string(obj, people[i], "login");
		if (val == NULL)
			val = nested_string(obj, people[i], "username");
	}
	if (val != NULL)
		gctl_resource_set_author(res, val);
}

/*
 * parse_ci:
 * @res: the resource
 * @obj: a workflow run or a pipeline
 *
 * The state is how the run ended, once it has: GitHub and Gitea say only
 * "completed" in "status".
 */
static void
parse_ci(
	GctlResource *res,
	JsonObject   *obj
){
	static const gchar * const titles[] = {
		"display_title", "title", "name", "source", NULL
	};
	static const gchar * const branches[] = {
		"head_branch", "prettyref", "ref", NULL
	};
	static const gchar * const numbers[] = {
		"run_number", "index_in_repo", "iid", NULL
	};
	const gchar *val;
	guint i;

	val = first_string(obj, titles);
	if (val != NULL)
		gctl_resource_set_title(res, val);
	val = json_string_member(obj, "conclusion");
	if (val != NULL && val[0] != '\0')
		gctl_resource_set_state(res, val);
	val = first_string(obj, branches);
	if (val != NULL)
		gctl_resource_set_extra(res, "branch", val);
	val = json_string_member(obj, "event");
	if (val != NULL)
		gctl_resource_set_extra(res, "event", val);

	/* the number on the page of the run, which is not the id */
	for (i = 0; numbers[i] != NULL; i++) {
		g_autofree gchar *number = NULL;

		if (!json_member_is_set(obj, numbers[i]))
			continue;
		number = g_strdup_printf("%" G_GINT64_FORMAT,
			json_int_member(obj, numbers[i]));
		gctl_resource_set_extra(res, "run_number", number);
		break;
	}

	/* Forgejo's names */
	val = json_string_member(obj, "created");
	if (val != NULL && gctl_resource_get_created_at(res) == NULL)
		gctl_resource_set_created_at(res, val);
	val = json_string_member(obj, "updated");
	if (val != NULL && gctl_resource_get_updated_at(res) == NULL)
		gctl_resource_set_updated_at(res, val);
}

/*
 * parse_notification:
 * @res: the resource
 * @obj: a notification, or a to-do item of GitLab
 */
static void
parse_notification(
	GctlResource *res,
	JsonObject   *obj
){
	const gchar *type;
	const gchar *val;

	val = nested_string(obj, "subject", "title");
	if (val == NULL)
		val = nested_string(obj, "target", "title");
	if (val != NULL)
		gctl_resource_set_title(res, val);
	type = nested_string(obj, "subject", "type");
	if (type == NULL)
		type = json_string_member(obj, "target_type");
	if (type != NULL)
		gctl_resource_set_extra(res, "subject_type", type);
	val = nested_string(obj, "repository", "full_name");
	if (val == NULL)
		val = nested_string(obj, "project", "path_with_namespace");
	if (val != NULL)
		gctl_resource_set_extra(res, "repo", val);

	val = nested_string(obj, "subject", "html_url");
	if (val == NULL || val[0] == '\0')
		val = json_string_member(obj, "target_url");
	if (val != NULL) {
		gctl_resource_set_url(res, val);
		return;
	}

	/* GitHub gives the address in the API only, which ends in a number */
	val = nested_string(obj, "repository", "html_url");
	if (val != NULL) {
		g_autofree gchar *page = NULL;
		const gchar *api;
		const gchar *number;

		api = nested_string(obj, "subject", "url");
		number = api != NULL ? strrchr(api, '/') : NULL;
		if (number != NULL && g_ascii_isdigit(number[1]) &&
		    (g_strcmp0(type, "PullRequest") == 0 ||
		     g_strcmp0(type, "Issue") == 0))
			page = g_strconcat(val, type[0] == 'P'
				? "/pull" : "/issues", number, NULL);
		gctl_resource_set_url(res, page != NULL ? page : val);
	}
}

/*
 * parse_webhook:
 * @res: the resource
 * @obj: a webhook
 */
static void
parse_webhook(
	GctlResource *res,
	JsonObject   *obj
){
	g_autoptr(GString) events = NULL;
	JsonNode *node;
	const gchar *val;
	gboolean flag;

	val = nested_string(obj, "config", "url");
	if (val == NULL)
		val = json_string_member(obj, "url");
	if (val != NULL)
		gctl_resource_set_url(res, val);

	events = g_string_new(NULL);
	node = json_object_get_member(obj, "events");
	if (node != NULL && JSON_NODE_HOLDS_ARRAY(node)) {
		JsonArray *list;
		guint i;

		list = json_node_get_array(node);
		for (i = 0; i < json_array_get_length(list); i++) {
			JsonNode *item;

			item = json_array_get_element(list, i);
			if (JSON_NODE_HOLDS_VALUE(item) &&
			    json_node_get_value_type(item) == G_TYPE_STRING)
				g_string_append_printf(events, "%s%s",
					events->len > 0 ? "," : "",
					json_node_get_string(item));
		}
	} else {
		JsonObjectIter iter;

		/* GitLab has a flag for each: "push_events": true */
		json_object_iter_init(&iter, obj);
		while (json_object_iter_next(&iter, &val, &node)) {
			if (g_str_has_suffix(val, "_events") &&
			    json_bool_member(obj, val, &flag) && flag)
				g_string_append_printf(events, "%s%.*s",
					events->len > 0 ? "," : "",
					(gint)(strlen(val) - strlen("_events")),
					val);
		}
		/* it turns a hook off that fails too often */
		val = json_string_member(obj, "alert_status");
		if (val != NULL)
			gctl_resource_set_extra(res, "active",
				strcmp(val, "executable") == 0
					? "true" : "false");
	}
	gctl_resource_set_extra(res, "events", events->str);
	if (json_bool_member(obj, "active", &flag))
		gctl_resource_set_extra(res, "active", flag ? "true" : "false");
}

/*
 * parse_key:
 * @res: the resource
 * @obj: an SSH key
 *
 * GitHub and GitLab do not give the fingerprint.  It is computed as
 * `ssh-keygen -l` does.
 */
static void
parse_key(
	GctlResource *res,
	JsonObject   *obj
){
	g_auto(GStrv) parts = NULL;
	g_autofree guchar *blob = NULL;
	g_autofree gchar *digest_text = NULL;
	g_autofree gchar *shown = NULL;
	g_autoptr(GChecksum) sum = NULL;
	guint8 digest[32];
	const gchar *val;
	gsize len;

	val = json_string_member(obj, "fingerprint");
	if (val != NULL && val[0] != '\0') {
		gctl_resource_set_extra(res, "fingerprint", val);
		return;
	}

	/* "ssh-ed25519 AAAAC3... comment" */
	val = json_string_member(obj, "key");
	parts = g_strsplit(val != NULL ? val : "", " ", 3);
	if (g_strv_length(parts) < 2)
		return;
	blob = g_base64_decode(parts[1], &len);
	if (blob == NULL || len == 0)
		return;
	sum = g_checksum_new(G_CHECKSUM_SHA256);
	g_checksum_update(sum, blob, (gssize)len);
	len = sizeof digest;
	g_checksum_get_digest(sum, digest, &len);
	digest_text = g_base64_encode(digest, len);
	digest_text[strcspn(digest_text, "=")] = '\0';
	shown = g_strconcat("SHA256:", digest_text, NULL);
	gctl_resource_set_extra(res, "fingerprint", shown);
}

/**
 * parse_resource:
 * @obj: JSON object from a REST response
 * @kind: resource kind
 * @dialect: field-name dialect
 *
 * Maps REST JSON onto #GctlResource, accepting both snake_case REST
 * names and camelCase leftovers from older CLI parsers.
 *
 * The number is the one that the other verbs take: that in the
 * repository for a pull request or an issue, else the id.  A release or a
 * mirror without an id has the number -1, which is not printed.
 *
 * Returns: (transfer full): a resource
 */
static GctlResource *
parse_resource(
	JsonObject        *obj,
	GctlResourceKind   kind,
	GctlApiDialect     dialect
){
	GctlResource *res;
	g_autofree gchar *id = NULL;
	const gchar *val;
	gboolean flag;
	static const gchar *title_keys[] = { "title", "name", "tag_name", "tagName", NULL };
	/* never "url", which is an address in the API */
	static const gchar *url_keys[] = { "html_url", "web_url", NULL };
	static const gchar *created_keys[] = { "created_at", "createdAt", "published_at", "publishedAt", NULL };
	static const gchar *updated_keys[] = { "updated_at", "updatedAt", NULL };
	static const gchar *body_keys[] = { "body", "description", NULL };

	res = gctl_resource_new(kind);

	id = id_text(obj);
	if (kind == GCTL_RESOURCE_KIND_PR || kind == GCTL_RESOURCE_KIND_ISSUE)
		res->number = json_int_member(obj,
			dialect == GCTL_API_DIALECT_GITLAB ? "iid" : "number");
	if (res->number == 0 && id != NULL)
		res->number = g_ascii_strtoll(id, NULL, 10);
	/* GitLab's releases have none, and a mirror can have a name only */
	if (id == NULL && (kind == GCTL_RESOURCE_KIND_RELEASE ||
	                   kind == GCTL_RESOURCE_KIND_MIRROR))
		res->number = -1;

	val = first_string(obj, title_keys);
	if (val != NULL)
		gctl_resource_set_title(res, val);

	parse_people_and_state(res, obj);

	/* only GitLab says "merged" in the state */
	if (kind == GCTL_RESOURCE_KIND_PR &&
	    (json_member_is_set(obj, "merged_at") ||
	     (json_bool_member(obj, "merged", &flag) && flag)))
		gctl_resource_set_state(res, "merged");

	val = first_string(obj, url_keys);
	if (val == NULL && kind == GCTL_RESOURCE_KIND_RELEASE)
		val = nested_string(obj, "_links", "self");
	if (val != NULL)
		gctl_resource_set_url(res, val);

	val = first_string(obj, created_keys);
	if (val != NULL)
		gctl_resource_set_created_at(res, val);

	val = first_string(obj, updated_keys);
	if (val != NULL)
		gctl_resource_set_updated_at(res, val);

	val = first_string(obj, body_keys);
	if (val != NULL)
		gctl_resource_set_description(res, val);

	val = json_string_member(obj, "tag_name");
	if (val == NULL)
		val = json_string_member(obj, "tagName");
	if (val != NULL)
		gctl_resource_set_extra(res, "tag", val);

	val = nested_string(obj, "head", "ref");
	if (val == NULL)
		val = json_string_member(obj, "source_branch");
	if (val != NULL)
		gctl_resource_set_extra(res, "branch", val);

	switch (kind) {
	case GCTL_RESOURCE_KIND_CI:
		parse_ci(res, obj);
		break;
	case GCTL_RESOURCE_KIND_NOTIFICATION:
		parse_notification(res, obj);
		break;
	case GCTL_RESOURCE_KIND_WEBHOOK:
		parse_webhook(res, obj);
		break;
	case GCTL_RESOURCE_KIND_KEY:
		parse_key(res, obj);
		break;
	case GCTL_RESOURCE_KIND_LABEL:
		/* GitLab has a '#' before it, the others do not */
		val = json_string_member(obj, "color");
		if (val != NULL)
			gctl_resource_set_extra(res, "color",
				val[0] == '#' ? val + 1 : val);
		break;
	default:
		break;
	}

	val = json_string_member(obj, "interval");
	if (val != NULL)
		gctl_resource_set_extra(res, "interval", val);

	val = json_string_member(obj, "branch_filter");
	if (val == NULL)
		val = json_string_member(obj, "mirror_branch_regex");
	if (val != NULL && val[0] != '\0')
		gctl_resource_set_extra(res, "branch_filter", val);

	val = json_string_member(obj, "remote_address");
	if (val == NULL && kind == GCTL_RESOURCE_KIND_MIRROR)
		val = json_string_member(obj, "url");
	if (val != NULL)
		gctl_resource_set_url(res, val);

	val = json_string_member(obj, "remote_name");
	if (val != NULL) {
		if (gctl_resource_get_title(res) == NULL)
			gctl_resource_set_title(res, val);
		gctl_resource_set_extra(res, "mirror_id", val);
	}

	if (id != NULL) {
		gctl_resource_set_extra(res, "id", id);
		if (gctl_resource_get_extra(res, "mirror_id") == NULL)
			gctl_resource_set_extra(res, "mirror_id", id);
	}

	if (kind == GCTL_RESOURCE_KIND_MIRROR) {
		const gchar *err;

		gctl_resource_set_extra(res, "direction", "push");

		val = json_string_member(obj, "created");
		if (val != NULL && gctl_resource_get_created_at(res) == NULL)
			gctl_resource_set_created_at(res, val);

		val = json_string_member(obj, "last_update");
		if (val == NULL)
			val = json_string_member(obj, "last_update_at");
		if (val != NULL && gctl_resource_get_updated_at(res) == NULL)
			gctl_resource_set_updated_at(res, val);

		if (json_bool_member(obj, "sync_on_commit", &flag))
			gctl_resource_set_extra(res, "sync_on_commit",
				flag ? "true" : "false");

		if (json_bool_member(obj, "enabled", &flag))
			gctl_resource_set_extra(res, "enabled",
				flag ? "true" : "false");

		err = json_string_member(obj, "last_error");
		if (err != NULL && err[0] != '\0') {
			gctl_resource_set_extra(res, "last_error", err);
			if (dialect == GCTL_API_DIALECT_GITLAB)
				gctl_resource_set_state(res,
					json_string_member(obj, "update_status") != NULL
						? json_string_member(obj, "update_status")
						: "error");
			else
				gctl_resource_set_state(res, "error");
		} else {
			val = json_string_member(obj, "update_status");
			if (val != NULL)
				gctl_resource_set_state(res, val);
			else
				gctl_resource_set_state(res, "ok");
		}

		if (dialect == GCTL_API_DIALECT_GITEA) {
			gctl_resource_set_extra(res, "branch_filter", "(all)");
		} else if (dialect == GCTL_API_DIALECT_GITLAB) {
			val = json_string_member(obj, "mirror_branch_regex");
			if (val != NULL && val[0] != '\0')
				gctl_resource_set_extra(res, "branch_filter", val);
			else if (json_bool_member(obj, "only_protected_branches", &flag)
			         && flag)
				gctl_resource_set_extra(res, "branch_filter", "(protected)");
			else
				gctl_resource_set_extra(res, "branch_filter", "(all)");
		} else {
			val = json_string_member(obj, "branch_filter");
			if (val == NULL || val[0] == '\0')
				gctl_resource_set_extra(res, "branch_filter", "(all)");
			else
				gctl_resource_set_extra(res, "branch_filter", val);
		}
	}

	if (json_bool_member(obj, "draft", &flag) ||
	    json_bool_member(obj, "isDraft", &flag))
		gctl_resource_set_extra(res, "isDraft", flag ? "true" : "false");

	if (json_bool_member(obj, "prerelease", &flag) ||
	    json_bool_member(obj, "isPrerelease", &flag))
		gctl_resource_set_extra(res, "isPrerelease", flag ? "true" : "false");

	if (json_bool_member(obj, "private", &flag) &&
	    gctl_resource_get_state(res) == NULL)
		gctl_resource_set_state(res, flag ? "private" : "public");
	/* Forgejo and Gitea: for everybody with an account */
	if (kind == GCTL_RESOURCE_KIND_REPO &&
	    json_bool_member(obj, "internal", &flag) && flag &&
	    g_strcmp0(gctl_resource_get_state(res), "public") == 0)
		gctl_resource_set_state(res, "internal");

	return res;
}

/**
 * gctl_api_find_list: (skip)
 * @root: the root of an answer
 *
 * A list is an array, or an object with one, such as "workflow_runs".
 *
 * Returns: (transfer none) (nullable): the list, or %NULL if @root is none
 */
JsonArray *
gctl_api_find_list(JsonNode *root)
{
	JsonObject *obj;
	const gchar *wrappers[] = {
		"workflow_runs", "jobs", "items", "values", "data",
		"notifications", NULL
	};
	gint i;

	if (JSON_NODE_HOLDS_ARRAY(root))
		return json_node_get_array(root);

	if (!JSON_NODE_HOLDS_OBJECT(root))
		return NULL;

	obj = json_node_get_object(root);
	for (i = 0; wrappers[i] != NULL; i++) {
		JsonNode *node;

		if (!json_object_has_member(obj, wrappers[i]))
			continue;

		node = json_object_get_member(obj, wrappers[i]);
		if (JSON_NODE_HOLDS_ARRAY(node))
			return json_node_get_array(node);
	}

	return NULL;
}

/*
 * is_pr_issue:
 *
 * An issues endpoint entry is a pull request when it carries a
 * non-null "pull_request".  GitHub leaves the member out of plain
 * issues; Forgejo and Gitea send "pull_request": null on them.
 */
static gboolean
is_pr_issue(JsonObject *obj)
{
	return json_member_is_set(obj, "pull_request");
}

/**
 * gctl_api_parse_list:
 * @dialect: JSON dialect
 * @kind: resource kind
 * @raw_output: REST response body
 * @error: (nullable): error location
 *
 * Parses a JSON array or a wrapped object into resources.  Empty output
 * yields an empty array, and anything that is no list is an error.  The GitHub, Forgejo and
 * Gitea issues endpoints also return pull requests; entries with a
 * non-null "pull_request" are dropped when @kind is
 * %GCTL_RESOURCE_KIND_ISSUE.
 *
 * Returns: (transfer full) (element-type GctlResource) (nullable): array
 */
GPtrArray *
gctl_api_parse_list(
	GctlApiDialect     dialect,
	GctlResourceKind   kind,
	const gchar       *raw_output,
	GError           **error
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonArray *array;
	GPtrArray *results;
	guint i;
	guint len;
	const gchar *p;

	results = g_ptr_array_new_with_free_func(
		(GDestroyNotify)gctl_resource_free);

	if (raw_output == NULL || raw_output[0] == '\0')
		return results;

	p = raw_output;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p == '\0')
		return results;

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, raw_output, -1, error)) {
		g_ptr_array_unref(results);
		return NULL;
	}

	root = json_parser_get_root(parser);
	array = gctl_api_find_list(root);

	if (array == NULL) {
		g_set_error_literal(
			error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"Expected a JSON array in list output");
		g_ptr_array_unref(results);
		return NULL;
	}

	len = json_array_get_length(array);
	for (i = 0; i < len; i++) {
		JsonObject *obj;
		GctlResource *res;

		obj = json_array_get_object_element(array, i);
		if (obj == NULL)
			continue;

		if (kind == GCTL_RESOURCE_KIND_ISSUE &&
		    dialect != GCTL_API_DIALECT_GITLAB &&
		    is_pr_issue(obj))
			continue;

		res = parse_resource(obj, kind, dialect);
		g_ptr_array_add(results, res);
	}

	return results;
}

/**
 * gctl_api_make_request:
 * @forge_type: forge (selects default API origin)
 * @context: (nullable): supplies host, owner, repo, and optional api_base
 * @method: HTTP method
 * @path_tmpl: path template, possibly with a query string
 * @params: (nullable): expansion parameters
 * @body: (nullable): JSON body
 *
 * Expands @path_tmpl and joins it to the forge API origin.  When
 * @context carries an api_base override that origin is used instead
 * of the built-in default.
 *
 * Returns: (transfer full): a #GctlHttpRequest
 */
GctlHttpRequest *
gctl_api_make_request(
	GctlForgeType      forge_type,
	GctlForgeContext  *context,
	const gchar       *method,
	const gchar       *path_tmpl,
	GHashTable        *params,
	const gchar       *body
){
	g_autofree gchar *base = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *url = NULL;
	GctlHttpRequest *request;
	const gchar *host;
	const gchar *override;

	g_return_val_if_fail(method != NULL, NULL);
	g_return_val_if_fail(path_tmpl != NULL, NULL);

	host = (context != NULL) ? gctl_forge_context_get_host(context) : NULL;
	override = (context != NULL)
		? gctl_forge_context_get_api_base(context)
		: NULL;

	if (override != NULL && override[0] != '\0')
		base = g_strdup(override);
	else
		base = gctl_api_default_base(forge_type, host);

	path = gctl_api_expand_path(path_tmpl, context, params);
	url = gctl_api_url_join(base, path);

	request = gctl_http_request_new(method, url, body);
	gctl_http_request_set_host(request, host);
	return request;
}

/*
 * is_resource:
 * @obj: the answer to a request for one thing
 *
 * Returns: whether @obj has any of what names a thing on a forge
 */
static gboolean
is_resource(JsonObject *obj)
{
	static const gchar * const names[] = {
		"id", "number", "iid", "name", "title", "tag_name",
		"remote_name", "sha"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(names); i++) {
		if (json_object_has_member(obj, names[i]))
			return TRUE;
	}
	return FALSE;
}

/**
 * gctl_api_parse_get:
 * @dialect: JSON dialect
 * @kind: resource kind
 * @raw_output: REST response body
 * @error: (nullable): error location
 *
 * Parses a single JSON object.  A one-element array is accepted.
 *
 * Returns: (transfer full) (nullable): the resource
 */
GctlResource *
gctl_api_parse_get(
	GctlApiDialect     dialect,
	GctlResourceKind   kind,
	const gchar       *raw_output,
	GError           **error
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	const gchar *p;

	if (raw_output == NULL || raw_output[0] == '\0') {
		g_set_error_literal(
			error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"Empty API response");
		return NULL;
	}

	p = raw_output;
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p != '[' && *p != '{') {
		g_set_error(
			error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"Unexpected API output: %.*s", 80, raw_output);
		return NULL;
	}

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, raw_output, -1, error))
		return NULL;

	root = json_parser_get_root(parser);
	if (JSON_NODE_HOLDS_OBJECT(root) &&
	    is_resource(json_node_get_object(root)))
		return parse_resource(json_node_get_object(root), kind, dialect);

	if (JSON_NODE_HOLDS_ARRAY(root)) {
		JsonArray *array;
		JsonNode *first;

		array = json_node_get_array(root);
		if (json_array_get_length(array) == 0) {
			g_set_error_literal(
				error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
				"Empty JSON array in get output");
			return NULL;
		}

		first = json_array_get_element(array, 0);
		if (JSON_NODE_HOLDS_OBJECT(first) &&
		    is_resource(json_node_get_object(first)))
			return parse_resource(json_node_get_object(first),
			                      kind, dialect);
	}

	g_set_error_literal(
		error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
		"the answer does not describe what was asked for, so it may "
		"not come from the API of the forge");
	return NULL;
}
