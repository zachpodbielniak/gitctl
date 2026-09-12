/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-remote-url-private.h - Shared owner/repo path splitting
 *
 * GitLab, Forgejo, and Gitea allow nested namespaces, so a remote path
 * is "everything except the last segment" / "last segment", not the
 * first two segments.  GitHub happens to be the two-segment special
 * case of the same rule.
 *
 * This header is NOT part of the public API.
 */

#ifndef GCTL_REMOTE_URL_PRIVATE_H
#define GCTL_REMOTE_URL_PRIVATE_H

#include <glib.h>
#include <string.h>

/*
 * gctl_strip_git_suffix:
 * @name: (nullable): a repository name that may end in ".git"
 *
 * Truncates @name in place if it has a ".git" suffix.
 */
static inline void
gctl_strip_git_suffix(gchar *name)
{
	if (name != NULL && g_str_has_suffix(name, ".git"))
		name[strlen(name) - 4] = '\0';
}

/*
 * gctl_split_owner_repo:
 * @segments: (array zero-terminated=1): path segments after the host
 * @out_owner: (out) (transfer full): namespace (may contain slashes)
 * @out_repo: (out) (transfer full): repository name, ".git" stripped
 *
 * Takes URL path segments such as ["group", "sub", "repo.git", ""] and
 * returns owner="group/sub", repo="repo".  Trailing empty segments from
 * a trailing slash are ignored.  Empty middle segments are skipped so
 * a doubled slash does not become an empty namespace component.
 *
 * Returns: %TRUE on success
 */
static inline gboolean
gctl_split_owner_repo(
	gchar   **segments,
	gchar   **out_owner,
	gchar   **out_repo
){
	guint count;
	guint last;
	guint i;
	guint n_parts;
	GString *owner;

	if (segments == NULL)
		return FALSE;

	count = g_strv_length(segments);
	while (count > 0 &&
	       (segments[count - 1] == NULL || segments[count - 1][0] == '\0'))
	{
		count--;
	}

	if (count < 2)
		return FALSE;

	n_parts = 0;
	for (i = 0; i < count; i++) {
		if (segments[i] != NULL && segments[i][0] != '\0')
			n_parts++;
	}
	if (n_parts < 2)
		return FALSE;

	last = count - 1;
	owner = g_string_new(NULL);
	for (i = 0; i < last; i++) {
		if (segments[i] == NULL || segments[i][0] == '\0')
			continue;
		if (owner->len > 0)
			g_string_append_c(owner, '/');
		g_string_append(owner, segments[i]);
	}

	if (owner->len == 0) {
		g_string_free(owner, TRUE);
		return FALSE;
	}

	*out_owner = g_string_free(owner, FALSE);
	*out_repo = g_strdup(segments[last]);
	gctl_strip_git_suffix(*out_repo);

	if ((*out_repo)[0] == '\0') {
		g_free(*out_owner);
		g_free(*out_repo);
		*out_owner = NULL;
		*out_repo = NULL;
		return FALSE;
	}

	return TRUE;
}

/*
 * gctl_split_owner_repo_slug:
 * @slug: an "owner/repo" or "group/sub/repo" string
 * @out_owner: (out) (transfer full): namespace
 * @out_repo: (out) (transfer full): repository name
 *
 * Splits a --repo override the same way a remote URL path is split:
 * the last slash-separated component is the repo name.
 *
 * Returns: %TRUE on success
 */
static inline gboolean
gctl_split_owner_repo_slug(
	const gchar  *slug,
	gchar       **out_owner,
	gchar       **out_repo
){
	g_auto(GStrv) parts = NULL;

	if (slug == NULL || *slug == '\0')
		return FALSE;

	parts = g_strsplit(slug, "/", 0);
	return gctl_split_owner_repo(parts, out_owner, out_repo);
}

#endif /* GCTL_REMOTE_URL_PRIVATE_H */
