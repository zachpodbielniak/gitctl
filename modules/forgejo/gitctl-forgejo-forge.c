/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-github-forge.c - Forgejo forge backend
 *
 * Talks to the Forgejo REST API directly through #GctlHttpClient.
 */

#define GCTL_COMPILATION
#include <gitctl.h>
#include <gmodule.h>
#include <string.h>

#define GCTL_TYPE_FORGEJO_FORGE (gctl_forgejo_forge_get_type())

G_DECLARE_FINAL_TYPE(
	GctlForgejoForge,
	gctl_forgejo_forge,
	GCTL,
	FORGEJO_FORGE,
	GctlModule
)

struct _GctlForgejoForge
{
	GctlModule parent_instance;
};

static const gchar *
forgejo_forge_get_name(GctlForge *self)
{
	return "Forgejo";
}

static GctlForgeType
forgejo_forge_get_forge_type(GctlForge *self)
{
	return GCTL_FORGE_TYPE_FORGEJO;
}

static gboolean
forgejo_forge_can_handle_url(
	GctlForge    *self,
	const gchar  *remote_url
){
	if (remote_url == NULL)
		return FALSE;
	return (strstr(remote_url, "codeberg.org") != NULL);
}

static void
set_unsupported(
	GError            **error,
	GctlResourceKind    resource,
	GctlVerb            verb
){
	g_set_error(
		error,
		GCTL_ERROR,
		GCTL_ERROR_FORGE_UNSUPPORTED,
		"Forgejo does not support %s + %s",
		gctl_resource_kind_to_string(resource),
		gctl_verb_to_string(verb)
	);
}

static GctlHttpRequest *
req(
	GctlForgeContext *context,
	const gchar      *method,
	const gchar      *path,
	GHashTable       *params,
	const gchar      *body
){
	return gctl_api_make_request(
		GCTL_FORGE_TYPE_FORGEJO, context, method, path, params, body);
}

/*
 * list_req:
 * @context: the forge context
 * @path: the list, which may have a query already
 * @params: the request parameters
 *
 * Returns: (transfer full): the request for one page of a list
 */
static GctlHttpRequest *
list_req(
	GctlForgeContext *context,
	const gchar      *path,
	GHashTable       *params
){
	GString *built;
	GctlHttpRequest *request;

	built = g_string_new(path);
	gctl_api_append_query(built, "limit", gctl_api_param(params, "limit"));
	gctl_api_append_query(built, "page", gctl_api_param(params, "page"));
	request = req(context, "GET", built->str, params, NULL);
	g_string_free(built, TRUE);
	return request;
}

/*
 * filtered_req:
 * @context: the forge context
 * @path: the list, which may have a query already
 * @params: the request parameters
 * @filters: (array zero-terminated=1): pairs of the name of a parameter
 *     and that of the forge for it
 *
 * Returns: (transfer full): the request for one page of a list with
 *     filters
 */
static GctlHttpRequest *
filtered_req(
	GctlForgeContext     *context,
	const gchar          *path,
	GHashTable           *params,
	const gchar * const  *filters
){
	GString *built;
	GctlHttpRequest *request;
	guint i;

	built = g_string_new(path);
	for (i = 0; filters[i] != NULL; i += 2)
		gctl_api_append_query(built, filters[i + 1],
			gctl_api_param(params, filters[i]));
	request = list_req(context, built->str, params);
	g_string_free(built, TRUE);
	return request;
}

/*
 * list_state:
 * @params: the request parameters
 *
 * Returns: (transfer none) (nullable): the state for a list of pull
 *     requests; a merged one is a closed one there, and the caller has to
 *     tell them apart
 */
static const gchar *
list_state(GHashTable *params)
{
	const gchar *state;

	state = gctl_api_param(params, "state");
	return g_strcmp0(state, "merged") == 0 ? "closed" : state;
}

/*
 * run_status:
 * @params: the request parameters
 *
 * Returns: (transfer none) (nullable): the status for a list of runs, in
 *     the words of this forge; %NULL for all of them
 */
static const gchar *
run_status(GHashTable *params)
{
	static const struct {
		const gchar *given;
		const gchar *name;
	} names[] = {
		{ "failed", "failure" },
		{ "canceled", "cancelled" },
		{ "in_progress", "running" },
		{ "pending", "waiting" },
		{ "queued", "waiting" }
	};
	const gchar *state;
	guint i;

	state = gctl_api_param(params, "state");
	if (g_strcmp0(state, "all") == 0)
		return NULL;
	for (i = 0; i < G_N_ELEMENTS(names); i++) {
		if (g_strcmp0(state, names[i].given) == 0)
			return names[i].name;
	}
	return state;
}

static gchar *
json_keys(
	GHashTable          *params,
	const gchar * const *keys
){
	return gctl_api_json_object_from_params(params, keys);
}

static gchar *
forgejo_build_body(
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
){
	static const gchar *pr_create[] = { "title", "body", "head", "base", NULL };
	static const gchar *pr_edit[] = { "title", "body", "base", NULL };
	static const gchar *issue_text[] = { "title", "body", NULL };
	static const gchar *repo_create[] = { "name", "description", "private", "homepage", NULL };
	static const gchar *release_create[] = { "tag_name", "name", "body", "draft", "prerelease", NULL };
	static const gchar *label_create[] = { "name", "color", "description", NULL };
	static const gchar *comment[] = { "body", NULL };
	static const gchar *key_create[] = { "title", "key", NULL };
	const gchar *val;

	if (kind == GCTL_RESOURCE_KIND_MIRROR) {
		val = gctl_api_param(params, "body");
		if (val != NULL)
			return g_strdup(val);
	}

	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_CLOSE)
		return g_strdup("{\"state\":\"closed\"}");
	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_REOPEN)
		return g_strdup("{\"state\":\"open\"}");
	if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_CLOSE)
		return g_strdup("{\"state\":\"closed\"}");
	if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_REOPEN)
		return g_strdup("{\"state\":\"open\"}");

	if ((kind == GCTL_RESOURCE_KIND_PR || kind == GCTL_RESOURCE_KIND_ISSUE) &&
	    verb == GCTL_VERB_COMMENT)
		return json_keys(params, comment);

	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_MERGE) {
		val = gctl_api_param(params, "strategy");
		if (val == NULL)
			val = "merge";
		{
			g_autofree gchar *esc = NULL;

			esc = gctl_api_json_escape(val);
			return g_strdup_printf("{\"Do\":\"%s\"}", esc);
		}
	}

	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_REVIEW) {
		const gchar *action;
		const gchar *event;
		g_autofree gchar *body = NULL;

		action = gctl_api_param(params, "action");
		if (g_strcmp0(action, "approve") == 0)
			event = "APPROVED";
		else if (g_strcmp0(action, "request-changes") == 0)
			event = "REQUEST_CHANGES";
		else
			event = "COMMENT";

		body = gctl_api_json_object_from_params(params, comment);
		if (body != NULL && body[0] == '{') {
			g_autofree gchar *inner = NULL;

			inner = g_strdup(body + 1);
			if (inner[strlen(inner) - 1] == '}')
				inner[strlen(inner) - 1] = '\0';
			return g_strdup_printf("{\"event\":\"%s\",%s}", event, inner);
		}

		return g_strdup_printf("{\"event\":\"%s\"}", event);
	}

	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_CREATE)
		return json_keys(params, pr_create);
	if ((kind == GCTL_RESOURCE_KIND_PR || kind == GCTL_RESOURCE_KIND_ISSUE) &&
	    (verb == GCTL_VERB_EDIT || verb == GCTL_VERB_CREATE)) {
		gchar *json;

		json = json_keys(params,
			kind == GCTL_RESOURCE_KIND_PR ? pr_edit : issue_text);
		json = gctl_api_json_add_list(json, "assignees",
			gctl_api_param(params, "assignee"), FALSE);
		/* the edit of an issue takes no labels, see the command */
		if (kind == GCTL_RESOURCE_KIND_PR || verb == GCTL_VERB_CREATE)
			json = gctl_api_json_add_list(json, "labels",
				gctl_api_param(params, "label_ids"), TRUE);
		return json;
	}
	if (kind == GCTL_RESOURCE_KIND_REPO && verb == GCTL_VERB_CREATE)
		return json_keys(params, repo_create);
	if (kind == GCTL_RESOURCE_KIND_RELEASE && verb == GCTL_VERB_CREATE) {
		g_autoptr(GHashTable) mapped = NULL;
		const gchar *tag;

		mapped = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
		tag = gctl_api_param(params, "tag");
		if (tag != NULL)
			g_hash_table_insert(mapped, g_strdup("tag_name"), g_strdup(tag));
		val = gctl_api_param(params, "title");
		if (val == NULL)
			val = gctl_api_param(params, "name");
		if (val != NULL)
			g_hash_table_insert(mapped, g_strdup("name"), g_strdup(val));
		/*
		 * The CLI passes the release notes as "notes"; "body"
		 * is kept for callers that use the API's own name.
		 */
		val = gctl_api_param(params, "notes");
		if (val == NULL)
			val = gctl_api_param(params, "body");
		if (val != NULL)
			g_hash_table_insert(mapped, g_strdup("body"), g_strdup(val));
		/* "true"/"false" strings become JSON booleans */
		val = gctl_api_param(params, "draft");
		if (val != NULL)
			g_hash_table_insert(mapped, g_strdup("draft"), g_strdup(val));
		val = gctl_api_param(params, "prerelease");
		if (val != NULL)
			g_hash_table_insert(mapped, g_strdup("prerelease"),
			                    g_strdup(val));
		return json_keys(mapped, release_create);
	}
	if (kind == GCTL_RESOURCE_KIND_LABEL && verb == GCTL_VERB_CREATE)
		return json_keys(params, label_create);
	if (kind == GCTL_RESOURCE_KIND_KEY && verb == GCTL_VERB_CREATE)
		return json_keys(params, key_create);
	if (kind == GCTL_RESOURCE_KIND_WEBHOOK && verb == GCTL_VERB_CREATE) {
		/*
		 * url, events, secret and content_type; the "type"
		 * member names the hook kind (required by Forgejo/Gitea).
		 */
		return gctl_api_webhook_json(params, "type", "forgejo");
	}

	return json_keys(params, NULL);
}

static GctlHttpRequest *
forgejo_forge_build_request(
	GctlForge          *self,
	GctlResourceKind    resource,
	GctlVerb            verb,
	GctlForgeContext   *context,
	GHashTable         *params,
	GError            **error
){
	static const gchar * const merge_methods[] = {
		"merge", "rebase", "rebase-merge", "squash",
		"fast-forward-only", NULL
	};
	g_autofree gchar *body = NULL;
	const gchar *path;

	body = forgejo_build_body(resource, verb, params);

	switch (resource) {
	case GCTL_RESOURCE_KIND_PR:
		switch (verb) {
		case GCTL_VERB_LIST: {
			static const gchar * const filters[] = {
				"author", "poster", NULL
			};
			g_autoptr(GString) built = NULL;

			built = g_string_new("/repos/{owner}/{repo}/pulls");
			gctl_api_append_query(built, "state", list_state(params));
			return filtered_req(context, built->str, params, filters);
		}
		case GCTL_VERB_GET:
			return req(context, "GET", "/repos/{owner}/{repo}/pulls/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/repos/{owner}/{repo}/pulls", params, body);
		case GCTL_VERB_EDIT:
		case GCTL_VERB_CLOSE:
		case GCTL_VERB_REOPEN:
			return req(context, "PATCH", "/repos/{owner}/{repo}/pulls/{number}", params, body);
		case GCTL_VERB_MERGE:
			if (!gctl_api_check_merge_method("Forgejo",
			        gctl_api_param(params, "strategy"),
			        merge_methods, error))
				return NULL;
			return req(context, "POST", "/repos/{owner}/{repo}/pulls/{number}/merge", params, body);
		case GCTL_VERB_COMMENT:
			return req(context, "POST", "/repos/{owner}/{repo}/issues/{number}/comments", params, body);
		case GCTL_VERB_REVIEW:
			return req(context, "POST", "/repos/{owner}/{repo}/pulls/{number}/reviews", params, body);
		case GCTL_VERB_DIFF:
			return req(context, "GET", "/repos/{owner}/{repo}/pulls/{number}.diff", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_ISSUE:
		switch (verb) {
		case GCTL_VERB_LIST: {
			static const gchar * const filters[] = {
				"author", "created_by",
				"assignee", "assigned_by",
				"label", "labels", NULL
			};
			g_autoptr(GString) built = NULL;

			/* the list has the pull requests too unless told not to */
			built = g_string_new("/repos/{owner}/{repo}/issues?type=issues");
			gctl_api_append_query(built, "state", list_state(params));
			return filtered_req(context, built->str, params, filters);
		}
		case GCTL_VERB_GET:
			return req(context, "GET", "/repos/{owner}/{repo}/issues/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/repos/{owner}/{repo}/issues", params, body);
		case GCTL_VERB_EDIT:
		case GCTL_VERB_CLOSE:
		case GCTL_VERB_REOPEN:
			return req(context, "PATCH", "/repos/{owner}/{repo}/issues/{number}", params, body);
		case GCTL_VERB_COMMENT:
			return req(context, "POST", "/repos/{owner}/{repo}/issues/{number}/comments", params, body);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_REPO:
		switch (verb) {
		case GCTL_VERB_LIST: {
			const gchar *owner;
			GString *path_buf;
			GctlHttpRequest *request;

			owner = gctl_api_param(params, "owner");
			path_buf = g_string_new(NULL);
			if (owner != NULL)
			{
				g_autofree gchar *user = NULL;

				/* '?', '#' and '/' must not end the segment */
				user = gctl_api_percent_encode(owner);
				g_string_append_printf(path_buf, "/users/%s/repos", user);
			}
			else
				g_string_append(path_buf, "/user/repos");
			/* no filter and no order: the caller has to do it */
			request = list_req(context, path_buf->str, params);
			g_string_free(path_buf, TRUE);
			return request;
		}
		case GCTL_VERB_GET:
			return req(context, "GET", "/repos/{owner}/{repo}", params, NULL);
		case GCTL_VERB_CREATE:
			if (gctl_api_param(params, "owner") != NULL)
				path = "/orgs/{owner}/repos";
			else
				path = "/user/repos";
			return req(context, "POST", path, params, body);
		case GCTL_VERB_EDIT:
			/* built here, not in forgejo_build_body(): it can refuse */
			body = gctl_api_gitea_repo_edit_json(params, "Forgejo", error);
			if (body == NULL)
				return NULL;
			return req(context, "PATCH", "/repos/{owner}/{repo}", params, body);
		case GCTL_VERB_MIGRATE: {
			g_autofree gchar *migrate = NULL;

			migrate = gctl_api_gitea_migrate_json(params);
			return req(context, "POST", "/repos/migrate", params, migrate);
		}
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/repos/{owner}/{repo}", params, NULL);
		case GCTL_VERB_FORK:
			return req(context, "POST", "/repos/{owner}/{repo}/forks", params, "{}");
		case GCTL_VERB_STAR:
			return req(context, "PUT", "/user/starred/{owner}/{repo}", params, NULL);
		case GCTL_VERB_UNSTAR:
			return req(context, "DELETE", "/user/starred/{owner}/{repo}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_RELEASE:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/repos/{owner}/{repo}/releases", params);
		case GCTL_VERB_GET: {
			const gchar *tag;
			const gchar *number;

			tag = gctl_api_param(params, "tag");
			number = gctl_api_param(params, "number");
			if (tag != NULL || (number != NULL && strchr(number, '.') != NULL))
				return req(context, "GET", "/repos/{owner}/{repo}/releases/tags/{tag}", params, NULL);
			if (number != NULL && g_ascii_isdigit(number[0]))
				return req(context, "GET", "/repos/{owner}/{repo}/releases/{number}", params, NULL);
			return req(context, "GET", "/repos/{owner}/{repo}/releases/tags/{number}", params, NULL);
		}
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/repos/{owner}/{repo}/releases", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/repos/{owner}/{repo}/releases/tags/{tag}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_MIRROR:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/repos/{owner}/{repo}/push_mirrors", params);
		case GCTL_VERB_GET:
			return req(context, "GET", "/repos/{owner}/{repo}/push_mirrors/{mirror_id}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/repos/{owner}/{repo}/push_mirrors", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/repos/{owner}/{repo}/push_mirrors/{mirror_id}", params, NULL);
		case GCTL_VERB_SYNC:
			return req(context, "POST", "/repos/{owner}/{repo}/push_mirrors-sync", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_CI:
		switch (verb) {
		case GCTL_VERB_LIST: {
			g_autoptr(GString) built = NULL;

			built = g_string_new("/repos/{owner}/{repo}/actions/runs");
			gctl_api_append_query(built, "status", run_status(params));
			return list_req(context, built->str, params);
		}
		case GCTL_VERB_GET:
			return req(context, "GET", "/repos/{owner}/{repo}/actions/runs/{number}", params, NULL);
		case GCTL_VERB_LOG:
			/* of a job: that of a run is a ZIP archive */
			return req(context, "GET", "/repos/{owner}/{repo}/actions/jobs/{number}/logs", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_LABEL:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/repos/{owner}/{repo}/labels", params);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/repos/{owner}/{repo}/labels", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/repos/{owner}/{repo}/labels/{number}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_NOTIFICATION:
		switch (verb) {
		case GCTL_VERB_LIST:
			/* the default has the pinned ones as well, read or not */
			return list_req(context, "/notifications?status-types=unread", params);
		case GCTL_VERB_READ:
			if (gctl_api_param(params, "number") != NULL)
				return req(context, "PATCH", "/notifications/threads/{number}", params, NULL);
			return req(context, "PUT", "/notifications", params, "{}");
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_KEY:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/user/keys", params);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/user/keys", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/user/keys/{number}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_WEBHOOK:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/repos/{owner}/{repo}/hooks", params);
		case GCTL_VERB_GET:
			return req(context, "GET", "/repos/{owner}/{repo}/hooks/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/repos/{owner}/{repo}/hooks", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/repos/{owner}/{repo}/hooks/{number}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_COMMIT:
		set_unsupported(error, resource, verb);
		return NULL;

	default:
		set_unsupported(error, resource, verb);
		return NULL;
	}
}

static GPtrArray *
forgejo_forge_parse_list_output(
	GctlForge          *self,
	GctlResourceKind    resource,
	const gchar        *raw_output,
	GError            **error
){
	return gctl_api_parse_list(
		GCTL_API_DIALECT_GITHUB, resource, raw_output, error);
}

static GctlResource *
forgejo_forge_parse_get_output(
	GctlForge          *self,
	GctlResourceKind    resource,
	const gchar        *raw_output,
	GError            **error
){
	return gctl_api_parse_get(
		GCTL_API_DIALECT_GITHUB, resource, raw_output, error);
}

static GctlHttpRequest *
forgejo_forge_build_api_request(
	GctlForge          *self,
	const gchar        *method,
	const gchar        *endpoint,
	const gchar        *body,
	GctlForgeContext   *context,
	GError            **error
){
	return req(context, method, endpoint, NULL, body);
}

static const gchar *
forgejo_module_get_name(GctlModule *self)
{
	return "forgejo";
}

static const gchar *
forgejo_module_get_description(GctlModule *self)
{
	return "Forgejo forge backend using the Forgejo REST API";
}

static gboolean
forgejo_module_activate(GctlModule *self)
{
	return TRUE;
}

static void
forgejo_module_deactivate(GctlModule *self)
{
}

static void
gctl_forgejo_forge_forge_init(GctlForgeInterface *iface)
{
	iface->get_name = forgejo_forge_get_name;
	iface->get_forge_type = forgejo_forge_get_forge_type;
	iface->can_handle_url = forgejo_forge_can_handle_url;
	iface->build_request = forgejo_forge_build_request;
	iface->parse_list_output = forgejo_forge_parse_list_output;
	iface->parse_get_output = forgejo_forge_parse_get_output;
	iface->build_api_request = forgejo_forge_build_api_request;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(
	GctlForgejoForge,
	gctl_forgejo_forge,
	GCTL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GCTL_TYPE_FORGE, gctl_forgejo_forge_forge_init)
)

static void
gctl_forgejo_forge_class_init(GctlForgejoForgeClass *klass)
{
	GctlModuleClass *module_class = GCTL_MODULE_CLASS(klass);

	module_class->get_name = forgejo_module_get_name;
	module_class->get_description = forgejo_module_get_description;
	module_class->activate = forgejo_module_activate;
	module_class->deactivate = forgejo_module_deactivate;
}

static void
gctl_forgejo_forge_init(GctlForgejoForge *self)
{
}

G_MODULE_EXPORT GType
gctl_module_register(void)
{
	return GCTL_TYPE_FORGEJO_FORGE;
}
