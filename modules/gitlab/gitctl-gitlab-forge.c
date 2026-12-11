/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-gitlab-forge.c - GitLab forge backend using the REST API.
 */

#define GCTL_COMPILATION
#include <gitctl.h>
#include <gmodule.h>
#include <string.h>

#define GCTL_TYPE_GITLAB_FORGE (gctl_gitlab_forge_get_type())

G_DECLARE_FINAL_TYPE(
	GctlGitlabForge,
	gctl_gitlab_forge,
	GCTL,
	GITLAB_FORGE,
	GctlModule
)

struct _GctlGitlabForge
{
	GctlModule parent_instance;
};

static const gchar *
gitlab_forge_get_name(GctlForge *self)
{
	return "GitLab";
}

static const gchar *
gitlab_forge_get_cli_tool(GctlForge *self)
{
	return "glab";
}

static GctlForgeType
gitlab_forge_get_forge_type(GctlForge *self)
{
	return GCTL_FORGE_TYPE_GITLAB;
}

static gboolean
gitlab_forge_can_handle_url(
	GctlForge    *self,
	const gchar  *remote_url
){
	if (remote_url == NULL)
		return FALSE;
	return (strstr(remote_url, "gitlab") != NULL);
}

static gboolean
gitlab_forge_is_available(GctlForge *self)
{
	return TRUE;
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
		"GitLab does not support %s + %s",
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
		GCTL_FORGE_TYPE_GITLAB, context, method, path, params, body);
}

static GctlHttpRequest *
list_req(
	GctlForgeContext *context,
	const gchar      *path,
	GHashTable       *params
){
	GString *built;
	GctlHttpRequest *request;

	built = g_string_new(path);
	gctl_api_append_query(built, "state", gctl_api_param(params, "state"));
	gctl_api_append_query(built, "per_page", gctl_api_param(params, "limit"));
	gctl_api_append_query(built, "author_username", gctl_api_param(params, "author"));
	gctl_api_append_query(built, "labels", gctl_api_param(params, "label"));
	gctl_api_append_query(built, "assignee_username", gctl_api_param(params, "assignee"));
	request = req(context, "GET", built->str, params, NULL);
	g_string_free(built, TRUE);
	return request;
}

static gchar *
gitlab_build_body(
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
){
	const gchar *val;
	GString *out;
	gboolean first;

	if (kind == GCTL_RESOURCE_KIND_MIRROR) {
		val = gctl_api_param(params, "body");
		if (val != NULL)
			return g_strdup(val);
	}

	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_CLOSE)
		return g_strdup("{\"state_event\":\"close\"}");
	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_REOPEN)
		return g_strdup("{\"state_event\":\"reopen\"}");
	if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_CLOSE)
		return g_strdup("{\"state_event\":\"close\"}");
	if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_REOPEN)
		return g_strdup("{\"state_event\":\"reopen\"}");
	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_MERGE)
		return g_strdup("{}");
	if ((kind == GCTL_RESOURCE_KIND_PR || kind == GCTL_RESOURCE_KIND_ISSUE) &&
	    verb == GCTL_VERB_COMMENT)
	{
		static const gchar *comment_keys[] = { "body", NULL };

		return gctl_api_json_object_from_params(params, comment_keys);
	}

	out = g_string_new("{");
	first = TRUE;

#define ADD_STR(json_key, param_key) \
	do { \
		val = gctl_api_param(params, (param_key)); \
		if (val != NULL) { \
			g_autofree gchar *esc = NULL; \
			if (!first) g_string_append_c(out, ','); \
			first = FALSE; \
			esc = gctl_api_json_escape(val); \
			g_string_append_printf(out, "\"%s\":\"%s\"", (json_key), esc); \
		} \
	} while (0)

	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_CREATE) {
		ADD_STR("title", "title");
		ADD_STR("description", "body");
		ADD_STR("source_branch", "head");
		ADD_STR("target_branch", "base");
	} else if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_EDIT) {
		ADD_STR("title", "title");
		ADD_STR("description", "body");
	} else if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_CREATE) {
		ADD_STR("title", "title");
		ADD_STR("description", "body");
	} else if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_EDIT) {
		ADD_STR("title", "title");
		ADD_STR("description", "body");
	} else if (kind == GCTL_RESOURCE_KIND_REPO && verb == GCTL_VERB_CREATE) {
		ADD_STR("name", "name");
		ADD_STR("description", "description");
		val = gctl_api_param(params, "private");
		if (val != NULL && g_strcmp0(val, "true") == 0) {
			if (!first) g_string_append_c(out, ',');
			first = FALSE;
			g_string_append(out, "\"visibility\":\"private\"");
		}
		val = gctl_api_param(params, "public");
		if (val != NULL && g_strcmp0(val, "true") == 0) {
			if (!first) g_string_append_c(out, ',');
			first = FALSE;
			g_string_append(out, "\"visibility\":\"public\"");
		}
	} else if (kind == GCTL_RESOURCE_KIND_REPO && verb == GCTL_VERB_EDIT) {
		ADD_STR("description", "description");
		ADD_STR("visibility", "visibility");
		ADD_STR("default_branch", "default_branch");
	} else if (kind == GCTL_RESOURCE_KIND_RELEASE && verb == GCTL_VERB_CREATE) {
		ADD_STR("tag_name", "tag");
		ADD_STR("name", "title");
		/*
		 * The CLI passes the release notes as "notes"; "body" is
		 * kept for API callers.  GitLab has no draft or
		 * prerelease flag, so those are not sent.
		 */
		if (gctl_api_param(params, "notes") != NULL)
			ADD_STR("description", "notes");
		else
			ADD_STR("description", "body");
	} else if (kind == GCTL_RESOURCE_KIND_LABEL && verb == GCTL_VERB_CREATE) {
		ADD_STR("name", "name");
		ADD_STR("color", "color");
		ADD_STR("description", "description");
	} else if (kind == GCTL_RESOURCE_KIND_KEY && verb == GCTL_VERB_CREATE) {
		ADD_STR("title", "title");
		ADD_STR("key", "key");
	} else if (kind == GCTL_RESOURCE_KIND_WEBHOOK && verb == GCTL_VERB_CREATE) {
		ADD_STR("url", "url");
	}

#undef ADD_STR

	if (first) {
		g_string_free(out, TRUE);
		return NULL;
	}

	g_string_append_c(out, '}');
	return g_string_free(out, FALSE);
}

static GctlHttpRequest *
gitlab_forge_build_request(
	GctlForge          *self,
	GctlResourceKind    resource,
	GctlVerb            verb,
	GctlForgeContext   *context,
	GHashTable         *params,
	GError            **error
){
	g_autofree gchar *body = NULL;

	body = gitlab_build_body(resource, verb, params);

	switch (resource) {
	case GCTL_RESOURCE_KIND_PR:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/projects/{project}/merge_requests", params);
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/merge_requests/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/projects/{project}/merge_requests", params, body);
		case GCTL_VERB_EDIT:
		case GCTL_VERB_CLOSE:
		case GCTL_VERB_REOPEN:
			return req(context, "PUT", "/projects/{project}/merge_requests/{number}", params, body);
		case GCTL_VERB_MERGE:
			return req(context, "PUT", "/projects/{project}/merge_requests/{number}/merge", params, body);
		case GCTL_VERB_COMMENT:
			return req(context, "POST", "/projects/{project}/merge_requests/{number}/notes", params, body);
		case GCTL_VERB_DIFF:
			return req(context, "GET", "/projects/{project}/merge_requests/{number}/diffs", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_ISSUE:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/projects/{project}/issues", params);
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/issues/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/projects/{project}/issues", params, body);
		case GCTL_VERB_EDIT:
		case GCTL_VERB_CLOSE:
		case GCTL_VERB_REOPEN:
			return req(context, "PUT", "/projects/{project}/issues/{number}", params, body);
		case GCTL_VERB_COMMENT:
			return req(context, "POST", "/projects/{project}/issues/{number}/notes", params, body);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_REPO:
		switch (verb) {
		case GCTL_VERB_LIST: {
			const gchar *owner;
			GString *path;
			GctlHttpRequest *request;

			owner = gctl_api_param(params, "owner");
			path = g_string_new(NULL);
			if (owner != NULL)
				g_string_append_printf(path, "/groups/%s/projects", owner);
			else
				g_string_append(path, "/projects");
			gctl_api_append_query(path, "per_page", gctl_api_param(params, "limit"));
			request = req(context, "GET", path->str, params, NULL);
			g_string_free(path, TRUE);
			return request;
		}
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}", params, NULL);
		case GCTL_VERB_CREATE:
			if (gctl_api_param(params, "owner") != NULL)
				return req(context, "POST", "/groups/{owner}/projects", params, body);
			return req(context, "POST", "/projects", params, body);
		case GCTL_VERB_EDIT:
			return req(context, "PUT", "/projects/{project}", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/projects/{project}", params, NULL);
		case GCTL_VERB_FORK:
			return req(context, "POST", "/projects/{project}/fork", params, NULL);
		case GCTL_VERB_STAR:
			return req(context, "POST", "/projects/{project}/star", params, NULL);
		case GCTL_VERB_UNSTAR:
			return req(context, "POST", "/projects/{project}/unstar", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_RELEASE:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/projects/{project}/releases", params);
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/releases/{tag}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/projects/{project}/releases", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/projects/{project}/releases/{tag}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_CI:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/projects/{project}/pipelines", params);
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/pipelines/{number}", params, NULL);
		case GCTL_VERB_LOG:
			return req(context, "GET", "/projects/{project}/jobs/{number}/trace", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_LABEL:
		switch (verb) {
		case GCTL_VERB_LIST:
			return list_req(context, "/projects/{project}/labels", params);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/projects/{project}/labels", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/projects/{project}/labels/{number}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_NOTIFICATION:
		switch (verb) {
		case GCTL_VERB_LIST:
			return req(context, "GET", "/todos", params, NULL);
		case GCTL_VERB_READ:
			return req(context, "POST", "/todos/mark_as_done", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_KEY:
		switch (verb) {
		case GCTL_VERB_LIST:
			return req(context, "GET", "/user/keys", params, NULL);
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
			return req(context, "GET", "/projects/{project}/hooks", params, NULL);
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/hooks/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/projects/{project}/hooks", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/projects/{project}/hooks/{number}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_MIRROR:
		switch (verb) {
		case GCTL_VERB_LIST:
			return req(context, "GET", "/projects/{project}/remote_mirrors", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/projects/{project}/remote_mirrors", params, body);
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/remote_mirrors/{mirror_id}", params, NULL);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/projects/{project}/remote_mirrors/{mirror_id}", params, NULL);
		case GCTL_VERB_SYNC:
			return req(context, "POST", "/projects/{project}/remote_mirrors/{mirror_id}/sync", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	default:
		set_unsupported(error, resource, verb);
		return NULL;
	}
}

static GPtrArray *
gitlab_forge_parse_list_output(
	GctlForge          *self,
	GctlResourceKind    resource,
	const gchar        *raw_output,
	GError            **error
){
	return gctl_api_parse_list(
		GCTL_API_DIALECT_GITLAB, resource, raw_output, error);
}

static GctlResource *
gitlab_forge_parse_get_output(
	GctlForge          *self,
	GctlResourceKind    resource,
	const gchar        *raw_output,
	GError            **error
){
	return gctl_api_parse_get(
		GCTL_API_DIALECT_GITLAB, resource, raw_output, error);
}

static GctlHttpRequest *
gitlab_forge_build_api_request(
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
gitlab_module_get_name(GctlModule *self)
{
	return "gitlab";
}

static const gchar *
gitlab_module_get_description(GctlModule *self)
{
	return "GitLab forge backend using the REST API";
}

static gboolean
gitlab_module_activate(GctlModule *self)
{
	return TRUE;
}

static void
gitlab_module_deactivate(GctlModule *self)
{
}

static void
gctl_gitlab_forge_forge_init(GctlForgeInterface *iface)
{
	iface->get_name = gitlab_forge_get_name;
	iface->get_cli_tool = gitlab_forge_get_cli_tool;
	iface->get_forge_type = gitlab_forge_get_forge_type;
	iface->can_handle_url = gitlab_forge_can_handle_url;
	iface->is_available = gitlab_forge_is_available;
	iface->build_request = gitlab_forge_build_request;
	iface->parse_list_output = gitlab_forge_parse_list_output;
	iface->parse_get_output = gitlab_forge_parse_get_output;
	iface->build_api_request = gitlab_forge_build_api_request;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(
	GctlGitlabForge,
	gctl_gitlab_forge,
	GCTL_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(GCTL_TYPE_FORGE, gctl_gitlab_forge_forge_init)
)

static void
gctl_gitlab_forge_class_init(GctlGitlabForgeClass *klass)
{
	GctlModuleClass *module_class = GCTL_MODULE_CLASS(klass);

	module_class->get_name = gitlab_module_get_name;
	module_class->get_description = gitlab_module_get_description;
	module_class->activate = gitlab_module_activate;
	module_class->deactivate = gitlab_module_deactivate;
}

static void
gctl_gitlab_forge_init(GctlGitlabForge *self)
{
}

G_MODULE_EXPORT GType
gctl_module_register(void)
{
	return GCTL_TYPE_GITLAB_FORGE;
}
