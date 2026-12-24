/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-list.c - Lists that are complete
 *
 * A forge answers with one page, and knows only some of the filters.  This
 * is where the other pages are read, and where what the forge cannot
 * filter or sort is done, before the list is cut to the number wanted
 * (VENTURE #1007).
 */

#define GCTL_COMPILATION

#include "commands/gitctl-cmd-common-private.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* where a list that does not end is given up */
#define LIST_MAX_PAGES (1000)

/*
 * uses_gitea_api:
 * @forge_type: a forge
 *
 * Returns: whether it is Forgejo or Gitea
 */
static gboolean
uses_gitea_api(GctlForgeType forge_type)
{
	return forge_type == GCTL_FORGE_TYPE_FORGEJO ||
	       forge_type == GCTL_FORGE_TYPE_GITEA;
}

/*
 * put:
 * @params: the request parameters
 * @key: a name
 * @value: (transfer full): its value
 */
static void
put(
	GHashTable  *params,
	const gchar *key,
	gchar       *value
){
	g_hash_table_insert(params, g_strdup(key), value);
}

/* ── What was asked for ───────────────────────────────────────────── */

/*
 * check_choice:
 * @params: the request parameters
 * @key: one of them
 * @choices: (array zero-terminated=1): its values
 * @error: return location for a #GError
 *
 * Returns: %FALSE with @error set if @key has another value
 */
static gboolean
check_choice(
	GHashTable           *params,
	const gchar          *key,
	const gchar * const  *choices,
	GError              **error
){
	g_autofree gchar *shown = NULL;
	g_autofree gchar *known = NULL;
	const gchar *value;

	value = gctl_api_param(params, key);
	if (value == NULL || g_strv_contains(choices, value))
		return TRUE;

	shown = gctl_arg_for_message(value);
	known = g_strjoinv(", ", (gchar **)choices);
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		"--%s '%s' is not known here; it is one of: %s",
		key, shown, known);
	return FALSE;
}

/*
 * check_filters:
 * @forge_type: the forge
 * @kind: what is listed
 * @params: the request parameters
 * @error: return location for a #GError
 *
 * A forge ignores a filter that it does not understand, and the list
 * would look as if it were filtered.
 *
 * Returns: %FALSE with @error set
 */
static gboolean
check_filters(
	GctlForgeType      forge_type,
	GctlResourceKind   kind,
	GHashTable        *params,
	GError           **error
){
	static const gchar * const pr_states[] = {
		"open", "closed", "merged", "all", NULL
	};
	static const gchar * const issue_states[] = {
		"open", "closed", "all", NULL
	};
	static const gchar * const visibilities[] = {
		"public", "private", "internal", "all", NULL
	};
	static const gchar * const sorts[] = {
		"name", "created", "updated", "stars", NULL
	};

	switch (kind) {
	case GCTL_RESOURCE_KIND_PR:
	case GCTL_RESOURCE_KIND_ISSUE:
		/* GitLab's own word for it */
		if (g_strcmp0(gctl_api_param(params, "state"), "opened") == 0)
			put(params, "state", g_strdup("open"));
		return check_choice(params, "state",
			kind == GCTL_RESOURCE_KIND_PR ? pr_states : issue_states,
			error);
	case GCTL_RESOURCE_KIND_REPO:
		if (!check_choice(params, "visibility", visibilities, error) ||
		    !check_choice(params, "sort", sorts, error))
			return FALSE;
		/* its repositories do not say it, and only one list asks */
		if (forge_type == GCTL_FORGE_TYPE_GITLAB &&
		    gctl_api_param(params, "language") != NULL &&
		    gctl_api_param(params, "owner") != NULL) {
			g_set_error_literal(error, GCTL_ERROR,
				GCTL_ERROR_INVALID_ARGS,
				"GitLab can filter by --language only in the "
				"list of your own repositories, without an owner");
			return FALSE;
		}
		return TRUE;
	default:
		return TRUE;
	}
}

/* ── Filters ──────────────────────────────────────────────────────── */

/*
 * is_set:
 * @obj: a JSON object
 * @name: a member
 *
 * Returns: whether @obj has @name, and it is not null
 */
static gboolean
is_set(
	JsonObject  *obj,
	const gchar *name
){
	JsonNode *node;

	node = json_object_get_member(obj, name);
	return node != NULL && !JSON_NODE_HOLDS_NULL(node);
}

/*
 * is_true:
 * @obj: a JSON object
 * @name: a member
 *
 * Returns: whether @name is true
 */
static gboolean
is_true(
	JsonObject  *obj,
	const gchar *name
){
	JsonNode *node;

	node = json_object_get_member(obj, name);
	return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	       json_node_get_value_type(node) == G_TYPE_BOOLEAN &&
	       json_node_get_boolean(node);
}

/*
 * text_of:
 * @node: (nullable): a string, or an object
 * @names: (array zero-terminated=1): members that name the object
 *
 * Returns: (transfer none) (nullable): the string, or the first member
 *     that is one
 */
static const gchar *
text_of(
	JsonNode             *node,
	const gchar * const  *names
){
	guint i;

	if (node == NULL)
		return NULL;
	if (JSON_NODE_HOLDS_VALUE(node))
		return json_node_get_value_type(node) == G_TYPE_STRING
			? json_node_get_string(node) : NULL;
	if (!JSON_NODE_HOLDS_OBJECT(node))
		return NULL;
	for (i = 0; names[i] != NULL; i++) {
		JsonNode *member;

		member = json_object_get_member(
			json_node_get_object(node), names[i]);
		if (member != NULL && JSON_NODE_HOLDS_VALUE(member) &&
		    json_node_get_value_type(member) == G_TYPE_STRING)
			return json_node_get_string(member);
	}
	return NULL;
}

static const gchar * const user_names[] = { "login", "username", NULL };
static const gchar * const label_names[] = { "name", NULL };

/*
 * list_has:
 * @obj: a JSON object
 * @name: a member with a list
 * @names: (array zero-terminated=1): what names an object in it
 * @wanted: what to look for
 * @fold: whether upper and lower case are the same
 *
 * Returns: whether @wanted is in the list
 */
static gboolean
list_has(
	JsonObject           *obj,
	const gchar          *name,
	const gchar * const  *names,
	const gchar          *wanted,
	gboolean              fold
){
	JsonNode *node;
	JsonArray *list;
	guint i;

	node = json_object_get_member(obj, name);
	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return FALSE;
	list = json_node_get_array(node);
	for (i = 0; i < json_array_get_length(list); i++) {
		const gchar *text;

		text = text_of(json_array_get_element(list, i), names);
		if (text != NULL && (fold
		        ? g_ascii_strcasecmp(text, wanted) == 0
		        : strcmp(text, wanted) == 0))
			return TRUE;
	}
	return FALSE;
}

/*
 * matches_people_and_labels:
 * @obj: a pull request or an issue
 * @forge_type: the forge; GitHub's labels are the same in any case
 * @params: the request parameters
 *
 * Returns: whether @obj is by the author, for the assignee and has every
 *     one of the labels
 */
static gboolean
matches_people_and_labels(
	JsonObject    *obj,
	GctlForgeType  forge_type,
	GHashTable    *params
){
	const gchar *author;
	const gchar *assignee;
	const gchar *label;

	author = gctl_api_param(params, "author");
	if (author != NULL) {
		const gchar *by;

		by = text_of(json_object_get_member(obj, "user"), user_names);
		if (by == NULL)
			by = text_of(json_object_get_member(obj, "author"),
			             user_names);
		if (by == NULL || g_ascii_strcasecmp(by, author) != 0)
			return FALSE;
	}

	assignee = gctl_api_param(params, "assignee");
	if (assignee != NULL &&
	    !list_has(obj, "assignees", user_names, assignee, TRUE)) {
		const gchar *to;

		to = text_of(json_object_get_member(obj, "assignee"),
		             user_names);
		if (to == NULL || g_ascii_strcasecmp(to, assignee) != 0)
			return FALSE;
	}

	label = gctl_api_param(params, "label");
	if (label != NULL) {
		g_auto(GStrv) wanted = NULL;
		guint i;

		wanted = g_strsplit(label, ",", -1);
		for (i = 0; wanted[i] != NULL; i++) {
			g_strstrip(wanted[i]);
			if (wanted[i][0] != '\0' &&
			    !list_has(obj, "labels", label_names, wanted[i],
			              forge_type == GCTL_FORGE_TYPE_GITHUB))
				return FALSE;
		}
	}
	return TRUE;
}

/*
 * matches_repo:
 * @obj: a repository
 * @forge_type: the forge
 * @params: the request parameters
 *
 * Returns: whether @obj has the visibility, the language and the topic
 */
static gboolean
matches_repo(
	JsonObject    *obj,
	GctlForgeType  forge_type,
	GHashTable    *params
){
	const gchar *wanted;

	wanted = gctl_api_param(params, "visibility");
	if (wanted != NULL && strcmp(wanted, "all") != 0) {
		const gchar *visibility;

		visibility = text_of(json_object_get_member(obj, "visibility"),
		                     label_names);
		if (visibility == NULL)
			visibility = is_true(obj, "private") ? "private"
				: is_true(obj, "internal") ? "internal"
				: "public";
		if (strcmp(visibility, wanted) != 0)
			return FALSE;
	}

	wanted = gctl_api_param(params, "topic");
	if (wanted != NULL && !list_has(obj, "topics", label_names, wanted, TRUE))
		return FALSE;

	wanted = gctl_api_param(params, "language");
	if (wanted != NULL && forge_type != GCTL_FORGE_TYPE_GITLAB) {
		const gchar *language;

		language = text_of(json_object_get_member(obj, "language"),
		                   label_names);
		if (language == NULL ||
		    g_ascii_strcasecmp(language, wanted) != 0)
			return FALSE;
	}
	return TRUE;
}

/*
 * is_wanted:
 * @node: an entry of the list
 * @forge_type: the forge
 * @kind: what is listed
 * @params: the request parameters
 *
 * The forge had the filters too, as far as it knows them.  They are
 * applied again where a forge, or an older version of it, ignores one
 * without a word.
 *
 * Returns: whether @node belongs in the list
 */
static gboolean
is_wanted(
	JsonNode         *node,
	GctlForgeType     forge_type,
	GctlResourceKind  kind,
	GHashTable       *params
){
	JsonObject *obj;

	if (!JSON_NODE_HOLDS_OBJECT(node))
		return FALSE;
	obj = json_node_get_object(node);

	switch (kind) {
	case GCTL_RESOURCE_KIND_PR:
		/* merged ones are closed ones, except on GitLab */
		if (g_strcmp0(gctl_api_param(params, "state"), "merged") == 0 &&
		    forge_type != GCTL_FORGE_TYPE_GITLAB &&
		    !is_set(obj, "merged_at") && !is_true(obj, "merged"))
			return FALSE;
		return matches_people_and_labels(obj, forge_type, params);
	case GCTL_RESOURCE_KIND_ISSUE:
		/* these have the pull requests in the list of issues */
		if (forge_type != GCTL_FORGE_TYPE_GITLAB &&
		    is_set(obj, "pull_request"))
			return FALSE;
		/* the others know "none" and "*" as well */
		return !uses_gitea_api(forge_type) ||
		       matches_people_and_labels(obj, forge_type, params);
	case GCTL_RESOURCE_KIND_REPO:
		return matches_repo(obj, forge_type, params);
	default:
		return TRUE;
	}
}

/*
 * filters_here:
 * @forge_type: the forge
 * @kind: what is listed
 * @params: the request parameters
 *
 * Returns: whether is_wanted() may leave something out, so that a page as
 *     long as the list wanted is not enough
 */
static gboolean
filters_here(
	GctlForgeType     forge_type,
	GctlResourceKind  kind,
	GHashTable       *params
){
	switch (kind) {
	case GCTL_RESOURCE_KIND_PR:
		return gctl_api_param(params, "author") != NULL ||
		       gctl_api_param(params, "assignee") != NULL ||
		       gctl_api_param(params, "label") != NULL ||
		       g_strcmp0(gctl_api_param(params, "state"), "merged") == 0;
	case GCTL_RESOURCE_KIND_ISSUE:
		return forge_type == GCTL_FORGE_TYPE_GITHUB ||
		       (uses_gitea_api(forge_type) &&
		        (gctl_api_param(params, "author") != NULL ||
		         gctl_api_param(params, "assignee") != NULL ||
		         gctl_api_param(params, "label") != NULL));
	case GCTL_RESOURCE_KIND_REPO:
		return gctl_api_param(params, "visibility") != NULL ||
		       gctl_api_param(params, "topic") != NULL ||
		       gctl_api_param(params, "language") != NULL;
	default:
		return FALSE;
	}
}

/* ── Order ────────────────────────────────────────────────────────── */

/*
 * sorts_here:
 * @forge_type: the forge
 * @kind: what is listed
 * @params: the request parameters
 *
 * Returns: whether the forge cannot sort as asked, so that the whole list
 *     is needed
 */
static gboolean
sorts_here(
	GctlForgeType     forge_type,
	GctlResourceKind  kind,
	GHashTable       *params
){
	const gchar *sort;

	sort = gctl_api_param(params, "sort");
	if (kind != GCTL_RESOURCE_KIND_REPO || sort == NULL)
		return FALSE;
	return uses_gitea_api(forge_type) ||
	       (forge_type == GCTL_FORGE_TYPE_GITHUB &&
	        strcmp(sort, "stars") == 0);
}

/*
 * number_for_order:
 * @obj: a repository
 * @sort: "created", "updated" or "stars"
 *
 * Returns: a number that is greater for what comes first
 */
static gint64
number_for_order(
	JsonObject  *obj,
	const gchar *sort
){
	g_autoptr(GDateTime) when = NULL;
	const gchar *text;

	if (strcmp(sort, "stars") == 0) {
		const gchar *name;

		name = json_object_has_member(obj, "stargazers_count")
			? "stargazers_count" : "stars_count";
		return json_object_get_int_member_with_default(obj, name, 0);
	}
	text = text_of(json_object_get_member(obj,
		strcmp(sort, "created") == 0 ? "created_at" : "updated_at"),
		label_names);
	when = text != NULL ? g_date_time_new_from_iso8601(text, NULL) : NULL;
	return when != NULL ? g_date_time_to_unix(when) : 0;
}

/*
 * compare_repos:
 * @a: a #JsonNode with a repository
 * @b: another
 * @data: the order, as for --sort
 *
 * A #GCompareDataFunc.  Names go from A to Z, the rest from the latest or
 * the most.
 */
static gint
compare_repos(
	gconstpointer a,
	gconstpointer b,
	gpointer      data
){
	JsonObject *first;
	JsonObject *second;
	const gchar *sort;
	gint64 x;
	gint64 y;

	first = json_node_get_object(*(JsonNode * const *)a);
	second = json_node_get_object(*(JsonNode * const *)b);
	sort = (const gchar *)data;
	if (strcmp(sort, "name") == 0) {
		const gchar *one;
		const gchar *two;

		one = text_of(json_object_get_member(first, "name"),
		              label_names);
		two = text_of(json_object_get_member(second, "name"),
		              label_names);
		return g_ascii_strcasecmp(one != NULL ? one : "",
		                          two != NULL ? two : "");
	}
	x = number_for_order(first, sort);
	y = number_for_order(second, sort);
	return x < y ? 1 : x > y ? -1 : 0;
}

/* ── Pages ────────────────────────────────────────────────────────── */

/*
 * read_page:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @request: the request for the page
 * @page: (out): what the answer says about other pages
 * @out_parser: (out) (transfer full): the owner of the list
 * @error: return location for a #GError
 *
 * Returns: (transfer none) (nullable): the list; %NULL with @error set, or
 *     without it in a dry run and for a 204 or a null
 */
static JsonArray *
read_page(
	GctlApp           *app,
	GctlForge         *forge,
	GctlHttpRequest   *request,
	GctlHttpPage      *page,
	JsonParser       **out_parser,
	GError           **error
){
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(JsonParser) parser = NULL;
	const gchar *text;
	JsonNode *root;
	JsonArray *list;

	result = gctl_http_client_send_for_page(
		gctl_app_get_http_client(app), request,
		gctl_forge_get_forge_type(forge), page, error);
	if (result == NULL)
		return NULL;
	if (gctl_command_result_get_exit_code(result) != 0) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			gctl_command_result_get_stderr(result));
		return NULL;
	}

	text = gctl_command_result_get_stdout(result);
	if (gctl_app_get_dry_run(app) ||
	    page->status == 204)
		return NULL;
	/* an empty list is "[]"; no answer at all is not the end of one */
	if (text == NULL || text[strspn(text, " \t\r\n")] == '\0') {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"the answer is empty and not a list, so the list is "
			"not complete");
		return NULL;
	}

	/* a sign-in page with 200 is no empty list */
	parser = json_parser_new();
	root = json_parser_load_from_data(parser, text, -1, NULL)
		? json_parser_get_root(parser) : NULL;
	if (root != NULL && JSON_NODE_HOLDS_NULL(root))
		return NULL;
	list = root != NULL ? gctl_api_find_list(root) : NULL;
	if (list == NULL) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"the answer is not a list, so it may not come from the "
			"API of the forge (a sign-in page, or a wrong api_url)");
		return NULL;
	}
	if (page->total < 0 && JSON_NODE_HOLDS_OBJECT(root))
		page->total = json_object_get_int_member_with_default(
			json_node_get_object(root), "total_count", -1);
	*out_parser = (JsonParser *)g_steal_pointer(&parser);
	return list;
}

/*
 * is_last_page:
 * @page: what the answer says about other pages
 * @n: the number of entries on this page
 * @size: the number asked for
 * @seen: the number of entries on all pages so far
 *
 * A server may give less than it was asked for, and says so in one of two
 * headers.
 *
 * Returns: whether the list ends with this page
 */
static gboolean
is_last_page(
	const GctlHttpPage *page,
	guint               n,
	guint               size,
	gint64              seen
){
	if (n == 0)
		return TRUE;
	if (page->has_links)
		return !page->has_next;
	return page->total >= 0 ? seen >= page->total : n < size;
}

GPtrArray *
gctl_cmd_fetch_endpoint(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	const gchar       *endpoint,
	GError           **error
){
	g_autoptr(GPtrArray) found = NULL;
	GctlForgeType forge_type;
	guint page_number;
	guint size;

	forge_type = gctl_forge_get_forge_type(forge);
	size = uses_gitea_api(forge_type) ? 50 : 100;
	found = g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref);
	for (page_number = 1; page_number <= LIST_MAX_PAGES; page_number++) {
		g_autoptr(GctlHttpRequest) request = NULL;
		g_autoptr(JsonParser) parser = NULL;
		g_autoptr(GError) page_error = NULL;
		g_autofree gchar *path = NULL;
		GctlHttpPage page;
		JsonArray *list;
		guint n;
		guint i;

		path = g_strdup_printf("%s?%s=%u&page=%u", endpoint,
			uses_gitea_api(forge_type) ? "limit" : "per_page",
			size, page_number);
		request = gctl_api_make_request(forge_type, context, "GET",
		                                path, NULL, NULL);
		list = read_page(app, forge, request, &page, &parser,
		                 &page_error);
		if (page_error != NULL) {
			g_propagate_error(error,
				(GError *)g_steal_pointer(&page_error));
			return NULL;
		}
		n = list != NULL ? json_array_get_length(list) : 0;
		/* the whole list again: Forgejo has no pages for some */
		if (page_number > 1 && n > 0 && !page.has_links &&
		    page.total < 0 && json_node_equal(
		        json_array_get_element(list, 0),
		        (JsonNode *)g_ptr_array_index(found, 0)))
			return (GPtrArray *)g_steal_pointer(&found);
		for (i = 0; i < n; i++)
			g_ptr_array_add(found, json_node_copy(
				json_array_get_element(list, i)));
		if (is_last_page(&page, n, size, (gint64)found->len))
			return (GPtrArray *)g_steal_pointer(&found);
	}
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
		"the list does not end after %d pages", LIST_MAX_PAGES);
	return NULL;
}

GPtrArray *
gctl_cmd_fetch_list(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GHashTable        *params,
	GError           **error
){
	g_autoptr(GPtrArray) found = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;
	GctlForgeType forge_type;
	JsonArray *all;
	const gchar *limit_text;
	const gchar *owner;
	const gchar *sort;
	gboolean may_be_user;
	gboolean sorts;
	gint64 limit;
	gint64 seen;
	guint size;
	guint page_number;
	guint i;

	if (gctl_app_get_http_client(app) == NULL) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_GENERAL,
			"application not properly initialized");
		return NULL;
	}

	forge_type = gctl_forge_get_forge_type(forge);
	limit_text = gctl_api_param(params, "limit");
	limit = limit_text != NULL
		? g_ascii_strtoll(limit_text, NULL, 10) : G_MAXINT64;
	if (limit < 1) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
			"--limit must be 1 or more");
		return NULL;
	}
	if (!gctl_cmd_check_target(context, kind, GCTL_VERB_LIST, params,
	                           error) ||
	    !check_filters(forge_type, kind, params, error))
		return NULL;

	/*
	 * The size stays the same for every page, as it decides where the
	 * second one begins.  Forgejo and Gitea give no more than 50 in
	 * their default settings, the others 100.
	 */
	size = uses_gitea_api(forge_type) ? 50 : 100;
	sorts = sorts_here(forge_type, kind, params);
	if (limit < (gint64)size && !sorts &&
	    !filters_here(forge_type, kind, params))
		size = (guint)limit;
	put(params, "limit", g_strdup_printf("%u", size));

	/* GitLab has a list for groups and one for users */
	owner = kind == GCTL_RESOURCE_KIND_REPO
		? gctl_api_param(params, "owner") : NULL;
	may_be_user = owner != NULL && forge_type == GCTL_FORGE_TYPE_GITLAB &&
		strchr(owner, '/') == NULL;
	if (may_be_user && !gctl_cmd_owner_is_org(owner)) {
		put(params, "is_user", g_strdup("true"));
		may_be_user = FALSE;
	}
	if (owner != NULL && forge_type == GCTL_FORGE_TYPE_GITHUB)
		g_printerr("note: GitHub lists only the public repositories of "
		           "an owner; 'repo list' without one has your private "
		           "ones\n");

	found = g_ptr_array_new_with_free_func((GDestroyNotify)json_node_unref);
	seen = 0;
	for (page_number = 1; ; page_number++) {
		g_autoptr(GctlHttpRequest) request = NULL;
		g_autoptr(JsonParser) parser = NULL;
		g_autoptr(GError) page_error = NULL;
		GctlHttpPage page;
		JsonArray *list;
		guint n;

		if (page_number > LIST_MAX_PAGES) {
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"the list does not end after %d pages",
				LIST_MAX_PAGES);
			return NULL;
		}
		if (page_number > 1)
			put(params, "page", g_strdup_printf("%u", page_number));
		request = gctl_forge_build_request(forge, kind, GCTL_VERB_LIST,
			context, params, error);
		if (request == NULL)
			return NULL;
		list = read_page(app, forge, request, &page, &parser,
		                 &page_error);
		if (page_error != NULL && may_be_user && page_number == 1 &&
		    page.status == 404) {
			put(params, "is_user", g_strdup("true"));
			may_be_user = FALSE;
			page_number = 0;
			continue;
		}
		if (page_error != NULL) {
			g_propagate_error(error,
				(GError *)g_steal_pointer(&page_error));
			return NULL;
		}
		n = list != NULL ? json_array_get_length(list) : 0;
		for (i = 0; i < n; i++) {
			JsonNode *node;

			node = json_array_get_element(list, i);
			if (is_wanted(node, forge_type, kind, params))
				g_ptr_array_add(found, json_node_copy(node));
		}
		seen += n;

		if ((!sorts && (gint64)found->len >= limit) ||
		    is_last_page(&page, n, size, seen))
			break;
	}

	sort = gctl_api_param(params, "sort");
	if (sorts)
		g_ptr_array_sort_with_data(found, compare_repos,
		                           (gpointer)sort);

	all = json_array_new();
	for (i = 0; i < found->len && (gint64)i < limit; i++)
		json_array_add_element(all, json_node_copy(
			(JsonNode *)g_ptr_array_index(found, i)));
	root = json_node_init_array(json_node_alloc(), all);
	json_array_unref(all);
	text = json_to_string(root, FALSE);
	return gctl_forge_parse_list_output(forge, kind, text, error);
}
