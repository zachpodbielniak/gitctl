/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-http-redirect-private.h - What GctlHttpClient does with a redirect
 *
 * libsoup follows redirects by itself, but it knows only some of the
 * headers that hold a credential and none of gitctl's token rule.
 * GctlHttpClient therefore turns that off and follows them one by one.
 * This is the part that decides about one hop, without any I/O, so that
 * the tests can ask it about https servers too.
 *
 * This header is NOT part of the public API.
 */

#ifndef GCTL_HTTP_REDIRECT_PRIVATE_H
#define GCTL_HTTP_REDIRECT_PRIVATE_H

#include <glib.h>

#include "gitctl-enums.h"
#include "gitctl-types.h"

G_BEGIN_DECLS

/* As many hops as libsoup allows by itself. */
#define GCTL_HTTP_MAX_REDIRECTS (20)

/*
 * GctlHttpHop:
 * @uri: (nullable) (owned): where to send the next request, or %NULL if
 *     the answer is the final one
 * @method: (nullable): the method of the next request
 * @keep_body: whether the next request repeats the body
 * @needs_api: whether the next request writes or has a body, so that it
 *     may only go to an address of the original request's API
 * @same_origin: whether @uri has the scheme, host and port of the
 *     address before it
 *
 * The next request of a redirected one.
 */
typedef struct {
	GUri        *uri;
	const gchar *method;
	gboolean     keep_body;
	gboolean     needs_api;
	gboolean     same_origin;
} GctlHttpHop;

gchar *
gctl_http_uri_origin(GUri *uri);

gboolean
gctl_http_redirect_next(
	GUri         *current,
	const gchar  *method,
	gboolean      has_body,
	guint         status,
	const gchar  *location,
	GctlHttpHop  *hop,
	GError      **error
);

gboolean
gctl_http_client_hop_takes_token(
	GctlHttpClient *self,
	GctlForgeType   forge_type,
	const gchar    *host,
	GUri           *uri,
	const gchar    *token
);

G_END_DECLS

#endif /* GCTL_HTTP_REDIRECT_PRIVATE_H */
