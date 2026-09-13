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

/**
 * lookup_token:
 * @self: a #GctlHttpClient
 * @forge_type: forge whose token to resolve
 *
 * Resolves a bearer/private token from config, then well-known
 * environment variables.  Never logs the value.
 *
 * Returns: (transfer none) (nullable): the token, or %NULL
 */
static const gchar *
lookup_token(
	GctlHttpClient *self,
	GctlForgeType   forge_type
){
	const gchar *token;
	const gchar *env1;
	const gchar *env2;
	const gchar *env3;

	if (self->config != NULL) {
		token = gctl_config_get_token(self->config, forge_type);
		if (token != NULL && token[0] != '\0')
			return token;
	}

	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:
		env1 = "GITCTL_GITHUB_TOKEN";
		env2 = "GITHUB_TOKEN";
		env3 = "GH_TOKEN";
		break;
	case GCTL_FORGE_TYPE_GITLAB:
		env1 = "GITCTL_GITLAB_TOKEN";
		env2 = "GITLAB_TOKEN";
		env3 = "GLAB_TOKEN";
		break;
	case GCTL_FORGE_TYPE_FORGEJO:
		env1 = "GITCTL_FORGEJO_TOKEN";
		env2 = "FORGEJO_TOKEN";
		env3 = "GITEA_TOKEN";
		break;
	case GCTL_FORGE_TYPE_GITEA:
		env1 = "GITCTL_GITEA_TOKEN";
		env2 = "GITEA_TOKEN";
		env3 = NULL;
		break;
	default:
		env1 = NULL;
		env2 = NULL;
		env3 = NULL;
		break;
	}

	token = (env1 != NULL) ? g_getenv(env1) : NULL;
	if (token != NULL && token[0] != '\0')
		return token;

	token = (env2 != NULL) ? g_getenv(env2) : NULL;
	if (token != NULL && token[0] != '\0')
		return token;

	token = (env3 != NULL) ? g_getenv(env3) : NULL;
	if (token != NULL && token[0] != '\0')
		return token;

	return NULL;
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
	const gchar *token;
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

	if (self->verbose || self->dry_run) {
		g_printerr("%s %s %s\n",
			self->dry_run ? "[dry-run]" : "[http]",
			method, url);
		if (body != NULL && body[0] != '\0' && self->verbose)
			g_printerr("[http] body: %s\n", body);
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

	token = lookup_token(self, forge_type);
	apply_auth(msg, forge_type, token);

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

	if (status >= 400) {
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
