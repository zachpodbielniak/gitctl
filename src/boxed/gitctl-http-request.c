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
	g_return_val_if_fail(src != NULL, NULL);

	return gctl_http_request_new(src->method, src->url, src->body);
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
