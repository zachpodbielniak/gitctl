/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-http-client.c - libsoup REST client for forge APIs */

#define GCTL_COMPILATION
#include "gitctl.h"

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
};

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
		"GITCTL_FORGEJO_TOKEN", "FORGEJO_TOKEN", "GITEA_TOKEN", NULL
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
	const gchar    **out_source,
	GError         **error
){
	const gchar * const *env;

	*out_source = "none";

	if (self->config != NULL) {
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

	choice->source = "none";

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

	choice->takes_forge_token = gctl_config_url_takes_forge_token(
		config, forge_type, host, url);
	if (choice->takes_forge_token) {
		choice->token = lookup_forge_token(
			self, forge_type, &choice->source, &token_error);
		if (token_error != NULL) {
			g_propagate_prefixed_error(error,
				(GError *)g_steal_pointer(&token_error),
				"no request sent to %s: ",
				(host != NULL && host[0] != '\0') ? host : url);
			return FALSE;
		}
		return TRUE;
	}

	/* one that is not usable is not sent either: no error here */
	unsent = lookup_forge_token(
		self, forge_type, &forge_source, &token_error);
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
		return g_strdup(host);

	url = gctl_http_request_get_url(request);
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	return g_strdup((uri != NULL && g_uri_get_host(uri) != NULL)
		? g_uri_get_host(uri) : url);
}

/**
 * note_withheld:
 * @forge_type: forge that owns the request
 * @request: the request
 *
 * Tells the user once per process why @request carries no token, and
 * which config key to set for it.
 */
static void
note_withheld(
	GctlForgeType           forge_type,
	const GctlHttpRequest  *request
){
	static gboolean noted = FALSE;
	g_autofree gchar *host = NULL;

	if (noted)
		return;
	noted = TRUE;

	host = request_host(request);
	g_printerr(
		"note: sending no token to %s: the forges.%s token (config "
		"or environment) is only for the address of its "
		"default_host and for its api_url. To authenticate, set "
		"token or token_file on the forges.%s.hosts entry of this "
		"host ({ host: %s, token_file: PATH }).\n",
		host,
		gctl_forge_type_to_string(forge_type),
		gctl_forge_type_to_string(forge_type),
		host);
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

static void
gctl_http_client_init(GctlHttpClient *self)
{
	self->session = soup_session_new();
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
 * to stderr and returns a synthetic success.  Tokens are never printed.
 *
 * If the token that belongs to the request cannot be used, nothing is
 * sent (nor shown by a dry run) and @error is %GCTL_ERROR_AUTH.  That is
 * a `token` or `token_file` of the host's own that is empty, cannot be
 * read or has no API address to go to, and any token, also a forge-level
 * one, with whitespace or a control character inside it.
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
	g_autoptr(SoupMessage) msg = NULL;
	g_autoptr(GBytes) response = NULL;
	g_autoptr(GTimer) timer = NULL;
	g_autoptr(GError) local_error = NULL;
	SoupStatus status;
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
		g_printerr("%s %s %s\n",
			self->dry_run ? "[dry-run]" : "[http]",
			method, url);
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

			shown = gctl_api_json_redact(body);
			g_printerr("[http] body: %s\n", shown);
		}
	}

	if (self->dry_run) {
		return gctl_command_result_new(
			0, "", "", (const gchar * const *)argv, 0.0);
	}

	msg = soup_message_new(method, url);
	if (msg == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"Invalid HTTP request URL: %s", url);
		return NULL;
	}

	soup_message_headers_replace(
		soup_message_get_request_headers(msg),
		"Accept",
		"application/json");

	if (body != NULL && body[0] != '\0') {
		GBytes *bytes;

		bytes = g_bytes_new(body, strlen(body));
		soup_message_set_request_body_from_bytes(
			msg, "application/json", bytes);
		g_bytes_unref(bytes);
	}

	if (choice.withheld)
		note_withheld(forge_type, request);
	apply_auth(msg, forge_type, choice.token);

	timer = g_timer_new();
	response = soup_session_send_and_read(
		self->session, msg, NULL, &local_error);
	g_timer_stop(timer);

	if (response == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_HTTP,
			"HTTP request failed: %s",
			local_error != NULL ? local_error->message : "unknown error");
		return NULL;
	}

	status = soup_message_get_status(msg);
	data = g_bytes_get_data(response, &len);
	stdout_text = (data != NULL && len > 0)
		? g_utf8_make_valid((const gchar *)data, (gssize)len)
		: g_strdup("");

	if (choice.token == NULL && !choice.withheld &&
	    (status == SOUP_STATUS_UNAUTHORIZED ||
	     status == SOUP_STATUS_FORBIDDEN ||
	     status == SOUP_STATUS_NOT_FOUND)) {
		g_autofree gchar *where = NULL;

		if (choice.takes_forge_token) {
			g_autofree gchar *env_names = NULL;

			env_names = g_strjoinv(", ",
				(gchar **)forge_token_env_vars(forge_type));
			where = g_strdup_printf(
				"one of %s, or token or token_file under "
				"forges.%s in the config", env_names,
				gctl_forge_type_to_string(forge_type));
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
			"for a private repository without one. Set %s.",
			stdout_text, status, where);
	} else if (status >= 400) {
		exit_code = 1;
		stderr_text = g_strdup(stdout_text);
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
		g_free(stdout_text);
		g_free(stderr_text);
		return result;
	}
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
gctl_http_client_set_config(
	GctlHttpClient *self,
	GctlConfig     *config
){
	g_return_if_fail(GCTL_IS_HTTP_CLIENT(self));

	g_set_object(&self->config, config);
}
