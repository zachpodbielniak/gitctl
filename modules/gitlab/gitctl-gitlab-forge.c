/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-gitlab-forge.c - GitLab forge backend using the REST API.
 */

#define GCTL_COMPILATION
#include <gitctl.h>
#include "core/gitctl-redact-private.h"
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
	gctl_api_append_query(built, "per_page", gctl_api_param(params, "limit"));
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
 * Returns: (transfer none) (nullable): the state for a list of merge
 *     requests or issues, in GitLab's words
 */
static const gchar *
list_state(GHashTable *params)
{
	const gchar *state;

	state = gctl_api_param(params, "state");
	return g_strcmp0(state, "open") == 0 ? "opened" : state;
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
		{ "failure", "failed" },
		{ "cancelled", "canceled" },
		{ "in_progress", "running" },
		{ "queued", "pending" },
		{ "waiting", "pending" }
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

/*
 * GitlabHookEvent:
 *
 * An event name gitctl accepts for `webhook create --events` and the
 * GitLab hook flag it turns on.  Names follow the other forges where
 * they differ (pull_request is GitLab's merge request).
 */
typedef struct {
	const gchar *name;
	const gchar *field;
} GitlabHookEvent;

static const GitlabHookEvent gitlab_hook_events[] = {
	{ "push",                "push_events" },
	{ "tag_push",            "tag_push_events" },
	{ "tag",                 "tag_push_events" },
	{ "create",              "tag_push_events" },
	{ "merge_request",       "merge_requests_events" },
	{ "pull_request",        "merge_requests_events" },
	{ "issues",              "issues_events" },
	{ "issue",               "issues_events" },
	{ "confidential_issues", "confidential_issues_events" },
	{ "note",                "note_events" },
	{ "comment",             "note_events" },
	{ "pipeline",            "pipeline_events" },
	{ "job",                 "job_events" },
	{ "deployment",          "deployment_events" },
	{ "release",             "releases_events" },
	{ "wiki",                "wiki_page_events" },
	{ "wiki_page",           "wiki_page_events" },
	{ NULL, NULL }
};

/*
 * gitlab_hook_event_field:
 * @name: an event name, trimmed
 *
 * Returns: (nullable): the GitLab flag for @name, %NULL if unknown
 */
static const gchar *
gitlab_hook_event_field(const gchar *name)
{
	guint i;

	for (i = 0; gitlab_hook_events[i].name != NULL; i++) {
		if (g_ascii_strcasecmp(name, gitlab_hook_events[i].name) == 0)
			return gitlab_hook_events[i].field;
	}
	return NULL;
}

/*
 * gitlab_check_hook_events:
 * @events: (nullable): the comma-separated --events value
 * @error: (nullable): return location for a #GError
 *
 * Refuses an event name GitLab has no flag for, naming the valid ones,
 * rather than creating a hook that silently ignores it.
 *
 * Returns: %TRUE if every name is known
 */
static gboolean
gitlab_check_hook_events(
	const gchar  *events,
	GError      **error
){
	g_auto(GStrv) parts = NULL;
	guint i;

	if (events == NULL)
		return TRUE;

	parts = g_strsplit(events, ",", -1);
	for (i = 0; parts[i] != NULL; i++) {
		g_autofree gchar *shown = NULL;
		gchar *name;

		name = g_strstrip(parts[i]);
		if (name[0] == '\0' || gitlab_hook_event_field(name) != NULL)
			continue;

		shown = gctl_arg_for_message(name);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		            "unknown GitLab webhook event '%s' (valid: push, "
		            "tag_push, merge_request, pull_request, issues, "
		            "confidential_issues, note, comment, pipeline, job, "
		            "deployment, release, wiki)", shown);
		return FALSE;
	}
	return TRUE;
}

/*
 * gitlab_append_hook_events:
 * @out: the body being built, after at least one member
 * @events: (nullable): the comma-separated --events value
 *
 * Appends one boolean per GitLab hook flag that was asked for.  When
 * --events is given, "push_events" is written as false unless push
 * was asked for, because GitLab turns it on by default.  Without
 * --events nothing is appended and GitLab's default (push) applies.
 */
static void
gitlab_append_hook_events(
	GString     *out,
	const gchar *events
){
	g_auto(GStrv) parts = NULL;
	g_autoptr(GHashTable) wanted = NULL;
	guint i;

	if (events == NULL)
		return;

	/* the set of flags asked for */
	wanted = g_hash_table_new(g_str_hash, g_str_equal);
	parts = g_strsplit(events, ",", -1);
	for (i = 0; parts[i] != NULL; i++) {
		const gchar *field;

		field = gitlab_hook_event_field(g_strstrip(parts[i]));
		if (field != NULL)
			g_hash_table_add(wanted, (gpointer)field);
	}

	/* push always written, the rest only when asked for */
	g_string_append_printf(out, ",\"push_events\":%s",
		g_hash_table_contains(wanted, "push_events") ? "true" : "false");
	g_hash_table_remove(wanted, "push_events");

	/* table order keeps the output stable; each flag once */
	for (i = 0; gitlab_hook_events[i].name != NULL; i++) {
		const gchar *field;

		field = gitlab_hook_events[i].field;
		if (!g_hash_table_remove(wanted, field))
			continue;
		g_string_append_printf(out, ",\"%s\":true", field);
	}
}

static gchar *
gitlab_build_body(
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
){
	/* our param name, then the project attribute */
	static const gchar * const access_levels[][2] = {
		{ "enable_issues", "issues_access_level" },
		{ "enable_wiki",   "wiki_access_level" }
	};
	const gchar *val;
	gchar *json;
	GString *out;
	gboolean first;
	guint i;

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
	if (kind == GCTL_RESOURCE_KIND_PR && verb == GCTL_VERB_MERGE) {
		/* without "squash" the merge request's own setting holds */
		val = gctl_api_param(params, "strategy");
		if (val == NULL)
			return g_strdup("{}");
		return g_strdup_printf("{\"squash\":%s}",
			strcmp(val, "squash") == 0 ? "true" : "false");
	}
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
		ADD_STR("labels", "label");
	} else if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_CREATE) {
		ADD_STR("title", "title");
		ADD_STR("description", "body");
		ADD_STR("labels", "label");
	} else if (kind == GCTL_RESOURCE_KIND_ISSUE && verb == GCTL_VERB_EDIT) {
		ADD_STR("title", "title");
		ADD_STR("description", "body");
		ADD_STR("labels", "label");
	} else if (kind == GCTL_RESOURCE_KIND_REPO && verb == GCTL_VERB_CREATE) {
		ADD_STR("name", "name");
		/*
		 * The id is a JSON number.  Anything else is the
		 * placeholder of a dry run, which has no id, and is
		 * written as the string it is.
		 */
		val = gctl_api_param(params, "namespace_id");
		if (val != NULL) {
			guint64 id;

			if (g_ascii_string_to_unsigned(val, 10, 1, G_MAXINT64,
			                               &id, NULL)) {
				if (!first) g_string_append_c(out, ',');
				first = FALSE;
				g_string_append_printf(out,
					"\"namespace_id\":%" G_GUINT64_FORMAT, id);
			} else {
				ADD_STR("namespace_id", "namespace_id");
			}
		}
		/*
		 * Without a path GitLab makes one from the name, and a dot
		 * in it becomes a dash.  A name that is no path is left to
		 * GitLab.
		 */
		val = gctl_api_param(params, "name");
		if (val != NULL && val[strspn(val, G_CSET_a_2_z G_CSET_A_2_Z
		        G_CSET_DIGITS "_.-")] == '\0')
			ADD_STR("path", "name");
		ADD_STR("description", "description");
		val = gctl_api_param(params, "private");
		if (val != NULL && g_strcmp0(val, "true") == 0) {
			if (!first) g_string_append_c(out, ',');
			first = FALSE;
			g_string_append(out, "\"visibility\":\"private\"");
		}
		/* private wins, and a second member would replace the first */
		if (g_strcmp0(val, "true") != 0 && g_strcmp0(
		        gctl_api_param(params, "public"), "true") == 0) {
			if (!first) g_string_append_c(out, ',');
			first = FALSE;
			g_string_append(out, "\"visibility\":\"public\"");
		}
	} else if (kind == GCTL_RESOURCE_KIND_REPO && verb == GCTL_VERB_EDIT) {
		ADD_STR("description", "description");
		ADD_STR("visibility", "visibility");
		ADD_STR("default_branch", "default_branch");

		/* the on/off switches are access levels, sent as strings */
		for (i = 0; i < G_N_ELEMENTS(access_levels); i++) {
			val = gctl_api_param(params, access_levels[i][0]);
			if (val == NULL)
				continue;
			if (g_strcmp0(val, "true") == 0)
				val = "enabled";
			else if (g_strcmp0(val, "false") == 0)
				val = "disabled";
			if (!first) g_string_append_c(out, ',');
			first = FALSE;
			{
				g_autofree gchar *esc = NULL;

				esc = gctl_api_json_escape(val);
				g_string_append_printf(out, "\"%s\":\"%s\"",
					access_levels[i][1], esc);
			}
		}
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
		/*
		 * GitLab calls the secret "token" and has no content type
		 * (always JSON).  Events are boolean flags.
		 */
		ADD_STR("url", "url");
		ADD_STR("token", "secret");
		if (!first)
			gitlab_append_hook_events(out,
				gctl_api_param(params, "events"));
	}

#undef ADD_STR

	if (first)
		g_string_truncate(out, 0);
	else
		g_string_append_c(out, '}');
	json = g_string_free(out, FALSE);
	if (first)
		g_clear_pointer(&json, g_free);
	if ((kind == GCTL_RESOURCE_KIND_PR || kind == GCTL_RESOURCE_KIND_ISSUE) &&
	    (verb == GCTL_VERB_CREATE || verb == GCTL_VERB_EDIT))
		json = gctl_api_json_add_list(json, "assignee_ids",
			gctl_api_param(params, "assignee_ids"), TRUE);
	return json;
}

/*
 * gitlab_repo_edit_request:
 * @context: the target project
 * @params: (nullable): the repo edit params, as the CLI names them
 * @body: (nullable): the `PUT /projects/{project}` body built from @params
 * @error: (nullable): return location for a #GError
 *
 * Picks the one request a `repo edit` maps to.  Archiving is not a
 * project attribute but its own POST, so it cannot be combined with
 * other settings.  Settings GitLab has no equivalent for, a visibility
 * it does not have and an edit that changes nothing are errors.
 *
 * Returns: (transfer full) (nullable): the request, or %NULL with @error set
 */
static GctlHttpRequest *
gitlab_repo_edit_request(
	GctlForgeContext  *context,
	GHashTable        *params,
	const gchar       *body,
	GError           **error
){
	/* our param name, then the option the user typed */
	static const gchar * const unsupported[][2] = {
		{ "homepage",        "--homepage" },
		{ "enable_projects", "--enable-projects/--disable-projects" }
	};
	const gchar *visibility;
	const gchar *archive;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(unsupported); i++) {
		if (gctl_api_param(params, unsupported[i][0]) == NULL)
			continue;
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_UNSUPPORTED,
			"GitLab has no project setting for %s",
			unsupported[i][1]);
		return NULL;
	}

	visibility = gctl_api_param(params, "visibility");
	if (visibility != NULL &&
	    g_strcmp0(visibility, "public") != 0 &&
	    g_strcmp0(visibility, "private") != 0 &&
	    g_strcmp0(visibility, "internal") != 0)
	{
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(visibility);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
			"unknown visibility '%s' "
			"(valid on GitLab: public, private, internal)",
			shown);
		return NULL;
	}

	/* a body means there is something other than archiving to set */
	archive = gctl_api_param(params, "archive");
	if (archive != NULL) {
		if (body != NULL) {
			g_set_error(error, GCTL_ERROR,
				GCTL_ERROR_INVALID_ARGS,
				"GitLab cannot archive or unarchive together "
				"with other settings; run them as two "
				"separate edits");
			return NULL;
		}
		return req(context, "POST",
			g_strcmp0(archive, "true") == 0 ?
				"/projects/{project}/archive" :
				"/projects/{project}/unarchive",
			params, NULL);
	}

	if (body == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
			"no repository setting that GitLab can change was given");
		return NULL;
	}

	return req(context, "PUT", "/projects/{project}", params, body);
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
	static const gchar * const merge_methods[] = {
		"merge", "squash", NULL
	};
	g_autofree gchar *body = NULL;

	/* refuse an event GitLab cannot subscribe to */
	if (resource == GCTL_RESOURCE_KIND_WEBHOOK && verb == GCTL_VERB_CREATE &&
	    !gitlab_check_hook_events(gctl_api_param(params, "events"), error))
		return NULL;

	body = gitlab_build_body(resource, verb, params);

	switch (resource) {
	case GCTL_RESOURCE_KIND_PR:
		switch (verb) {
		case GCTL_VERB_LIST: {
			static const gchar * const filters[] = {
				"author", "author_username",
				"assignee", "assignee_username",
				"label", "labels", NULL
			};
			g_autoptr(GString) built = NULL;

			built = g_string_new("/projects/{project}/merge_requests");
			gctl_api_append_query(built, "state", list_state(params));
			return filtered_req(context, built->str, params, filters);
		}
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/merge_requests/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			return req(context, "POST", "/projects/{project}/merge_requests", params, body);
		case GCTL_VERB_EDIT:
		case GCTL_VERB_CLOSE:
		case GCTL_VERB_REOPEN:
			return req(context, "PUT", "/projects/{project}/merge_requests/{number}", params, body);
		case GCTL_VERB_MERGE:
			/* a rebase is another request there, and no merge */
			if (!gctl_api_check_merge_method("GitLab",
			        gctl_api_param(params, "strategy"),
			        merge_methods, error))
				return NULL;
			return req(context, "PUT", "/projects/{project}/merge_requests/{number}/merge", params, body);
		case GCTL_VERB_COMMENT:
			return req(context, "POST", "/projects/{project}/merge_requests/{number}/notes", params, body);
		case GCTL_VERB_DIFF:
			return req(context, "GET", "/projects/{project}/merge_requests/{number}/raw_diffs", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_ISSUE:
		switch (verb) {
		case GCTL_VERB_LIST: {
			static const gchar * const filters[] = {
				"author", "author_username",
				"assignee", "assignee_username",
				"label", "labels", NULL
			};
			g_autoptr(GString) built = NULL;

			built = g_string_new("/projects/{project}/issues");
			gctl_api_append_query(built, "state", list_state(params));
			return filtered_req(context, built->str, params, filters);
		}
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
			const gchar *wanted;
			GString *path;
			GctlHttpRequest *request;

			owner = gctl_api_param(params, "owner");
			path = g_string_new(NULL);
			if (owner != NULL)
			{
				g_autofree gchar *group = NULL;

				/* group/sub is one path segment: group%2Fsub */
				group = gctl_api_percent_encode(owner);
				/* an account is no group */
				g_string_append_printf(path, "/%s/%s/projects",
					g_strcmp0(gctl_api_param(params, "is_user"),
						"true") == 0 ? "users" : "groups",
					group);
			}
			else
				/* without it, all that anybody can see */
				g_string_append(path, "/projects?membership=true");
			wanted = gctl_api_param(params, "visibility");
			if (g_strcmp0(wanted, "all") != 0)
				gctl_api_append_query(path, "visibility", wanted);
			gctl_api_append_query(path, "topic",
				gctl_api_param(params, "topic"));
			gctl_api_append_query(path, "with_programming_language",
				gctl_api_param(params, "language"));
			wanted = gctl_api_param(params, "sort");
			if (g_strcmp0(wanted, "name") == 0) {
				gctl_api_append_query(path, "order_by", "name");
				gctl_api_append_query(path, "sort", "asc");
			} else if (wanted != NULL) {
				gctl_api_append_query(path, "order_by",
					g_strcmp0(wanted, "created") == 0 ? "created_at"
					: g_strcmp0(wanted, "stars") == 0 ? "star_count"
					: "updated_at");
				gctl_api_append_query(path, "sort", "desc");
			}
			request = list_req(context, path->str, params);
			g_string_free(path, TRUE);
			return request;
		}
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}", params, NULL);
		case GCTL_VERB_CREATE:
			/*
			 * GitLab names the group by numeric id only.  One
			 * request cannot look it up, so the caller has to
			 * (gctl_cmd_add_namespace_id()).  Without the id
			 * GitLab would create the project in the user's own
			 * namespace, so refuse.
			 */
			if (gctl_api_param(params, "owner") != NULL &&
			    gctl_api_param(params, "namespace_id") == NULL) {
				g_set_error(error, GCTL_ERROR,
					GCTL_ERROR_INVALID_ARGS,
					"creating a project in the GitLab "
					"namespace '%s' needs its namespace_id",
					gctl_api_param(params, "owner"));
				return NULL;
			}
			return req(context, "POST", "/projects", params, body);
		case GCTL_VERB_EDIT:
			return gitlab_repo_edit_request(context, params, body,
			                                error);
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
			/* a release that was to be a draft must not go public */
			if (gctl_api_param(params, "draft") != NULL ||
			    gctl_api_param(params, "prerelease") != NULL) {
				g_set_error_literal(error, GCTL_ERROR,
					GCTL_ERROR_FORGE_UNSUPPORTED,
					"GitLab has no draft or pre-release: "
					"the release would be public at once");
				return NULL;
			}
			return req(context, "POST", "/projects/{project}/releases", params, body);
		case GCTL_VERB_DELETE:
			return req(context, "DELETE", "/projects/{project}/releases/{tag}", params, NULL);
		default:
			set_unsupported(error, resource, verb);
			return NULL;
		}

	case GCTL_RESOURCE_KIND_CI:
		switch (verb) {
		case GCTL_VERB_LIST: {
			g_autoptr(GString) built = NULL;

			built = g_string_new("/projects/{project}/pipelines");
			gctl_api_append_query(built, "status", run_status(params));
			return list_req(context, built->str, params);
		}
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
			return list_req(context, "/todos", params);
		case GCTL_VERB_READ:
			if (gctl_api_param(params, "number") != NULL)
				return req(context, "POST", "/todos/{number}/mark_as_done", params, NULL);
			return req(context, "POST", "/todos/mark_as_done", params, NULL);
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
			return list_req(context, "/projects/{project}/hooks", params);
		case GCTL_VERB_GET:
			return req(context, "GET", "/projects/{project}/hooks/{number}", params, NULL);
		case GCTL_VERB_CREATE:
			if (gctl_api_param(params, "content_type") != NULL &&
			    strcmp(gctl_api_param(params, "content_type"),
			           "json") != 0) {
				g_set_error_literal(error, GCTL_ERROR,
					GCTL_ERROR_FORGE_UNSUPPORTED,
					"GitLab sends webhooks as JSON only");
				return NULL;
			}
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
			return list_req(context, "/projects/{project}/remote_mirrors", params);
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
	iface->get_forge_type = gitlab_forge_get_forge_type;
	iface->can_handle_url = gitlab_forge_can_handle_url;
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
