/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-context-resolver.h - Forge detection from git remote URLs */

#ifndef GCTL_CONTEXT_RESOLVER_H
#define GCTL_CONTEXT_RESOLVER_H

#if !defined(GCTL_INSIDE) && !defined(GCTL_COMPILATION)
#error "Only <gitctl.h> can be included directly."
#endif

#include <glib-object.h>
#include "gitctl-enums.h"
#include "gitctl-types.h"

G_BEGIN_DECLS

#define GCTL_TYPE_CONTEXT_RESOLVER (gctl_context_resolver_get_type())

G_DECLARE_FINAL_TYPE(GctlContextResolver, gctl_context_resolver,
                     GCTL, CONTEXT_RESOLVER, GObject)

/* Forward declaration — defined in boxed/gitctl-forge-context.h */
typedef struct _GctlForgeContext GctlForgeContext;

/**
 * gctl_context_resolver_new:
 * @config: (transfer none): a #GctlConfig to use for host lookups
 *
 * Creates a new #GctlContextResolver that will use @config for
 * mapping hostnames to forge types and CLI tool paths.  The resolver
 * does not take ownership of @config.
 *
 * Returns: (transfer full): a newly created #GctlContextResolver
 */
GctlContextResolver *
gctl_context_resolver_new(GctlConfig *config);

/**
 * gctl_context_resolver_set_forced_forge:
 * @self: a #GctlContextResolver
 * @forge_type: the #GctlForgeType to force, or
 *     %GCTL_FORGE_TYPE_UNKNOWN to clear the override
 *
 * Forces the resolver to use @forge_type instead of auto-detecting
 * from the remote URL hostname.  The remote URL is still queried for
 * owner and repository name extraction.
 */
void
gctl_context_resolver_set_forced_forge(
	GctlContextResolver  *self,
	GctlForgeType         forge_type
);

/**
 * gctl_context_resolver_get_forced_forge:
 * @self: a #GctlContextResolver
 *
 * Returns the forced forge type, or %GCTL_FORGE_TYPE_UNKNOWN if none.
 *
 * Returns: the forced #GctlForgeType
 */
GctlForgeType
gctl_context_resolver_get_forced_forge(GctlContextResolver *self);

/**
 * gctl_context_resolver_resolve:
 * @self: a #GctlContextResolver
 * @remote_name: the git remote name to inspect (e.g. "origin")
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Resolves the forge context for the given git remote.  This runs
 * `git remote get-url @remote_name` to obtain the URL, parses
 * out the hostname, owner, and repository name, then maps the
 * hostname to a #GctlForgeType via the configuration.
 *
 * If the hostname is not recognized or the URL names no repository of a
 * forge, and no forced forge has been set, @error is set to
 * %GCTL_ERROR_FORGE_DETECT.  With a forced forge such a URL gives only
 * the host, if it has one, and a local path counts as no remote.
 *
 * Returns: (transfer full) (nullable): a newly allocated
 *     #GctlForgeContext on success, or %NULL on error
 */
GctlForgeContext *
gctl_context_resolver_resolve(
	GctlContextResolver  *self,
	const gchar          *remote_name,
	GError              **error
);

/**
 * gctl_context_resolver_set_forced_repo:
 * @self: a #GctlContextResolver
 * @owner: the repository owner
 * @repo: the repository name
 *
 * Forces the resolver to use @owner and @repo instead of parsing
 * them from the git remote URL.  The remote URL is still queried
 * for hostname detection (unless a forced forge is also set).
 *
 * Pass %NULL for both to clear the override.
 */
void
gctl_context_resolver_set_forced_repo(
	GctlContextResolver  *self,
	const gchar          *owner,
	const gchar          *repo
);

/**
 * gctl_context_resolver_get_forced_repo:
 * @self: a #GctlContextResolver
 * @out_owner: (out) (optional) (nullable) (transfer none): return
 *     location for the forced owner or namespace
 * @out_repo: (out) (optional) (nullable) (transfer none): return
 *     location for the forced repository name
 *
 * Reads the override set with gctl_context_resolver_set_forced_repo().
 * Both locations are set to %NULL when there is none.  The strings
 * belong to @self and are valid until the override is next changed.
 *
 * Returns: %TRUE if a repository is forced
 */
gboolean
gctl_context_resolver_get_forced_repo(
	GctlContextResolver  *self,
	const gchar         **out_owner,
	const gchar         **out_repo
);

/**
 * gctl_context_resolver_set_forced_host:
 * @self: a #GctlContextResolver
 * @host: (nullable): the hostname to use, without scheme or port, or
 *     %NULL (or an empty string) to clear the override
 *
 * Makes gctl_context_resolver_resolve() build the context for @host
 * and not for the host of a git remote.  While it is set the git remote
 * is not read at all, so the context has no remote URL, and its owner
 * and repository are those of gctl_context_resolver_set_forced_repo()
 * or %NULL.
 *
 * The forge type is the one of gctl_context_resolver_set_forced_forge(),
 * else the one the configuration gives for @host; without either,
 * resolving fails with %GCTL_ERROR_FORGE_DETECT.  A forge's `ssh_host`
 * stands for its `default_host`, as it does in a remote URL.
 */
void
gctl_context_resolver_set_forced_host(
	GctlContextResolver  *self,
	const gchar          *host
);

/**
 * gctl_context_resolver_get_forced_host:
 * @self: a #GctlContextResolver
 *
 * Reads the override set with gctl_context_resolver_set_forced_host().
 * The string belongs to @self and is valid until the override is next
 * changed.
 *
 * Returns: (transfer none) (nullable): the forced host, or %NULL
 */
const gchar *
gctl_context_resolver_get_forced_host(GctlContextResolver *self);

G_END_DECLS

#endif /* GCTL_CONTEXT_RESOLVER_H */
