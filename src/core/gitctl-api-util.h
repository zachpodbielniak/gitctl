/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-api-util.h - Shared REST URL, JSON body, and resource parsers */

#ifndef GCTL_API_UTIL_H
#define GCTL_API_UTIL_H

#if !defined(GCTL_INSIDE) && !defined(GCTL_COMPILATION)
#error "Only <gitctl.h> can be included directly."
#endif

#include <glib.h>
#include <json-glib/json-glib.h>
#include "gitctl-enums.h"
#include "gitctl-types.h"

G_BEGIN_DECLS

/**
 * GctlApiDialect:
 * @GCTL_API_DIALECT_GITHUB: GitHub REST field names (number, user.login, html_url)
 * @GCTL_API_DIALECT_GITLAB: GitLab REST field names (iid, author.username, web_url)
 * @GCTL_API_DIALECT_GITEA: Gitea/Forgejo REST field names (GitHub-like)
 *
 * JSON field dialect used when parsing forge REST responses.
 */
typedef enum
{
	GCTL_API_DIALECT_GITHUB = 0,
	GCTL_API_DIALECT_GITLAB,
	GCTL_API_DIALECT_GITEA
} GctlApiDialect;

gchar *
gctl_api_url_join(
	const gchar *base,
	const gchar *path
);

gchar *
gctl_api_percent_encode(const gchar *value);

gchar *
gctl_api_expand_path(
	const gchar      *tmpl,
	GctlForgeContext *context,
	GHashTable       *params
);

void
gctl_api_append_query(
	GString      *url,
	const gchar  *key,
	const gchar  *value
);

gchar *
gctl_api_json_object_from_params(
	GHashTable          *params,
	const gchar * const *keys
);

gchar *
gctl_api_json_literal(const gchar *json);

gchar *
gctl_api_json_escape(const gchar *s);

gchar *
gctl_api_json_csv_array(const gchar *csv);

gchar *
gctl_api_json_redact(const gchar *json);

gchar *
gctl_api_json_redact_for_url(
	const gchar *json,
	const gchar *url
);

gchar *
gctl_api_gitea_migrate_json(GHashTable *params);

gchar *
gctl_api_clean_token(
	const gchar  *raw,
	GError      **error
);

gchar *
gctl_api_webhook_json(
	GHashTable   *params,
	const gchar  *id_member,
	const gchar  *id_value
);

GHashTable *
gctl_api_rename_params(
	GHashTable            *params,
	const gchar * const  (*names)[2],
	guint                  n_names,
	const gchar          **keys
);

gchar *
gctl_api_json_add_list(
	gchar        *object,
	const gchar  *key,
	const gchar  *csv,
	gboolean      as_numbers
);

gboolean
gctl_api_check_merge_method(
	const gchar         *forge_name,
	const gchar         *method,
	const gchar * const *methods,
	GError             **error
);

gchar *
gctl_api_gitea_repo_edit_json(
	GHashTable   *params,
	const gchar  *forge_name,
	GError      **error
);

gchar *
gctl_api_default_base(
	GctlForgeType  forge_type,
	const gchar   *host
);

GPtrArray *
gctl_api_parse_list(
	GctlApiDialect     dialect,
	GctlResourceKind   kind,
	const gchar       *raw_output,
	GError           **error
);

GctlResource *
gctl_api_parse_get(
	GctlApiDialect     dialect,
	GctlResourceKind   kind,
	const gchar       *raw_output,
	GError           **error
);

const gchar *
gctl_api_param(
	GHashTable   *params,
	const gchar  *key
);

GctlHttpRequest *
gctl_api_make_request(
	GctlForgeType      forge_type,
	GctlForgeContext  *context,
	const gchar       *method,
	const gchar       *path_tmpl,
	GHashTable        *params,
	const gchar       *body
);

/* the root of an answer: a list, or an object with one */
JsonArray *
gctl_api_find_list(JsonNode *root);

G_END_DECLS

#endif /* GCTL_API_UTIL_H */
