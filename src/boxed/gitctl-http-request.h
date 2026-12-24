/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-http-request.h - Boxed type for a forge REST request */

#ifndef GCTL_HTTP_REQUEST_H
#define GCTL_HTTP_REQUEST_H

#if !defined(GCTL_INSIDE) && !defined(GCTL_COMPILATION)
#error "Only <gitctl.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * GCTL_TYPE_HTTP_REQUEST:
 *
 * The #GType for #GctlHttpRequest.
 */
#define GCTL_TYPE_HTTP_REQUEST (gctl_http_request_get_type())

/**
 * GctlHttpRequest:
 * @method: HTTP method (GET, POST, PATCH, PUT, DELETE)
 * @url: fully-qualified request URL
 * @body: (nullable): JSON request body, or %NULL
 * @host: (nullable): forge host the request is for, or %NULL
 * @accept: (nullable): media type to ask for, or %NULL for JSON
 *
 * A boxed type describing one REST call to a forge.  Tokens are
 * applied by #GctlHttpClient and are never stored here so dry-run
 * output cannot leak credentials.
 */
struct _GctlHttpRequest
{
	gchar *method;
	gchar *url;
	gchar *body;
	gchar *host;
	gchar *accept;
};

GType
gctl_http_request_get_type(void) G_GNUC_CONST;

/**
 * gctl_http_request_new:
 * @method: HTTP method
 * @url: fully-qualified URL
 * @body: (nullable): JSON body, or %NULL
 *
 * Creates a new #GctlHttpRequest.  Strings are deep-copied.
 *
 * Returns: (transfer full): a newly allocated #GctlHttpRequest
 */
GctlHttpRequest *
gctl_http_request_new(
	const gchar *method,
	const gchar *url,
	const gchar *body
);

GctlHttpRequest *
gctl_http_request_copy(const GctlHttpRequest *src);

void
gctl_http_request_free(GctlHttpRequest *self);

const gchar *
gctl_http_request_get_method(const GctlHttpRequest *self);

const gchar *
gctl_http_request_get_url(const GctlHttpRequest *self);

const gchar *
gctl_http_request_get_body(const GctlHttpRequest *self);

void
gctl_http_request_set_host(
	GctlHttpRequest *self,
	const gchar     *host
);

const gchar *
gctl_http_request_get_host(const GctlHttpRequest *self);

void
gctl_http_request_set_accept(
	GctlHttpRequest *self,
	const gchar     *accept
);

const gchar *
gctl_http_request_get_accept(const GctlHttpRequest *self);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(GctlHttpRequest, gctl_http_request_free)

G_END_DECLS

#endif /* GCTL_HTTP_REQUEST_H */
