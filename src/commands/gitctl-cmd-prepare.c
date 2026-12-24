/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-prepare.c - What a request needs that the user did not say
 *
 * Some forges name a thing by an id where the user gives a name, and have
 * their own idea of a colour or a draft.  This is where the difference is
 * looked up or filled in, before the forge's module builds the request.
 */

#define GCTL_COMPILATION

#include "commands/gitctl-cmd-common-private.h"

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <string.h>

/* a page of labels, and where a list that does not end is given up */
#define LABEL_PAGE_SIZE 50
#define LABEL_MAX_PAGES 100

/* the grey GitHub gives a label without a colour */
#define DEFAULT_LABEL_COLOR "ededed"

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

/*
 * get_json:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the forge context
 * @endpoint: what to ask for
 * @what: what is looked up, for the message
 * @out_parser: (out) (transfer full) (nullable): owner of the answer;
 *     %NULL in a dry run
 * @error: return location for a #GError
 *
 * Sends the GET of a lookup.  The message says that nothing was changed,
 * as the request the lookup is for was not sent.
 *
 * Returns: %FALSE with @error set
 */
static gboolean
get_json(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	const gchar       *endpoint,
	const gchar       *what,
	JsonParser       **out_parser,
	GError           **error
){
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) send_error = NULL;

	*out_parser = NULL;
	result = gctl_cmd_api_call(app, forge, context, "GET", endpoint, NULL,
	                           &send_error);
	if (result == NULL || gctl_command_result_get_exit_code(result) != 0) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"could not look up %s; nothing was changed: %s", what,
			result != NULL ? gctl_command_result_get_stderr(result)
			               : send_error->message);
		return FALSE;
	}
	if (gctl_app_get_dry_run(app))
		return TRUE;

	parser = json_parser_new();
	if (!json_parser_load_from_data(parser,
	        gctl_command_result_get_stdout(result), -1, NULL) ||
	    json_parser_get_root(parser) == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"could not look up %s; nothing was changed: the answer "
			"is not JSON", what);
		return FALSE;
	}
	*out_parser = (JsonParser *)g_steal_pointer(&parser);
	return TRUE;
}

/*
 * object_member:
 * @node: (nullable): a JSON node
 * @name: a member
 * @type: %G_TYPE_INT64 or %G_TYPE_STRING
 *
 * Returns: (transfer none) (nullable): the member of that type, or %NULL
 */
static JsonNode *
object_member(
	JsonNode    *node,
	const gchar *name,
	GType        type
){
	JsonNode *member;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return NULL;
	member = json_object_get_member(json_node_get_object(node), name);
	if (member == NULL || !JSON_NODE_HOLDS_VALUE(member) ||
	    json_node_get_value_type(member) != type)
		return NULL;
	return member;
}

/*
 * is_same_in_any_case:
 * @wanted: a label name from the command line
 * @found: one from the forge
 *
 * Returns: %TRUE if both are the same but for upper and lower case
 */
static gboolean
is_same_in_any_case(
	const gchar *wanted,
	const gchar *found
){
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;

	if (!g_utf8_validate(wanted, -1, NULL))
		return FALSE;
	a = g_utf8_casefold(wanted, -1);
	b = g_utf8_casefold(found, -1);
	return strcmp(a, b) == 0;
}

/*
 * find_labels:
 * @forge_type: the forge; GitHub's labels are the same in any case
 * @list: a page of labels
 * @names: the names wanted
 * @ids: the id of each name, 0 while it is not known
 *
 * Fills in the ids of the labels on this page.  A name has to match
 * exactly: "7" is the label with that name and never the one with that id.
 */
static void
find_labels(
	GctlForgeType       forge_type,
	JsonArray          *list,
	const gchar *const *names,
	gint64             *ids
){
	guint i;
	guint n;

	for (i = 0; i < json_array_get_length(list); i++) {
		JsonNode *item;
		JsonNode *name;
		JsonNode *id;

		item = json_array_get_element(list, i);
		name = object_member(item, "name", G_TYPE_STRING);
		id = object_member(item, "id", G_TYPE_INT64);
		if (name == NULL || id == NULL)
			continue;
		for (n = 0; names[n] != NULL; n++) {
			const gchar *found;

			found = json_node_get_string(name);
			if (ids[n] == 0 && (strcmp(names[n], found) == 0 ||
			    (forge_type == GCTL_FORGE_TYPE_GITHUB &&
			     is_same_in_any_case(names[n], found))))
				ids[n] = json_node_get_int(id);
		}
	}
}

/*
 * look_up_labels:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the repository
 * @label: label names, separated by commas, or a single one
 * @is_list: whether a comma in @label separates names
 * @error: return location for a #GError
 *
 * Forgejo and Gitea take labels by id.  GitHub and GitLab take the names
 * of a list, but make a new label of one that they do not know, so those
 * are looked up as well.  On Forgejo and Gitea a label can be the
 * repository's or, for @is_list, its organization's.
 *
 * Returns: (transfer full) (nullable): the ids, separated by commas, or
 *     %NULL with @error set if a label does not exist
 */
static gchar *
look_up_labels(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	const gchar       *label,
	gboolean           is_list,
	GError           **error
){
	const gchar *lists[] = {
		"/repos/{owner}/{repo}/labels", "/orgs/{owner}/labels"
	};
	const gchar *size_name;
	GctlForgeType forge_type;
	g_auto(GStrv) names = NULL;
	g_autofree gint64 *ids = NULL;
	g_autoptr(GString) found = NULL;
	guint n_names;
	guint n_lists;
	guint which;
	guint page;
	guint i;

	forge_type = gctl_forge_get_forge_type(forge);
	size_name = uses_gitea_api(forge_type) ? "limit" : "per_page";
	if (forge_type == GCTL_FORGE_TYPE_GITLAB)
		lists[0] = "/projects/{project}/labels";

	names = g_strsplit(label, is_list ? "," : "\n", -1);
	n_names = 0;
	for (i = 0; names[i] != NULL; i++) {
		if (is_list)
			g_strstrip(names[i]);
		if (names[i][0] == '\0')
			g_free(names[i]);
		else
			names[n_names++] = names[i];
	}
	names[n_names] = NULL;
	if (n_names == 0)
		return g_strdup("");

	ids = g_new0(gint64, n_names);
	n_lists = is_list && uses_gitea_api(forge_type) ? 2 : 1;
	for (which = 0; which < n_lists; which++) {
		for (page = 1; page <= LABEL_MAX_PAGES; page++) {
			g_autofree gchar *endpoint = NULL;
			g_autoptr(JsonParser) parser = NULL;
			JsonNode *root;

			for (i = 0; i < n_names && ids[i] != 0; i++)
				;
			if (i == n_names)
				break;
			endpoint = g_strdup_printf("%s?%s=%d&page=%u",
				lists[which], size_name, LABEL_PAGE_SIZE, page);
			/* a user has no labels: that is no error */
			if (!get_json(app, forge, context, endpoint,
			              "the labels", &parser,
			              which == 0 ? error : NULL)) {
				if (which == 0)
					return NULL;
				break;
			}
			if (parser == NULL) {
				/* the others get the names of a list */
				if (!is_list || uses_gitea_api(forge_type))
					g_printerr("note: LABEL_ID below stands "
					           "for the id from the lookup "
					           "above\n");
				return g_strdup("LABEL_ID");
			}
			root = json_parser_get_root(parser);
			if (!JSON_NODE_HOLDS_ARRAY(root) ||
			    json_array_get_length(json_node_get_array(root)) == 0)
				break;
			find_labels(forge_type, json_node_get_array(root),
				(const gchar *const *)names, ids);
		}
	}

	found = g_string_new(NULL);
	for (i = 0; i < n_names; i++) {
		if (ids[i] == 0) {
			g_autofree gchar *shown = NULL;

			shown = gctl_arg_for_message(names[i]);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
				"there is no label '%s'; nothing was changed",
				shown);
			return NULL;
		}
		g_string_append_printf(found, "%s%" G_GINT64_FORMAT,
			i > 0 ? "," : "", ids[i]);
	}
	return g_strdup(found->str);
}

/*
 * look_up_users:
 * @app: the #GctlApp instance
 * @forge: the GitLab module
 * @context: the repository
 * @users: user names, separated by commas
 * @error: return location for a #GError
 *
 * GitLab takes assignees by id.
 *
 * Returns: (transfer full) (nullable): the ids, separated by commas, or
 *     %NULL with @error set if there is no such user
 */
static gchar *
look_up_users(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	const gchar       *users,
	GError           **error
){
	g_auto(GStrv) names = NULL;
	g_autoptr(GString) found = NULL;
	guint i;

	found = g_string_new(NULL);
	names = g_strsplit(users, ",", -1);
	for (i = 0; names[i] != NULL; i++) {
		g_autoptr(GString) endpoint = NULL;
		g_autoptr(JsonParser) parser = NULL;
		g_autofree gchar *shown = NULL;
		JsonNode *root;
		JsonNode *id;

		g_strstrip(names[i]);
		if (names[i][0] == '\0')
			continue;
		endpoint = g_string_new("/users");
		gctl_api_append_query(endpoint, "username", names[i]);
		if (!get_json(app, forge, context, endpoint->str, "the user",
		              &parser, error))
			return NULL;
		if (parser == NULL) {
			g_printerr("note: USER_ID below stands for the id from "
			           "the lookup above\n");
			return g_strdup("USER_ID");
		}
		root = json_parser_get_root(parser);
		id = JSON_NODE_HOLDS_ARRAY(root) &&
		     json_array_get_length(json_node_get_array(root)) == 1
			? object_member(json_array_get_element(
			      json_node_get_array(root), 0), "id", G_TYPE_INT64)
			: NULL;
		if (id == NULL) {
			shown = gctl_arg_for_message(names[i]);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
				"there is no user '%s'; nothing was changed",
				shown);
			return NULL;
		}
		g_string_append_printf(found, "%s%" G_GINT64_FORMAT,
			found->len > 0 ? "," : "", json_node_get_int(id));
	}
	return g_strdup(found->str);
}

/*
 * prepare_release_delete:
 * @app: the #GctlApp instance
 * @forge: the GitHub module
 * @context: the repository
 * @params: the request parameters; "number" becomes the release's id
 * @error: return location for a #GError
 *
 * GitHub deletes a release by id only, and a tag such as 2024 is the id
 * of another one (VENTURE #1006).
 *
 * Returns: %FALSE with @error set
 */
static gboolean
prepare_release_delete(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GHashTable        *params,
	GError           **error
){
	g_autofree gchar *tag = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *id;
	JsonNode *name;

	tag = gctl_api_percent_encode(gctl_api_param(params, "tag"));
	endpoint = g_strconcat("/repos/{owner}/{repo}/releases/tags/", tag,
	                       NULL);
	if (!get_json(app, forge, context, endpoint, "the release", &parser,
	              error))
		return FALSE;
	if (parser == NULL) {
		g_printerr("note: RELEASE_ID below stands for the id from the "
		           "lookup above\n");
		put(params, "number", g_strdup("RELEASE_ID"));
		return TRUE;
	}

	/* deleting cannot be undone: the answer has to be about this tag */
	id = object_member(json_parser_get_root(parser), "id", G_TYPE_INT64);
	name = object_member(json_parser_get_root(parser), "tag_name",
	                     G_TYPE_STRING);
	if (id == NULL || name == NULL ||
	    g_strcmp0(json_node_get_string(name),
	              gctl_api_param(params, "tag")) != 0) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"the answer does not name the release with this tag; "
			"nothing was deleted");
		return FALSE;
	}
	put(params, "number", g_strdup_printf("%" G_GINT64_FORMAT,
		json_node_get_int(id)));
	return TRUE;
}

/*
 * prepare_label_color:
 * @forge_type: the forge
 * @params: the request parameters
 *
 * GitHub wants "ff0000" and may go without; the others want "#ff0000".
 * Not all of them know the short form "f00", so it is written out.
 * What is no hexadecimal number is left for the forge to judge: GitLab
 * knows names of colours.
 */
static void
prepare_label_color(
	GctlForgeType  forge_type,
	GHashTable    *params
){
	const gchar *color;
	const gchar *mark;
	gsize len;

	color = gctl_api_param(params, "color");
	if (color == NULL && forge_type == GCTL_FORGE_TYPE_GITHUB)
		return;
	if (color == NULL)
		color = DEFAULT_LABEL_COLOR;
	if (color[0] == '#')
		color++;
	len = strlen(color);
	if ((len != 3 && len != 6) ||
	    strspn(color, G_CSET_DIGITS "abcdefABCDEF") != len)
		return;
	mark = forge_type == GCTL_FORGE_TYPE_GITHUB ? "" : "#";
	if (len == 3)
		put(params, "color", g_strdup_printf("%s%c%c%c%c%c%c", mark,
			color[0], color[0], color[1], color[1], color[2],
			color[2]));
	else
		put(params, "color", g_strconcat(mark, color, NULL));
}

/*
 * current_branch:
 *
 * Returns: (transfer full) (nullable): the branch that is checked out
 */
static gchar *
current_branch(void)
{
	g_autoptr(GSubprocess) git = NULL;
	g_autofree gchar *out = NULL;

	git = g_subprocess_new(
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
		NULL, "git", "symbolic-ref", "--short", "-q", "HEAD", NULL);
	if (git == NULL ||
	    !g_subprocess_communicate_utf8(git, NULL, NULL, &out, NULL, NULL) ||
	    !g_subprocess_get_successful(git) || out == NULL)
		return NULL;
	g_strchomp(out);
	return out[0] != '\0' ? (gchar *)g_steal_pointer(&out) : NULL;
}

/*
 * prepare_pr_create:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the repository
 * @params: the request parameters
 * @error: return location for a #GError
 *
 * Fills in the head (the branch that is checked out) and the base (the
 * default branch of the repository), and marks a draft in the title for
 * the forges that have no other way.
 *
 * Returns: %FALSE with @error set
 */
static gboolean
prepare_pr_create(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GHashTable        *params,
	GError           **error
){
	GctlForgeType forge_type;
	const gchar *title;

	forge_type = gctl_forge_get_forge_type(forge);
	title = gctl_api_param(params, "title");
	if (g_strcmp0(gctl_api_param(params, "draft"), "true") == 0 &&
	    forge_type != GCTL_FORGE_TYPE_GITHUB) {
		const gchar *mark;

		/* "WIP:" is the prefix both have in their default settings */
		mark = forge_type == GCTL_FORGE_TYPE_GITLAB ? "Draft: " : "WIP: ";
		if (g_ascii_strncasecmp(title, mark, strlen(mark) - 1) != 0)
			put(params, "title", g_strconcat(mark, title, NULL));
		g_hash_table_remove(params, "draft");
	}

	if (gctl_api_param(params, "head") == NULL) {
		gchar *branch;

		/* the branch of this checkout is of no use elsewhere */
		branch = NULL;
		if (!gctl_context_resolver_get_forced_repo(
		        gctl_app_get_resolver(app), NULL, NULL) ||
		    gctl_cmd_remote_is_context_repo(
		        gctl_app_get_config(app), context))
			branch = current_branch();
		if (branch == NULL) {
			g_set_error_literal(error, GCTL_ERROR,
				GCTL_ERROR_INVALID_ARGS,
				"no branch of this repository is checked out "
				"here; name it with --head");
			return FALSE;
		}
		put(params, "head", branch);
	}

	if (gctl_api_param(params, "base") == NULL) {
		g_autoptr(JsonParser) parser = NULL;
		JsonNode *branch;

		if (!get_json(app, forge, context,
		        forge_type == GCTL_FORGE_TYPE_GITLAB
		            ? "/projects/{project}" : "/repos/{owner}/{repo}",
		        "the default branch", &parser, error))
			return FALSE;
		if (parser == NULL) {
			g_printerr("note: DEFAULT_BRANCH below stands for the "
			           "one from the lookup above\n");
			put(params, "base", g_strdup("DEFAULT_BRANCH"));
			return TRUE;
		}
		branch = object_member(json_parser_get_root(parser),
		                       "default_branch", G_TYPE_STRING);
		if (branch == NULL || json_node_get_string(branch)[0] == '\0') {
			g_set_error_literal(error, GCTL_ERROR,
				GCTL_ERROR_PARSE_OUTPUT,
				"the repository has no default branch; name the "
				"target with --base");
			return FALSE;
		}
		put(params, "base", g_strdup(json_node_get_string(branch)));
	}
	return TRUE;
}

/*
 * check_number_kind:
 * @app: the #GctlApp instance
 * @forge: the module of GitHub, Forgejo or Gitea
 * @context: the repository
 * @kind: %GCTL_RESOURCE_KIND_PR or %GCTL_RESOURCE_KIND_ISSUE
 * @verb: what is to be done
 * @number: the number that was given
 * @error: return location for a #GError
 *
 * Pull requests and issues share their numbers there, and the requests for
 * an issue work for a pull request too: "issue close" would close one.  An
 * answer that does not say what the number is stops nothing, as the forge
 * then judges the request itself.
 *
 * Returns: %FALSE with @error set if @number is of the other kind, or if
 *     there was no answer
 */
static gboolean
check_number_kind(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	const gchar       *number,
	GError           **error
){
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autofree gchar *shown = NULL;
	JsonNode *root;
	JsonNode *link;
	const gchar *text;
	gboolean is_pr;

	encoded = gctl_api_percent_encode(number);
	endpoint = g_strconcat("/repos/{owner}/{repo}/issues/", encoded, NULL);
	result = gctl_cmd_api_call(app, forge, context, "GET", endpoint, NULL,
	                           error);
	if (result == NULL) {
		g_prefix_error(error, "nothing was changed: ");
		return FALSE;
	}
	text = gctl_command_result_get_stdout(result);
	if (gctl_command_result_get_exit_code(result) != 0 || text == NULL)
		return TRUE;

	parser = json_parser_new();
	root = json_parser_load_from_data(parser, text, -1, NULL)
		? json_parser_get_root(parser) : NULL;
	if (object_member(root, "number", G_TYPE_INT64) == NULL)
		return TRUE;

	/* an issue has none, or null */
	link = json_object_get_member(json_node_get_object(root),
	                              "pull_request");
	is_pr = link != NULL && !JSON_NODE_HOLDS_NULL(link);
	if (is_pr == (kind == GCTL_RESOURCE_KIND_PR))
		return TRUE;

	shown = gctl_arg_for_message(number);
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		"%s is %s; nothing was changed. Use 'gitctl %s %s %s'", shown,
		is_pr ? "a pull request and not an issue"
		      : "an issue and not a pull request",
		is_pr ? "pr" : "issue", gctl_verb_to_string(verb), shown);
	return FALSE;
}

gboolean
gctl_cmd_prepare_params(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	GHashTable        *params,
	GError           **error
){
	GctlForgeType forge_type;
	const gchar *label;
	const gchar *assignee;
	gchar *ids;

	forge_type = gctl_forge_get_forge_type(forge);
	if (params == NULL)
		return TRUE;

	if (kind == GCTL_RESOURCE_KIND_RELEASE && verb == GCTL_VERB_DELETE &&
	    forge_type == GCTL_FORGE_TYPE_GITHUB)
		return prepare_release_delete(app, forge, context, params, error);

	if (kind == GCTL_RESOURCE_KIND_LABEL && verb == GCTL_VERB_CREATE)
		prepare_label_color(forge_type, params);

	/*
	 * GitLab takes a name too, but looks for an id first, and reads
	 * "3d printing" and "+3" as 3
	 */
	label = gctl_api_param(params, "number");
	if (kind == GCTL_RESOURCE_KIND_LABEL && verb == GCTL_VERB_DELETE &&
	    (uses_gitea_api(forge_type) ||
	     (forge_type == GCTL_FORGE_TYPE_GITLAB && label != NULL &&
	      g_ascii_isdigit(label[strspn(label, " +")])))) {
		ids = look_up_labels(app, forge, context,
			gctl_api_param(params, "number"), FALSE, error);
		if (ids == NULL)
			return FALSE;
		put(params, "number", ids);
	}

	/* the other verbs of a pull request have requests of their own */
	if (forge_type != GCTL_FORGE_TYPE_GITLAB &&
	    ((kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_COMMENT) ||
	     (kind == GCTL_RESOURCE_KIND_ISSUE &&
	      (verb == GCTL_VERB_COMMENT || verb == GCTL_VERB_EDIT ||
	       verb == GCTL_VERB_CLOSE || verb == GCTL_VERB_REOPEN))) &&
	    !check_number_kind(app, forge, context, kind, verb,
	                       gctl_api_param(params, "number"), error))
		return FALSE;

	if ((kind != GCTL_RESOURCE_KIND_PR && kind != GCTL_RESOURCE_KIND_ISSUE) ||
	    (verb != GCTL_VERB_CREATE && verb != GCTL_VERB_EDIT))
		return TRUE;

	label = gctl_api_param(params, "label");
	assignee = gctl_api_param(params, "assignee");
	/* this edit goes to the issue of that number, which may be no PR */
	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_EDIT &&
	    forge_type == GCTL_FORGE_TYPE_GITHUB &&
	    (label != NULL || assignee != NULL)) {
		g_autoptr(JsonParser) parser = NULL;
		g_autofree gchar *number = NULL;
		g_autofree gchar *endpoint = NULL;

		number = gctl_api_percent_encode(
			gctl_api_param(params, "number"));
		endpoint = g_strconcat("/repos/{owner}/{repo}/pulls/", number,
		                       NULL);
		if (!get_json(app, forge, context, endpoint,
		              "the pull request", &parser, error))
			return FALSE;
	}
	if (label != NULL) {
		ids = look_up_labels(app, forge, context, label, TRUE, error);
		if (ids == NULL)
			return FALSE;
		/* the others take the names */
		if (uses_gitea_api(forge_type))
			put(params, "label_ids", ids);
		else
			g_free(ids);
	}
	if (assignee != NULL && forge_type == GCTL_FORGE_TYPE_GITLAB) {
		ids = look_up_users(app, forge, context, assignee, error);
		if (ids == NULL)
			return FALSE;
		put(params, "assignee_ids", ids);
	}

	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_CREATE)
		return prepare_pr_create(app, forge, context, params, error);
	return TRUE;
}

gboolean
gctl_cmd_sets_labels_apart(
	GctlForge        *forge,
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
){
	return kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_EDIT &&
	       uses_gitea_api(gctl_forge_get_forge_type(forge)) &&
	       gctl_api_param(params, "label_ids") != NULL;
}

GctlCommandResult *
gctl_cmd_set_issue_labels(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GHashTable        *params,
	GError           **error
){
	g_autofree gchar *number = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autofree gchar *body = NULL;

	number = gctl_api_percent_encode(gctl_api_param(params, "number"));
	endpoint = g_strconcat("/repos/{owner}/{repo}/issues/", number,
	                       "/labels", NULL);
	body = gctl_api_json_add_list(NULL, "labels",
		gctl_api_param(params, "label_ids"), TRUE);
	return gctl_cmd_api_call(app, forge, context, "PUT", endpoint, body,
	                         error);
}
