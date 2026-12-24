/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-cmd-dispatch.c - Shared forge REST dispatch for command handlers
 */

#define GCTL_COMPILATION

#include "commands/gitctl-cmd-common-private.h"
#include "core/gitctl-config-private.h"
#include "core/gitctl-remote-url-private.h"

#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <string.h>

/* global options every verb also accepts; set once by the program */
static const GOptionEntry     *verb_globals = NULL;
static GctlCmdGlobalsApplyFunc verb_globals_apply = NULL;
static gpointer                verb_globals_data = NULL;

void
gctl_cmd_set_verb_globals(
	const GOptionEntry      *entries,
	GctlCmdGlobalsApplyFunc  apply,
	gpointer                 user_data
){
	verb_globals = entries;
	verb_globals_apply = apply;
	verb_globals_data = user_data;
}

/*
 * verb_has_long:
 * verb_has_short:
 *
 * Whether the verb's own option table uses this long name or short
 * letter.
 */
static gboolean
verb_has_long(
	const GOptionEntry *verb_entries,
	const gchar        *long_name
){
	const GOptionEntry *e;

	if (verb_entries == NULL)
		return FALSE;
	for (e = verb_entries; e->long_name != NULL; e++) {
		if (g_strcmp0(e->long_name, long_name) == 0)
			return TRUE;
	}
	return FALSE;
}

static gboolean
verb_has_short(
	const GOptionEntry *verb_entries,
	gchar               short_name
){
	const GOptionEntry *e;

	if (verb_entries == NULL || short_name == '\0')
		return FALSE;
	for (e = verb_entries; e->long_name != NULL; e++) {
		if (e->short_name == short_name)
			return TRUE;
	}
	return FALSE;
}

GOptionGroup *
gctl_cmd_verb_globals_group(
	const GOptionEntry *verb_entries
){
	g_autofree GOptionEntry *kept = NULL;
	GOptionGroup *group;
	const GOptionEntry *e;
	guint n;
	guint i;

	if (verb_globals == NULL)
		return NULL;

	/* copy the globals the verb does not shadow, plus the terminator */
	for (n = 0; verb_globals[n].long_name != NULL; n++)
		;
	kept = g_new0(GOptionEntry, n + 1);
	i = 0;
	for (e = verb_globals; e->long_name != NULL; e++) {
		if (verb_has_long(verb_entries, e->long_name))
			continue;
		kept[i] = *e;
		if (verb_has_short(verb_entries, e->short_name))
			kept[i].short_name = '\0';
		i++;
	}

	/* g_option_group_add_entries() copies the array */
	group = g_option_group_new("global", "Global Options:",
	                           "Show global options", NULL, NULL);
	g_option_group_add_entries(group, kept);
	return group;
}

gboolean
gctl_cmd_apply_verb_globals(
	GError **error
){
	if (verb_globals_apply == NULL)
		return TRUE;
	return verb_globals_apply(verb_globals_data, error);
}

gboolean
gctl_cmd_check_positionals(
	gint         *argc,
	gchar       **argv,
	const gchar  *usage
){
	g_auto(GStrv) words = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *name = NULL;
	gint n_named;
	gint i;

	/* GOption keeps the "--" if a later argument begins with '-' */
	for (i = 1; i < *argc; i++) {
		if (g_strcmp0(argv[i], "--") != 0)
			continue;
		for (; i < *argc; i++)
			argv[i] = argv[i + 1];
		(*argc)--;
	}

	/* "<source-url> --to <forge> - text": an option is not counted */
	n_named = 0;
	words = g_strsplit(usage, " ", -1);
	for (i = 0; words[i] != NULL && g_strcmp0(words[i], "-") != 0; i++) {
		if (g_str_has_prefix(words[i], "--")) {
			if (words[i + 1] != NULL)
				i++;
			continue;
		}
		n_named++;
		g_free(name);
		/* "[owner/repo]" and "[owner/]<name>" are repositories */
		name = strchr(words[i], '/') != NULL
			? g_strdup("repository")
			: g_strdelimit(g_strndup(words[i] + 1,
				strlen(words[i]) - 2), "-", ' ');
	}

	if (*argc - 1 <= n_named)
		return TRUE;

	shown = gctl_arg_for_message(argv[n_named + 1]);
	if (n_named == 0)
		g_printerr("error: unexpected argument '%s'\n", shown);
	else if (n_named == 1)
		g_printerr("error: only one %s may be given, but found extra "
		           "argument '%s'\n", name, shown);
	else
		g_printerr("error: only %d arguments may be given, but found "
		           "extra argument '%s'\n", n_named, shown);
	return FALSE;
}

/*
 * check_path_value:
 * @what: what @value is, for the message
 * @value: (nullable): an identifier that becomes a part of the path
 * @error: return location for a #GError
 *
 * An empty identifier, "." and ".." make the path another one: DELETE
 * .../hooks/.. is a DELETE of the repository (VENTURE #1004).  "%2e" is
 * encoded again and means itself.
 *
 * Returns: %FALSE with @error set if @value cannot be sent
 */
static gboolean
check_path_value(
	const gchar  *what,
	const gchar  *value,
	GError      **error
){
	if (value == NULL)
		return TRUE;
	if (value[0] != '\0' && g_strcmp0(value, ".") != 0 &&
	    g_strcmp0(value, "..") != 0)
		return TRUE;

	g_set_error(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		"'%s' is not %s; no request was sent", value, what);
	return FALSE;
}

/*
 * gctl_cmd_check_target:
 * @context: the forge context
 * @kind: resource kind
 * @verb: action
 * @params: (nullable): request parameters
 * @error: return location for a #GError
 *
 * Whether every part of the path of a request is known.  All but a few
 * requests are about one repository.
 *
 * Returns: %FALSE with @error set if one is missing or is no name
 */
gboolean
gctl_cmd_check_target(
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	GHashTable        *params,
	GError           **error
){
	gboolean of_repo;

	if (!check_path_value("a number or an id",
	        gctl_api_param(params, "number"), error) ||
	    !check_path_value("a tag", gctl_api_param(params, "tag"),
	        error) ||
	    !check_path_value("a mirror id",
	        gctl_api_param(params, "mirror_id"), error))
		return FALSE;

	of_repo = kind != GCTL_RESOURCE_KIND_NOTIFICATION &&
	          kind != GCTL_RESOURCE_KIND_KEY &&
	          !(kind == GCTL_RESOURCE_KIND_REPO &&
	            (verb == GCTL_VERB_LIST || verb == GCTL_VERB_CREATE ||
	             verb == GCTL_VERB_MIGRATE));
	if (!of_repo || (gctl_forge_context_get_owner(context) != NULL &&
	                 gctl_forge_context_get_repo_name(context) != NULL))
		return TRUE;

	g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_INVALID_ARGS,
		kind == GCTL_RESOURCE_KIND_REPO
			? "no repository given and not inside a checkout of "
			  "one; name it as owner/repo"
			: "no repository given and not inside a checkout of "
			  "one; name it with --repo owner/repo");
	return FALSE;
}

GctlCommandResult *
gctl_cmd_forge_call_for_answer(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GctlResourceKind   kind,
	GctlVerb           verb,
	GHashTable        *params,
	GctlHttpAnswer    *answer,
	GError           **error
){
	g_autoptr(GctlHttpRequest) req = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	GctlHttpAnswer own_answer;
	GctlHttpClient *http;
	gboolean labels_apart;

	/*
	 * A forge redirects the old name of a repository.  What deletes
	 * something, or changes a repository itself, must not go on to one
	 * that the user did not name: with an answer to fill in, no redirect
	 * is followed.
	 */
	if (answer == NULL && (verb == GCTL_VERB_DELETE ||
	    (kind == GCTL_RESOURCE_KIND_REPO && verb == GCTL_VERB_EDIT)))
		answer = &own_answer;

	/* the request may fail before it reaches the client */
	if (answer != NULL)
		memset(answer, 0, sizeof *answer);

	http = gctl_app_get_http_client(app);
	if (http == NULL) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_GENERAL,
			"application not properly initialized");
		return NULL;
	}

	if (!gctl_cmd_check_target(context, kind, verb, params, error))
		return NULL;

	/* every repo create passes here; GitLab needs a lookup first */
	if (kind == GCTL_RESOURCE_KIND_REPO && verb == GCTL_VERB_CREATE &&
	    !gctl_cmd_add_namespace_id(app, forge, context, params, error))
		return NULL;

	if (!gctl_cmd_prepare_params(app, forge, context, kind, verb, params,
	                             error))
		return NULL;

	/* Forgejo and Gitea change the labels of an issue by another request */
	labels_apart = gctl_cmd_sets_labels_apart(forge, kind, verb, params);
	if (labels_apart && gctl_api_param(params, "title") == NULL &&
	    gctl_api_param(params, "body") == NULL &&
	    gctl_api_param(params, "assignee") == NULL)
		return gctl_cmd_set_issue_labels(app, forge, context, params,
		                                 error);

	req = gctl_forge_build_request(
		forge, kind, verb, context, params, error);
	if (req == NULL)
		return NULL;

	result = gctl_http_client_send_for_answer(
		http, req, gctl_forge_get_forge_type(forge), answer, error);
	if (labels_apart && result != NULL &&
	    gctl_command_result_get_exit_code(result) == 0) {
		g_autoptr(GctlCommandResult) labels = NULL;

		labels = gctl_cmd_set_issue_labels(app, forge, context, params,
		                                   error);
		if (labels == NULL ||
		    gctl_command_result_get_exit_code(labels) != 0) {
			g_printerr("note: the issue was changed, but not its "
			           "labels\n");
			return (GctlCommandResult *)g_steal_pointer(&labels);
		}
	}
	return (GctlCommandResult *)g_steal_pointer(&result);
}

GctlForgeContext *
gctl_cmd_repo_context_new(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *remote_url,
	const gchar   *owner,
	const gchar   *repo,
	const gchar   *host
){
	GctlForgeContext *context;

	context = gctl_forge_context_new(
		forge_type, remote_url, owner, repo, host);
	gctl_forge_context_set_api_base(context,
		gctl_config_get_api_url_for_host(
			gctl_app_get_config(app), forge_type, host));
	return context;
}

/*
 * has_dot_part:
 * @path: a path, or a URL with one
 *
 * Returns: %TRUE if a component of @path is "." or ".."
 */
static gboolean
has_dot_part(const gchar *path)
{
	g_auto(GStrv) parts = NULL;

	parts = g_strsplit(path, "/", -1);
	return g_strv_contains((const gchar * const *)parts, ".") ||
	       g_strv_contains((const gchar * const *)parts, "..");
}

gboolean
gctl_cmd_parse_mirror_url(
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo
){
	g_autofree gchar *known = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	const gchar *rest;
	const gchar *at;

	/*
	 * git takes "[HOST]" for the host also where a user name stands:
	 * it goes to the one in "[HOST]@OTHER:path", and the same in ssh://
	 */
	at = strrchr(url, '@');
	if (at != NULL && strcspn(url, "[]") < (gsize)(at - url))
		return FALSE;

	/* GUri would resolve them, and not all of git's transports do */
	if (has_dot_part(url))
		return FALSE;

	rest = strstr(url, "://");
	if (rest != NULL) {
		g_autoptr(GUri) uri = NULL;
		g_autofree gchar *scheme = NULL;
		const gchar *plain;

		scheme = g_ascii_strdown(url, (gssize)(rest - url));
		if (g_strcmp0(scheme, "ssh") == 0)
			/*
			 * git decodes all of it before it looks for the host,
			 * so an encoded '/' in the user name would move that
			 */
			plain = url;
		else if (g_strcmp0(scheme, "http") == 0 ||
		         g_strcmp0(scheme, "https") == 0)
			/* user name and password may be encoded */
			plain = strchr(rest + strlen("://"), '/');
		else
			return FALSE;

		uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
		if (uri == NULL || plain == NULL ||
		    strchr(plain, '%') != NULL ||
		    g_uri_get_query(uri) != NULL ||
		    g_uri_get_fragment(uri) != NULL)
			return FALSE;

		/* gctl_parse_remote_url() knows the scheme in lower case only */
		known = g_strconcat(scheme, rest, NULL);
	} else {
		const gchar *p;

		/* git takes NAME::ADDRESS for the remote helper NAME */
		p = url;
		while (g_ascii_isalnum(*p) || *p == '+' || *p == '-' ||
		       *p == '.')
			p++;
		if (g_str_has_prefix(p, "::"))
			return FALSE;
		known = g_strdup(url);
	}

	if (!gctl_parse_remote_url(known, &host, &owner, &repo, NULL) ||
	    host[0] == '\0')
		return FALSE;

	/*
	 * No forge has one of these characters in a name.  Brackets can be
	 * behind the last '@' as well, which can be in the path.  With a
	 * slash missing, as in http:/USER:PASSWORD@HOST/REPO, git and gitctl
	 * read the scp form: "http" is the host and the password a part of
	 * the owner, or of the name.
	 */
	if (strpbrk(host, "@?#") != NULL ||
	    strpbrk(owner, "[]@:?#") != NULL ||
	    strpbrk(repo, "[]@:?#") != NULL)
		return FALSE;

	*out_host = (gchar *)g_steal_pointer(&host);
	*out_owner = (gchar *)g_steal_pointer(&owner);
	*out_repo = (gchar *)g_steal_pointer(&repo);
	return TRUE;
}

gboolean
gctl_cmd_host_has_address(
	GctlConfig    *config,
	GctlForgeType  forge_type,
	const gchar   *host
){
	/* %NULL is the host's own https address */
	if (gctl_config_get_api_url_for_host(config, forge_type, host) == NULL ||
	    gctl_config_host_has_api_url(config, forge_type, host))
		return TRUE;

	return gctl_config_api_url_is_of_host(config, forge_type, host);
}

/*
 * default_port:
 * @uri: an http or https URL
 *
 * Returns: the port that @uri goes to if it has none of its own
 */
static gint
default_port(GUri *uri)
{
	return g_ascii_strcasecmp(g_uri_get_scheme(uri), "https") == 0
		? 443 : 80;
}

/*
 * uri_port:
 * @uri: an http or https URL
 *
 * Returns: the port that @uri goes to
 */
static gint
uri_port(GUri *uri)
{
	return g_uri_get_port(uri) > 0 ? g_uri_get_port(uri)
	                               : default_port(uri);
}

/*
 * api_uri_of_host:
 * @app: the #GctlApp instance
 * @forge_type: the forge of @host
 * @host: the host of a URL
 *
 * Returns: (transfer full) (nullable): the address that
 *     gctl_api_make_request() would use for @host
 */
static GUri *
api_uri_of_host(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *host
){
	g_autofree gchar *base = NULL;

	base = g_strdup(gctl_config_get_api_url_for_host(
		gctl_app_get_config(app), forge_type, host));
	if (base == NULL)
		base = gctl_api_default_base(forge_type, host);
	return base != NULL ? g_uri_parse(base, G_URI_FLAGS_NONE, NULL) : NULL;
}

gboolean
gctl_cmd_parse_forge_url(
	GctlApp      *app,
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo
){
	g_autofree gchar *prefix = NULL;
	GctlConfig *config;
	GctlForgeType forge_type;
	const gchar *owner;

	if (!gctl_cmd_parse_mirror_url(url, out_host, out_owner, out_repo))
		return FALSE;

	/* an SSH URL never has the path of the web pages */
	if (g_ascii_strncasecmp(url, "http://", 7) != 0 &&
	    g_ascii_strncasecmp(url, "https://", 8) != 0)
		return TRUE;
	config = gctl_app_get_config(app);
	forge_type = gctl_config_get_forge_for_host(config, *out_host);
	if (forge_type == GCTL_FORGE_TYPE_UNKNOWN)
		return TRUE;
	prefix = gctl_config_dup_web_prefix(config, forge_type, *out_host);
	owner = gctl_skip_path_prefix(*out_owner, prefix);
	if (owner != *out_owner && *owner != '\0') {
		gchar *rest;

		rest = g_strdup(owner);
		g_free(*out_owner);
		*out_owner = rest;
	}
	return TRUE;
}

/*
 * api_is_on:
 * @api: the address of an API
 * @host: a hostname, or HOST:PORT
 *
 * Returns: %TRUE if @api is on @host
 */
static gboolean
api_is_on(
	GUri        *api,
	const gchar *host
){
	g_autofree gchar *named = NULL;

	named = g_strdup_printf("%s:%d", g_uri_get_host(api), uri_port(api));
	return gctl_same_host(g_uri_get_host(api), host) ||
	       gctl_same_host(named, host);
}

/*
 * gctl_cmd_check_url_port:
 * @app: the #GctlApp instance
 * @forge_type: the forge of @host
 * @url: a URL gctl_cmd_parse_mirror_url() took
 * @host: its host
 *
 * The config names a server by its host alone.  An http or https URL
 * with a port of its own may be another server on the same host, unless
 * the API is on that port too.  The port of an ssh URL says nothing
 * about the API, and the default port is the same as none.
 *
 * Returns: (transfer full) (nullable): what is wrong with the port, or
 *     %NULL
 */
gchar *
gctl_cmd_check_url_port(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *url,
	const gchar   *host
){
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GUri) api = NULL;
	gint port;

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	/* the scp form is no URI; -1 is no port, and 0 is one */
	if (uri == NULL || g_uri_get_port(uri) < 0 ||
	    g_ascii_strcasecmp(g_uri_get_scheme(uri), "ssh") == 0)
		return NULL;
	port = g_uri_get_port(uri);
	if (port == default_port(uri))
		return NULL;

	api = api_uri_of_host(app, forge_type, host);
	if (api != NULL && api_is_on(api, host) &&
	    uri_port(api) == port)
		return NULL;

	return g_strdup_printf("the URL has port %d, but the API address of "
		"that host is on another host or port, so it may be another "
		"server's", port);
}

/*
 * gctl_cmd_check_password_url:
 * @app: the #GctlApp instance
 * @forge_type: the forge of @host
 * @url: the URL of a push mirror that gctl_cmd_parse_mirror_url() took
 * @host: its host
 *
 * The config has the token of a host, and says with its API address
 * which server that is.  The source forge sends the token to @url, so a
 * token that gitctl chose itself is given to it only if @url is that
 * server: https without a port of its own, or else on the port of the
 * API.  Over http anybody on the way can read it, so there the API has to
 * be http on the same host as well: then the token goes that way already
 * (VENTURE #953).  Without a port that is port 80, and the API has to be
 * there too.  The ssh URLs do not use it.
 *
 * Returns: (transfer full) (nullable): why the token is not for @url, or
 *     %NULL if it is
 */
gchar *
gctl_cmd_check_password_url(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *url,
	const gchar   *host
){
	g_autoptr(GUri) uri = NULL;
	g_autoptr(GUri) api = NULL;
	gboolean has_address;

	/* the scp form of ssh */
	if (strstr(url, "://") == NULL)
		return NULL;
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL)
		return g_strdup("the URL cannot be read");
	if (g_ascii_strcasecmp(g_uri_get_scheme(uri), "ssh") == 0)
		return NULL;
	/* a web browser's parser ends the host there, others do not */
	if (strchr(url, '\\') != NULL)
		return g_strdup("the URL has a backslash, which some programs "
			"take for the end of the host");

	has_address = gctl_cmd_host_has_address(
		gctl_app_get_config(app), forge_type, host);
	if (g_ascii_strcasecmp(g_uri_get_scheme(uri), "https") != 0) {
		api = api_uri_of_host(app, forge_type, host);
		if (!has_address || api == NULL ||
		    g_ascii_strcasecmp(g_uri_get_scheme(api), "http") != 0 ||
		    !api_is_on(api, host))
			return g_strdup("the URL is http, which sends a "
				"password in clear text, and the config has "
				"no http API address on that host");
		/* gctl_cmd_check_url_port() has nothing to say about port 80 */
		if ((g_uri_get_port(uri) < 0 ||
		     g_uri_get_port(uri) == default_port(uri)) &&
		    uri_port(api) != default_port(uri))
			return g_strdup_printf("the URL is http on port %d, "
				"but the API address of that host is on port "
				"%d, so it may be another server's, and http "
				"sends a password in clear text",
				default_port(uri), uri_port(api));
	} else if (!has_address && g_uri_get_port(uri) >= 0 &&
	           g_uri_get_port(uri) != default_port(uri)) {
		return g_strdup_printf("the URL has port %d, and the config "
			"has no API address for that host, so it may be "
			"another server's", g_uri_get_port(uri));
	}

	return gctl_cmd_check_url_port(app, forge_type, url, host);
}

/* ── Repository visibility ───────────────────────────────────────────── */

/*
 * json_bool:
 * @obj: a JSON object
 * @member: member name
 * @out: (out): its value
 *
 * Returns: %TRUE if @member is there and a boolean
 */
static gboolean
json_bool(
	JsonObject  *obj,
	const gchar *member,
	gboolean    *out
){
	JsonNode *node;

	node = json_object_get_member(obj, member);
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_BOOLEAN)
		return FALSE;

	*out = json_node_get_boolean(node);
	return TRUE;
}

/*
 * load_object:
 * @parser: a parser, which owns the result
 * @response: (nullable): the text of an answer
 *
 * Returns: (transfer none) (nullable): the JSON object that @response is
 */
static JsonObject *
load_object(
	JsonParser  *parser,
	const gchar *response
){
	JsonNode *root;

	if (response == NULL ||
	    !json_parser_load_from_data(parser, response, -1, NULL))
		return NULL;
	root = json_parser_get_root(parser);
	return (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
		? json_node_get_object(root) : NULL;
}

/*
 * names_other_repo:
 * @response: (nullable): a repository as the forge answers it
 * @context: the repository that was asked for
 *
 * GitLab has the whole name in "path_with_namespace", the others in
 * "full_name".  No forge tells names apart by their case.
 *
 * Returns: %TRUE if the answer has that member and it is not the name of
 *     @context; %FALSE if there is none
 */
static gboolean
names_other_repo(
	const gchar      *response,
	GctlForgeContext *context
){
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *asked = NULL;
	JsonObject *obj;
	JsonNode *node;

	parser = json_parser_new();
	obj = load_object(parser, response);
	if (obj == NULL)
		return FALSE;
	node = json_object_get_member(obj,
		gctl_forge_context_get_forge_type(context) ==
		GCTL_FORGE_TYPE_GITLAB ? "path_with_namespace" : "full_name");
	if (node == NULL)
		return FALSE;
	if (!JSON_NODE_HOLDS_VALUE(node) ||
	    json_node_get_value_type(node) != G_TYPE_STRING)
		return TRUE;

	asked = g_strdup_printf("%s/%s",
		gctl_forge_context_get_owner(context),
		gctl_forge_context_get_repo_name(context));
	return g_ascii_strcasecmp(json_node_get_string(node), asked) != 0;
}

/*
 * parse_visibility:
 * @response: (nullable): a repository as the forge answers it
 * @forge_type: the forge, for the names of the members
 *
 * GitHub and GitLab have the string "visibility".  GitHub has "private"
 * as well, but that is also true for an internal repository, so it is
 * never enough; it only must not contradict.  Forgejo and Gitea have the
 * boolean "private", and "internal" for a repository that is open to
 * whoever is signed in.
 *
 * Returns: the visibility, unknown unless the answer clearly says it
 */
static const gchar *
json_text(
	JsonObject  *obj,
	const gchar *member
);

static GctlRepoVisibility
parse_visibility(
	const gchar   *response,
	GctlForgeType  forge_type
){
	g_autoptr(JsonParser) parser = NULL;

	parser = json_parser_new();
	return gctl_cmd_visibility_of_repo(
		load_object(parser, response), forge_type);
}

/*
 * json_text:
 * @obj: a JSON object
 * @member: member name
 *
 * Returns: (transfer none) (nullable): its value, if it is a string
 */
static const gchar *
json_text(
	JsonObject  *obj,
	const gchar *member
){
	JsonNode *node;

	node = json_object_get_member(obj, member);
	return node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
		json_node_get_value_type(node) == G_TYPE_STRING
		? json_node_get_string(node) : NULL;
}

GctlRepoVisibility
gctl_cmd_visibility_of_repo(
	JsonObject    *obj,
	GctlForgeType  forge_type
){
	const gchar *text;
	gboolean is_private;
	gboolean is_internal;
	gboolean has_private;

	if (obj == NULL)
		return GCTL_REPO_VISIBILITY_UNKNOWN;
	has_private = json_bool(obj, "private", &is_private);

	if (forge_type == GCTL_FORGE_TYPE_FORGEJO ||
	    forge_type == GCTL_FORGE_TYPE_GITEA) {
		if (!has_private)
			return GCTL_REPO_VISIBILITY_UNKNOWN;
		if (json_bool(obj, "internal", &is_internal) && is_internal)
			return GCTL_REPO_VISIBILITY_INTERNAL;
		/* of an owner that only users who signed in can see */
		text = json_object_has_member(obj, "owner") &&
			JSON_NODE_HOLDS_OBJECT(json_object_get_member(obj,
				"owner"))
			? json_text(json_object_get_object_member(obj, "owner"),
				"visibility") : NULL;
		if (!is_private && text != NULL &&
		    g_strcmp0(text, "public") != 0)
			return GCTL_REPO_VISIBILITY_INTERNAL;
		return is_private ? GCTL_REPO_VISIBILITY_PRIVATE
		                  : GCTL_REPO_VISIBILITY_PUBLIC;
	}

	text = json_text(obj, "visibility");
	if (text == NULL)
		return GCTL_REPO_VISIBILITY_UNKNOWN;
	/* a public GitLab project can keep its code to its members */
	if (g_strcmp0(text, "public") == 0 &&
	    (g_strcmp0(json_text(obj, "repository_access_level"),
	               "private") == 0 ||
	     g_strcmp0(json_text(obj, "repository_access_level"),
	               "disabled") == 0))
		return GCTL_REPO_VISIBILITY_INTERNAL;

	if (g_strcmp0(text, "internal") == 0)
		return GCTL_REPO_VISIBILITY_INTERNAL;
	if (g_strcmp0(text, "private") == 0 && (!has_private || is_private))
		return GCTL_REPO_VISIBILITY_PRIVATE;
	if (g_strcmp0(text, "public") == 0 && (!has_private || !is_private))
		return GCTL_REPO_VISIBILITY_PUBLIC;
	return GCTL_REPO_VISIBILITY_UNKNOWN;
}

/* the word for a visibility that is known */
static const gchar *
visibility_name(GctlRepoVisibility visibility)
{
	switch (visibility) {
	case GCTL_REPO_VISIBILITY_PUBLIC:   return "public";
	case GCTL_REPO_VISIBILITY_INTERNAL: return "internal";
	case GCTL_REPO_VISIBILITY_PRIVATE:  return "private";
	default:                            return "unknown";
	}
}

/*
 * describe_failure:
 * @result: (nullable): the result of a request
 * @answer: what is known of the answer
 * @error: (nullable): the error, if there is no @result
 *
 * Why a request failed, in a few words.  The forge's own text is left
 * out: it is not always one line, and may repeat what was sent.
 *
 * Returns: (transfer full) (nullable): the reason, or %NULL if the
 *     request did not fail
 */
static gchar *
describe_failure(
	const GctlCommandResult *result,
	const GctlHttpAnswer    *answer,
	const GError            *error
){
	if (result == NULL)
		return g_strdup(error != NULL ? error->message
		                              : "unknown error");
	if (gctl_command_result_get_exit_code(result) == 0)
		return NULL;
	return g_strdup_printf("HTTP %u%s", answer->status,
		answer->no_token ? ", and no token was sent" : "");
}

GctlRepoVisibility
gctl_cmd_get_repo_visibility(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	gchar            **out_reason
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	GctlRepoVisibility visibility;
	GctlHttpAnswer answer;

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	result = gctl_cmd_forge_call_for_answer(app, forge, context,
		GCTL_RESOURCE_KIND_REPO, GCTL_VERB_GET, params,
		&answer, &error);

	*out_reason = describe_failure(result, &answer, error);
	if (*out_reason != NULL)
		return GCTL_REPO_VISIBILITY_UNKNOWN;

	if (names_other_repo(
	        gctl_command_result_get_stdout(result), context)) {
		*out_reason = g_strdup("the answer names another repository");
		return GCTL_REPO_VISIBILITY_UNKNOWN;
	}

	visibility = parse_visibility(
		gctl_command_result_get_stdout(result),
		gctl_forge_get_forge_type(forge));
	if (visibility == GCTL_REPO_VISIBILITY_UNKNOWN)
		*out_reason = g_strdup("the answer does not say the visibility");
	return visibility;
}

gboolean
gctl_cmd_ensure_repo_visibility(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	gboolean           want_private,
	gchar            **out_reason
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *change_failure = NULL;
	g_autofree gchar *get_failure = NULL;
	GctlRepoVisibility wanted;
	GctlRepoVisibility found;
	GctlForgeType forge_type;
	GctlHttpAnswer answer;
	const gchar *name;

	*out_reason = NULL;
	forge_type = gctl_forge_get_forge_type(forge);
	wanted = want_private ? GCTL_REPO_VISIBILITY_PRIVATE
	                      : GCTL_REPO_VISIBILITY_PUBLIC;
	name = visibility_name(wanted);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:
	case GCTL_FORGE_TYPE_GITLAB:
		g_hash_table_insert(params, g_strdup("visibility"),
			g_strdup(name));
		break;
	default:
		g_hash_table_insert(params, g_strdup("private"),
			g_strdup(want_private ? "true" : "false"));
		break;
	}

	if (gctl_app_get_verbose(app)) {
		g_autofree gchar *shown = NULL;

		shown = gctl_repo_for_message(
			gctl_forge_context_get_owner(context),
			gctl_forge_context_get_repo_name(context));
		g_printerr("note: setting %s visibility to %s\n",
			shown, name);
	}

	result = gctl_cmd_forge_call_for_answer(app, forge, context,
		GCTL_RESOURCE_KIND_REPO, GCTL_VERB_EDIT, params,
		&answer, &error);
	if (gctl_app_get_dry_run(app))
		return TRUE;

	change_failure = describe_failure(result, &answer, error);
	if (change_failure == NULL &&
	    !names_other_repo(gctl_command_result_get_stdout(result),
	                      context) &&
	    parse_visibility(gctl_command_result_get_stdout(result),
	                     forge_type) == wanted)
		return TRUE;

	/* whatever came of the change, what the forge says now counts */
	found = gctl_cmd_get_repo_visibility(
		app, forge, context, &get_failure);
	if (found == wanted)
		return TRUE;

	{
		g_autofree gchar *change = NULL;
		g_autofree gchar *state = NULL;

		change = (change_failure != NULL)
			? g_strdup_printf("the change to %s failed (%s)",
			                  name, change_failure)
			: g_strdup_printf("the forge accepted the change to %s",
			                  name);
		state = (get_failure != NULL)
			? g_strdup_printf("its visibility could not be "
			                  "read (%s)", get_failure)
			: g_strdup_printf("the forge says that it is %s",
			                  visibility_name(found));
		*out_reason = g_strdup_printf("%s, %s %s", change,
			change_failure != NULL ? "and" : "but", state);
	}
	return FALSE;
}

gboolean
gctl_cmd_owner_is_org(const gchar *owner)
{
	g_auto(GStrv) own = NULL;
	guint i;

	if (owner == NULL)
		return FALSE;
	own = g_strsplit_set(gctl_cmd_own_accounts(), ", ", -1);
	for (i = 0; own[i] != NULL; i++) {
		if (own[i][0] != '\0' &&
		    g_ascii_strcasecmp(own[i], owner) == 0)
			return FALSE;
	}
	return TRUE;
}

const gchar *
gctl_cmd_own_accounts(void)
{
	const gchar *names;

	names = g_getenv("GITCTL_USER");
	return names != NULL ? names : "";
}

/*
 * source_is_empty:
 * @app: the #GctlApp instance
 * @source: the repository to mirror from
 *
 * Asks the forge whether the repository has no code.  Forgejo and Gitea
 * say "empty", GitLab "empty_repo".
 *
 * Returns: %TRUE if it says so; %FALSE also if it cannot be read
 */
static gboolean
source_is_empty(
	GctlApp          *app,
	GctlForgeContext *source
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *failure = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;
	GctlHttpAnswer answer;
	JsonObject *obj;
	gboolean empty;

	forge = gctl_module_manager_find_forge(
		gctl_app_get_module_manager(app),
		gctl_forge_context_get_forge_type(source));
	if (forge == NULL)
		return FALSE;
	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	result = gctl_cmd_forge_call_for_answer(app, forge, source,
		GCTL_RESOURCE_KIND_REPO, GCTL_VERB_GET, params,
		&answer, &error);
	failure = describe_failure(result, &answer, error);
	if (failure != NULL)
		return FALSE;

	parser = json_parser_new();
	obj = load_object(parser, gctl_command_result_get_stdout(result));
	return obj != NULL &&
	       (json_bool(obj, "empty", &empty) ||
	        json_bool(obj, "empty_repo", &empty)) && empty;
}

gboolean
gctl_cmd_prepare_mirror_destination(
	GctlApp            *app,
	GctlForge          *forge,
	const gchar        *url,
	const gchar        *host,
	const gchar        *owner,
	const gchar        *repo,
	GctlDestVisibility  visibility,
	GctlForgeContext   *source,
	gboolean            must_be_new
){
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *create_failure = NULL;
	g_autofree gchar *reason = NULL;
	g_autofree gchar *no_address = NULL;
	GctlForgeType forge_type;
	GctlHttpAnswer answer;
	const gchar *forge_name;
	gboolean want_private;
	gboolean names_owner;
	gboolean is_new;

	forge_type = gctl_forge_get_forge_type(forge);
	forge_name = gctl_forge_type_to_string(forge_type);
	want_private = visibility == GCTL_DEST_VISIBILITY_PRIVATE ||
		visibility == GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW;

	/* another server's repository of that name is not to be touched */
	if (!gctl_cmd_host_has_address(
	        gctl_app_get_config(app), forge_type, host))
		no_address = g_strdup_printf("the host has no api_url, and "
			"forges.%s.api_url is the address of the configured "
			"default_host",
			forge_name);
	else
		no_address = gctl_cmd_check_url_port(
			app, forge_type, url, host);
	if (no_address != NULL) {
		g_printerr("error: cannot ask for %s/%s on %s: %s. No mirror "
		           "to it was added. Set api_url on the entry of '%s' "
		           "under forges.%s.hosts, or add the mirror without a "
		           "check with 'mirror add --no-create-repo'\n",
		           owner, repo, host, no_address, host, forge_name);
		return FALSE;
	}

	context = gctl_cmd_repo_context_new(
		app, forge_type, url, owner, repo, host);

	params = g_hash_table_new_full(
		g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("name"), g_strdup(repo));
	/*
	 * On your own account a request that names the owner is refused.
	 * GitLab looks the owner up, whatever it is (VENTURE #969).
	 */
	names_owner = forge_type == GCTL_FORGE_TYPE_GITLAB ||
		gctl_cmd_owner_is_org(owner);
	if (names_owner)
		g_hash_table_insert(params, g_strdup("owner"),
			g_strdup(owner));
	if (want_private)
		g_hash_table_insert(params, g_strdup("private"),
			g_strdup("true"));
	else
		g_hash_table_insert(params, g_strdup("public"),
			g_strdup("true"));

	if (gctl_app_get_verbose(app))
		g_printerr("note: creating destination repo %s/%s on %s\n",
			owner, repo, forge_name);

	result = gctl_cmd_forge_call_for_answer(app, forge, context,
		GCTL_RESOURCE_KIND_REPO, GCTL_VERB_CREATE, params,
		&answer, &error);
	create_failure = describe_failure(result, &answer, error);
	if (create_failure != NULL && must_be_new)
		g_printerr("warning: repo creation on %s failed: %s\n",
		           forge_name, create_failure);
	else if (create_failure != NULL)
		g_printerr("warning: repo creation on %s failed: %s; "
		           "%s/%s on %s may already exist, continuing\n",
		           forge_name, create_failure, owner, repo, host);
	if (create_failure != NULL && names_owner &&
	    forge_type != GCTL_FORGE_TYPE_GITLAB && result != NULL &&
	    answer.status == 404)
		g_printerr("note: '%s' was taken as an organization. If it is "
		           "your own account, add it to GITCTL_USER.\n", owner);

	/* the token may be of another account than GITCTL_USER says */
	if (!names_owner && create_failure == NULL &&
	    !gctl_app_get_dry_run(app) &&
	    names_other_repo(
	        gctl_command_result_get_stdout(result), context)) {
		g_printerr("error: GITCTL_USER has %s, but the token for %s is "
		           "of another account: the repository WAS created "
		           "there and not as %s/%s. No mirror to it was "
		           "added.\n", owner, host, owner, repo);
		return FALSE;
	}

	/* only a 201 says that the repository was not there before */
	is_new = gctl_app_get_dry_run(app) || (answer.status == 201 &&
		!names_other_repo(gctl_command_result_get_stdout(result),
		                  context));
	if (!is_new && (must_be_new || source_is_empty(app, source))) {
		g_printerr("error: %s/%s on %s was not created now, so it may "
		           "have code. A mirror from a repository that is still "
		           "empty would delete its branches and tags: no mirror "
		           "to it was added. Push to the source repository first, "
		           "and then use 'mirror add'\n", owner, repo, host);
		return FALSE;
	}
	if (visibility == GCTL_DEST_VISIBILITY_PRIVATE_IF_NEW && !is_new) {
		GctlRepoVisibility found;

		/* to make it private could cost it its stars and forks */
		found = gctl_cmd_get_repo_visibility(
			app, forge, context, &reason);
		if (found == GCTL_REPO_VISIBILITY_PRIVATE)
			return TRUE;
		if (reason == NULL)
			reason = g_strdup_printf("the forge says that it is %s",
				visibility_name(found));
		g_printerr("error: %s/%s on %s is not confirmed private: %s. "
		           "The source is not known to be public, so no "
		           "mirror to it was added. --private changes the "
		           "repository to private first, --public mirrors to "
		           "a public one\n", owner, repo, host, reason);
		return FALSE;
	}
	if (visibility == GCTL_DEST_VISIBILITY_PUBLIC_IF_NEW) {
		if (answer.status != 201)
			return TRUE;
		if (names_other_repo(
		        gctl_command_result_get_stdout(result), context)) {
			g_printerr("warning: the forge's answer to the "
			           "creation of %s/%s on %s names another "
			           "repository; its visibility was not "
			           "changed\n", owner, repo, host);
			return TRUE;
		}
	}

	if (gctl_cmd_ensure_repo_visibility(
	        app, forge, context, want_private, &reason))
		return TRUE;

	if (!want_private) {
		g_printerr("warning: %s/%s on %s is not confirmed public: %s\n",
			owner, repo, host, reason);
		return TRUE;
	}
	g_printerr("error: %s/%s on %s is not confirmed private: %s. "
	           "No mirror to it was added.\n", owner, repo, host, reason);
	return FALSE;
}

/**
 * run_git:
 * @app: application
 * @argv: git argv
 *
 * Runs a local git subprocess through #GctlExecutor, for as long as it
 * takes: a large repository needs more than the usual time to clone, and
 * git killed halfway leaves a broken directory.
 *
 * Returns: 0 on success
 */
static gint
run_git(
	GctlApp               *app,
	const gchar * const   *argv
){
	GctlExecutor *executor;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	gint timeout;

	executor = gctl_app_get_executor(app);
	timeout = gctl_executor_get_timeout(executor);
	gctl_executor_set_timeout(executor, 0);
	result = gctl_executor_run(executor, argv, &error);
	gctl_executor_set_timeout(executor, timeout);
	if (result == NULL) {
		g_printerr("error: %s\n",
			error != NULL ? error->message : "git failed");
		return 1;
	}
	if (gctl_command_result_get_exit_code(result) != 0) {
		const gchar *err;

		err = gctl_command_result_get_stderr(result);
		if (err != NULL && err[0] != '\0')
			g_printerr("error: %s\n", err);
		else
			g_printerr("error: git exited with status %d\n",
				gctl_command_result_get_exit_code(result));
		return 1;
	}

	return 0;
}

/*
 * forge_env_token_name:
 * @forge_type: a forge type
 *
 * Returns: (transfer none) (nullable): the environment variable with
 *     the forge's token
 */
static const gchar *
forge_env_token_name(GctlForgeType forge_type)
{
	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:  return "GITHUB_TOKEN";
	case GCTL_FORGE_TYPE_GITLAB:  return "GITLAB_TOKEN";
	case GCTL_FORGE_TYPE_FORGEJO: return "FORGEJO_TOKEN";
	case GCTL_FORGE_TYPE_GITEA:   return "GITEA_TOKEN";
	default:                      return NULL;
	}
}

gboolean
gctl_cmd_check_host_token(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *base = NULL;

	/* no forge, no requests */
	if (host == NULL || forge_type == GCTL_FORGE_TYPE_UNKNOWN)
		return TRUE;

	/* the address gctl_api_make_request() would use */
	base = g_strdup(gctl_config_get_api_url_for_host(
		gctl_app_get_config(app), forge_type, host));
	if (base == NULL)
		base = gctl_api_default_base(forge_type, host);

	if (gctl_http_client_check_token(gctl_app_get_http_client(app),
	                                 forge_type, host, base, &error))
		return TRUE;

	g_printerr("error: %s\n", error->message);
	return FALSE;
}

/*
 * choose_host_token:
 * @app: the #GctlApp instance
 * @forge_type: forge of @host
 * @host: the host the credential is for
 * @out_token: (out) (transfer full) (nullable): the token
 * @out_env_name: (out) (nullable): the forge's variable, if @out_token
 *     is from it or it was withheld
 * @error: return location for a #GError, or %NULL
 *
 * Returns: %FALSE with @error set if the token that belongs to @host
 *     cannot be used
 */
static gboolean
choose_host_token(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	gchar         **out_token,
	const gchar   **out_env_name,
	GError        **error
){
	g_autoptr(GError) token_error = NULL;
	g_autofree gchar *env_token = NULL;
	GctlConfig *config;
	const gchar *env_name;

	*out_token = NULL;
	*out_env_name = NULL;
	config = gctl_app_get_config(app);

	/* the host's own token, usable or not, rules out every other */
	*out_token = g_strdup(gctl_config_get_host_token(
		config, forge_type, host, &token_error));
	if (token_error != NULL) {
		g_propagate_error(error,
			(GError *)g_steal_pointer(&token_error));
		return FALSE;
	}
	if (*out_token != NULL)
		return TRUE;

	/* the variable holds the default host's token and no other's */
	env_name = forge_env_token_name(forge_type);
	if (env_name == NULL)
		return TRUE;
	env_token = gctl_api_clean_token(g_getenv(env_name), &token_error);
	if (env_token == NULL && token_error == NULL)
		return TRUE;

	*out_env_name = env_name;
	if (!gctl_config_host_takes_env_token(config, forge_type, host))
		return TRUE;
	if (token_error != NULL) {
		g_propagate_prefixed_error(error,
			(GError *)g_steal_pointer(&token_error),
			"cannot use the token in %s for %s: ", env_name, host);
		return FALSE;
	}

	*out_token = (gchar *)g_steal_pointer(&env_token);
	return TRUE;
}

/*
 * say_token_used:
 * @app: the #GctlApp instance
 * @forge_type: forge of @host
 * @host: the host the token is for
 * @env_name: (nullable): the variable it is from, or %NULL for the config
 *
 * With --verbose, says where the token is from.
 */
static void
say_token_used(
	GctlApp       *app,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *env_name
){
	if (!gctl_app_get_verbose(app))
		return;
	if (env_name != NULL)
		g_printerr("note: using %s for %s\n", env_name, host);
	else
		g_printerr("note: using the token of the forges.%s."
		           "hosts entry for %s\n",
		           gctl_forge_type_to_string(forge_type), host);
}

gboolean
gctl_cmd_note_api_token(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *option
){
	GctlConfig *config;
	const gchar *forge_name;

	config = gctl_app_get_config(app);
	if (forge_type == GCTL_FORGE_TYPE_UNKNOWN ||
	    gctl_config_get_token(config, forge_type, NULL) == NULL ||
	    !gctl_config_host_takes_forge_token(config, forge_type, host))
		return FALSE;

	forge_name = gctl_forge_type_to_string(forge_type);
	g_printerr("note: using no token for %s: the one of forges.%s is for "
	           "gitctl's own requests and is not given to another server. "
	           "To authenticate, set token or token_file on the "
	           "forges.%s.hosts entry of this host ({ host: %s, "
	           "token_file: PATH }), or %s.\n",
	           host, forge_name, forge_name, host, option);
	return TRUE;
}

gboolean
gctl_cmd_url_has_password(const gchar *url)
{
	const gchar *start;
	const gchar *at;

	/* git uses no password over SSH */
	start = strstr(url, "://");
	if (start == NULL || g_ascii_strncasecmp(url, "http", 4) != 0)
		return FALSE;
	start += strlen("://");
	at = g_strrstr_len(start, (gssize)strcspn(start, "/?#"), "@");
	return at != NULL && memchr(start, ':', (gsize)(at - start)) != NULL;
}

gboolean
gctl_cmd_check_mirror_password(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *url
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *problem = NULL;
	g_autofree gchar *token = NULL;
	const gchar *env_name;

	if (gctl_cmd_url_has_password(url) ||
	    choose_host_token(app, forge_type, host, &token, &env_name,
	                      &error))
		return TRUE;

	/* nobody asks for the token of a URL that gets none */
	problem = gctl_cmd_check_password_url(app, forge_type, url, host);
	if (problem != NULL)
		return TRUE;

	g_printerr("error: %s\n", error->message);
	return FALSE;
}

gboolean
gctl_cmd_choose_mirror_password(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *url,
	const gchar    *instead,
	gchar         **out_token
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *problem = NULL;
	g_autofree gchar *token = NULL;
	const gchar *forge_name;
	const gchar *env_name;

	*out_token = NULL;
	/* a login in the URL may be a limited one, given on purpose */
	if (gctl_cmd_url_has_password(url))
		return TRUE;
	choose_host_token(app, forge_type, host, &token, &env_name, &error);
	problem = gctl_cmd_check_password_url(app, forge_type, url, host);
	if (token == NULL && env_name == NULL && error == NULL) {
		/* git uses no password over ssh */
		if (problem == NULL && strstr(url, "://") != NULL &&
		    g_ascii_strncasecmp(url, "http", 4) == 0)
			gctl_cmd_note_api_token(app, forge_type, host, instead);
		return TRUE;
	}
	if (problem != NULL) {
		g_printerr("note: using no token for the mirror to %s: %s. "
		           "To send one all the same, %s.\n",
		           host, problem, instead);
		return TRUE;
	}
	if (error != NULL) {
		g_printerr("error: %s\n", error->message);
		return FALSE;
	}

	if (token != NULL) {
		say_token_used(app, forge_type, host, env_name);
	} else {
		forge_name = gctl_forge_type_to_string(forge_type);
		g_printerr("note: using no token for %s: %s belongs to the "
		           "default_host of forges.%s, or to the server of its "
		           "api_url if the config sets no default_host. To authenticate, set "
		           "token or token_file on the forges.%s.hosts entry "
		           "of this host ({ host: %s, token_file: PATH }).\n",
		           host, env_name, forge_name, forge_name, host);
	}
	*out_token = (gchar *)g_steal_pointer(&token);
	return TRUE;
}

/*
 * add_url_login:
 * @url: the URL of a mirror
 * @username: (nullable): the user name
 * @token: (nullable): the password
 *
 * Writes the credentials into an http or https URL, in place of any that
 * are there.  Without a password @url is returned as it is, and so is an
 * SSH address, where git uses no password.
 *
 * Returns: (transfer full): the URL, which is a secret with @token
 */
static gchar *
add_url_login(
	const gchar *url,
	const gchar *username,
	const gchar *token
){
	g_autofree gchar *user = NULL;
	g_autofree gchar *password = NULL;
	const gchar *start;
	const gchar *host;
	const gchar *at;

	start = strstr(url, "://");
	if (token == NULL || start == NULL ||
	    g_ascii_strncasecmp(url, "http", 4) != 0)
		return g_strdup(url);
	start += strlen("://");
	host = start;
	at = g_strrstr_len(start, (gssize)strcspn(start, "/?#"), "@");
	if (at != NULL)
		host = at + 1;

	/* a forge that has tokens takes any user name, but not none */
	user = g_uri_escape_string(username != NULL && username[0] != '\0'
		? username : "oauth2", NULL, FALSE);
	password = g_uri_escape_string(token, NULL, FALSE);
	return g_strdup_printf("%.*s%s:%s@%s", (gint)(start - url), url,
		user, password, host);
}

gchar *
gctl_cmd_build_push_mirror_body(
	GctlForgeType  forge_type,
	const gchar   *url,
	const gchar   *username,
	const gchar   *token,
	const gchar   *interval,
	gboolean       sync_on_commit,
	const gchar   *branch_filter,
	gboolean       mask_token
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonGenerator) gen = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *full_url = NULL;
	gchar *json_str;

	/* a user name alone would take the place of the URL's whole login */
	if (token == NULL && gctl_cmd_url_has_password(url))
		username = NULL;

	builder = json_builder_new();

	if (forge_type == GCTL_FORGE_TYPE_FORGEJO ||
	    forge_type == GCTL_FORGE_TYPE_GITEA)
	{
		json_builder_begin_object(builder);

		json_builder_set_member_name(builder, "remote_address");
		json_builder_add_string_value(builder, url);

		if (username != NULL)
		{
			json_builder_set_member_name(builder, "remote_username");
			json_builder_add_string_value(builder, username);
		}

		if (token != NULL)
		{
			json_builder_set_member_name(builder, "remote_password");
			json_builder_add_string_value(builder,
			                              mask_token ? "***" : token);
		}

		json_builder_set_member_name(builder, "interval");
		json_builder_add_string_value(builder, interval);

		json_builder_set_member_name(builder, "sync_on_commit");
		json_builder_add_boolean_value(builder, sync_on_commit);

		/*
		 * Forgejo stores the branch filter verbatim; omitting it
		 * leaves the mirror pushing every branch.
		 */
		if (branch_filter != NULL && *branch_filter != '\0')
		{
			json_builder_set_member_name(builder, "branch_filter");
			json_builder_add_string_value(builder, branch_filter);
		}

		json_builder_end_object(builder);
	}
	else if (forge_type == GCTL_FORGE_TYPE_GITLAB)
	{
		json_builder_begin_object(builder);

		/* GitLab takes the credentials in the URL only */
		full_url = add_url_login(url, username,
		                         mask_token && token != NULL
		                             ? "***" : token);
		json_builder_set_member_name(builder, "url");
		json_builder_add_string_value(builder, full_url);

		json_builder_set_member_name(builder, "enabled");
		json_builder_add_boolean_value(builder, TRUE);

		/* GitLab filters branches by regex rather than by glob */
		if (branch_filter != NULL && *branch_filter != '\0')
		{
			g_autofree gchar *regex = NULL;

			regex = gctl_cmd_branch_filter_to_regex(branch_filter);
			if (regex != NULL)
			{
				json_builder_set_member_name(
					builder, "mirror_branch_regex");
				json_builder_add_string_value(builder, regex);
			}
		}

		json_builder_end_object(builder);
	}
	else
	{
		/* GitHub does not support push mirrors via API */
		return NULL;
	}

	root = json_builder_get_root(builder);
	gen = json_generator_new();
	json_generator_set_root(gen, root);

	json_str = json_generator_to_data(gen, NULL);
	return json_str;
}

gboolean
gctl_cmd_check_mirror_branches(
	GctlForgeType            forge_type,
	GHashTable              *params,
	const GctlCommandResult *result
){
	g_autoptr(JsonParser) parser = NULL;
	const gchar *body;
	const gchar *text;
	JsonNode *root;

	body = gctl_api_param(params, "body");
	text = gctl_command_result_get_stdout(result);
	if (forge_type != GCTL_FORGE_TYPE_GITLAB || body == NULL ||
	    strstr(body, "\"mirror_branch_regex\"") == NULL ||
	    text == NULL || text[0] == '\0')
		return TRUE;

	parser = json_parser_new();
	root = json_parser_load_from_data(parser, text, -1, NULL)
		? json_parser_get_root(parser) : NULL;
	if (root != NULL && JSON_NODE_HOLDS_OBJECT(root) &&
	    json_text(json_node_get_object(root),
	              "mirror_branch_regex") != NULL)
		return TRUE;

	g_printerr("error: the mirror WAS added, but GitLab did not confirm "
	           "the branches, so it may push every branch. The filter "
	           "needs GitLab Premium. 'mirror list' shows the mirror, and "
	           "'mirror remove' removes it\n");
	return FALSE;
}

gboolean
gctl_cmd_check_push_mirrors(
	GctlForgeType  forge_type,
	gchar        **branches,
	const gchar   *option
){
	g_autofree gchar *filter = NULL;

	if (forge_type == GCTL_FORGE_TYPE_GITHUB) {
		g_printerr("error: push mirrors not supported on github: its "
		           "API has none, so no request was sent\n");
		return FALSE;
	}

	filter = gctl_cmd_normalize_branch_filter(branches);
	if (branches != NULL && branches[0] != NULL && filter == NULL) {
		g_printerr("error: %s names no branch; leave it out to mirror "
		           "all of them\n", option);
		return FALSE;
	}
	/* Gitea's push mirror API has no branch_filter field */
	if (filter != NULL && forge_type == GCTL_FORGE_TYPE_GITEA)
		g_printerr("warning: Gitea's push mirror API has no branch "
		           "filter; %s will be ignored\n", option);
	return TRUE;
}

gboolean
gctl_cmd_choose_host_token(
	GctlApp        *app,
	GctlForgeType   forge_type,
	const gchar    *host,
	gchar         **out_token
){
	g_autoptr(GError) error = NULL;
	const gchar *env_name;

	if (!choose_host_token(app, forge_type, host, out_token, &env_name,
	                       &error)) {
		g_printerr("error: %s\n", error->message);
		return FALSE;
	}
	if (*out_token != NULL)
		say_token_used(app, forge_type, host, env_name);
	return TRUE;
}

/*
 * web_site:
 * @config: the configuration
 * @forge_type: the forge of @host
 * @host: a hostname
 *
 * Returns: (transfer full): @host, with the path if the forge is
 *     installed below one, as in "HOST/gitlab"
 */
static gchar *
web_site(
	GctlConfig    *config,
	GctlForgeType  forge_type,
	const gchar   *host
){
	g_autofree gchar *prefix = NULL;

	prefix = gctl_config_dup_web_prefix(config, forge_type, host);
	return prefix != NULL ? g_strconcat(host, "/", prefix, NULL)
	                      : g_strdup(host);
}

gchar *
gctl_cmd_build_clone_url(
	GctlConfig     *config,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *owner,
	const gchar    *repo,
	gboolean        use_ssh
){
	g_autofree gchar *path = NULL;

	g_return_val_if_fail(host != NULL, NULL);
	g_return_val_if_fail(repo != NULL, NULL);

	if (owner != NULL)
		path = g_strdup_printf("%s/%s.git", owner, repo);
	else
		path = g_strdup_printf("%s.git", repo);

	if (!use_ssh) {
		g_autofree gchar *site = NULL;

		site = web_site(config, forge_type, host);
		return g_strdup_printf("https://%s/%s", site, path);
	}

	/*
	 * ssh_host is the SSH name of the forge's default_host (e.g.
	 * git-ssh.example.com for git.example.com).  Another host of the
	 * same forge type, such as codeberg.org beside a self-hosted
	 * Forgejo, is a different server and keeps its own name.
	 */
	return g_strdup_printf("git@%s:%s",
		gctl_config_get_ssh_name(config, forge_type, host), path);
}

/*
 * remote_is_ssh:
 * @remote_url: (nullable): the checkout's remote URL
 *
 * The resolver accepts http(s)://, git://, ssh:// (also under its old
 * names) and scp-style remotes only, so whatever is not one of the first
 * three is SSH.
 *
 * Returns: %TRUE if @remote_url is reached over SSH
 */
static gboolean
remote_is_ssh(const gchar *remote_url)
{
	return remote_url != NULL &&
	       !g_str_has_prefix(remote_url, "https://") &&
	       !g_str_has_prefix(remote_url, "http://") &&
	       !g_str_has_prefix(remote_url, "git://");
}

/*
 * gctl_cmd_remote_is_context_repo:
 * @config: the configuration, for the forge's host names
 * @context: the context, with any -R repository already applied
 *
 * Whether the checkout's own remote is the repository @context names.
 * The remote may use the forge's ssh_host where @context has its
 * default_host.  Forges ignore case in owner and repository names.
 *
 * Returns: %TRUE if both are the same repository on the same host
 */
gboolean
gctl_cmd_remote_is_context_repo(
	GctlConfig       *config,
	GctlForgeContext *context
){
	g_autofree gchar *remote_host = NULL;
	g_autofree gchar *remote_owner = NULL;
	g_autofree gchar *remote_repo = NULL;
	g_autofree gchar *prefix = NULL;
	const gchar *remote_url;
	const gchar *path;
	const gchar *host;
	GctlForgeType ft;

	remote_url = gctl_forge_context_get_remote_url(context);
	host = gctl_forge_context_get_host(context);
	ft = gctl_forge_context_get_forge_type(context);

	if (remote_url == NULL || host == NULL ||
	    !gctl_parse_remote_url(remote_url, &remote_host, &remote_owner,
	                           &remote_repo, NULL))
		return FALSE;
	gctl_config_name_host_with_port(config, ft, remote_url, &remote_host);

	if (g_ascii_strcasecmp(remote_host, host) != 0 &&
	    !gctl_same_host(host, gctl_config_get_server_name(
	        config, ft, remote_host)))
		return FALSE;

	/* the path the forge is installed below is in no SSH remote */
	path = remote_owner;
	if (!remote_is_ssh(remote_url)) {
		prefix = gctl_config_dup_web_prefix(config, ft, host);
		path = gctl_skip_path_prefix(remote_owner, prefix);
	}
	return g_ascii_strcasecmp(path,
	           gctl_forge_context_get_owner(context)) == 0 &&
	       g_ascii_strcasecmp(remote_repo,
	           gctl_forge_context_get_repo_name(context)) == 0;
}

/*
 * checkout_fetch_source:
 * @app: application
 * @context: forge context
 *
 * What `git fetch` must read a pull request from: the configured
 * remote (--remote), unless -R names another repository or --forge
 * another server, whose own URL is used then.  A pull request number
 * means nothing in any other repository (VENTURE #942).
 *
 * Returns: (transfer full) (nullable): a remote name or URL, or %NULL
 *     when the forge has no known host
 */
static gchar *
checkout_fetch_source(
	GctlApp          *app,
	GctlForgeContext *context
){
	GctlConfig *config;
	const gchar *host;

	config = gctl_app_get_config(app);
	if (gctl_cmd_remote_is_context_repo(config, context))
		return g_strdup(gctl_config_get_default_remote(config));

	host = gctl_forge_context_get_host(context);
	if (host == NULL)
		return NULL;

	return gctl_cmd_build_clone_url(
		config, gctl_forge_context_get_forge_type(context), host,
		gctl_forge_context_get_owner(context),
		gctl_forge_context_get_repo_name(context),
		remote_is_ssh(gctl_forge_context_get_remote_url(context)));
}

/*
 * open_page:
 * @app: the #GctlApp instance
 * @url: an https or http address
 *
 * Opens @url in the browser, or prints it if there is none.
 *
 * Returns: 0
 */
static gint
open_page(
	GctlApp     *app,
	const gchar *url
){
	g_autofree gchar *shown = NULL;
	g_autoptr(GError) error = NULL;

	/* the number may be any word, and the host one of the config */
	shown = gctl_arg_for_message(url);
	if (gctl_app_get_dry_run(app)) {
		g_printerr("[dry-run] open %s\n", shown);
		return 0;
	}

	if (!g_app_info_launch_default_for_uri(url, NULL, &error)) {
		g_print("%s\n", shown);
		if (error != NULL)
			g_printerr("note: could not open browser: %s\n",
				error->message);
	}
	return 0;
}

/*
 * browse_run:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @context: the repository
 * @id: the id of a CI run
 *
 * The address of a run has its number in the repository on some forges
 * and its id on others, so the forge is asked for it.
 *
 * Returns: 0 on success, 1 on error
 */
static gint
browse_run(
	GctlApp          *app,
	GctlForge        *forge,
	GctlForgeContext *context,
	const gchar      *id
){
	g_autoptr(GHashTable) params = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GctlResource) run = NULL;
	const gchar *url;

	params = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_insert(params, g_strdup("number"), g_strdup(id));
	result = gctl_cmd_send_verb(app, forge, context,
		GCTL_RESOURCE_KIND_CI, GCTL_VERB_GET, params);
	if (result == NULL)
		return 1;
	if (gctl_app_get_dry_run(app))
		return 0;

	/* the opener would take any address, also one of a local file */
	run = gctl_forge_parse_get_output(forge, GCTL_RESOURCE_KIND_CI,
		gctl_command_result_get_stdout(result), NULL);
	url = run != NULL ? gctl_resource_get_url(run) : NULL;
	if (url == NULL || (!g_str_has_prefix(url, "https://") &&
	                    !g_str_has_prefix(url, "http://"))) {
		g_printerr("error: the forge does not say where the page of "
		           "this run is\n");
		return 1;
	}
	return open_page(app, url);
}

/**
 * handle_local_verb:
 * @app: application
 * @kind: resource kind
 * @verb: CHECKOUT, CLONE, or BROWSE
 * @context: forge context
 * @id: (nullable): PR/issue number or similar
 *
 * Local git / browser operations that do not go through the REST API.
 *
 * Returns: 0 on success, 1 on error, -1 if @verb is not local
 */
static gint
handle_local_verb(
	GctlApp          *app,
	GctlResourceKind  kind,
	GctlVerb          verb,
	GctlForgeContext *context,
	const gchar      *id
){
	const gchar *host;
	const gchar *owner;
	const gchar *repo;
	GctlForgeType ft;

	host = gctl_forge_context_get_host(context);
	owner = gctl_forge_context_get_owner(context);
	repo = gctl_forge_context_get_repo_name(context);
	ft = gctl_forge_context_get_forge_type(context);

	if (verb == GCTL_VERB_BROWSE) {
		g_autofree gchar *url = NULL;
		g_autofree gchar *site = NULL;

		if (host == NULL || owner == NULL || repo == NULL) {
			g_printerr("error: cannot build browse URL without host/owner/repo\n");
			return 1;
		}
		site = web_site(gctl_app_get_config(app), ft, host);
		host = site;

		if (kind == GCTL_RESOURCE_KIND_PR && id != NULL) {
			if (ft == GCTL_FORGE_TYPE_GITLAB)
				url = g_strdup_printf("https://%s/%s/%s/-/merge_requests/%s",
					host, owner, repo, id);
			else if (ft == GCTL_FORGE_TYPE_GITHUB)
				url = g_strdup_printf("https://%s/%s/%s/pull/%s",
					host, owner, repo, id);
			else
				url = g_strdup_printf("https://%s/%s/%s/pulls/%s",
					host, owner, repo, id);
		} else if (kind == GCTL_RESOURCE_KIND_ISSUE && id != NULL) {
			if (ft == GCTL_FORGE_TYPE_GITLAB)
				url = g_strdup_printf("https://%s/%s/%s/-/issues/%s",
					host, owner, repo, id);
			else
				url = g_strdup_printf("https://%s/%s/%s/issues/%s",
					host, owner, repo, id);
		} else if (kind == GCTL_RESOURCE_KIND_CI) {
			url = g_strdup_printf("https://%s/%s/%s/%s",
				host, owner, repo,
				ft == GCTL_FORGE_TYPE_GITLAB
					? "-/pipelines" : "actions");
		} else {
			url = g_strdup_printf("https://%s/%s/%s", host, owner, repo);
		}

		return open_page(app, url);
	}

	if (verb == GCTL_VERB_CLONE) {
		g_autofree gchar *url = NULL;
		const gchar *argv[4];

		if (host == NULL || owner == NULL || repo == NULL) {
			g_printerr("error: cannot build clone URL without host/owner/repo\n");
			return 1;
		}

		/*
		 * The context's remote_url is the checkout's own remote,
		 * whatever owner/repo was asked for, so it never names the
		 * repository to clone (VENTURE #941).  It only says how the
		 * user reaches forges from here: over SSH or HTTPS.
		 */
		url = gctl_cmd_build_clone_url(
			gctl_app_get_config(app), ft, host, owner, repo,
			remote_is_ssh(gctl_forge_context_get_remote_url(context)));

		argv[0] = "git";
		argv[1] = "clone";
		argv[2] = url;
		argv[3] = NULL;
		return run_git(app, argv);
	}

	if (verb == GCTL_VERB_CHECKOUT) {
		g_autofree gchar *branch = NULL;
		g_autofree gchar *refspec = NULL;
		g_autofree gchar *source = NULL;
		const gchar *fetch[5];
		const gchar *checkout[4];
		g_autoptr(GError) error = NULL;

		if (id == NULL) {
			g_printerr("error: checkout requires a pull request number\n");
			return 1;
		}
		if (!gctl_cmd_check_target(context, kind, verb, NULL, &error)) {
			g_printerr("error: %s\n", error->message);
			return 1;
		}

		source = checkout_fetch_source(app, context);
		if (source == NULL) {
			g_printerr("error: cannot build the URL to fetch from "
			           "without a host\n");
			return 1;
		}

		if (ft == GCTL_FORGE_TYPE_GITLAB) {
			branch = g_strdup_printf("mr-%s", id);
			refspec = g_strdup_printf("merge-requests/%s/head:%s", id, branch);
		} else {
			branch = g_strdup_printf("pr-%s", id);
			refspec = g_strdup_printf("pull/%s/head:%s", id, branch);
		}

		fetch[0] = "git";
		fetch[1] = "fetch";
		fetch[2] = source;
		fetch[3] = refspec;
		fetch[4] = NULL;
		if (run_git(app, fetch) != 0)
			return 1;

		checkout[0] = "git";
		checkout[1] = "checkout";
		checkout[2] = branch;
		checkout[3] = NULL;
		return run_git(app, checkout);
	}

	return -1;
}

/* what a dry run sends as namespace_id; only the forge knows the id */
#define NAMESPACE_ID_PLACEHOLDER "NAMESPACE_ID"

/*
 * parse_namespace_id:
 * @response: (nullable): the answer to `GET /namespaces/{path}`
 * @path: the full path asked for
 * @error: return location for a #GError
 *
 * GitLab reads a path of digits as an id, so a namespace whose
 * full_path is not @path is another one and is refused.
 *
 * Returns: the id, or 0 with @error set
 */
static gint64
parse_namespace_id(
	const gchar  *response,
	const gchar  *path,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonNode *node;
	JsonObject *obj;
	const gchar *full_path;
	gint64 id;

	parser = json_parser_new();
	root = NULL;
	if (response != NULL &&
	    json_parser_load_from_data(parser, response, -1, NULL))
		root = json_parser_get_root(parser);
	obj = (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
		? json_node_get_object(root) : NULL;

	node = (obj != NULL) ? json_object_get_member(obj, "id") : NULL;
	id = (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	      json_node_get_value_type(node) == G_TYPE_INT64)
		? json_node_get_int(node) : 0;
	if (id <= 0) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"GitLab's answer for the namespace '%s' has no usable "
			"id; no repository was created", path);
		return 0;
	}

	node = json_object_get_member(obj, "full_path");
	full_path = (node != NULL && JSON_NODE_HOLDS_VALUE(node) &&
	             json_node_get_value_type(node) == G_TYPE_STRING)
		? json_node_get_string(node) : NULL;
	if (full_path != NULL && g_ascii_strcasecmp(full_path, path) != 0) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_PARSE_OUTPUT,
			"GitLab answered with the namespace '%s' for '%s'; "
			"no repository was created", full_path, path);
		return 0;
	}

	return id;
}

gboolean
gctl_cmd_add_namespace_id(
	GctlApp           *app,
	GctlForge         *forge,
	GctlForgeContext  *context,
	GHashTable        *params,
	GError           **error
){
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) lookup_error = NULL;
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autofree gchar *shown_owner = NULL;
	const gchar *owner;
	gint64 id;

	owner = gctl_api_param(params, "owner");
	if (owner == NULL ||
	    gctl_forge_get_forge_type(forge) != GCTL_FORGE_TYPE_GITLAB)
		return TRUE;

	shown_owner = gctl_arg_for_message(owner);
	/* a nested path is one segment: group%2Fsub */
	encoded = gctl_api_percent_encode(owner);
	endpoint = g_strconcat("/namespaces/", encoded, NULL);
	result = gctl_cmd_api_call(app, forge, context, "GET", endpoint,
	                           NULL, &lookup_error);
	if (result == NULL ||
	    gctl_command_result_get_exit_code(result) != 0)
	{
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"could not look up the GitLab namespace '%s'; no "
			"repository was created: %s", shown_owner,
			result != NULL
				? gctl_command_result_get_stderr(result)
				: lookup_error->message);
		return FALSE;
	}

	if (gctl_app_get_dry_run(app)) {
		g_printerr("note: the create below sends namespace_id "
			NAMESPACE_ID_PLACEHOLDER ", which stands for the id "
			"of '%s' from the lookup above\n", shown_owner);
		g_hash_table_insert(params, g_strdup("namespace_id"),
			g_strdup(NAMESPACE_ID_PLACEHOLDER));
		return TRUE;
	}

	id = parse_namespace_id(
		gctl_command_result_get_stdout(result), owner, error);
	if (id == 0)
		return FALSE;

	g_hash_table_insert(params, g_strdup("namespace_id"),
		g_strdup_printf("%" G_GINT64_FORMAT, id));
	return TRUE;
}

GctlForgeContext *
gctl_cmd_resolve_context(
	GctlApp    *app,
	GctlForge **out_forge
){
	GctlContextResolver *resolver;
	GctlModuleManager *module_manager;
	GctlConfig *config;
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GError) error = NULL;

	resolver = gctl_app_get_resolver(app);
	module_manager = gctl_app_get_module_manager(app);
	config = gctl_app_get_config(app);

	if (gctl_app_get_http_client(app) == NULL || resolver == NULL ||
	    gctl_app_get_formatter(app) == NULL ||
	    module_manager == NULL || config == NULL)
	{
		g_printerr("error: application not properly initialized\n");
		return NULL;
	}

	context = gctl_context_resolver_resolve(
		resolver, gctl_config_get_default_remote(config), &error);
	if (context == NULL) {
		g_printerr("error: failed to resolve forge context: %s\n",
			error ? error->message : "unknown error");
		return NULL;
	}

	*out_forge = gctl_module_manager_find_forge(
		module_manager, gctl_forge_context_get_forge_type(context));
	if (*out_forge == NULL) {
		g_printerr("error: no forge module available for %s\n",
			gctl_forge_type_to_string(
				gctl_forge_context_get_forge_type(context)));
		return NULL;
	}

	return (GctlForgeContext *)g_steal_pointer(&context);
}

gboolean
gctl_cmd_check_change_answer(const GctlCommandResult *result)
{
	g_autoptr(JsonParser) parser = NULL;
	const gchar *text;

	text = gctl_command_result_get_stdout(result);
	if (text == NULL || text[strspn(text, " \t\r\n")] == '\0')
		return TRUE;
	parser = json_parser_new();
	if (json_parser_load_from_data(parser, text, -1, NULL))
		return TRUE;
	g_printerr("error: the answer is not JSON, so it may not come from the "
	           "API of the forge (a sign-in page, or a wrong api_url); "
	           "check whether the change was made\n");
	return FALSE;
}

/*
 * is_same_event:
 * @taken: (nullable): an event of the forge's answer
 * @wanted: an event that was asked for
 *
 * A forge can make several events of one, or name a part by the whole:
 * pull_request_review becomes pull_request_review_approved and more.
 *
 * Returns: %TRUE if one name is the other, or its beginning up to a '_'
 */
static gboolean
is_same_event(
	const gchar *taken,
	const gchar *wanted
){
	gsize n;

	if (taken == NULL || *taken == '\0')
		return FALSE;
	n = MIN(strlen(taken), strlen(wanted));
	return strncmp(taken, wanted, n) == 0 &&
	       (taken[n] == '\0' || taken[n] == '_') &&
	       (wanted[n] == '\0' || wanted[n] == '_');
}

/*
 * check_hook_events:
 * @forge_type: the forge
 * @params: the parameters of the request, with its events
 * @result: the answer to the creation of a webhook
 *
 * Forgejo and Gitea leave an event out that they do not know, and create
 * the hook all the same.  Their answer lists what the hook is for.  They
 * have other names for a few events, so a missing one is a warning.
 *
 * Returns: %FALSE after printing the error if the hook has no event left
 */
static gboolean
check_hook_events(
	GctlForgeType            forge_type,
	GHashTable              *params,
	const GctlCommandResult *result
){
	g_autoptr(JsonParser) parser = NULL;
	g_auto(GStrv) wanted = NULL;
	const gchar *events;
	const gchar *text;
	JsonNode *root;
	JsonNode *member;
	JsonArray *taken;
	guint i;

	events = gctl_api_param(params, "events");
	text = gctl_command_result_get_stdout(result);
	if ((forge_type != GCTL_FORGE_TYPE_FORGEJO &&
	     forge_type != GCTL_FORGE_TYPE_GITEA) ||
	    events == NULL || text == NULL)
		return TRUE;

	parser = json_parser_new();
	root = json_parser_load_from_data(parser, text, -1, NULL)
		? json_parser_get_root(parser) : NULL;
	member = root != NULL && JSON_NODE_HOLDS_OBJECT(root)
		? json_object_get_member(json_node_get_object(root), "events")
		: NULL;
	if (member == NULL || !JSON_NODE_HOLDS_ARRAY(member))
		return TRUE;
	taken = json_node_get_array(member);
	if (json_array_get_length(taken) == 0) {
		g_printerr("error: the webhook WAS created, but the forge knows "
		           "none of its events, so it will never be called; "
		           "delete it and give other --events\n");
		return FALSE;
	}

	wanted = g_strsplit(events, ",", -1);
	for (i = 0; wanted[i] != NULL; i++) {
		g_autofree gchar *shown = NULL;
		gboolean found;
		guint j;

		g_strstrip(wanted[i]);
		found = wanted[i][0] == '\0';
		for (j = 0; !found && j < json_array_get_length(taken); j++) {
			JsonNode *node;

			node = json_array_get_element(taken, j);
			found = JSON_NODE_HOLDS_VALUE(node) &&
				is_same_event(json_node_get_string(node),
				              wanted[i]);
		}
		if (found)
			continue;
		shown = gctl_arg_for_message(wanted[i]);
		g_printerr("warning: the forge does not list the event '%s' "
		           "for the new webhook\n", shown);
	}
	return TRUE;
}

/* Whether --output or GITCTL_OUTPUT was given */
static gboolean output_chosen = FALSE;

void
gctl_cmd_set_output_chosen(void)
{
	output_chosen = TRUE;
}

/*
 * answer_is_list:
 * @result: the answer to a request
 *
 * Returns: %TRUE if it is a JSON array
 */
static gboolean
answer_is_list(const GctlCommandResult *result)
{
	const gchar *text;

	text = gctl_command_result_get_stdout(result);
	return text != NULL && text[strspn(text, " \t\r\n")] == '[';
}

/*
 * is_of_kind:
 * @obj: the answer to a change
 * @kind: what was changed
 *
 * The answer to a comment, a review or a merge is about that, and its "id"
 * is not one of @kind.
 *
 * Returns: %FALSE if @obj is no pull request or issue but should be one
 */
static gboolean
is_of_kind(
	JsonObject       *obj,
	GctlResourceKind  kind
){
	if (kind != GCTL_RESOURCE_KIND_PR && kind != GCTL_RESOURCE_KIND_ISSUE)
		return TRUE;
	return json_object_has_member(obj, "number") ||
	       json_object_has_member(obj, "iid");
}

/* The answers to print together, or %NULL to print each at once */
static GPtrArray *collected = NULL;

void
gctl_cmd_collect_change_answers(void)
{
	if (output_chosen && collected == NULL)
		collected = g_ptr_array_new_with_free_func(
			(GDestroyNotify)gctl_resource_free);
}

void
gctl_cmd_print_collected_answers(
	GctlApp          *app,
	GctlResourceKind  kind
){
	g_autoptr(GPtrArray) resources = NULL;

	resources = (GPtrArray *)g_steal_pointer(&collected);
	if (resources != NULL && resources->len > 0)
		gctl_output_formatter_print_list(gctl_app_get_formatter(app),
		                                 kind, resources);
}

/*
 * print_as_chosen:
 * @app: the #GctlApp instance
 * @forge: the forge module
 * @kind: what was changed
 * @text: the answer
 * @root: (nullable): the same, parsed
 *
 * Prints the answer in the format of --output, if it is a resource.
 */
static void
print_as_chosen(
	GctlApp          *app,
	GctlForge        *forge,
	GctlResourceKind  kind,
	const gchar      *text,
	JsonNode         *root
){
	g_autoptr(GPtrArray) resources = NULL;

	if (root != NULL && JSON_NODE_HOLDS_ARRAY(root)) {
		JsonArray *list;
		JsonNode *first;

		/* a list of labels or reviewers is no list of issues */
		list = json_node_get_array(root);
		first = json_array_get_length(list) > 0
			? json_array_get_element(list, 0) : NULL;
		if (first != NULL && JSON_NODE_HOLDS_OBJECT(first) &&
		    is_of_kind(json_node_get_object(first), kind))
			resources = gctl_forge_parse_list_output(forge, kind,
				text, NULL);
	} else if (root != NULL && JSON_NODE_HOLDS_OBJECT(root)) {
		JsonObject *obj;
		GctlResource *resource;

		obj = json_node_get_object(root);
		resource = is_of_kind(obj, kind)
			? gctl_forge_parse_get_output(forge, kind, text, NULL)
			: NULL;
		if (resource != NULL) {
			resources = g_ptr_array_new_with_free_func(
				(GDestroyNotify)gctl_resource_free);
			g_ptr_array_add(resources, resource);
		} else if (json_object_has_member(obj, "id")) {
			g_printerr("note: the forge answered with something "
			           "that has no form for --output; leave "
			           "--output out to see it\n");
		}
	}
	if (resources == NULL || resources->len == 0)
		return;

	if (collected != NULL) {
		g_ptr_array_extend_and_steal(collected,
			(GPtrArray *)g_steal_pointer(&resources));
		return;
	}
	gctl_output_formatter_print_list(gctl_app_get_formatter(app), kind,
	                                 resources);
}

void
gctl_cmd_print_change_answer(
	GctlApp                 *app,
	GctlForge               *forge,
	GctlResourceKind         kind,
	const GctlCommandResult *result
){
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar *cleaned = NULL;
	const gchar *text;
	JsonNode *root;

	text = gctl_command_result_get_stdout(result);
	if (text == NULL)
		text = "";
	parser = json_parser_new();
	root = json_parser_load_from_data(parser, text, -1, NULL)
		? json_parser_get_root(parser) : NULL;

	if (output_chosen) {
		print_as_chosen(app, forge, kind, text, root);
		return;
	}

	/* GitLab gives the secret that registers a runner for the project */
	if (root != NULL && JSON_NODE_HOLDS_OBJECT(root) &&
	    json_object_has_member(json_node_get_object(root),
	                           "runners_token")) {
		json_object_remove_member(json_node_get_object(root),
		                          "runners_token");
		cleaned = json_to_string(root, FALSE);
		gctl_output_write_answer(NULL, cleaned);
		return;
	}
	gctl_output_write_answer(gctl_command_result_get_stdout_bytes(result),
	                         text);
}

GctlCommandResult *
gctl_cmd_send_verb(
	GctlApp          *app,
	GctlForge        *forge,
	GctlForgeContext *context,
	GctlResourceKind  kind,
	GctlVerb          verb,
	GHashTable       *params
){
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;

	result = gctl_cmd_forge_call(
		app, forge, context, kind, verb, params, &error);
	if (result == NULL) {
		g_printerr("error: %s\n",
			error ? error->message : "request failed");
		return NULL;
	}

	if (gctl_command_result_get_exit_code(result) != 0) {
		const gchar *stderr_text;

		stderr_text = gctl_command_result_get_stderr(result);
		if (stderr_text != NULL && stderr_text[0] != '\0')
			g_printerr("error: %s\n", stderr_text);
		else
			g_printerr("error: request failed with status %d\n",
				gctl_command_result_get_exit_code(result));
		return NULL;
	}

	return (GctlCommandResult *)g_steal_pointer(&result);
}

/**
 * gctl_cmd_execute_verb:
 * @app: the #GctlApp instance
 * @kind: resource kind
 * @verb: action
 * @id: (nullable): resource identifier
 * @params: (nullable): extra parameters
 *
 * Resolves the forge, builds a REST request, sends it, and formats
 * list/get output.
 *
 * Returns: 0 on success, 1 on error
 */
gint
gctl_cmd_execute_verb(
	GctlApp          *app,
	GctlResourceKind  kind,
	GctlVerb          verb,
	const gchar      *id,
	GHashTable       *params
){
	GctlOutputFormatter *formatter;
	g_autoptr(GctlForgeContext) context = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	GctlForge *forge;
	gint local_ret;

	if (params != NULL && g_hash_table_lookup(params, "pager") != NULL)
		gctl_output_use_pager();

	context = gctl_cmd_resolve_context(app, &forge);
	if (context == NULL)
		return 1;
	formatter = gctl_app_get_formatter(app);

	if (kind == GCTL_RESOURCE_KIND_CI && verb == GCTL_VERB_BROWSE &&
	    id != NULL)
		return browse_run(app, forge, context, id);

	local_ret = handle_local_verb(app, kind, verb, context, id);
	if (local_ret >= 0)
		return local_ret;

	if (id != NULL && params != NULL) {
		g_hash_table_insert(params, g_strdup("number"), g_strdup(id));
		if (g_hash_table_lookup(params, "tag") == NULL)
			g_hash_table_insert(params, g_strdup("tag"), g_strdup(id));
	}

	if (verb == GCTL_VERB_LIST) {
		g_autoptr(GPtrArray) resources = NULL;

		resources = gctl_cmd_fetch_list(app, forge, context, kind,
		                                params, &error);
		if (resources == NULL) {
			g_printerr("error: %s\n", error->message);
			return 1;
		}
		if (!gctl_app_get_dry_run(app))
			gctl_output_formatter_print_list(
				formatter, kind, resources);
		return 0;
	}

	result = gctl_cmd_send_verb(app, forge, context, kind, verb, params);
	if (result == NULL)
		return 1;

	if (gctl_http_client_get_dry_run(gctl_app_get_http_client(app)))
		return 0;

	if (verb == GCTL_VERB_GET) {
		g_autoptr(GctlResource) resource = NULL;

		resource = gctl_forge_parse_get_output(
			forge, kind, gctl_command_result_get_stdout(result), &error);
		if (resource == NULL) {
			g_printerr("error: failed to parse output: %s\n",
				error ? error->message : "unknown error");
			return 1;
		}
		gctl_output_formatter_print_resource(formatter, resource);
	} else if (verb == GCTL_VERB_DIFF || verb == GCTL_VERB_LOG) {
		gctl_output_write_answer(
			gctl_command_result_get_stdout_bytes(result),
			gctl_command_result_get_stdout(result));
	} else {
		if (!gctl_cmd_check_change_answer(result))
			return 1;
		if (kind == GCTL_RESOURCE_KIND_MIRROR &&
		    verb == GCTL_VERB_CREATE &&
		    !gctl_cmd_check_mirror_branches(
		        gctl_forge_get_forge_type(forge), params, result))
			return 1;
		if (kind == GCTL_RESOURCE_KIND_WEBHOOK &&
		    verb == GCTL_VERB_CREATE &&
		    !check_hook_events(
		        gctl_forge_get_forge_type(forge), params, result))
			return 1;
		/*
		 * Forgejo and Gitea answer a change of only the labels with
		 * the labels.  The issue has to be read for --output.
		 */
		if (output_chosen && kind == GCTL_RESOURCE_KIND_ISSUE &&
		    verb == GCTL_VERB_EDIT && answer_is_list(result)) {
			g_clear_pointer(&result, gctl_command_result_free);
			result = gctl_cmd_send_verb(app, forge, context, kind,
			                            GCTL_VERB_GET, params);
			if (result == NULL) {
				g_printerr("note: the labels WERE changed, but "
				           "the issue could not be read\n");
				return 1;
			}
		}
		gctl_cmd_print_change_answer(app, forge, kind, result);
	}

	return 0;
}
