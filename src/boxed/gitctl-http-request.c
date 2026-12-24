/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-http-request.c - Boxed type for a forge REST request */

#define GCTL_COMPILATION
#include "gitctl.h"

G_DEFINE_BOXED_TYPE(
	GctlHttpRequest,
	gctl_http_request,
	gctl_http_request_copy,
	gctl_http_request_free
)

/**
 * gctl_http_request_new:
 * @method: HTTP method
 * @url: fully-qualified URL
 * @body: (nullable): JSON body, or %NULL
 *
 * Creates a new #GctlHttpRequest.  Strings are deep-copied so the
 * caller retains ownership of the originals.
 *
 * Returns: (transfer full): a newly allocated #GctlHttpRequest
 */
GctlHttpRequest *
gctl_http_request_new(
	const gchar *method,
	const gchar *url,
	const gchar *body
){
	GctlHttpRequest *self;

	g_return_val_if_fail(method != NULL, NULL);
	g_return_val_if_fail(url != NULL, NULL);

	self = g_new0(GctlHttpRequest, 1);
	self->method = g_strdup(method);
	self->url = g_strdup(url);
	self->body = g_strdup(body);

	return self;
}

/**
 * gctl_http_request_copy:
 * @src: (not nullable): the request to copy
 *
 * Returns: (transfer full): a newly allocated copy of @src
 */
GctlHttpRequest *
gctl_http_request_copy(const GctlHttpRequest *src)
{
	GctlHttpRequest *copy;

	g_return_val_if_fail(src != NULL, NULL);

	copy = gctl_http_request_new(src->method, src->url, src->body);
	copy->host = g_strdup(src->host);
	copy->accept = g_strdup(src->accept);
	return copy;
}

/**
 * gctl_http_request_free:
 * @self: (nullable): a #GctlHttpRequest, or %NULL
 *
 * Frees @self.  %NULL is a no-op.
 */
void
gctl_http_request_free(GctlHttpRequest *self)
{
	if (self == NULL)
		return;

	g_free(self->method);
	g_free(self->url);
	g_free(self->body);
	g_free(self->host);
	g_free(self->accept);
	g_free(self);
}

const gchar *
gctl_http_request_get_method(const GctlHttpRequest *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->method;
}

const gchar *
gctl_http_request_get_url(const GctlHttpRequest *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->url;
}

const gchar *
gctl_http_request_get_body(const GctlHttpRequest *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->body;
}

/**
 * gctl_http_request_set_host:
 * @self: a #GctlHttpRequest
 * @host: (nullable): the forge host, or %NULL
 *
 * Records which forge host the request is for.  See
 * gctl_http_request_get_host().
 */
void
gctl_http_request_set_host(
	GctlHttpRequest *self,
	const gchar     *host
){
	g_return_if_fail(self != NULL);

	g_free(self->host);
	self->host = g_strdup(host);
}

/**
 * gctl_http_request_get_host:
 * @self: a #GctlHttpRequest
 *
 * The forge host the request is for, as the config names it.  An
 * `api_url` can send it to another address, so the URL does not always
 * tell; #GctlHttpClient needs it to pick the host's own token.
 *
 * Returns: (transfer none) (nullable): the host, or %NULL if unknown
 */
const gchar *
gctl_http_request_get_host(const GctlHttpRequest *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->host;
}

/**
 * gctl_http_request_set_accept:
 * @self: a #GctlHttpRequest
 * @accept: (nullable): a media type, or %NULL for JSON
 *
 * Asks for the answer in another form than JSON, such as the diff of a
 * pull request on GitHub.
 */
void
gctl_http_request_set_accept(
	GctlHttpRequest *self,
	const gchar     *accept
){
	g_return_if_fail(self != NULL);

	g_free(self->accept);
	self->accept = g_strdup(accept);
}

/**
 * gctl_http_request_get_accept:
 * @self: a #GctlHttpRequest
 *
 * Returns: (transfer none) (nullable): the media type to ask for, or
 *     %NULL for JSON
 */
const gchar *
gctl_http_request_get_accept(const GctlHttpRequest *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return self->accept;
}
