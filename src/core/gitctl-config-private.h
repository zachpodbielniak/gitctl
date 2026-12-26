/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-config-private.h - What the commands ask of the config
 *
 * This header is NOT part of the public API.
 */

#ifndef GCTL_CONFIG_PRIVATE_H
#define GCTL_CONFIG_PRIVATE_H

#include <glib.h>

#include "gitctl-enums.h"
#include "gitctl-types.h"

G_BEGIN_DECLS

/*
 * gctl_config_api_url_is_of_host:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @host: (nullable): a hostname
 *
 * Whether the forge-level `api_url` of @forge_type is the address of
 * @host.  It belongs to the configured default_host, and to an ssh_host
 * that the config sets, which is another name for it.  GITCTL_HOST_*
 * does not count: it chooses another host, but it does not move the
 * `api_url` there (VENTURE #959).
 *
 * Returns: %TRUE if so, also if there is no forge-level `api_url`
 */
gboolean
gctl_config_api_url_is_of_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/*
 * gctl_config_dup_web_prefix:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @host: (nullable): a hostname, or HOST:PORT
 *
 * A forge can be installed below a path of its server.  The `api_url`
 * says so: with https://HOST/gitlab/api/v4 the pages and the clone URLs
 * are below https://HOST/gitlab.  An `api_url` on another host, such as a
 * gateway, says nothing about the pages of @host.
 *
 * Returns: (transfer full) (nullable): the path without a '/' at its
 *     ends, or %NULL without one
 */
gchar *
gctl_config_dup_web_prefix(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/*
 * gctl_config_name_host_with_port:
 * @self: a #GctlConfig
 * @forge_type: the forge of @host, or %GCTL_FORGE_TYPE_UNKNOWN
 * @url: the URL that @host is from
 * @host: (inout) (transfer full): the host of @url
 *
 * The config can list one server of a host as HOST:PORT.  If it has the
 * port of an http or https @url, that is the name of the server; the port
 * of an ssh URL says nothing about the API.
 */
void
gctl_config_name_host_with_port(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	const gchar    *url,
	gchar         **host
);

/*
 * gctl_config_list_aliases:
 * @self: a #GctlConfig
 *
 * Returns: (transfer full) (array zero-terminated=1): the names of all
 *     aliases, sorted
 */
gchar **
gctl_config_list_aliases(
	GctlConfig *self
);

/*
 * gctl_config_split_alias:
 * @self: a #GctlConfig
 * @alias: the name of an alias that @self has
 * @words: (out) (transfer full) (array zero-terminated=1): its words
 * @error: (nullable): return location for a #GError
 *
 * Splits the text of @alias as a shell does: quotes and backslashes keep
 * a space in a word.  Nothing is expanded, and a '#' is no comment.
 *
 * Returns: %TRUE on success, %FALSE if @alias is empty or a quote is not
 *     closed.  The message does not have the text of the alias.
 */
gboolean
gctl_config_split_alias(
	GctlConfig    *self,
	const gchar   *alias,
	gchar       ***words,
	GError       **error
);

/*
 * gctl_config_path_has_dots:
 * @path: the still encoded path of a URL
 * @single: whether a "." component counts as well
 *
 * Whether any server or gateway could read a component of @path as "..",
 * and so take the request for another address than its text says.  They
 * differ, so all of these count: encoded once or more often (%2e, %252e),
 * with parameters ("..;x=1"), behind a '\\', and as the UTF-8 sequences
 * that are longer than allowed (%c0%ae, %c0%af).
 *
 * Returns: %TRUE if there is one, or if @path has a '%' that encodes
 *     nothing
 */
gboolean
gctl_config_path_has_dots(
	const gchar *path,
	gboolean     single
);

G_END_DECLS

#endif /* GCTL_CONFIG_PRIVATE_H */
