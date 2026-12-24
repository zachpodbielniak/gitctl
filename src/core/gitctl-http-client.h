/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-http-client.h - libsoup REST client for forge APIs */

#ifndef GCTL_HTTP_CLIENT_H
#define GCTL_HTTP_CLIENT_H

#if !defined(GCTL_INSIDE) && !defined(GCTL_COMPILATION)
#error "Only <gitctl.h> can be included directly."
#endif

#include <glib-object.h>
#include "gitctl-enums.h"
#include "gitctl-types.h"

G_BEGIN_DECLS

#define GCTL_TYPE_HTTP_CLIENT (gctl_http_client_get_type())

G_DECLARE_FINAL_TYPE(GctlHttpClient, gctl_http_client, GCTL, HTTP_CLIENT, GObject)

/**
 * gctl_http_client_new:
 * @config: (nullable) (transfer none): configuration used to resolve
 *     API tokens, or %NULL
 *
 * Creates a REST client.  Default timeout is 30 seconds.
 *
 * Returns: (transfer full): a newly created #GctlHttpClient
 */
GctlHttpClient *
gctl_http_client_new(GctlConfig *config);

/**
 * gctl_http_client_send:
 * @self: a #GctlHttpClient
 * @request: (transfer none): the REST request to send
 * @forge_type: forge that owns the request (selects auth header style)
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Sends @request.  In dry-run mode the method and URL are printed to
 * stderr and a synthetic success result is returned without touching
 * the network.  HTTP statuses >= 400 are returned as a result with a
 * non-zero exit code rather than as a #GError, matching
 * gctl_executor_run().
 *
 * Returns: (transfer full) (nullable): a #GctlCommandResult, or %NULL
 *     on transport failure
 */
GctlCommandResult *
gctl_http_client_send(
	GctlHttpClient          *self,
	const GctlHttpRequest   *request,
	GctlForgeType            forge_type,
	GError                 **error
);

gboolean
gctl_http_client_check_token(
	GctlHttpClient  *self,
	GctlForgeType    forge_type,
	const gchar     *host,
	const gchar     *url,
	GError         **error
);

void
gctl_http_client_set_dry_run(
	GctlHttpClient *self,
	gboolean        dry_run
);

gboolean
gctl_http_client_get_dry_run(GctlHttpClient *self);

void
gctl_http_client_set_verbose(
	GctlHttpClient *self,
	gboolean        verbose
);

gboolean
gctl_http_client_get_verbose(GctlHttpClient *self);

void
gctl_http_client_set_timeout(
	GctlHttpClient *self,
	gint            seconds
);

gint
gctl_http_client_get_timeout(GctlHttpClient *self);

/**
 * gctl_http_client_set_given_token:
 * @self: a #GctlHttpClient
 * @base: (nullable): the API address the token is for
 * @token: (nullable): the token, or %NULL to end this
 *
 * Has requests to @base use a token that the user gave for it on the
 * command line, instead of one of the config or the environment.  A
 * request to any other address, also after a redirect, does not get it.
 */
void
gctl_http_client_set_given_token(
	GctlHttpClient *self,
	const gchar    *base,
	const gchar    *token
);

void
gctl_http_client_set_config(
	GctlHttpClient *self,
	GctlConfig     *config
);

G_END_DECLS

#endif /* GCTL_HTTP_CLIENT_H */
