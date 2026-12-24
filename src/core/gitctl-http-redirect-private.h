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

/*
 * GctlHttpAnswer:
 * @status: the HTTP status of the last answer, or 0 if there is none
 * @no_token: whether the request was sent without a token
 *
 * What a #GctlCommandResult does not say about an answer.
 */
typedef struct {
	guint    status;
	gboolean no_token;
} GctlHttpAnswer;

/*
 * GctlHttpPage:
 * @status: the HTTP status, or 0 if there was no answer
 * @has_links: whether the answer has a Link header, which names the next
 *     page if there is one
 * @has_next: whether it does
 * @total: how many entries the whole list has (X-Total-Count or X-Total),
 *     or -1 if the answer does not say
 *
 * What the last answer says about a list that comes in pages.
 */
typedef struct {
	guint    status;
	gboolean has_links;
	gboolean has_next;
	gint64   total;
} GctlHttpPage;

/*
 * gctl_http_client_send_for_page:
 * @page: (out): what the answer says about other pages
 *
 * gctl_http_client_send() for one page of a list.
 */
GctlCommandResult *
gctl_http_client_send_for_page(
	GctlHttpClient         *self,
	const GctlHttpRequest  *request,
	GctlForgeType           forge_type,
	GctlHttpPage           *page,
	GError                **error
);

/*
 * gctl_http_client_send_for_answer:
 * @answer: (out caller-allocates) (nullable): what is known of the
 *     answer; it is set also if this fails, and all zero in a dry run
 *
 * gctl_http_client_send(), for callers that must know whose answer the
 * result is.  With @answer no redirect is followed, because the answer
 * would be about another address, and a write would be made there: 301,
 * 302, 303, 307 and 308 are then %GCTL_ERROR_HTTP.
 *
 * Returns: (transfer full) (nullable): the result
 */
GctlCommandResult *
gctl_http_client_send_for_answer(
	GctlHttpClient         *self,
	const GctlHttpRequest  *request,
	GctlForgeType           forge_type,
	GctlHttpAnswer         *answer,
	GError                **error
);

G_END_DECLS

#endif /* GCTL_HTTP_REDIRECT_PRIVATE_H */
