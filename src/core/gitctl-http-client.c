/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-http-client.c - libsoup REST client for forge APIs */

#define GCTL_COMPILATION
#include "gitctl.h"
#include "core/gitctl-http-redirect-private.h"
#include "core/gitctl-redact-private.h"

#include <libsoup/soup.h>
#include <string.h>

struct _GctlHttpClient
{
	GObject       parent_instance;

	SoupSession  *session;
	GctlConfig   *config;
	gboolean      dry_run;
	gboolean      verbose;
	gint          timeout_seconds;
	gchar        *given_base;	/* what given_token is for */
	gchar        *given_token;
	GCancellable *stop;		/* (unowned): of the request under way */
	guint         n_proxy_refusals;	/* 407 answers to that request */
};

/* the 407 answers to a request after which the password is not sent again */
#define GCTL_HTTP_PROXY_TRIES (1)

G_DEFINE_FINAL_TYPE(GctlHttpClient, gctl_http_client, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_DRY_RUN,
	PROP_VERBOSE,
	PROP_TIMEOUT,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

/**
 * apply_timeout:
 * @self: a #GctlHttpClient
 *
 * Pushes the configured timeout onto the SoupSession.  libsoup
 * treats 0 as no timeout.
 */
static void
apply_timeout(GctlHttpClient *self)
{
	guint seconds;

	seconds = (self->timeout_seconds < 0)
		? 0
		: (guint)self->timeout_seconds;
	soup_session_set_timeout(self->session, seconds);
}

static const gchar * const *
forge_token_env_vars(GctlForgeType forge_type)
{
	static const gchar * const github[] = {
		"GITCTL_GITHUB_TOKEN", "GITHUB_TOKEN", "GH_TOKEN", NULL
	};
	static const gchar * const gitlab[] = {
		"GITCTL_GITLAB_TOKEN", "GITLAB_TOKEN", "GLAB_TOKEN", NULL
	};
	static const gchar * const forgejo[] = {
		"GITCTL_FORGEJO_TOKEN", "FORGEJO_TOKEN", NULL
	};
	static const gchar * const gitea[] = {
		"GITCTL_GITEA_TOKEN", "GITEA_TOKEN", NULL
	};
	static const gchar * const none[] = { NULL };

	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:
		return github;
	case GCTL_FORGE_TYPE_GITLAB:
		return gitlab;
	case GCTL_FORGE_TYPE_FORGEJO:
		return forgejo;
	case GCTL_FORGE_TYPE_GITEA:
		return gitea;
	default:
		return none;
	}
}

/**
 * lookup_forge_token:
 * @self: a #GctlHttpClient
 * @forge_type: forge whose token to resolve
 * @from_config: whether the config's token may be used
 * @from_env: whether the variables' token may be used
 * @out_source: (out): where the token came from, for messages
 * @error: (nullable): return location for a #GError
 *
 * Resolves the forge-level token: config `token` / `token_file`, then
 * well-known environment variables.  The first one that is set decides:
 * if it is not a token, that is an error, and the next one is not tried.
 * Never logs the value.
 *
 * Returns: (transfer full) (nullable): the token, or %NULL
 */
static gchar *
lookup_forge_token(
	GctlHttpClient  *self,
	GctlForgeType    forge_type,
	gboolean         from_config,
	gboolean         from_env,
	const gchar    **out_source,
	GError         **error
){
	const gchar * const *env;

	*out_source = "none";

	if (from_config && self->config != NULL) {
		g_autoptr(GError) config_error = NULL;
		const gchar *token;

		token = gctl_config_get_token(
			self->config, forge_type, &config_error);
		if (config_error != NULL) {
			g_propagate_error(error,
				(GError *)g_steal_pointer(&config_error));
			return NULL;
		}
		if (token != NULL) {
			*out_source = "forge config token";
			return g_strdup(token);
		}
	}

	if (!from_env)
		return NULL;

	for (env = forge_token_env_vars(forge_type); *env != NULL; env++) {
		g_autoptr(GError) env_error = NULL;
		gchar *token;

		token = gctl_api_clean_token(g_getenv(*env), &env_error);
		if (env_error != NULL) {
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
				"cannot use the token in %s: %s",
				*env, env_error->message);
			return NULL;
		}
		if (token != NULL) {
			*out_source = *env;
			return token;
		}
	}

	return NULL;
}

/**
 * TokenChoice:
 * @token: (nullable) (owned): the token to send, or %NULL
 * @source: where @token came from, for messages
 * @takes_forge_token: whether the request may carry the forge-level
 *     token
 * @withheld: %TRUE when a forge-level token exists but the request does
 *     not take it
 *
 * What lookup_token() decided for one request.
 */
typedef struct {
	gchar       *token;
	const gchar *source;
	gboolean     takes_forge_token;
	gboolean     withheld;
} TokenChoice;

static void
token_choice_clear(TokenChoice *choice)
{
	g_clear_pointer(&choice->token, g_free);
}

G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(TokenChoice, token_choice_clear)

/**
 * lookup_token:
 * @self: a #GctlHttpClient
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the request is for, if known
 * @url: the request URL
 * @choice: (inout): the decision, zeroed by the caller
 * @error: (nullable): return location for a #GError
 *
 * Picks the credential for a request.  The token of @host's own `hosts`
 * entry wins.  The forge-level token (config, then environment) belongs
 * to the default host's server only (see
 * gctl_config_url_takes_forge_token()).  Any other address gets no
 * token.  Never logs the value.
 *
 * Returns: %FALSE with @error set if the token that belongs to the
 *     request cannot be used; the request must then not be sent
 */
static gboolean
lookup_token(
	GctlHttpClient  *self,
	GctlForgeType    forge_type,
	const gchar     *host,
	const gchar     *url,
	TokenChoice     *choice,
	GError         **error
){
	g_autoptr(GctlConfig) fallback = NULL;
	g_autoptr(GError) token_error = NULL;
	g_autofree gchar *unsent = NULL;
	GctlConfig *config;
	const gchar *forge_source;
	gboolean takes_config;
	gboolean takes_env;

	choice->source = "none";

	/* the API address with its path, and then the end or a '/' */
	if (self->given_token != NULL &&
	    g_str_has_prefix(url, self->given_base) &&
	    strchr("/?", url[strlen(self->given_base)]) != NULL) {
		choice->token = g_strdup(self->given_token);
		choice->source = "given token";
		return TRUE;
	}

	config = self->config;
	if (config == NULL) {
		/* Built-in hosts only, so env tokens still reach them. */
		fallback = gctl_config_new();
		config = fallback;
	}

	choice->token = g_strdup(gctl_config_get_host_token_for_url(
		config, forge_type, host, url, &token_error));
	if (token_error != NULL) {
		g_propagate_error(error,
			(GError *)g_steal_pointer(&token_error));
		return FALSE;
	}
	if (choice->token != NULL) {
		choice->source = "host entry token";
		return TRUE;
	}

	/* GITCTL_HOST_* can make them two servers */
	takes_config = gctl_config_url_takes_forge_token(
		config, forge_type, host, url);
	takes_env = gctl_config_url_takes_env_token(
		config, forge_type, host, url);
	choice->takes_forge_token = takes_config || takes_env;
	if (choice->takes_forge_token) {
		choice->token = lookup_forge_token(
			self, forge_type, takes_config, takes_env,
			&choice->source, &token_error);
		if (token_error != NULL) {
			g_autofree gchar *shown = NULL;

			shown = (host != NULL && host[0] != '\0')
				? gctl_arg_for_message(host)
				: gctl_request_url_for_message(url);
			g_propagate_prefixed_error(error,
				(GError *)g_steal_pointer(&token_error),
				"no request sent to %s: ", shown);
			return FALSE;
		}
		if (choice->token != NULL || (takes_config && takes_env))
			return TRUE;
	}

	/* one that is not usable is not sent either: no error here */
	unsent = lookup_forge_token(
		self, forge_type, TRUE, TRUE, &forge_source, &token_error);
	choice->withheld = unsent != NULL || token_error != NULL;
	return TRUE;
}

/**
 * gctl_http_client_check_token:
 * @self: a #GctlHttpClient
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the request is for, if known
 * @url: the request URL, or the API address it starts with
 * @error: (nullable): return location for a #GError
 *
 * Says whether gctl_http_client_send() would find a usable credential,
 * or none at all, for a request to @url.  A command with several
 * requests can so stop before the first.  Nothing is sent.
 *
 * Returns: %FALSE with @error set to the error that
 *     gctl_http_client_send() would give
 */
gboolean
gctl_http_client_check_token(
	GctlHttpClient  *self,
	GctlForgeType    forge_type,
	const gchar     *host,
	const gchar     *url,
	GError         **error
){
	g_auto(TokenChoice) choice = { NULL, NULL, FALSE, FALSE };

	g_return_val_if_fail(GCTL_IS_HTTP_CLIENT(self), FALSE);
	g_return_val_if_fail(url != NULL, FALSE);

	return lookup_token(self, forge_type, host, url, &choice, error);
}

/**
 * request_host:
 * @request: the request
 *
 * The name to give the server of @request in a message about the
 * config.  The URL's host is the fallback: it is not always a name that
 * can stand in `hosts` (api.github.com serves github.com).
 *
 * Returns: (transfer full): the host
 */
static gchar *
request_host(const GctlHttpRequest *request)
{
	g_autoptr(GUri) uri = NULL;
	const gchar *host;
	const gchar *url;

	host = gctl_http_request_get_host(request);
	if (host != NULL && host[0] != '\0')
		return gctl_arg_for_message(host);

	url = gctl_http_request_get_url(request);
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	return (uri != NULL && g_uri_get_host(uri) != NULL)
		? g_strdup(g_uri_get_host(uri))
		: gctl_request_url_for_message(url);
}

/*
 * has_dot_segment:
 * @path: an encoded path
 *
 * Returns: %TRUE if @path has a "." or ".." component, encoded or not,
 *     so that a server may read it as another path than it looks like
 */
static gboolean
has_dot_segment(const gchar *path)
{
	g_autofree gchar *decoded = NULL;
	g_auto(GStrv) parts = NULL;
	guint i;

	decoded = g_uri_unescape_string(path, NULL);
	if (decoded == NULL)
		return TRUE;

	parts = g_strsplit(decoded, "/", -1);
	for (i = 0; parts[i] != NULL; i++) {
		if (g_strcmp0(parts[i], ".") == 0 ||
		    g_strcmp0(parts[i], "..") == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * note_withheld:
 * @self: a #GctlHttpClient
 * @forge_type: forge that owns the request
 * @request: the request
 *
 * Tells the user once per process why @request carries no token, and
 * which config key to set for it.
 */
static void
note_withheld(
	GctlHttpClient         *self,
	GctlForgeType           forge_type,
	const GctlHttpRequest  *request
){
	static gboolean noted = FALSE;
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *host = NULL;
	const gchar *forge_name;

	if (noted)
		return;
	noted = TRUE;

	host = request_host(request);
	forge_name = gctl_forge_type_to_string(forge_type);
	uri = g_uri_parse(gctl_http_request_get_url(request),
		G_URI_FLAGS_ENCODED_PATH, NULL);
	if (uri != NULL && has_dot_segment(g_uri_get_path(uri))) {
		g_printerr("note: sending no token to %s: the path of the "
			"request has '..' in it, so a server could take it "
			"for an address outside of the API.\n", host);
		return;
	}

	g_printerr(
		"note: sending no token to %s: the forges.%s token (config "
		"or environment) is only for the address of its "
		"default_host and for its api_url. To authenticate, set "
		"token or token_file on the forges.%s.hosts entry of this "
		"host ({ host: %s, token_file: PATH }).\n",
		host, forge_name, forge_name, host);
	if (self->config != NULL &&
	    gctl_config_get_moved_host(self->config, forge_type) != NULL)
		g_printerr("note: the environment has GITCTL_HOST_* for %s, so "
			"a token variable is for that host only, and the "
			"config's token for the default_host in the config.\n",
			forge_name);
}

/**
 * apply_auth:
 * @msg: the Soup message
 * @forge_type: forge that owns the request
 * @token: (nullable): API token
 *
 * Sets the Authorization / PRIVATE-TOKEN header for @forge_type.
 * GitHub uses Bearer, GitLab uses PRIVATE-TOKEN, Forgejo/Gitea use
 * `token <value>`.
 */
static void
apply_auth(
	SoupMessage   *msg,
	GctlForgeType  forge_type,
	const gchar   *token
){
	SoupMessageHeaders *hdrs;
	g_autofree gchar *value = NULL;

	if (token == NULL || token[0] == '\0')
		return;

	hdrs = soup_message_get_request_headers(msg);

	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITLAB:
		soup_message_headers_replace(hdrs, "PRIVATE-TOKEN", token);
		break;
	case GCTL_FORGE_TYPE_FORGEJO:
	case GCTL_FORGE_TYPE_GITEA:
		value = g_strdup_printf("token %s", token);
		soup_message_headers_replace(hdrs, "Authorization", value);
		break;
	case GCTL_FORGE_TYPE_GITHUB:
	default:
		value = g_strdup_printf("Bearer %s", token);
		soup_message_headers_replace(hdrs, "Authorization", value);
		break;
	}
}

/*
 * effective_port:
 * @uri: an http or https address
 *
 * Returns: the port of @uri, also if it is the scheme's own
 */
static gint
effective_port(GUri *uri)
{
	gint port;

	port = g_uri_get_port(uri);
	if (port >= 0)
		return port;
	return g_strcmp0(g_uri_get_scheme(uri), "http") == 0 ? 80 : 443;
}

/*
 * gctl_http_uri_origin:
 * @uri: an http or https address
 *
 * The part of an address that is safe to print: a redirect target can
 * have a password in the user info or a signature in the query.
 *
 * Returns: (transfer full): "scheme://host:port"
 */
gchar *
gctl_http_uri_origin(GUri *uri)
{
	const gchar *host;
	gboolean ipv6;

	host = g_uri_get_host(uri);
	ipv6 = strchr(host, ':') != NULL;
	return g_strdup_printf("%s://%s%s%s:%d",
		g_uri_get_scheme(uri),
		ipv6 ? "[" : "", host, ipv6 ? "]" : "",
		effective_port(uri));
}

/*
 * same_origin:
 * @a: an http or https address
 * @b: an http or https address
 *
 * Returns: %TRUE if both have the same scheme, host and port
 */
static gboolean
same_origin(
	GUri *a,
	GUri *b
){
	return g_strcmp0(g_uri_get_scheme(a), g_uri_get_scheme(b)) == 0 &&
	       g_ascii_strcasecmp(g_uri_get_host(a), g_uri_get_host(b)) == 0 &&
	       effective_port(a) == effective_port(b);
}

/*
 * method_is_get / method_is_safe:
 * @method: an HTTP method
 *
 * `gitctl api get` sends the method as it was typed, so GET and HEAD
 * count in small letters too.
 *
 * Returns: %TRUE if @method is GET or HEAD; for method_is_safe() also if
 *     it is another one that writes nothing
 */
static gboolean
method_is_get(const gchar *method)
{
	return g_ascii_strcasecmp(method, "GET") == 0 ||
	       g_ascii_strcasecmp(method, "HEAD") == 0;
}

static gboolean
method_is_safe(const gchar *method)
{
	return method_is_get(method) ||
	       g_strcmp0(method, "OPTIONS") == 0 ||
	       g_strcmp0(method, "PROPFIND") == 0 ||
	       g_strcmp0(method, "TRACE") == 0;
}

/*
 * parse_target:
 * @current: the address that answered with the redirect
 * @location: its Location header, absolute or relative
 *
 * The host ends up in messages, and GUri has already decoded it, so
 * nothing is accepted that cannot stand in a hostname or IP address.
 * "a%3ab" is "a:b" by now: only an IPv6 address may have a colon.
 *
 * Returns: (transfer full) (nullable): the target, or %NULL if it is
 *     not a usable http or https address
 */
static GUri *
parse_target(
	GUri        *current,
	const gchar *location
){
	g_autoptr(GUri) target = NULL;
	const gchar *host;
	const gchar *scheme;
	const gchar *c;

	target = g_uri_parse_relative(
		current, location, SOUP_HTTP_URI_FLAGS, NULL);
	if (target == NULL)
		return NULL;

	scheme = g_uri_get_scheme(target);
	if (g_strcmp0(scheme, "http") != 0 && g_strcmp0(scheme, "https") != 0)
		return NULL;

	host = g_uri_get_host(target);
	if (host == NULL || host[0] == '\0')
		return NULL;
	for (c = host; *c != '\0'; c++) {
		if (!g_ascii_isalnum(*c) && strchr("-._:", *c) == NULL)
			return NULL;
	}
	if (strchr(host, ':') != NULL && !g_hostname_is_ip_address(host))
		return NULL;

	return (GUri *)g_steal_pointer(&target);
}

/*
 * set_not_repeated:
 * @error: (nullable): return location for a #GError
 * @from: the origin that answered
 * @status: the status of its answer
 * @method: the method of the request
 * @to: the origin of the target
 * @where: what else to say about the target, or ""
 *
 * The error for a request that is not sent again.  It does not say that
 * nothing was changed: only the server knows.
 */
static void
set_not_repeated(
	GError      **error,
	const gchar  *from,
	guint         status,
	const gchar  *method,
	const gchar  *to,
	const gchar  *where
){
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
		"%s redirects (HTTP %u) the %s request to %s%s: gitctl did "
		"not repeat it there. Check whether the repository was moved "
		"or renamed", from, status, method, to, where);
}

/*
 * gctl_http_redirect_next:
 * @current: the address that was asked
 * @method: the method it was asked with
 * @has_body: whether that request had a body
 * @status: the status of the answer
 * @location: (nullable): the Location header of the answer
 * @hop: (out): the next request; its @uri belongs to the caller
 * @error: (nullable): return location for a #GError
 *
 * Decides what follows the answer @status.  On the same origin:
 *
 * - 303: a GET (a HEAD stays one) without the body.  The server has
 *   handled the request, and the answer is elsewhere.
 * - 307 and 308, and 301 and 302 to a safe method: the same request,
 *   with its body if it has one
 * - 301 and 302 to any other method: an error.  Clients commonly send a
 *   GET then, which writes nothing and still looks like a success.
 *
 * A step from https to http is an error, and so is any request but a GET
 * or HEAD without a body that is sent to another origin.  No error has
 * more of the target than its origin.
 *
 * Any other 3xx, and one without a Location, is an error as well: it is
 * no answer to the request.  The exception is a 304 to a method that is
 * not GET or HEAD.  GitLab says so that there was nothing to change, for
 * example to a star on a project that has one.
 *
 * Returns: %FALSE with @error set if the request must stop here
 */
gboolean
gctl_http_redirect_next(
	GUri         *current,
	const gchar  *method,
	gboolean      has_body,
	guint         status,
	const gchar  *location,
	GctlHttpHop  *hop,
	GError      **error
){
	g_autoptr(GUri) target = NULL;
	g_autofree gchar *from = NULL;
	g_autofree gchar *to = NULL;
	gboolean is_safe;
	gboolean as_get;

	hop->uri = NULL;
	hop->method = NULL;
	hop->keep_body = FALSE;
	hop->needs_api = FALSE;
	hop->same_origin = FALSE;

	if (status < 300 || status >= 400)
		return TRUE;

	if (status == SOUP_STATUS_NOT_MODIFIED && !method_is_get(method))
		return TRUE;

	from = gctl_http_uri_origin(current);
	if (status != SOUP_STATUS_MOVED_PERMANENTLY &&
	    status != SOUP_STATUS_FOUND &&
	    status != SOUP_STATUS_SEE_OTHER &&
	    status != SOUP_STATUS_TEMPORARY_REDIRECT &&
	    status != SOUP_STATUS_PERMANENT_REDIRECT) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"%s answered the %s request with HTTP %u, which is "
			"neither a result nor a redirect that gitctl follows",
			from, method, status);
		return FALSE;
	}
	if (location == NULL || location[0] == '\0') {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"%s redirects (HTTP %u) the %s request without saying "
			"where to: there is no Location header",
			from, status, method);
		return FALSE;
	}

	target = parse_target(current, location);
	if (target == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"%s redirects (HTTP %u) to something that is not a "
			"usable http or https address", from, status);
		return FALSE;
	}
	to = gctl_http_uri_origin(target);

	if (g_strcmp0(g_uri_get_scheme(current), "https") == 0 &&
	    g_strcmp0(g_uri_get_scheme(target), "https") != 0) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"%s redirects (HTTP %u) to %s, which is not https: "
			"not followed", from, status, to);
		return FALSE;
	}

	hop->same_origin = same_origin(current, target);
	if (!hop->same_origin && (has_body || !method_is_get(method))) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"%s redirects (HTTP %u) the %s request to another "
			"server, %s: not followed, only a GET without a body "
			"is", from, status, method, to);
		return FALSE;
	}

	is_safe = method_is_safe(method);
	if (!is_safe && (status == SOUP_STATUS_MOVED_PERMANENTLY ||
	                 status == SOUP_STATUS_FOUND)) {
		set_not_repeated(error, from, status, method, to, "");
		return FALSE;
	}

	as_get = status == SOUP_STATUS_SEE_OTHER;
	hop->method = (as_get && g_ascii_strcasecmp(method, "HEAD") != 0)
		? "GET" : method;
	hop->keep_body = has_body && !as_get;
	hop->needs_api = !as_get && (has_body || !is_safe);
	hop->uri = (GUri *)g_steal_pointer(&target);
	return TRUE;
}

/*
 * gctl_http_client_hop_takes_token:
 * @self: a #GctlHttpClient
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the original request was for
 * @uri: the target of a redirect
 * @token: (nullable): the token of the original request
 *
 * Asks lookup_token(), as for a request of its own, which token @uri
 * gets.  Only the very same one counts: a redirect must not choose
 * another credential.  The path is compared as text there, so a target
 * that could mean another path than it says gets none.
 *
 * Without @token the question is whether @uri is an address for the
 * forge-level token, if there were one.  The config does not say that
 * of a host that this token is not for, so the answer is then %FALSE.
 *
 * Returns: %TRUE if @token, or a request without one, belongs to @uri
 */
gboolean
gctl_http_client_hop_takes_token(
	GctlHttpClient *self,
	GctlForgeType   forge_type,
	const gchar    *host,
	GUri           *uri,
	const gchar    *token
){
	g_auto(TokenChoice) choice = { NULL, NULL, FALSE, FALSE };
	g_autofree gchar *url = NULL;

	if (has_dot_segment(g_uri_get_path(uri)))
		return FALSE;

	/* a token that cannot be used is no reason to stop: none is sent */
	url = g_uri_to_string(uri);
	return lookup_token(self, forge_type, host, url, &choice, NULL) &&
	       g_strcmp0(choice.token, token) == 0 &&
	       (token != NULL || choice.takes_forge_token);
}

/*
 * without_user_info:
 * @uri: the target of a redirect
 *
 * User info is a credential as well, libsoup answers a 401 with it.  The
 * token rule cannot be asked about it, since the original request may
 * have no token, so no redirect takes it along.
 *
 * Returns: (transfer full): @uri without its user info
 */
static GUri *
without_user_info(GUri *uri)
{
	return g_uri_build(g_uri_get_flags(uri), g_uri_get_scheme(uri),
		NULL, g_uri_get_host(uri), g_uri_get_port(uri),
		g_uri_get_path(uri), g_uri_get_query(uri), NULL);
}

/*
 * Resend:
 * @body: (nullable) (owned): the request body
 * @stop: (nullable) (owned): cancels the request, if it writes
 * @answered: whether the server has answered this message once
 *
 * What has to happen when libsoup sends a message again by itself.
 */
typedef struct {
	GBytes       *body;
	GCancellable *stop;
	gboolean      answered;
} Resend;

static void
resend_free(
	gpointer  data,
	GClosure *closure
){
	Resend *resend = data;

	g_clear_pointer(&resend->body, g_bytes_unref);
	g_clear_object(&resend->stop);
	g_free(resend);
}

/*
 * on_restarted:
 * @msg: the message
 * @user_data: its Resend
 *
 * libsoup (3.6) sends a message again after a 401 for which it has a
 * password, and when a connection that already served a request closes
 * without an answer.  It has read the body once by then and would send
 * none, so the body is set again.
 *
 * In the second case the server may have handled the request, so a write
 * must not be sent twice.  A write starts on a connection of its own
 * (see new_message()), which leaves only the one that a 401 came on.
 * This handler runs before the session's, which clears the status: a
 * status says that there was an answer.
 */
static void
on_restarted(
	SoupMessage *msg,
	gpointer     user_data
){
	Resend *resend = user_data;

	if (soup_message_get_status(msg) != SOUP_STATUS_NONE)
		resend->answered = TRUE;
	else if (resend->answered && resend->stop != NULL)
		g_cancellable_cancel(resend->stop);

	if (resend->body != NULL)
		soup_message_set_request_body_from_bytes(
			msg, "application/json", resend->body);
}

/*
 * new_message:
 * @uri: the address
 * @method: the HTTP method
 * @body: (nullable): the JSON body
 * @accept: (nullable): the media type to ask for, or %NULL for JSON
 * @stop: what the message will be sent with; cancelled when libsoup is
 *     about to repeat a write that may have been handled
 *
 * Returns: (transfer full) (nullable): a message without a token, whose
 *     redirects libsoup leaves to gctl_http_client_send(), or %NULL if
 *     libsoup does not take @uri
 */
static SoupMessage *
new_message(
	GUri         *uri,
	const gchar  *method,
	const gchar  *body,
	const gchar  *accept,
	GCancellable *stop
){
	g_autoptr(SoupMessage) msg = NULL;
	Resend *resend;

	msg = soup_message_new_from_uri(method, uri);
	if (msg == NULL)
		return NULL;

	soup_message_add_flags(msg, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_headers_replace(
		soup_message_get_request_headers(msg),
		"Accept",
		accept != NULL ? accept : "application/json");

	resend = g_new0(Resend, 1);
	if (body != NULL && body[0] != '\0') {
		resend->body = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(
			msg, "application/json", resend->body);
	}
	/* libsoup never repeats a request on a connection's first use */
	if (!method_is_safe(method)) {
		resend->stop = g_object_ref(stop);
		soup_message_add_flags(msg, SOUP_MESSAGE_NEW_CONNECTION);
	}
	g_signal_connect_data(msg, "restarted", G_CALLBACK(on_restarted),
		resend, resend_free, G_CONNECT_DEFAULT);

	return (SoupMessage *)g_steal_pointer(&msg);
}

/*
 * links_have:
 * @links: a Link header
 * @rel: a relation
 *
 * Returns: whether @links has an address with that relation
 */
static gboolean
links_have(
	const gchar *links,
	const gchar *rel
){
	g_autofree gchar *quoted = NULL;
	g_autofree gchar *plain = NULL;
	const gchar *found;

	quoted = g_strdup_printf("rel=\"%s\"", rel);
	if (strstr(links, quoted) != NULL)
		return TRUE;
	plain = g_strdup_printf("rel=%s", rel);
	found = strstr(links, plain);
	return found != NULL &&
		!g_ascii_isalnum(found[strlen(plain)]) &&
		found[strlen(plain)] != '-';
}

/*
 * read_page_headers:
 * @msg: a message with its answer
 * @page: (out): what it says about other pages
 */
static void
read_page_headers(
	SoupMessage  *msg,
	GctlHttpPage *page
){
	SoupMessageHeaders *headers;
	const gchar *links;
	const gchar *total;

	headers = soup_message_get_response_headers(msg);
	links = soup_message_headers_get_list(headers, "Link");
	page->status = soup_message_get_status(msg);
	page->has_next = links != NULL && links_have(links, "next");
	/* a proxy can add links that say nothing about pages */
	page->has_links = page->has_next || (links != NULL &&
		(links_have(links, "prev") || links_have(links, "previous") ||
		 links_have(links, "first") || links_have(links, "last")));

	/* the second one is GitLab's */
	total = soup_message_headers_get_one(headers, "X-Total-Count");
	if (total == NULL)
		total = soup_message_headers_get_one(headers, "X-Total");
	page->total = total != NULL && g_ascii_isdigit(total[0])
		? g_ascii_strtoll(total, NULL, 10) : -1;
}

/* "wrote-headers": the server has at least a part of the request. */
static void
on_wrote_headers(
	SoupMessage *msg,
	gpointer     user_data
){
	gboolean *is_sent = user_data;

	*is_sent = TRUE;
}

/*
 * send_following:
 * @self: a #GctlHttpClient
 * @request: the request
 * @forge_type: forge that owns the request
 * @token: (nullable): the token of @request
 * @follow: %FALSE to make a redirect an error
 * @out_status: (out): the status of the last answer
 * @out_without_token: (out) (transfer full): the origin of the last
 *     address if a redirect led to where @request's credentials do not
 *     belong, else %NULL
 * @page: (out) (optional): what the last answer says about other pages
 * @out_after_write: (out): whether the server answered a write with 303,
 *     so that it may have handled it, also if this fails
 * @error: (nullable): return location for a #GError
 *
 * Sends @request and follows the redirects.  Each hop is a new message,
 * so it has only the headers put on it here.  Once a hop did not take
 * the token, no later one gets it, also not the first server.  User info
 * in the request's own URL is for the first request only, and so is what
 * libsoup remembers of it.  A write or a body is repeated only where the
 * token belongs, also when there is none.  After a 303 to a write only
 * such an address is followed: the answer is not on a login page.
 *
 * Returns: (transfer full) (nullable): the body of the last answer
 */
static GBytes *
send_following(
	GctlHttpClient         *self,
	const GctlHttpRequest  *request,
	GctlForgeType           forge_type,
	const gchar            *token,
	gboolean                follow,
	SoupStatus             *out_status,
	gchar                 **out_without_token,
	GctlHttpPage           *page,
	gboolean               *out_after_write,
	GError                **error
){
	g_autoptr(SoupMessage) usable = NULL;
	g_autoptr(GUri) current = NULL;
	const gchar *url;
	const gchar *method;
	const gchar *body;
	gboolean keeps;
	guint n_redirects;

	method = gctl_http_request_get_method(request);
	body = gctl_http_request_get_body(request);
	keeps = TRUE;
	*out_without_token = NULL;
	*out_after_write = FALSE;

	/*
	 * soup_message_new() says whether libsoup takes the address, and
	 * soup_message_new_from_uri() only warns if it does not.  The URL
	 * may have a password, so the message does not show it.
	 */
	url = gctl_http_request_get_url(request);
	usable = soup_message_new(method, url);
	if (usable != NULL)
		current = g_uri_parse(url, SOUP_HTTP_URI_FLAGS, NULL);
	if (current == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"Invalid HTTP request URL: not a usable http or https "
			"address. Check api_url under forges.%s in the config",
			gctl_forge_type_to_string(forge_type));
		return NULL;
	}

	for (n_redirects = 0; ; n_redirects++) {
		g_autoptr(SoupMessage) msg = NULL;
		g_autoptr(GCancellable) stop = NULL;
		g_autoptr(GBytes) response = NULL;
		g_autoptr(GError) send_error = NULL;
		g_autoptr(GUri) target = NULL;
		g_autofree gchar *origin = NULL;
		GctlHttpHop hop;
		gboolean belongs;
		gboolean is_sent;

		stop = g_cancellable_new();
		msg = new_message(current, method, body,
			gctl_http_request_get_accept(request), stop);
		if (msg == NULL) {
			g_autofree gchar *refused = NULL;

			refused = gctl_http_uri_origin(current);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"cannot send a request to %s", refused);
			return NULL;
		}
		if (keeps)
			apply_auth(msg, forge_type, token);
		if (n_redirects > 0)
			soup_message_add_flags(
				msg, SOUP_MESSAGE_DO_NOT_USE_AUTH_CACHE);

		is_sent = FALSE;
		g_signal_connect(msg, "wrote-headers",
			G_CALLBACK(on_wrote_headers), &is_sent);
		self->n_proxy_refusals = 0;
		self->stop = stop;
		response = soup_session_send_and_read(
			self->session, msg, stop, &send_error);
		self->stop = NULL;
		if (response == NULL &&
		    self->n_proxy_refusals > GCTL_HTTP_PROXY_TRIES) {
			g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"the proxy refuses the user name or the password "
				"in its address: check http_proxy and "
				"https_proxy, or the proxy settings of the "
				"desktop");
			return NULL;
		}
		if (response == NULL && g_cancellable_is_cancelled(stop)) {
			g_autofree gchar *closed = NULL;

			closed = gctl_http_uri_origin(current);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"%s closed the connection without an answer to "
				"the %s request: gitctl did not repeat it, since "
				"the server may have handled it", closed, method);
			return NULL;
		}
		if (response == NULL) {
			g_autofree gchar *shown = NULL;

			shown = gctl_text_for_message(send_error != NULL
				? send_error->message : "unknown error", TRUE);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"HTTP request failed: %s", shown);
			/* a user would repeat a merge that was done */
			if (is_sent && !method_is_safe(method))
				g_prefix_error(error, "the server may have "
					"handled the %s request, so look before "
					"you repeat it: ", method);
			return NULL;
		}

		*out_status = soup_message_get_status(msg);
		if (*out_status == SOUP_STATUS_SEE_OTHER &&
		    !method_is_safe(method))
			*out_after_write = TRUE;
		if (!follow && SOUP_STATUS_IS_REDIRECTION(*out_status) &&
		    *out_status != SOUP_STATUS_NOT_MODIFIED) {
			g_autofree gchar *from = NULL;

			from = gctl_http_uri_origin(current);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"%s redirects (HTTP %u) the repository, so it "
				"may have been renamed: use its current address",
				from, *out_status);
			return NULL;
		}
		if (!gctl_http_redirect_next(current, method,
		        body != NULL && body[0] != '\0', *out_status,
		        soup_message_headers_get_one(
		            soup_message_get_response_headers(msg), "Location"),
		        &hop, error))
			return NULL;
		target = hop.uri;
		if (target == NULL) {
			if (!keeps)
				*out_without_token =
					gctl_http_uri_origin(current);
			if (page != NULL)
				read_page_headers(msg, page);
			return (GBytes *)g_steal_pointer(&response);
		}

		origin = gctl_http_uri_origin(target);
		if (n_redirects >= GCTL_HTTP_MAX_REDIRECTS) {
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"too many redirects (more than %d), the last "
				"one to %s", GCTL_HTTP_MAX_REDIRECTS, origin);
			return NULL;
		}

		belongs = gctl_http_client_hop_takes_token(self, forge_type,
			gctl_http_request_get_host(request), target, token);
		if (hop.needs_api && !(keeps && belongs)) {
			g_autofree gchar *from = NULL;

			from = gctl_http_uri_origin(current);
			set_not_repeated(error, from, *out_status, method,
				origin, ", but not to an address that is known "
				"to be of the same API");
			return NULL;
		}

		if (*out_after_write && !(keeps && belongs)) {
			g_autofree gchar *from = NULL;

			from = gctl_http_uri_origin(current);
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
				"%s redirects (HTTP %u) to %s, but not to an "
				"address that is known to be of the same API: "
				"not followed", from, *out_status, origin);
			return NULL;
		}

		/* without a token this only decides what is said at the end */
		keeps = keeps && (token != NULL ? belongs : hop.same_origin);
		method = hop.method;
		if (!hop.keep_body)
			body = NULL;
		g_uri_unref(current);
		current = without_user_info(target);

		if (self->verbose)
			g_printerr("[http] redirect (HTTP %u): %s %s, auth: %s\n",
				*out_status, method, origin,
				(keeps && token != NULL) ? "same token" : "none");
	}
}

static void
gctl_http_client_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	GctlHttpClient *self;

	self = GCTL_HTTP_CLIENT(object);

	switch (prop_id) {
	case PROP_DRY_RUN:
		g_value_set_boolean(value, self->dry_run);
		break;
	case PROP_VERBOSE:
		g_value_set_boolean(value, self->verbose);
		break;
	case PROP_TIMEOUT:
		g_value_set_int(value, self->timeout_seconds);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
gctl_http_client_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	GctlHttpClient *self;

	self = GCTL_HTTP_CLIENT(object);

	switch (prop_id) {
	case PROP_DRY_RUN:
		self->dry_run = g_value_get_boolean(value);
		break;
	case PROP_VERBOSE:
		self->verbose = g_value_get_boolean(value);
		break;
	case PROP_TIMEOUT:
		self->timeout_seconds = g_value_get_int(value);
		if (self->session != NULL)
			apply_timeout(self);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
gctl_http_client_dispose(GObject *object)
{
	GctlHttpClient *self;

	self = GCTL_HTTP_CLIENT(object);
	g_clear_object(&self->session);
	g_clear_object(&self->config);
	g_clear_pointer(&self->given_base, g_free);
	g_clear_pointer(&self->given_token, g_free);

	G_OBJECT_CLASS(gctl_http_client_parent_class)->dispose(object);
}

static void
gctl_http_client_class_init(GctlHttpClientClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->get_property = gctl_http_client_get_property;
	object_class->set_property = gctl_http_client_set_property;
	object_class->dispose = gctl_http_client_dispose;

	properties[PROP_DRY_RUN] = g_param_spec_boolean(
		"dry-run",
		"Dry Run",
		"Print the request instead of sending it",
		FALSE,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	properties[PROP_VERBOSE] = g_param_spec_boolean(
		"verbose",
		"Verbose",
		"Log each HTTP request to stderr",
		FALSE,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	properties[PROP_TIMEOUT] = g_param_spec_int(
		"timeout",
		"Timeout",
		"Request timeout in seconds, or 0 to disable",
		0,
		G_MAXINT,
		30,
		G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

/*
 * QueuedUri:
 * @uri: the address a message was queued with
 * @from_proxy: whether its last answer was a 407
 * @client: (unowned): the client, which owns the session
 */
typedef struct {
	GUri           *uri;
	gboolean        from_proxy;
	GctlHttpClient *client;
} QueuedUri;

static void
queued_uri_free(gpointer data)
{
	QueuedUri *queued = data;

	g_uri_unref(queued->uri);
	g_free(queued);
}

/* "got-headers": notes the 407, before the session clears the status. */
static void
on_queued_got_headers(
	SoupMessage *msg,
	gpointer     user_data
){
	QueuedUri *queued = user_data;

	queued->from_proxy = soup_message_get_status(msg) ==
		SOUP_STATUS_PROXY_AUTHENTICATION_REQUIRED;
	if (queued->from_proxy)
		queued->client->n_proxy_refusals++;
}

/*
 * on_queued_restarted:
 * @msg: a message that is about to be sent again
 * @user_data: its QueuedUri
 *
 * libsoup (3.8) answers a 407 with the user info of the proxy's URL, and
 * then writes the proxy's address into the message, as it does with the
 * server's for a 401.  The request would go to the proxy itself, which
 * can answer 200 to a write that the forge never saw (VENTURE #965).
 *
 * It also sends a password that was refused 20 times, which can lock the
 * account.  The first 407 is the question and the second the refusal.
 */
static void
on_queued_restarted(
	SoupMessage *msg,
	gpointer     user_data
){
	QueuedUri *queued = user_data;

	if (queued->from_proxy)
		soup_message_set_uri(msg, queued->uri);
	if (queued->from_proxy && queued->client->stop != NULL &&
	    queued->client->n_proxy_refusals > GCTL_HTTP_PROXY_TRIES)
		g_cancellable_cancel(queued->client->stop);
	queued->from_proxy = FALSE;
}

/*
 * on_request_queued:
 * @session: the session
 * @msg: a message it got
 * @user_data: the #GctlHttpClient
 *
 * Watches every message, since the CONNECT for an https address is one
 * that libsoup makes itself.
 */
static void
on_request_queued(
	SoupSession *session,
	SoupMessage *msg,
	gpointer     user_data
){
	QueuedUri *queued;

	queued = g_new0(QueuedUri, 1);
	queued->uri = g_uri_ref(soup_message_get_uri(msg));
	queued->client = user_data;
	/* the message owns it, and with it both handlers end */
	g_object_set_data_full(G_OBJECT(msg), "gitctl-queued-uri",
		queued, queued_uri_free);
	g_signal_connect(msg, "got-headers",
		G_CALLBACK(on_queued_got_headers), queued);
	g_signal_connect(msg, "restarted",
		G_CALLBACK(on_queued_restarted), queued);
}

static void
gctl_http_client_init(GctlHttpClient *self)
{
	self->session = soup_session_new();
	g_signal_connect(self->session, "request-queued",
		G_CALLBACK(on_request_queued), self);
	self->config = NULL;
	self->dry_run = FALSE;
	self->verbose = FALSE;
	self->timeout_seconds = 30;
	soup_session_set_user_agent(self->session, "gitctl/" GCTL_VERSION);
	apply_timeout(self);
}

/**
 * gctl_http_client_new:
 * @config: (nullable) (transfer none): configuration used to resolve
 *     API tokens, or %NULL
 *
 * Returns: (transfer full): a newly created #GctlHttpClient
 */
GctlHttpClient *
gctl_http_client_new(GctlConfig *config)
{
	GctlHttpClient *self;

	self = (GctlHttpClient *)g_object_new(GCTL_TYPE_HTTP_CLIENT, NULL);
	if (config != NULL)
		self->config = (GctlConfig *)g_object_ref(config);

	return self;
}

/**
 * gctl_http_client_send:
 * @self: a #GctlHttpClient
 * @request: the REST request to send
 * @forge_type: forge that owns the request
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Sends @request over libsoup.  Dry-run prints `[dry-run] METHOD URL`
 * to stderr and returns a synthetic success.  Tokens are never printed,
 * nor is the user info of a URL.  It is left out of the error text of
 * the result too, which is otherwise the forge's answer.
 *
 * If the token that belongs to the request cannot be used, nothing is
 * sent (nor shown by a dry run) and @error is %GCTL_ERROR_AUTH.  That is
 * a `token` or `token_file` of the host's own that is empty, cannot be
 * read or has no API address to go to, and any token, also a forge-level
 * one, with whitespace or a control character inside it.
 *
 * Redirects are followed, up to 20.  The token goes along only to an
 * address that it belongs to, and does not come back after one that it
 * does not.  These are %GCTL_ERROR_HTTP:
 *
 * - a redirect from https to http
 * - one that leads any other request than a GET or HEAD without a body
 *   to another scheme, host or port, or with 307 or 308 to an address
 *   that the token does not belong to
 * - 301 and 302 to a request that writes
 * - after a 303 to such a request, one to an address that the token does
 *   not belong to
 * - any other answer 3xx that is not followed, but not a 304 to a
 *   request that writes: there was nothing to change
 *
 * A request that writes is never sent twice to the same address, unless
 * the server asked for a password.
 *
 * Returns: (transfer full) (nullable): a #GctlCommandResult
 */
GctlCommandResult *
gctl_http_client_send(
	GctlHttpClient          *self,
	const GctlHttpRequest   *request,
	GctlForgeType            forge_type,
	GError                 **error
){
	return gctl_http_client_send_for_answer(
		self, request, forge_type, NULL, error);
}

/*
 * send_request:
 * @answer: (out) (optional): more about the answer; a redirect is an error
 *     then
 * @page: (out) (optional): what the answer says about other pages
 *
 * Does the work of gctl_http_client_send() and its variants.
 */
static GctlCommandResult *
send_request(
	GctlHttpClient         *self,
	const GctlHttpRequest  *request,
	GctlForgeType           forge_type,
	GctlHttpAnswer         *answer,
	GctlHttpPage           *page,
	GError                **error
){
	g_autoptr(GBytes) response = NULL;
	g_autoptr(GTimer) timer = NULL;
	g_autofree gchar *without_token = NULL;
	g_autofree gchar *shown_answer = NULL;
	SoupStatus status;
	gboolean after_write;
	const gchar *method;
	const gchar *url;
	const gchar *body;
	g_auto(TokenChoice) choice = { NULL, NULL, FALSE, FALSE };
	gchar *argv[4];
	gchar *stdout_text;
	gchar *stderr_text;
	gsize len;
	gconstpointer data;
	gint exit_code;

	if (answer != NULL)
		memset(answer, 0, sizeof *answer);
	if (page != NULL) {
		memset(page, 0, sizeof *page);
		page->total = -1;
	}

	g_return_val_if_fail(GCTL_IS_HTTP_CLIENT(self), NULL);
	g_return_val_if_fail(request != NULL, NULL);

	method = gctl_http_request_get_method(request);
	url = gctl_http_request_get_url(request);
	body = gctl_http_request_get_body(request);

	argv[0] = (gchar *)method;
	argv[1] = (gchar *)url;
	argv[2] = NULL;

	if (!lookup_token(self, forge_type, gctl_http_request_get_host(request),
	                  url, &choice, error))
		return NULL;

	if (self->verbose || self->dry_run) {
		g_autofree gchar *shown_method = NULL;
		g_autofree gchar *shown_url = NULL;

		shown_method = gctl_arg_for_message(method);
		shown_url = gctl_request_url_for_message(url);
		g_printerr("%s %s %s\n",
			self->dry_run ? "[dry-run]" : "[http]",
			shown_method, shown_url);
		/* The source of the token is printed, never its value. */
		g_printerr("%s auth: %s%s\n",
			self->dry_run ? "[dry-run]" : "[http]",
			choice.source,
			choice.withheld
				? " (forge token withheld: not for this address)"
				: "");
		/* secrets in the body are masked, like the token */
		if (body != NULL && body[0] != '\0' && self->verbose) {
			g_autofree gchar *shown = NULL;

			shown = gctl_api_json_redact_for_url(body, url);
			g_printerr("[http] body: %s\n", shown);
		}
	}

	if (self->dry_run) {
		return gctl_command_result_new(
			0, "", "", (const gchar * const *)argv, 0.0);
	}

	if (choice.withheld)
		note_withheld(self, forge_type, request);

	/* a failure before the first answer leaves it at 0 */
	status = SOUP_STATUS_NONE;
	timer = g_timer_new();
	response = send_following(self, request, forge_type, choice.token,
		answer == NULL, &status, &without_token, page, &after_write,
		error);
	g_timer_stop(timer);
	if (answer != NULL) {
		answer->status = status;
		answer->no_token = choice.token == NULL;
	}
	if (response == NULL) {
		if (after_write)
			g_prefix_error(error, "the server may have handled the "
				"%s request (HTTP 303), but gitctl did not get "
				"its answer: ", method);
		return NULL;
	}

	/* the error text is a copy to print: a forge repeats what it got */
	data = g_bytes_get_data(response, &len);
	stdout_text = (data != NULL && len > 0)
		? g_utf8_make_valid((const gchar *)data, (gssize)len)
		: g_strdup("");
	/* made for an error only: every branch that prints it is one */
	if (status >= 400) {
		shown_answer = gctl_text_for_message(stdout_text, TRUE);
		if (shown_answer[strspn(shown_answer, " \t\r\n")] == '\0') {
			g_free(shown_answer);
			shown_answer = g_strdup_printf("HTTP %u %s", status,
				soup_status_get_phrase(status));
		}
	}

	if (without_token != NULL &&
	    (status == SOUP_STATUS_UNAUTHORIZED ||
	     status == SOUP_STATUS_FORBIDDEN ||
	     status == SOUP_STATUS_NOT_FOUND)) {
		/* another setting of the token would not have helped */
		exit_code = 1;
		stderr_text = g_strdup_printf(
			"%s\nnote: a redirect led to %s, and gitctl sends no "
			"token there.",
			shown_answer, without_token);
	} else if (choice.token == NULL && !choice.withheld &&
	    (status == SOUP_STATUS_UNAUTHORIZED ||
	     status == SOUP_STATUS_FORBIDDEN ||
	     status == SOUP_STATUS_NOT_FOUND)) {
		g_autofree gchar *where = NULL;
		const gchar *rename_hint = "";

		if (choice.takes_forge_token) {
			g_autofree gchar *env_names = NULL;

			env_names = g_strjoinv(", ",
				(gchar **)forge_token_env_vars(forge_type));
			where = g_strdup_printf(
				"one of %s, or token or token_file under "
				"forges.%s in the config", env_names,
				gctl_forge_type_to_string(forge_type));
			/* a Gitea token is another server's: say so */
			if (forge_type == GCTL_FORGE_TYPE_FORGEJO) {
				const gchar *gitea;

				gitea = g_getenv("GITEA_TOKEN");
				if (gitea != NULL && *gitea != '\0')
					rename_hint = " GITEA_TOKEN is not "
						"used for Forgejo, set "
						"FORGEJO_TOKEN.";
			}
		} else {
			g_autofree gchar *host = NULL;

			host = request_host(request);
			where = g_strdup_printf(
				"token or token_file on the forges.%s.hosts "
				"entry of %s in the config",
				gctl_forge_type_to_string(forge_type), host);
		}
		exit_code = 1;
		stderr_text = g_strdup_printf(
			"%s\nnote: no token was sent, and a forge answers %u "
			"for a private repository without one. Set %s.%s",
			shown_answer, status, where, rename_hint);
	} else if (status >= 400) {
		exit_code = 1;
		stderr_text = g_strdup(shown_answer);
	} else {
		exit_code = 0;
		stderr_text = g_strdup("");
	}

	{
		GctlCommandResult *result;

		result = gctl_command_result_new(
			exit_code,
			stdout_text,
			stderr_text,
			(const gchar * const *)argv,
			g_timer_elapsed(timer, NULL));
		gctl_command_result_set_stdout_bytes(result, response);
		g_free(stdout_text);
		g_free(stderr_text);
		return result;
	}
}

GctlCommandResult *
gctl_http_client_send_for_answer(
	GctlHttpClient         *self,
	const GctlHttpRequest  *request,
	GctlForgeType           forge_type,
	GctlHttpAnswer         *answer,
	GError                **error
){
	return send_request(self, request, forge_type, answer, NULL, error);
}

GctlCommandResult *
gctl_http_client_send_for_page(
	GctlHttpClient         *self,
	const GctlHttpRequest  *request,
	GctlForgeType           forge_type,
	GctlHttpPage           *page,
	GError                **error
){
	return send_request(self, request, forge_type, NULL, page, error);
}

void
gctl_http_client_set_dry_run(
	GctlHttpClient *self,
	gboolean        dry_run
){
	g_return_if_fail(GCTL_IS_HTTP_CLIENT(self));

	self->dry_run = !!dry_run;
}

gboolean
gctl_http_client_get_dry_run(GctlHttpClient *self)
{
	g_return_val_if_fail(GCTL_IS_HTTP_CLIENT(self), FALSE);

	return self->dry_run;
}

void
gctl_http_client_set_verbose(
	GctlHttpClient *self,
	gboolean        verbose
){
	g_return_if_fail(GCTL_IS_HTTP_CLIENT(self));

	self->verbose = !!verbose;
}

gboolean
gctl_http_client_get_verbose(GctlHttpClient *self)
{
	g_return_val_if_fail(GCTL_IS_HTTP_CLIENT(self), FALSE);

	return self->verbose;
}

void
gctl_http_client_set_timeout(
	GctlHttpClient *self,
	gint            seconds
){
	g_return_if_fail(GCTL_IS_HTTP_CLIENT(self));
	g_return_if_fail(seconds >= 0);

	self->timeout_seconds = seconds;
	apply_timeout(self);
}

gint
gctl_http_client_get_timeout(GctlHttpClient *self)
{
	g_return_val_if_fail(GCTL_IS_HTTP_CLIENT(self), 0);

	return self->timeout_seconds;
}

void
gctl_http_client_set_given_token(
	GctlHttpClient *self,
	const gchar    *base,
	const gchar    *token
){
	gsize len;

	g_return_if_fail(GCTL_IS_HTTP_CLIENT(self));
	g_return_if_fail(token == NULL || base != NULL);

	g_clear_pointer(&self->given_base, g_free);
	g_clear_pointer(&self->given_token, g_free);
	if (token == NULL)
		return;
	self->given_token = g_strdup(token);
	self->given_base = g_strdup(base);
	for (len = strlen(base); len > 0 && base[len - 1] == '/'; len--)
		self->given_base[len - 1] = '\0';
}

void
gctl_http_client_set_config(
	GctlHttpClient *self,
	GctlConfig     *config
){
	g_return_if_fail(GCTL_IS_HTTP_CLIENT(self));

	g_set_object(&self->config, config);
}
