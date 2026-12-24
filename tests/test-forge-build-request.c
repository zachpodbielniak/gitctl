/*
 * test-forge-build-request.c - Tests for forge REST request builders
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <json-glib/json-glib.h>
#include <string.h>

static GctlModuleManager *shared_mgr = NULL;
static gboolean modules_available = FALSE;

static void
init_shared_modules(void)
{
	g_autoptr(GError) error = NULL;
	gboolean ok;

	shared_mgr = gctl_module_manager_new();
	ok = gctl_module_manager_load_from_directory(
		shared_mgr, GCTL_DEV_MODULE_DIR, &error);
	modules_available = ok;
}

static GctlForge *
get_forge(GctlForgeType forge_type)
{
	GctlForge *forge;

	if (!modules_available) {
		g_test_skip("Module directory not available");
		return NULL;
	}

	forge = gctl_module_manager_find_forge(shared_mgr, forge_type);
	if (forge == NULL) {
		g_test_skip("Forge module not loaded");
		return NULL;
	}

	return forge;
}

static GctlHttpRequest *
build_repo(
	GctlForgeType  type,
	GctlVerb       verb,
	const gchar   *owner,
	const gchar   *repo,
	GHashTable    *params
){
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	GctlHttpRequest *req;

	forge = get_forge(type);
	if (forge == NULL)
		return NULL;

	ctx = gctl_forge_context_new(
		type, NULL, owner, repo,
		(type == GCTL_FORGE_TYPE_GITHUB) ? "github.com" :
		(type == GCTL_FORGE_TYPE_GITLAB) ? "gitlab.com" :
		(type == GCTL_FORGE_TYPE_FORGEJO) ? "codeberg.org" :
		"gitea.com");

	req = gctl_forge_build_request(
		forge, GCTL_RESOURCE_KIND_REPO, verb, ctx, params, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	return req;
}

/*
 * build_release_create:
 * @type: the forge
 *
 * Builds "release create" with the params the CLI sends for
 * `release create -T v1 -t Title -n NOTES -d -p` (VENTURE #335).
 *
 * Returns: (transfer full) (nullable): the request, %NULL when skipped
 */
static GctlHttpRequest *
build_release_create(GctlForgeType type)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;
	GctlHttpRequest *req;

	forge = get_forge(type);
	if (forge == NULL)
		return NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("tag"), g_strdup("v1"));
	g_hash_table_insert(params, g_strdup("title"), g_strdup("Title"));
	g_hash_table_insert(params, g_strdup("notes"),
		g_strdup("line one\nline two"));
	/* GitLab refuses these */
	if (type != GCTL_FORGE_TYPE_GITLAB) {
		g_hash_table_insert(params, g_strdup("draft"),
			g_strdup("true"));
		g_hash_table_insert(params, g_strdup("prerelease"),
			g_strdup("true"));
	}

	ctx = gctl_forge_context_new(type, NULL, "me", "tools",
		(type == GCTL_FORGE_TYPE_GITHUB) ? "github.com" :
		(type == GCTL_FORGE_TYPE_GITLAB) ? "gitlab.com" :
		(type == GCTL_FORGE_TYPE_FORGEJO) ? "codeberg.org" :
		"gitea.com");

	req = gctl_forge_build_request(forge, GCTL_RESOURCE_KIND_RELEASE,
		GCTL_VERB_CREATE, ctx, params, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	return req;
}

/* notes, draft and prerelease reach a GitHub-style release body */
static void
check_release_create_github_style(GctlForgeType type)
{
	g_autoptr(GctlHttpRequest) req = NULL;
	const gchar *body;

	req = build_release_create(type);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	body = gctl_http_request_get_body(req);
	g_assert_nonnull(strstr(body, "\"tag_name\":\"v1\""));
	g_assert_nonnull(strstr(body, "\"name\":\"Title\""));
	g_assert_nonnull(strstr(body, "\"body\":\"line one\\nline two\""));
	g_assert_nonnull(strstr(body, "\"draft\":true"));
	g_assert_nonnull(strstr(body, "\"prerelease\":true"));
}

static void
test_github_release_create(void)
{
	check_release_create_github_style(GCTL_FORGE_TYPE_GITHUB);
}

static void
test_forgejo_release_create(void)
{
	check_release_create_github_style(GCTL_FORGE_TYPE_FORGEJO);
}

static void
test_gitea_release_create(void)
{
	check_release_create_github_style(GCTL_FORGE_TYPE_GITEA);
}

/* GitLab keeps the notes in "description"; it has no draft flag */
static void
test_gitlab_release_create(void)
{
	g_autoptr(GctlHttpRequest) req = NULL;
	const gchar *body;

	req = build_release_create(GCTL_FORGE_TYPE_GITLAB);
	if (req == NULL)
		return;

	body = gctl_http_request_get_body(req);
	g_assert_nonnull(strstr(body, "\"tag_name\":\"v1\""));
	g_assert_nonnull(strstr(body, "\"name\":\"Title\""));
	g_assert_nonnull(strstr(body,
		"\"description\":\"line one\\nline two\""));
}

/*
 * build_kind:
 * @type: the forge
 * @kind: the resource
 * @verb: the verb
 * @params: the params, as the CLI sends them
 *
 * Returns: (transfer full) (nullable): the request, %NULL when skipped
 */
static GctlHttpRequest *
build_kind(
	GctlForgeType     type,
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
){
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;
	GctlHttpRequest *req;

	forge = get_forge(type);
	if (forge == NULL)
		return NULL;

	ctx = gctl_forge_context_new(type, NULL, "me", "tools",
		(type == GCTL_FORGE_TYPE_GITHUB) ? "github.com" :
		(type == GCTL_FORGE_TYPE_GITLAB) ? "gitlab.com" :
		(type == GCTL_FORGE_TYPE_FORGEJO) ? "codeberg.org" :
		"gitea.com");

	req = gctl_forge_build_request(forge, kind, verb, ctx, params, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	return req;
}

/*
 * body_object:
 * @req: a request
 *
 * Parses the request body, asserting that it is a JSON object.
 *
 * Returns: (transfer full): the parser holding the object
 */
static JsonParser *
body_object(GctlHttpRequest *req)
{
	g_autoptr(GError) error = NULL;
	JsonParser *parser;

	parser = json_parser_new();
	json_parser_load_from_data(parser, gctl_http_request_get_body(req),
		-1, &error);
	g_assert_no_error(error);
	g_assert_true(JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)));
	return parser;
}

/* UTF-8, quotes, backslashes and a newline, as typed */
#define AWKWARD_TEXT \
	"caf\xc3\xa9 \xe2\x80\x94 \"quoted\" back\\slash\nline two"

/* GitLab bodies are valid JSON for UTF-8 text (VENTURE #339) */
static void
test_gitlab_issue_create_utf8(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("title"), g_strdup(AWKWARD_TEXT));
	g_hash_table_insert(params, g_strdup("body"), g_strdup(AWKWARD_TEXT));

	req = build_kind(GCTL_FORGE_TYPE_GITLAB, GCTL_RESOURCE_KIND_ISSUE,
		GCTL_VERB_CREATE, params);
	if (req == NULL)
		return;

	parser = body_object(req);
	obj = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(obj, "title"), ==,
		AWKWARD_TEXT);
	g_assert_cmpstr(json_object_get_string_member(obj, "description"), ==,
		AWKWARD_TEXT);
}

/*
 * check_webhook_create:
 * @type: a GitHub-style forge
 * @id_member: "name" (GitHub) or "type" (Forgejo, Gitea)
 * @id_value: its expected value
 *
 * The url is escaped, --events becomes an array, and --secret and
 * --content-type reach the hook's config; the hook is active
 * (VENTURE #339, #343).
 */
static void
check_webhook_create(
	GctlForgeType  type,
	const gchar   *id_member,
	const gchar   *id_value
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;
	JsonObject *config;
	JsonArray *events;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("url"),
		g_strdup("https://hook.example/x?a=\"b\""));
	g_hash_table_insert(params, g_strdup("events"),
		g_strdup("push, pull_request"));
	g_hash_table_insert(params, g_strdup("secret"), g_strdup("s3cr\"et"));
	g_hash_table_insert(params, g_strdup("content_type"), g_strdup("form"));

	req = build_kind(type, GCTL_RESOURCE_KIND_WEBHOOK,
		GCTL_VERB_CREATE, params);
	if (req == NULL)
		return;

	parser = body_object(req);
	obj = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(obj, id_member), ==,
		id_value);
	g_assert_true(json_object_get_boolean_member(obj, "active"));
	config = json_object_get_object_member(obj, "config");
	g_assert_cmpstr(json_object_get_string_member(config, "url"), ==,
		"https://hook.example/x?a=\"b\"");
	g_assert_cmpstr(json_object_get_string_member(config, "secret"), ==,
		"s3cr\"et");
	g_assert_cmpstr(json_object_get_string_member(config, "content_type"),
		==, "form");
	events = json_object_get_array_member(obj, "events");
	g_assert_cmpuint(json_array_get_length(events), ==, 2);
	g_assert_cmpstr(json_array_get_string_element(events, 0), ==, "push");
	g_assert_cmpstr(json_array_get_string_element(events, 1), ==,
		"pull_request");
}

/* without --secret and --content-type: json, and no secret member */
static void
test_forgejo_webhook_defaults(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *config;
	JsonArray *events;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("url"), g_strdup("https://h/x"));

	req = build_kind(GCTL_FORGE_TYPE_FORGEJO, GCTL_RESOURCE_KIND_WEBHOOK,
		GCTL_VERB_CREATE, params);
	if (req == NULL)
		return;

	parser = body_object(req);
	config = json_object_get_object_member(
		json_node_get_object(json_parser_get_root(parser)), "config");
	g_assert_cmpstr(json_object_get_string_member(config, "content_type"),
		==, "json");
	g_assert_false(json_object_has_member(config, "secret"));
	events = json_object_get_array_member(
		json_node_get_object(json_parser_get_root(parser)), "events");
	g_assert_cmpuint(json_array_get_length(events), ==, 1);
	g_assert_cmpstr(json_array_get_string_element(events, 0), ==, "push");
}

/* GitLab: secret is "token", events are boolean flags */
static void
test_gitlab_webhook_create(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("url"), g_strdup("https://h/x"));
	g_hash_table_insert(params, g_strdup("events"),
		g_strdup("pull_request,issues, tag_push"));
	g_hash_table_insert(params, g_strdup("secret"), g_strdup("tok\"en"));

	req = build_kind(GCTL_FORGE_TYPE_GITLAB, GCTL_RESOURCE_KIND_WEBHOOK,
		GCTL_VERB_CREATE, params);
	if (req == NULL)
		return;

	parser = body_object(req);
	obj = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(obj, "url"), ==,
		"https://h/x");
	g_assert_cmpstr(json_object_get_string_member(obj, "token"), ==,
		"tok\"en");
	g_assert_true(json_object_get_boolean_member(obj,
		"merge_requests_events"));
	g_assert_true(json_object_get_boolean_member(obj, "issues_events"));
	g_assert_true(json_object_get_boolean_member(obj, "tag_push_events"));
	/* GitLab turns push on by default; asked-for events replace it */
	g_assert_false(json_object_get_boolean_member(obj, "push_events"));
}

/* GitLab: an unknown event name is refused, naming the valid ones */
static void
test_gitlab_webhook_unknown_event(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL)
		return;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("url"), g_strdup("https://h/x"));
	g_hash_table_insert(params, g_strdup("events"), g_strdup("push,bogus"));
	ctx = gctl_forge_context_new(GCTL_FORGE_TYPE_GITLAB, NULL, "me",
		"tools", "gitlab.com");

	req = gctl_forge_build_request(forge, GCTL_RESOURCE_KIND_WEBHOOK,
		GCTL_VERB_CREATE, ctx, params, &error);
	g_assert_null(req);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS);
	g_assert_nonnull(strstr(error->message, "bogus"));
	g_assert_nonnull(strstr(error->message, "merge_request"));
}

/* secrets are masked in printed bodies; other text is unchanged */
static void
test_api_json_redact(void)
{
	g_autofree gchar *plain = NULL;
	g_autofree gchar *masked = NULL;
	g_autofree gchar *not_json = NULL;

	plain = gctl_api_json_redact("{\"default_branch\":\"ma\\\"in\"}");
	g_assert_cmpstr(plain, ==, "{\"default_branch\":\"ma\\\"in\"}");

	masked = gctl_api_json_redact(
		"{\"config\":{\"url\":\"u\",\"secret\":\"s\"},\"token\":\"t\","
		"\"password\":\"p\"}");
	g_assert_null(strstr(masked, "\"s\""));
	g_assert_null(strstr(masked, "\"t\""));
	g_assert_null(strstr(masked, "\"p\""));
	g_assert_nonnull(strstr(masked, "\"url\":\"u\""));
	g_assert_nonnull(strstr(masked, "\"secret\":\"***\""));

	not_json = gctl_api_json_redact("not json");
	g_assert_cmpstr(not_json, ==, "not json");
}

/* A credential's name may have more in it than the word itself. */
static void
test_api_json_redact_names(void)
{
	g_autofree gchar *masked = NULL;

	masked = gctl_api_json_redact(
		"{\"remote_password\":\"p1\",\"nested\":[{\"authToken\":\"p2\","
		"\"CLIENT_SECRET\":\"p3\"}],\"interval\":\"8h\"}");
	g_assert_cmpstr(masked, ==,
		"{\"remote_password\":\"***\",\"nested\":[{\"authToken\":"
		"\"***\",\"CLIENT_SECRET\":\"***\"}],\"interval\":\"8h\"}");
}

/* Whitespace around a token is dropped, inside it is an error. */
static void
test_api_clean_token(void)
{
	static const gchar *bad[] = {
		"a b", "a\tb", "a\nX-Evil: 1", "a\rb", "a\001b", "a\177b"
	};
	g_autoptr(GError) error = NULL;
	g_autofree gchar *token = NULL;
	gsize i;

	token = gctl_api_clean_token(" \tabc-1_2.3\r\n", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(token, ==, "abc-1_2.3");

	g_assert_null(gctl_api_clean_token(NULL, &error));
	g_assert_null(gctl_api_clean_token("", &error));
	g_assert_null(gctl_api_clean_token(" \n", &error));
	g_assert_no_error(error);

	for (i = 0; i < G_N_ELEMENTS(bad); i++) {
		g_assert_null(gctl_api_clean_token(bad[i], &error));
		g_assert_error(error, GCTL_ERROR, GCTL_ERROR_AUTH);
		g_clear_error(&error);
	}
}

static void
test_github_webhook_create(void)
{
	check_webhook_create(GCTL_FORGE_TYPE_GITHUB, "name", "web");
}

static void
test_forgejo_webhook_create(void)
{
	check_webhook_create(GCTL_FORGE_TYPE_FORGEJO, "type", "forgejo");
}

static void
test_gitea_webhook_create(void)
{
	check_webhook_create(GCTL_FORGE_TYPE_GITEA, "type", "gitea");
}

/* Forgejo's merge is a POST with "Do" (VENTURE #1006) */
static void
test_forgejo_merge_method(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("number"), g_strdup("7"));
	g_hash_table_insert(params, g_strdup("strategy"),
		g_strdup("squash"));

	req = build_kind(GCTL_FORGE_TYPE_FORGEJO, GCTL_RESOURCE_KIND_PR,
		GCTL_VERB_MERGE, params);
	if (req == NULL)
		return;
	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");

	parser = body_object(req);
	obj = json_node_get_object(json_parser_get_root(parser));
	g_assert_cmpstr(json_object_get_string_member(obj, "Do"),
		==, "squash");
}

/* the exported escaper keeps UTF-8 and escapes the rest */
static void
test_api_json_escape(void)
{
	g_autofree gchar *esc = NULL;
	g_autofree gchar *arr = NULL;

	esc = gctl_api_json_escape("a\"b\\c\n\x01 caf\xc3\xa9");
	g_assert_cmpstr(esc, ==, "a\\\"b\\\\c\\n\\u0001 caf\xc3\xa9");

	arr = gctl_api_json_csv_array(" push ,, pull_request,\"x\" ");
	g_assert_cmpstr(arr, ==, "[\"push\",\"pull_request\",\"\\\"x\\\"\"]");
	g_clear_pointer(&arr, g_free);
	arr = gctl_api_json_csv_array(NULL);
	g_assert_cmpstr(arr, ==, "[]");
}

static void
test_github_create_with_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_CREATE,
		"myorg", "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/orgs/myorg/repos") != NULL);
	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"name\":\"myrepo\"") != NULL);
}

static void
test_github_create_without_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_CREATE,
		NULL, "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/user/repos") != NULL);
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/orgs/") == NULL);
}

static void
test_github_create_private(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("myorg"));
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_CREATE,
		"myorg", "myrepo", params);
	if (req == NULL)
		return;

	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"private\":true") != NULL);
}

static void
test_github_edit_visibility(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("visibility"), g_strdup("public"));

	req = build_repo(GCTL_FORGE_TYPE_GITHUB, GCTL_VERB_EDIT,
		"myorg", "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "PATCH");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/repos/myorg/myrepo") != NULL);
	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"visibility\":\"public\"") != NULL);
}

static void
test_gitlab_create_with_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"),
		g_strdup("mygroup/sub"));
	g_hash_table_insert(params, g_strdup("namespace_id"), g_strdup("42"));

	req = build_repo(GCTL_FORGE_TYPE_GITLAB, GCTL_VERB_CREATE,
		"mygroup/sub", "myrepo", params);
	if (req == NULL)
		return;

	/* POST /projects with the id as a number (VENTURE #946) */
	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "POST");
	g_assert_cmpstr(gctl_http_request_get_url(req), ==,
		"https://gitlab.com/api/v4/projects");
	g_assert_cmpstr(gctl_http_request_get_body(req), ==,
		"{\"name\":\"myrepo\",\"namespace_id\":42,\"path\":\"myrepo\"}");
}

/* without the id the project would land in the user's own namespace */
static void
test_gitlab_create_owner_needs_id(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;

	forge = get_forge(GCTL_FORGE_TYPE_GITLAB);
	if (forge == NULL)
		return;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));
	g_hash_table_insert(params, g_strdup("owner"), g_strdup("mygroup"));
	ctx = gctl_forge_context_new(GCTL_FORGE_TYPE_GITLAB, NULL,
		"mygroup", "myrepo", "gitlab.com");

	req = gctl_forge_build_request(forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_CREATE, ctx, params, &error);
	g_assert_null(req);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS);
	g_assert_nonnull(strstr(error->message, "'mygroup'"));
}

static void
test_gitlab_create_without_owner(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup("myrepo"));

	req = build_repo(GCTL_FORGE_TYPE_GITLAB, GCTL_VERB_CREATE,
		NULL, "myrepo", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_url(req), ==,
		"https://gitlab.com/api/v4/projects");
	g_assert_cmpstr(gctl_http_request_get_body(req), ==,
		"{\"name\":\"myrepo\",\"path\":\"myrepo\"}");
}

static void
test_forgejo_edit_uses_private_bool(void)
{
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("private"), g_strdup("true"));

	req = build_repo(GCTL_FORGE_TYPE_FORGEJO, GCTL_VERB_EDIT,
		"me", "tools", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "PATCH");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/repos/me/tools") != NULL);
	g_assert_true(strstr(gctl_http_request_get_body(req),
		"\"private\":true") != NULL);
}

static void
test_github_api_passthrough(void)
{
	GctlForge *forge;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL)
		return;

	ctx = gctl_forge_context_new(
		GCTL_FORGE_TYPE_GITHUB, NULL,
		"alice", "tools", "github.com");

	req = gctl_forge_build_api_request(
		forge, "GET", "/repos/{owner}/{repo}", NULL, ctx, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "GET");
	g_assert_true(strstr(gctl_http_request_get_url(req),
		"/repos/alice/tools") != NULL);
}

static void
test_parse_github_pr_rest_json(void)
{
	GctlForge *forge;
	g_autoptr(GctlResource) res = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *json;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL)
		return;

	json = "{"
		"\"number\": 7,"
		"\"title\": \"Fix parser\","
		"\"state\": \"open\","
		"\"html_url\": \"https://github.com/a/b/pull/7\","
		"\"user\": {\"login\": \"alice\"},"
		"\"created_at\": \"2026-01-01T00:00:00Z\","
		"\"body\": \"details\""
		"}";

	res = gctl_forge_parse_get_output(
		forge, GCTL_RESOURCE_KIND_PR, json, &error);
	g_assert_no_error(error);
	g_assert_nonnull(res);
	g_assert_cmpint(gctl_resource_get_number(res), ==, 7);
	g_assert_cmpstr(gctl_resource_get_title(res), ==, "Fix parser");
	g_assert_cmpstr(gctl_resource_get_author(res), ==, "alice");
	g_assert_cmpstr(gctl_resource_get_url(res), ==,
		"https://github.com/a/b/pull/7");
}

static void
test_parse_skips_pull_requests_in_issue_list(void)
{
	GctlForge *forge;
	g_autoptr(GPtrArray) list = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *json;

	forge = get_forge(GCTL_FORGE_TYPE_GITHUB);
	if (forge == NULL)
		return;

	json = "["
		"{\"number\":1,\"title\":\"bug\",\"user\":{\"login\":\"a\"}},"
		"{\"number\":2,\"title\":\"pr\",\"user\":{\"login\":\"b\"},"
		"\"pull_request\":{}}"
		"]";

	list = gctl_forge_parse_list_output(
		forge, GCTL_RESOURCE_KIND_ISSUE, json, &error);
	g_assert_no_error(error);
	g_assert_nonnull(list);
	g_assert_cmpuint(list->len, ==, 1);
	g_assert_cmpint(gctl_resource_get_number(list->pdata[0]), ==, 1);
}

/*
 * check_repo_edit:
 * @type: Forgejo or Gitea
 * @key: a param, as cmd_repo_edit() names it
 * @value: its value
 * @expected: the exact request body
 *
 * The server ignores a key it does not know and answers 200, so the
 * whole body is compared (VENTURE #939).
 */
static void
check_repo_edit(
	GctlForgeType  type,
	const gchar   *key,
	const gchar   *value,
	const gchar   *expected
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup(key), g_strdup(value));

	req = build_repo(type, GCTL_VERB_EDIT, "me", "tools", params);
	if (req == NULL)
		return;

	g_assert_cmpstr(gctl_http_request_get_method(req), ==, "PATCH");
	g_assert_true(g_str_has_suffix(gctl_http_request_get_url(req),
		"/repos/me/tools"));
	g_assert_cmpstr(gctl_http_request_get_body(req), ==, expected);
}

static void
test_gitea_style_repo_edit_keys(gconstpointer data)
{
	GctlForgeType type = (GctlForgeType)GPOINTER_TO_INT(data);

	check_repo_edit(type, "description", "text",
		"{\"description\":\"text\"}");
	check_repo_edit(type, "default_branch", "main",
		"{\"default_branch\":\"main\"}");
	check_repo_edit(type, "homepage", "https://x.example/",
		"{\"website\":\"https://x.example/\"}");
	check_repo_edit(type, "archive", "true", "{\"archived\":true}");
	check_repo_edit(type, "archive", "false", "{\"archived\":false}");
	check_repo_edit(type, "enable_issues", "true",
		"{\"has_issues\":true}");
	check_repo_edit(type, "enable_issues", "false",
		"{\"has_issues\":false}");
	check_repo_edit(type, "enable_wiki", "true", "{\"has_wiki\":true}");
	check_repo_edit(type, "enable_wiki", "false", "{\"has_wiki\":false}");
	check_repo_edit(type, "enable_projects", "true",
		"{\"has_projects\":true}");
	check_repo_edit(type, "enable_projects", "false",
		"{\"has_projects\":false}");
}

static void
test_gitea_style_repo_edit_visibility(gconstpointer data)
{
	GctlForgeType type = (GctlForgeType)GPOINTER_TO_INT(data);

	check_repo_edit(type, "visibility", "public", "{\"private\":false}");
	check_repo_edit(type, "visibility", "private", "{\"private\":true}");

	/* gctl_cmd_ensure_repo_visibility() passes "private" itself */
	check_repo_edit(type, "private", "true", "{\"private\":true}");
	check_repo_edit(type, "private", "false", "{\"private\":false}");
}

/*
 * check_repo_edit_refused:
 * @type: Forgejo or Gitea
 * @visibility: (nullable): the visibility param, %NULL for no params
 * @code: the expected #GctlError
 * @part: text the message must contain
 */
static void
check_repo_edit_refused(
	GctlForgeType  type,
	const gchar   *visibility,
	gint           code,
	const gchar   *part
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;

	forge = get_forge(type);
	if (forge == NULL)
		return;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	if (visibility != NULL)
		g_hash_table_insert(params, g_strdup("visibility"),
			g_strdup(visibility));

	ctx = gctl_forge_context_new(type, NULL, "me", "tools", "x.example");
	req = gctl_forge_build_request(forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_EDIT, ctx, params, &error);

	g_assert_null(req);
	g_assert_error(error, GCTL_ERROR, code);
	g_assert_nonnull(strstr(error->message, part));
}

static void
test_gitea_style_repo_edit_refusals(gconstpointer data)
{
	GctlForgeType type = (GctlForgeType)GPOINTER_TO_INT(data);

	check_repo_edit_refused(type, "internal",
		GCTL_ERROR_FORGE_UNSUPPORTED, "no internal visibility");
	check_repo_edit_refused(type, "secret",
		GCTL_ERROR_INVALID_ARGS, "public, private");
	check_repo_edit_refused(type, "",
		GCTL_ERROR_INVALID_ARGS, "public, private");
	check_repo_edit_refused(type, NULL,
		GCTL_ERROR_INVALID_ARGS, "no repository setting");
}

/*
 * build_repo_edit:
 * @type: GitHub or GitLab
 * @pairs: %NULL-terminated key, value, key, value...
 * @error: return location for a #GError
 */
static GctlHttpRequest *
build_repo_edit(
	GctlForgeType        type,
	const gchar * const *pairs,
	GError             **error
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlForgeContext) ctx = NULL;
	GctlForge *forge;
	guint i;

	forge = get_forge(type);
	if (forge == NULL)
		return NULL;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	for (i = 0; pairs[i] != NULL; i += 2)
		g_hash_table_insert(params, g_strdup(pairs[i]),
			g_strdup(pairs[i + 1]));

	ctx = gctl_forge_context_new(type, NULL, "me", "tools", "x.example");
	return gctl_forge_build_request(forge, GCTL_RESOURCE_KIND_REPO,
		GCTL_VERB_EDIT, ctx, params, error);
}

/* one param gives exactly this method, URL ending and body */
static void
check_edit_request(
	GctlForgeType  type,
	const gchar   *key,
	const gchar   *value,
	const gchar   *method,
	const gchar   *suffix,
	const gchar   *body
){
	const gchar *pairs[] = { key, value, NULL };
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GError) error = NULL;

	if (!modules_available) {
		g_test_skip("Module directory not available");
		return;
	}

	req = build_repo_edit(type, pairs, &error);
	g_assert_no_error(error);
	g_assert_nonnull(req);
	g_assert_cmpstr(gctl_http_request_get_method(req), ==, method);
	g_assert_true(g_str_has_suffix(gctl_http_request_get_url(req),
		suffix));
	g_assert_cmpstr(gctl_http_request_get_body(req), ==, body);
}

/* the params give no request, this error code and this text */
static void
check_edit_error(
	GctlForgeType        type,
	const gchar * const *pairs,
	gint                 code,
	const gchar         *part
){
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GError) error = NULL;

	if (!modules_available) {
		g_test_skip("Module directory not available");
		return;
	}

	req = build_repo_edit(type, pairs, &error);
	g_assert_null(req);
	g_assert_error(error, GCTL_ERROR, code);
	g_assert_nonnull(strstr(error->message, part));
}

static void
test_github_repo_edit_keys(void)
{
	static const gchar * const cases[][3] = {
		{ "description", "text", "{\"description\":\"text\"}" },
		{ "default_branch", "main", "{\"default_branch\":\"main\"}" },
		{ "homepage", "https://x.example/",
		  "{\"homepage\":\"https://x.example/\"}" },
		{ "private", "true", "{\"private\":true}" },
		{ "private", "false", "{\"private\":false}" },
		{ "visibility", "public", "{\"visibility\":\"public\"}" },
		{ "visibility", "private", "{\"visibility\":\"private\"}" },
		{ "visibility", "internal", "{\"visibility\":\"internal\"}" },
		{ "archive", "true", "{\"archived\":true}" },
		{ "archive", "false", "{\"archived\":false}" },
		{ "enable_issues", "true", "{\"has_issues\":true}" },
		{ "enable_issues", "false", "{\"has_issues\":false}" },
		{ "enable_wiki", "true", "{\"has_wiki\":true}" },
		{ "enable_wiki", "false", "{\"has_wiki\":false}" },
		{ "enable_projects", "true", "{\"has_projects\":true}" },
		{ "enable_projects", "false", "{\"has_projects\":false}" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
		check_edit_request(GCTL_FORGE_TYPE_GITHUB, cases[i][0],
			cases[i][1], "PATCH", "/repos/me/tools", cases[i][2]);
}

static void
test_github_repo_edit_refusals(void)
{
	static const gchar * const secret[] = { "visibility", "secret", NULL };
	static const gchar * const blank[] = { "visibility", "", NULL };
	static const gchar * const none[] = { NULL };

	check_edit_error(GCTL_FORGE_TYPE_GITHUB, secret,
		GCTL_ERROR_INVALID_ARGS, "public, private, internal");
	check_edit_error(GCTL_FORGE_TYPE_GITHUB, blank,
		GCTL_ERROR_INVALID_ARGS, "public, private, internal");
	check_edit_error(GCTL_FORGE_TYPE_GITHUB, none,
		GCTL_ERROR_INVALID_ARGS, "no repository setting");
}

static void
test_gitlab_repo_edit_keys(void)
{
	static const gchar * const cases[][3] = {
		{ "description", "text", "{\"description\":\"text\"}" },
		{ "default_branch", "main", "{\"default_branch\":\"main\"}" },
		{ "visibility", "public", "{\"visibility\":\"public\"}" },
		{ "visibility", "private", "{\"visibility\":\"private\"}" },
		{ "visibility", "internal", "{\"visibility\":\"internal\"}" },
		{ "enable_issues", "true",
		  "{\"issues_access_level\":\"enabled\"}" },
		{ "enable_issues", "false",
		  "{\"issues_access_level\":\"disabled\"}" },
		{ "enable_wiki", "true",
		  "{\"wiki_access_level\":\"enabled\"}" },
		{ "enable_wiki", "false",
		  "{\"wiki_access_level\":\"disabled\"}" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
		check_edit_request(GCTL_FORGE_TYPE_GITLAB, cases[i][0],
			cases[i][1], "PUT", "/projects/me%2Ftools",
			cases[i][2]);
}

static void
test_gitlab_repo_edit_archive(void)
{
	check_edit_request(GCTL_FORGE_TYPE_GITLAB, "archive", "true",
		"POST", "/projects/me%2Ftools/archive", NULL);
	check_edit_request(GCTL_FORGE_TYPE_GITLAB, "archive", "false",
		"POST", "/projects/me%2Ftools/unarchive", NULL);
}

static void
test_gitlab_repo_edit_refusals(void)
{
	static const gchar * const homepage[] = {
		"homepage", "https://x.example/", NULL
	};
	static const gchar * const projects_on[] = {
		"enable_projects", "true", NULL
	};
	static const gchar * const projects_off[] = {
		"enable_projects", "false", "description", "text", NULL
	};
	static const gchar * const secret[] = { "visibility", "secret", NULL };
	static const gchar * const blank[] = { "visibility", "", NULL };
	static const gchar * const mixed[] = {
		"archive", "true", "description", "text", NULL
	};
	static const gchar * const mixed_level[] = {
		"archive", "false", "enable_wiki", "false", NULL
	};
	static const gchar * const none[] = { NULL };

	check_edit_error(GCTL_FORGE_TYPE_GITLAB, homepage,
		GCTL_ERROR_FORGE_UNSUPPORTED, "--homepage");
	check_edit_error(GCTL_FORGE_TYPE_GITLAB, projects_on,
		GCTL_ERROR_FORGE_UNSUPPORTED, "--enable-projects");
	check_edit_error(GCTL_FORGE_TYPE_GITLAB, projects_off,
		GCTL_ERROR_FORGE_UNSUPPORTED, "--disable-projects");
	check_edit_error(GCTL_FORGE_TYPE_GITLAB, secret,
		GCTL_ERROR_INVALID_ARGS, "public, private, internal");
	check_edit_error(GCTL_FORGE_TYPE_GITLAB, blank,
		GCTL_ERROR_INVALID_ARGS, "public, private, internal");
	check_edit_error(GCTL_FORGE_TYPE_GITLAB, mixed,
		GCTL_ERROR_INVALID_ARGS, "two separate edits");
	check_edit_error(GCTL_FORGE_TYPE_GITLAB, mixed_level,
		GCTL_ERROR_INVALID_ARGS, "two separate edits");
	check_edit_error(GCTL_FORGE_TYPE_GITLAB, none,
		GCTL_ERROR_INVALID_ARGS, "no repository setting");
}

/* ── JSON types follow the key (VENTURE #944) ────────────────────── */

/* the two values that were once typed by their text */
static const gchar * const literal_texts[] = { "true", "false" };

/*
 * typed_case:
 * @kind: the resource
 * @verb: the verb
 * @param: the param name, as the CLI sends it
 * @member: the body member it becomes
 */
typedef struct
{
	GctlResourceKind  kind;
	GctlVerb          verb;
	const gchar      *param;
	const gchar      *member;
} typed_case;

/*
 * check_typed_member:
 * @type: the forge
 * @c: the case
 * @value: "true" or "false"
 * @value_type: G_TYPE_STRING or G_TYPE_BOOLEAN
 *
 * Builds a request with one param set to @value and checks both the
 * JSON type and the content of the member it becomes.
 */
static void
check_typed_member(
	GctlForgeType     type,
	const typed_case *c,
	const gchar      *value,
	GType             value_type
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *obj;
	JsonNode *node;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("number"), g_strdup("7"));
	g_hash_table_insert(params, g_strdup(c->param), g_strdup(value));

	req = build_kind(type, c->kind, c->verb, params);
	if (req == NULL)
		return;

	g_test_message("%s=%s as %s: %s", c->param, value, c->member,
		gctl_http_request_get_body(req));
	parser = body_object(req);
	obj = json_node_get_object(json_parser_get_root(parser));
	g_assert_true(json_object_has_member(obj, c->member));
	node = json_object_get_member(obj, c->member);
	g_assert_true(JSON_NODE_HOLDS_VALUE(node));
	g_assert_cmpstr(g_type_name(json_node_get_value_type(node)), ==,
		g_type_name(value_type));

	if (value_type == G_TYPE_STRING)
		g_assert_cmpstr(json_node_get_string(node), ==, value);
	else
		g_assert_cmpint(json_node_get_boolean(node), ==,
			g_strcmp0(value, "true") == 0);
}

/* free text that reads "true" or "false" is still a string */
static void
test_text_stays_string(gconstpointer data)
{
	GctlForgeType type = (GctlForgeType)GPOINTER_TO_INT(data);
	gboolean gitlab = (type == GCTL_FORGE_TYPE_GITLAB);
	const typed_case cases[] = {
		{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_COMMENT, "body", "body" },
		{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_COMMENT, "body", "body" },
		{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_CREATE, "title", "title" },
		{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_CREATE, "body",
		  gitlab ? "description" : "body" },
		{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_EDIT, "title", "title" },
		{ GCTL_RESOURCE_KIND_ISSUE, GCTL_VERB_EDIT, "body",
		  gitlab ? "description" : "body" },
		{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_CREATE, "title", "title" },
		{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_EDIT, "body",
		  gitlab ? "description" : "body" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_CREATE, "name", "name" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_CREATE, "description",
		  "description" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT, "description",
		  "description" },
		{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_CREATE, "title", "name" },
		{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_CREATE, "notes",
		  gitlab ? "description" : "body" },
		{ GCTL_RESOURCE_KIND_LABEL, GCTL_VERB_CREATE, "name", "name" }
	};
	guint i;
	guint j;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
		for (j = 0; j < G_N_ELEMENTS(literal_texts); j++)
			check_typed_member(type, &cases[i], literal_texts[j],
				G_TYPE_STRING);
}

/*
 * every boolean key is still a boolean on the GitHub-style forges;
 * GitLab sends none of them
 */
static void
test_boolean_keys_stay_boolean(gconstpointer data)
{
	GctlForgeType type = (GctlForgeType)GPOINTER_TO_INT(data);
	static const typed_case cases[] = {
		{ GCTL_RESOURCE_KIND_PR, GCTL_VERB_CREATE, "draft", "draft" },
		{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_CREATE, "draft",
		  "draft" },
		{ GCTL_RESOURCE_KIND_RELEASE, GCTL_VERB_CREATE, "prerelease",
		  "prerelease" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_CREATE, "private",
		  "private" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT, "private",
		  "private" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT, "archive",
		  "archived" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT, "enable_issues",
		  "has_issues" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT, "enable_wiki",
		  "has_wiki" },
		{ GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT, "enable_projects",
		  "has_projects" }
	};
	guint i;
	guint j;

	/* the first case: only GitHub has a draft that is not in the title */
	for (i = type == GCTL_FORGE_TYPE_GITHUB ? 0 : 1;
	     i < G_N_ELEMENTS(cases); i++)
		for (j = 0; j < G_N_ELEMENTS(literal_texts); j++)
			check_typed_member(type, &cases[i], literal_texts[j],
				G_TYPE_BOOLEAN);
}

/* the function itself: the key decides the type, not the value */
static void
test_api_json_object_types(void)
{
	static const gchar * const keys[] = {
		"draft", "prerelease", "private", "archived", "has_issues",
		"has_wiki", "has_projects", "title", "body", "name",
		"description", NULL
	};
	g_autoptr(GHashTable) params = NULL;
	g_autofree gchar *body = NULL;
	guint i;
	guint j;

	for (j = 0; j < G_N_ELEMENTS(literal_texts); j++) {
		g_autoptr(JsonParser) parser = NULL;
		JsonObject *obj;

		g_clear_pointer(&params, g_hash_table_unref);
		params = g_hash_table_new(g_str_hash, g_str_equal);
		for (i = 0; keys[i] != NULL; i++)
			g_hash_table_insert(params, (gpointer)keys[i],
				(gpointer)literal_texts[j]);

		g_clear_pointer(&body, g_free);
		body = gctl_api_json_object_from_params(params, keys);
		parser = json_parser_new();
		g_assert_true(json_parser_load_from_data(parser, body, -1,
			NULL));
		obj = json_node_get_object(json_parser_get_root(parser));

		/* the first seven keys are the boolean ones */
		for (i = 0; keys[i] != NULL; i++) {
			JsonNode *node;

			node = json_object_get_member(obj, keys[i]);
			g_assert_cmpstr(
				g_type_name(json_node_get_value_type(node)), ==,
				g_type_name(i < 7 ? G_TYPE_BOOLEAN
					: G_TYPE_STRING));
		}
	}

	/* any other value on a boolean key stays a string */
	g_hash_table_remove_all(params);
	g_hash_table_insert(params, (gpointer)"draft", (gpointer)"yes\"");
	g_clear_pointer(&body, g_free);
	body = gctl_api_json_object_from_params(params, keys);
	g_assert_cmpstr(body, ==, "{\"draft\":\"yes\\\"\"}");
}

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);
	init_shared_modules();

	g_test_add_func("/forge-request/gitlab/issue-create-utf8",
		test_gitlab_issue_create_utf8);
	g_test_add_func("/forge-request/github/webhook-create",
		test_github_webhook_create);
	g_test_add_func("/forge-request/forgejo/webhook-create",
		test_forgejo_webhook_create);
	g_test_add_func("/forge-request/gitea/webhook-create",
		test_gitea_webhook_create);
	g_test_add_func("/forge-request/forgejo/webhook-defaults",
		test_forgejo_webhook_defaults);
	g_test_add_func("/forge-request/gitlab/webhook-create",
		test_gitlab_webhook_create);
	g_test_add_func("/forge-request/gitlab/webhook-unknown-event",
		test_gitlab_webhook_unknown_event);
	g_test_add_func("/api-util/json-redact", test_api_json_redact);
	g_test_add_func("/api-util/json-redact-names",
		test_api_json_redact_names);
	g_test_add_func("/api-util/clean-token", test_api_clean_token);
	g_test_add_func("/forge-request/forgejo/merge-method",
		test_forgejo_merge_method);
	g_test_add_func("/api-util/json-escape", test_api_json_escape);
	g_test_add_func("/forge-request/github/release-create",
		test_github_release_create);
	g_test_add_func("/forge-request/forgejo/release-create",
		test_forgejo_release_create);
	g_test_add_func("/forge-request/gitea/release-create",
		test_gitea_release_create);
	g_test_add_func("/forge-request/gitlab/release-create",
		test_gitlab_release_create);
	g_test_add_func("/forge-request/github/create-with-owner",
		test_github_create_with_owner);
	g_test_add_func("/forge-request/github/create-without-owner",
		test_github_create_without_owner);
	g_test_add_func("/forge-request/github/create-private",
		test_github_create_private);
	g_test_add_func("/forge-request/github/edit-visibility",
		test_github_edit_visibility);
	g_test_add_func("/forge-request/gitlab/create-with-owner",
		test_gitlab_create_with_owner);
	g_test_add_func("/forge-request/gitlab/create-owner-needs-id",
		test_gitlab_create_owner_needs_id);
	g_test_add_func("/forge-request/gitlab/create-without-owner",
		test_gitlab_create_without_owner);
	g_test_add_func("/forge-request/forgejo/edit-private",
		test_forgejo_edit_uses_private_bool);
	g_test_add_data_func("/forge-request/forgejo/repo-edit-keys",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_FORGEJO),
		test_gitea_style_repo_edit_keys);
	g_test_add_data_func("/forge-request/gitea/repo-edit-keys",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITEA),
		test_gitea_style_repo_edit_keys);
	g_test_add_data_func("/forge-request/forgejo/repo-edit-visibility",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_FORGEJO),
		test_gitea_style_repo_edit_visibility);
	g_test_add_data_func("/forge-request/gitea/repo-edit-visibility",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITEA),
		test_gitea_style_repo_edit_visibility);
	g_test_add_data_func("/forge-request/forgejo/repo-edit-refusals",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_FORGEJO),
		test_gitea_style_repo_edit_refusals);
	g_test_add_data_func("/forge-request/gitea/repo-edit-refusals",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITEA),
		test_gitea_style_repo_edit_refusals);
	g_test_add_func("/forge-request/github/repo-edit-keys",
		test_github_repo_edit_keys);
	g_test_add_func("/forge-request/github/repo-edit-refusals",
		test_github_repo_edit_refusals);
	g_test_add_func("/forge-request/gitlab/repo-edit-keys",
		test_gitlab_repo_edit_keys);
	g_test_add_func("/forge-request/gitlab/repo-edit-archive",
		test_gitlab_repo_edit_archive);
	g_test_add_func("/forge-request/gitlab/repo-edit-refusals",
		test_gitlab_repo_edit_refusals);
	g_test_add_func("/forge-request/github/api-passthrough",
		test_github_api_passthrough);
	g_test_add_func("/forge-request/github/parse-pr-rest",
		test_parse_github_pr_rest_json);
	g_test_add_func("/forge-request/github/issue-list-skips-prs",
		test_parse_skips_pull_requests_in_issue_list);

	/* JSON types follow the key (VENTURE #944) */
	g_test_add_func("/api-util/json-object-types",
		test_api_json_object_types);
	g_test_add_data_func("/forge-request/github/text-stays-string",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITHUB),
		test_text_stays_string);
	g_test_add_data_func("/forge-request/gitlab/text-stays-string",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITLAB),
		test_text_stays_string);
	g_test_add_data_func("/forge-request/forgejo/text-stays-string",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_FORGEJO),
		test_text_stays_string);
	g_test_add_data_func("/forge-request/gitea/text-stays-string",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITEA),
		test_text_stays_string);
	g_test_add_data_func("/forge-request/github/boolean-keys",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITHUB),
		test_boolean_keys_stay_boolean);
	g_test_add_data_func("/forge-request/forgejo/boolean-keys",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_FORGEJO),
		test_boolean_keys_stay_boolean);
	g_test_add_data_func("/forge-request/gitea/boolean-keys",
		GINT_TO_POINTER(GCTL_FORGE_TYPE_GITEA),
		test_boolean_keys_stay_boolean);

	return g_test_run();
}
