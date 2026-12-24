/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-config.h - Configuration loader and accessor */

#ifndef GCTL_CONFIG_H
#define GCTL_CONFIG_H

#if !defined(GCTL_INSIDE) && !defined(GCTL_COMPILATION)
#error "Only <gitctl.h> can be included directly."
#endif

#include <glib-object.h>
#include "gitctl-enums.h"
#include "gitctl-types.h"

G_BEGIN_DECLS

#define GCTL_TYPE_CONFIG (gctl_config_get_type())

G_DECLARE_FINAL_TYPE(GctlConfig, gctl_config, GCTL, CONFIG, GObject)

/**
 * gctl_config_new:
 *
 * Creates a new #GctlConfig populated with built-in defaults.
 *
 * Default values:
 * - output format: %GCTL_OUTPUT_FORMAT_TABLE
 * - default remote: "origin"
 * - default forge: %GCTL_FORGE_TYPE_GITHUB
 * - forge hosts: github.com, gitlab.com, codeberg.org
 * - CLI paths: gh, glab, fj, tea
 *
 * Returns: (transfer full): a newly created #GctlConfig
 */
GctlConfig *
gctl_config_new(void);

/**
 * gctl_config_load:
 * @self: a #GctlConfig
 * @path: the path to a YAML configuration file
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Loads configuration from the YAML file at @path on top of what @self
 * has.  A forge's section with `hosts`, `default_host`, `api_url` or
 * `ssh_host` replaces everything earlier files said about that forge,
 * tokens included, and must name a server itself.  On error @self stays
 * as it was; %GCTL_ERROR_CONFIG_NOT_FOUND means that there is no file.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gctl_config_load(
	GctlConfig   *self,
	const gchar  *path,
	GError      **error
);

/**
 * gctl_config_load_default:
 * @self: a #GctlConfig
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Attempts to load the default configuration file from
 * `$XDG_CONFIG_HOME/gitctl/config.yaml` (falling back to
 * `~/.config/gitctl/config.yaml`).  If the file does not exist,
 * the built-in defaults are kept and %TRUE is returned.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gctl_config_load_default(
	GctlConfig  *self,
	GError     **error
);

/**
 * gctl_config_get_default_output_format:
 * @self: a #GctlConfig
 *
 * Retrieves the default output format from the configuration.
 *
 * Returns: the #GctlOutputFormat
 */
GctlOutputFormat
gctl_config_get_default_output_format(GctlConfig *self);

/**
 * gctl_config_get_default_remote:
 * @self: a #GctlConfig
 *
 * Retrieves the default git remote name from the configuration.
 *
 * Returns: (transfer none): the default remote name
 */
const gchar *
gctl_config_get_default_remote(GctlConfig *self);

/**
 * gctl_config_get_default_forge:
 * @self: a #GctlConfig
 *
 * Retrieves the default forge type from the configuration.
 *
 * Returns: the #GctlForgeType
 */
GctlForgeType
gctl_config_get_default_forge(GctlConfig *self);

/**
 * gctl_config_get_default_branch:
 * @self: a #GctlConfig
 *
 * Returns the default branch name for new repositories (e.g. "master").
 * If not configured, returns %NULL (the forge's own default is used).
 *
 * Returns: (transfer none) (nullable): the branch name, or %NULL
 */
const gchar *
gctl_config_get_default_branch(GctlConfig *self);

/**
 * gctl_config_get_forge_for_host:
 * @self: a #GctlConfig
 * @hostname: the hostname to look up
 *
 * Looks up the forge type associated with @hostname in the
 * configuration's forge-host mapping table.  A host that is not
 * listed there but is a forge's explicit `ssh_host` resolves to that
 * forge, so an ssh-only hostname (git@git-ssh.example:o/r.git) is
 * detected without being repeated under `hosts`.  So does a forge's
 * `default_host`, and the host that GITCTL_HOST_* names.
 *
 * Returns: the #GctlForgeType, or %GCTL_FORGE_TYPE_UNKNOWN if
 *     @hostname is neither listed nor an `ssh_host` or a default host
 */
GctlForgeType
gctl_config_get_forge_for_host(
	GctlConfig   *self,
	const gchar  *hostname
);

/**
 * gctl_config_has_host:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @host: (nullable): a hostname
 *
 * Says whether @host is in the `hosts` list of @forge_type (or built in
 * for it).  A host can be listed under two forges;
 * gctl_config_get_forge_for_host() then names only the last.
 *
 * Returns: %TRUE if @host is listed for @forge_type
 */
gboolean
gctl_config_has_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/**
 * gctl_config_get_default_host:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType to look up
 *
 * Returns the first (primary) hostname configured for @forge_type.
 * Useful for API calls when no git remote context is available.
 *
 * Returns: (transfer none) (nullable): the hostname, or %NULL
 */
const gchar *
gctl_config_get_default_host(
	GctlConfig   *self,
	GctlForgeType forge_type
);

/**
 * gctl_config_get_ssh_host:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType to look up
 *
 * Returns the SSH hostname for @forge_type, if different from the
 * default (HTTPS) host.  Falls back to the default host if no
 * explicit ssh_host is configured.
 *
 * Returns: (transfer none) (nullable): the SSH hostname
 */
const gchar *
gctl_config_get_ssh_host(
	GctlConfig   *self,
	GctlForgeType forge_type
);

/**
 * gctl_config_get_api_url:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType to look up
 *
 * Returns a configured REST API origin override such as
 * `https://git.example/api/v1`.
 *
 * Returns: (transfer none) (nullable): the API origin, or %NULL
 */
const gchar *
gctl_config_get_api_url(
	GctlConfig    *self,
	GctlForgeType  forge_type
);

/**
 * gctl_config_get_api_url_for_host:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType the remote resolved to
 * @host: (nullable): the remote host
 *
 * Returns the REST API origin for @host: the `api_url` of its own
 * `hosts` entry if it has one, else the forge-level `api_url` when
 * @host belongs to @forge_type in this config (or is %NULL), else
 * %NULL so the host's own https origin is used.
 *
 * Returns: (transfer none) (nullable): the API origin, or %NULL
 */
const gchar *
gctl_config_get_api_url_for_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/**
 * gctl_config_host_has_api_url:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @host: (nullable): a hostname
 *
 * Says whether the `hosts` entry of @forge_type for @host has an
 * `api_url` of its own.  Without one,
 * gctl_config_get_api_url_for_host() may still give the forge-level
 * `api_url`, which is the address of the `default_host`.
 *
 * Returns: %TRUE if it has
 */
gboolean
gctl_config_host_has_api_url(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/**
 * gctl_config_get_host_token:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 * @error: (nullable): return location for a #GError
 *
 * Returns the `token` / `token_file` of the `forges.<forge>.hosts`
 * entry for @host.  %NULL without @error means the host has none of its
 * own; %NULL with @error means it has one that cannot be used, and no
 * other credential may be sent in its place.
 *
 * Returns: (transfer none) (nullable): the token, or %NULL
 */
const gchar *
gctl_config_get_host_token(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	const gchar    *host,
	GError        **error
);

/**
 * gctl_config_get_host_token_for_url:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType that owns the request
 * @host: (nullable): the forge host the request is for, or %NULL for
 *     the default host
 * @url: the request URL
 * @error: (nullable): return location for a #GError
 *
 * Returns the `token` / `token_file` of the `forges.<forge>.hosts`
 * entry that a request to @url uses: the entry of @host, else the one
 * whose API origin (its `api_url`, else derived from `host`) is the
 * origin of @url.  %NULL with @error set means the entry's token cannot
 * be used and the request must not be sent.
 *
 * Returns: (transfer none) (nullable): the token, or %NULL
 */
const gchar *
gctl_config_get_host_token_for_url(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *url,
	GError        **error
);

/**
 * gctl_config_host_takes_forge_token:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 *
 * Says whether the forge-level credential of the config (`token`
 * or `token_file`) may be used
 * for @host: only the default host and its `ssh_host` alias, and only
 * without a `token` or `token_file` of its own.
 *
 * Returns: %TRUE if it may
 */
gboolean
gctl_config_host_takes_forge_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/**
 * gctl_config_url_takes_forge_token:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType that owns the request
 * @host: (nullable): the forge host the request is for, if known
 * @url: the request URL
 *
 * Says whether the forge-level credential of the config (`token`
 * or `token_file`) may be
 * sent to @url: only to the forge-level `api_url` and the origins of
 * the default host and its `ssh_host` alias, and not for a @host with a
 * token of its own.
 *
 * Returns: %TRUE if it may
 */
gboolean
gctl_config_url_takes_forge_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *url
);

/**
 * gctl_config_get_moved_host:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType to look up
 *
 * Says whether GITCTL_HOST_* names another server than the config does.
 * The forge-level `api_url` and `token` stay with the config's server,
 * and the token variables go to the named one.
 *
 * Returns: (transfer none) (nullable): the host in the variable, or
 *     %NULL if it is not set or names the config's own server
 */
const gchar *
gctl_config_get_moved_host(
	GctlConfig    *self,
	GctlForgeType  forge_type
);

/**
 * gctl_config_get_server_name:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 *
 * An `ssh_host` is not an HTTPS endpoint: it is the SSH name of the
 * `default_host` that the config sets.
 *
 * Returns: (transfer none) (nullable): that `default_host` if @host is
 *     either of the two, else @host
 */
const gchar *
gctl_config_get_server_name(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/**
 * gctl_config_get_ssh_name:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType of @host
 * @host: (nullable): a hostname
 *
 * Returns: (transfer none) (nullable): the `ssh_host` if there is one
 *     and @host is the `default_host` that the config sets, else @host
 */
const gchar *
gctl_config_get_ssh_name(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/**
 * gctl_config_host_takes_env_token:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 *
 * Like gctl_config_host_takes_forge_token(), for the forge's token
 * environment variables.  Their token goes to the host that
 * GITCTL_HOST_* names, if it is set.
 *
 * Returns: %TRUE if it may
 */
gboolean
gctl_config_host_takes_env_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
);

/**
 * gctl_config_url_takes_env_token:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType that owns the request
 * @host: (nullable): the forge host the request is for, if known
 * @url: the request URL
 *
 * Like gctl_config_url_takes_forge_token(), for the forge's token
 * environment variables.
 *
 * Returns: %TRUE if it may
 */
gboolean
gctl_config_url_takes_env_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *url
);

/**
 * gctl_config_get_token:
 * @self: a #GctlConfig
 * @forge_type: the #GctlForgeType to look up
 * @error: (nullable): return location for a #GError
 *
 * Returns an API token from the config file or from `token_file`.
 * Environment variables are not consulted here.  @error is set, to
 * %GCTL_ERROR_AUTH, only for a token with whitespace or a control
 * character inside it; without a usable key it is %NULL alone.
 *
 * Returns: (transfer none) (nullable): the token, or %NULL
 */
const gchar *
gctl_config_get_token(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	GError        **error
);

/**
 * gctl_config_set_default_remote:
 * @self: a #GctlConfig
 * @remote: the new default remote name
 *
 * Overrides the default git remote name stored in the configuration.
 * This is typically called when the user passes --remote on the
 * command line or sets the GITCTL_REMOTE environment variable.
 */
void
gctl_config_set_default_remote(
	GctlConfig   *self,
	const gchar  *remote
);

/**
 * gctl_config_set_default_output_format:
 * @self: a #GctlConfig
 * @format: the new default output format
 *
 * Overrides the default output format stored in the configuration.
 */
void
gctl_config_set_default_output_format(
	GctlConfig       *self,
	GctlOutputFormat  format
);

/**
 * gctl_config_set_default_forge:
 * @self: a #GctlConfig
 * @forge_type: the new default forge type
 *
 * Overrides the default forge type stored in the configuration.
 */
void
gctl_config_set_default_forge(
	GctlConfig    *self,
	GctlForgeType  forge_type
);

/**
 * gctl_config_get_config_path:
 * @self: a #GctlConfig
 *
 * Returns the path to the configuration file that was loaded, or
 * %NULL if no file has been loaded yet.
 *
 * Returns: (transfer none) (nullable): the configuration file path
 */
const gchar *
gctl_config_get_config_path(GctlConfig *self);

/**
 * gctl_config_get_alias:
 * @self: a #GctlConfig
 * @alias: the alias name to look up
 *
 * Looks up a command alias in the configuration.  Aliases map a
 * short name to an expanded command string.
 *
 * Returns: (transfer none) (nullable): the expanded command string,
 *     or %NULL if @alias is not defined
 */
const gchar *
gctl_config_get_alias(
	GctlConfig   *self,
	const gchar  *alias
);

G_END_DECLS

#endif /* GCTL_CONFIG_H */
