/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-context-resolver.c - Forge detection from git remote URLs */

#define GCTL_COMPILATION
#include "gitctl.h"
#include "core/gitctl-config-private.h"
#include "core/gitctl-remote-url-private.h"
#include "core/gitctl-redact-private.h"

#include <gio/gio.h>
#include <string.h>

/* ── Private structure ────────────────────────────────────────────── */

struct _GctlContextResolver
{
	GObject parent_instance;

	GctlConfig    *config;       /* weak ref, not owned */
	GctlForgeType  forced_forge;
	gchar         *forced_owner; /* --repo override: owner */
	gchar         *forced_repo;  /* --repo override: repo name */
	gchar         *forced_host;  /* host to use instead of the remote's */
};

G_DEFINE_TYPE(GctlContextResolver, gctl_context_resolver, G_TYPE_OBJECT)

/* ── GObject vfuncs ───────────────────────────────────────────────── */

static void
gctl_context_resolver_finalize(GObject *object)
{
	GctlContextResolver *self;

	self = GCTL_CONTEXT_RESOLVER(object);

	/*
	 * config is a weak reference — we do not own it, so we just
	 * clear the pointer without unreffing.
	 */
	self->config = NULL;

	g_free(self->forced_owner);
	g_free(self->forced_repo);
	g_free(self->forced_host);
	self->forced_owner = NULL;
	self->forced_repo  = NULL;
	self->forced_host  = NULL;

	G_OBJECT_CLASS(gctl_context_resolver_parent_class)->finalize(object);
}

static void
gctl_context_resolver_class_init(GctlContextResolverClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = gctl_context_resolver_finalize;
}

static void
gctl_context_resolver_init(GctlContextResolver *self)
{
	self->config       = NULL;
	self->forced_forge = GCTL_FORGE_TYPE_UNKNOWN;
	self->forced_owner = NULL;
	self->forced_repo  = NULL;
	self->forced_host  = NULL;
}

/* ── Internal helpers ─────────────────────────────────────────────── */

/*
 * run_git_remote_get_url:
 * @remote_name: the git remote name (e.g. "origin")
 * @error: return location for a #GError
 *
 * Spawns `git remote get-url <remote_name>` and returns the trimmed
 * stdout output.  On failure, sets @error and returns %NULL.
 */
static gchar *
run_git_remote_get_url(
	const gchar  *remote_name,
	GError      **error
){
	g_autoptr(GSubprocess) proc = NULL;
	g_autofree gchar *stdout_buf = NULL;
	g_autofree gchar *stderr_buf = NULL;

	proc = g_subprocess_new(
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE,
		error,
		"git", "remote", "get-url", remote_name, NULL);

	if (proc == NULL)
		return NULL;

	if (!g_subprocess_communicate_utf8(proc, NULL, NULL,
	                                   &stdout_buf, &stderr_buf, error))
	{
		return NULL;
	}

	if (!g_subprocess_get_successful(proc)) {
		g_autofree gchar *shown_name = NULL;
		g_autofree gchar *said = NULL;
		g_autofree gchar *shown = NULL;

		/* --remote may be given a URL, and git repeats it */
		shown_name = gctl_arg_for_message(remote_name);
		said = gctl_text_hide_arg(
			stderr_buf ? stderr_buf : "(no output)", remote_name);
		shown = gctl_text_for_message(said, TRUE);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_NO_REMOTE,
		            "git remote get-url %s failed: %s",
		            shown_name, shown);
		return NULL;
	}

	/* Trim trailing whitespace / newline */
	g_strstrip(stdout_buf);

	return g_steal_pointer(&stdout_buf);
}

/*
 * git_remote_names:
 * @out_names: (out) (transfer full) (nullable): the names, one a line
 * @error: return location for a #GError
 *
 * Runs `git remote`, which succeeds in every repository that git can
 * read, with or without a remote.  The messages of git are asked for in
 * English, since one of them has to be told from the others.
 *
 * Returns: %TRUE if there is no git or no repository here (@out_names is
 *     then %NULL) or git named the remotes; %FALSE with @error set if git
 *     refuses the repository
 */
static gboolean
git_remote_names(
	gchar  **out_names,
	GError **error
){
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autofree gchar *names = NULL;
	g_autofree gchar *said = NULL;
	g_autofree gchar *shown = NULL;

	*out_names = NULL;
	launcher = g_subprocess_launcher_new(
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_setenv(launcher, "LC_ALL", "C", TRUE);
	/* without git there is no checkout to misread */
	proc = g_subprocess_launcher_spawn(launcher, NULL, "git", "remote",
	                                   NULL);
	if (proc == NULL ||
	    !g_subprocess_communicate_utf8(proc, NULL, NULL, &names, &said,
	                                   NULL))
		return TRUE;

	if (g_subprocess_get_successful(proc)) {
		*out_names = (gchar *)g_steal_pointer(&names);
		return TRUE;
	}
	if (said != NULL && strstr(said, "not a git repository") != NULL)
		return TRUE;

	shown = gctl_text_for_message(
		said != NULL ? g_strchomp(said) : "(no output)", TRUE);
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_NO_REMOTE,
	            "git cannot read this repository, so its forge is not "
	            "known: %s", shown);
	return FALSE;
}

/*
 * check_no_remote:
 * @remote_name: the remote that has no URL
 * @forge_is_forced: whether the user named the forge
 * @error: return location for a #GError
 *
 * Whether the default forge may stand in for the remote.  It may where
 * there is none: outside a repository and in a new one.  In a repository
 * with other remotes, or one that git refuses, the request would go to
 * another server than that of the checkout (VENTURE #1004), so that is an
 * error, unless --forge says which server is meant.
 *
 * Returns: %TRUE if it may, %FALSE with @error set
 */
static gboolean
check_no_remote(
	const gchar  *remote_name,
	gboolean      forge_is_forced,
	GError      **error
){
	g_autoptr(GError) refused = NULL;
	g_autofree gchar *names = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *list = NULL;
	g_auto(GStrv) lines = NULL;

	if (!git_remote_names(&names, &refused)) {
		if (forge_is_forced)
			return TRUE;
		g_propagate_error(error, (GError *)g_steal_pointer(&refused));
		return FALSE;
	}

	/* outside of a repository, and in a new one, there is no remote */
	if (names == NULL || g_strstrip(names)[0] == '\0' || forge_is_forced)
		return TRUE;

	shown = gctl_arg_for_message(remote_name);
	lines = g_strsplit(names, "\n", -1);
	list = g_strjoinv(", ", lines);
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_NO_REMOTE,
	            "this repository has no remote '%s' (remotes: %s). Name "
	            "one with --remote, or the forge with --forge", shown, list);
	return FALSE;
}

/*
 * parse_https_url:
 * @url: an HTTPS git remote URL
 * @out_host: (out) (transfer full): the hostname
 * @out_owner: (out) (transfer full): the repository owner
 * @out_repo: (out) (transfer full): the repository name
 * @error: return location for a #GError
 *
 * Parses URLs of the form:
 *   https://github.com/owner/repo.git
 *   https://github.com/owner/repo
 *
 * Returns: %TRUE on success
 */
static gboolean
parse_https_url(
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo,
	GError      **error
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *shown = NULL;
	const gchar *host;
	const gchar *path;
	g_auto(GStrv) segments = NULL;
	gchar *owner = NULL;
	gchar *repo_name = NULL;

	shown = gctl_url_for_message(url);
	/* GLib's own message can repeat a part of the password */
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Could not parse the remote URL: %s", shown);
		return FALSE;
	}

	host = g_uri_get_host(uri);
	path = g_uri_get_path(uri);

	if (host == NULL || path == NULL || *path == '\0') {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Could not extract host/path from URL: %s", shown);
		return FALSE;
	}

	/*
	 * path looks like "/owner/repo", "/group/sub/repo.git", or
	 * the same with a trailing slash.  Skip the leading '/' then
	 * split; the last segment is the repo and the rest is owner.
	 */
	if (*path == '/')
		path++;

	segments = g_strsplit(path, "/", 0);
	if (!gctl_split_owner_repo(segments, &owner, &repo_name)) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "URL path has fewer than 2 segments: %s", shown);
		return FALSE;
	}

	*out_host  = g_strdup(host);
	*out_owner = owner;
	*out_repo  = repo_name;

	return TRUE;
}

/*
 * parse_ssh_url:
 * @url: an scp-style git remote
 * @out_host: (out) (transfer full): the hostname
 * @out_owner: (out) (transfer full): the repository owner
 * @out_repo: (out) (transfer full): the repository name
 * @error: return location for a #GError
 *
 * Parses scp-style remotes, with or without a user:
 *   git@github.com:owner/repo.git
 *   github.com:owner/repo
 *   ssh-alias:owner/repo.git
 *   user@[::1]:owner/repo
 *
 * The test follows git's own (url_is_local_not_ssh() and
 * parse_connect_url() in connect.c): the string is scp-style when it
 * has a ':' and no '/' comes before the first ':'.  Otherwise it is a
 * local path, and so is a DOS drive prefix such as "C:\x" or "C:/x".
 * A bracketed host ("[host]:path") may contain ':'.  The user part
 * before the last '@' of the host is optional and is dropped.  An
 * empty host is rejected.
 *
 * Returns: %TRUE on success
 */
static gboolean
parse_ssh_url(
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo,
	GError      **error
){
	const gchar *host_start;
	const gchar *host_end;
	const gchar *colon;
	const gchar *slash;
	const gchar *at_sign;
	const gchar *p;
	g_autofree gchar *shown = NULL;
	g_auto(GStrv) parts = NULL;
	gchar *owner = NULL;
	gchar *repo_name = NULL;

	shown = gctl_url_for_message(url);

	/* A DOS drive prefix ("C:\..." or "C:/...") is a local path */
	if (g_ascii_isalpha(url[0]) && url[1] == ':' &&
	    (url[2] == '\\' || url[2] == '/'))
	{
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Remote is a local path, not a URL: %s", shown);
		return FALSE;
	}

	/*
	 * Find the user (optional) and the start of the host.  The user
	 * ends at the last '@' before the host/path ':'; a bracketed
	 * host starts right after it.
	 */
	host_start = url;
	at_sign = NULL;
	for (p = url; *p != '\0' && *p != ':' && *p != '/'; p++) {
		if (*p == '@')
			at_sign = p;
	}
	if (at_sign != NULL)
		host_start = at_sign + 1;

	if (*host_start == '[') {
		/* "[host]:path": the host may contain ':' */
		host_end = strchr(host_start, ']');
		if (host_end == NULL || host_end[1] != ':') {
			g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
			            "SSH URL has an unclosed '[' host: %s", shown);
			return FALSE;
		}
		colon = host_end + 1;
		host_start++;
	} else {
		colon = strchr(host_start, ':');
		host_end = colon;
	}

	/* git: no ':' or a '/' before the first ':' means a local path */
	slash = strchr(url, '/');
	if (colon == NULL || (slash != NULL && slash < colon)) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Remote is a local path, not a URL: %s", shown);
		return FALSE;
	}

	if (host_end == host_start) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "SSH URL has an empty host: %s", shown);
		return FALSE;
	}

	*out_host = g_strndup(host_start, (gsize)(host_end - host_start));

	/* Extract path after ':' and split on '/' */
	parts = g_strsplit(colon + 1, "/", 0);
	if (!gctl_split_owner_repo(parts, &owner, &repo_name)) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "SSH URL path has fewer than 2 segments: %s", shown);
		g_free(*out_host);
		*out_host = NULL;
		return FALSE;
	}

	*out_owner = owner;
	*out_repo  = repo_name;

	return TRUE;
}

/*
 * parse_ssh_scheme_url:
 * @url: an SSH-scheme git remote URL
 * @out_host: (out) (transfer full): the hostname
 * @out_owner: (out) (transfer full): the repository owner
 * @out_repo: (out) (transfer full): the repository name
 * @error: return location for a #GError
 *
 * Parses URLs of the form:
 *   ssh://git@github.com/owner/repo.git
 *   git://github.com/owner/repo.git
 *   ssh://git@host:2222/owner/repo.git
 *   ssh://host/owner/repo.git
 *
 * Returns: %TRUE on success
 */
static gboolean
parse_ssh_scheme_url(
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo,
	GError      **error
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *shown = NULL;
	const gchar *host;
	const gchar *path;
	g_auto(GStrv) segments = NULL;
	gchar *owner = NULL;
	gchar *repo_name = NULL;

	shown = gctl_url_for_message(url);
	/* GLib's own message can repeat a part of the password */
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Could not parse the remote URL: %s", shown);
		return FALSE;
	}

	host = g_uri_get_host(uri);
	path = g_uri_get_path(uri);

	if (host == NULL || path == NULL || *path == '\0') {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Could not extract host/path from SSH URL: %s", shown);
		return FALSE;
	}

	/*
	 * path looks like "/owner/repo" or "/group/sub/repo.git".
	 * Skip the leading '/' then split on '/'.
	 */
	if (*path == '/')
		path++;

	segments = g_strsplit(path, "/", 0);
	if (!gctl_split_owner_repo(segments, &owner, &repo_name)) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "SSH URL path has fewer than 2 segments: %s", shown);
		return FALSE;
	}

	*out_host  = g_strdup(host);
	*out_owner = owner;
	*out_repo  = repo_name;

	return TRUE;
}

/*
 * url_scheme:
 * @url: a remote URL
 *
 * Returns: (transfer full) (nullable): what is before "://", or %NULL for
 *     an scp-style remote or a path, which can have "://" further on
 */
static gchar *
url_scheme(const gchar *url)
{
	const gchar *p;

	for (p = url; g_ascii_isalnum(*p) || *p == '+' || *p == '-' ||
	              *p == '.'; p++)
		;
	return p > url && g_str_has_prefix(p, "://")
		? g_strndup(url, (gsize)(p - url)) : NULL;
}

/*
 * parse_any_url:
 * @url: the raw remote URL string
 * @out_host: (out) (transfer full): the hostname
 * @out_owner: (out) (transfer full): the repository owner
 * @out_repo: (out) (transfer full): the repository name
 * @error: return location for a #GError
 *
 * Dispatches to the appropriate URL parser based on the URL scheme.  The
 * schemes are those of git: `git+ssh` and `ssh+git` are old names of
 * `ssh`, and a `file` URL is a local path.
 *
 * Returns: %TRUE on success
 */
static gboolean
parse_any_url(
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo,
	GError      **error
){
	static const gchar * const host_schemes[] = {
		"ssh", "git+ssh", "ssh+git", "git", NULL
	};
	g_autofree gchar *shown = NULL;
	g_autofree gchar *scheme = NULL;

	scheme = url_scheme(url);
	if (g_strcmp0(scheme, "https") == 0 || g_strcmp0(scheme, "http") == 0)
		return parse_https_url(url, out_host, out_owner, out_repo, error);

	/* these may include a port, which is not the one of the API */
	if (scheme != NULL && g_strv_contains(host_schemes, scheme))
		return parse_ssh_scheme_url(url, out_host, out_owner, out_repo, error);

	/* scp-style "[user@]host:path"; parse_ssh_url rejects local paths */
	if (scheme == NULL && strchr(url, ':') != NULL)
		return parse_ssh_url(url, out_host, out_owner, out_repo, error);

	shown = gctl_url_for_message(url);
	if (scheme == NULL || g_strcmp0(scheme, "file") == 0) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Remote is a local path, not a URL: %s", shown);
		return FALSE;
	}
	g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
	            "Unrecognized remote URL format: %s", shown);
	return FALSE;
}

/*
 * gctl_parse_remote_url:
 * @url: the raw remote URL string
 * @out_host: (out) (transfer full): the hostname
 * @out_owner: (out) (transfer full): the repository owner
 * @out_repo: (out) (transfer full): the repository name
 * @error: return location for a #GError
 *
 * Takes a remote URL apart, whatever its form.  No forge has a repository
 * or an owner named "." or "..", and in the path of a request they would
 * lead to another address, so a URL with one is refused (VENTURE #955).
 *
 * Returns: %TRUE on success
 */
gboolean
gctl_parse_remote_url(
	const gchar  *url,
	gchar       **out_host,
	gchar       **out_owner,
	gchar       **out_repo,
	GError      **error
){
	g_autofree gchar *host = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *decoded = NULL;
	g_auto(GStrv) parts = NULL;

	if (!parse_any_url(url, &host, &owner, &repo, error))
		return FALSE;

	/* GUri has resolved those of a URL already, so look at @url as well */
	decoded = g_uri_unescape_string(url, NULL);
	path = g_strconcat(owner, "/", repo, "/",
	                   decoded != NULL ? decoded : "", NULL);
	parts = g_strsplit(path, "/", -1);
	if (g_strv_contains((const gchar * const *)parts, ".") ||
	    g_strv_contains((const gchar * const *)parts, "..")) {
		g_autofree gchar *shown = NULL;

		shown = gctl_url_for_message(url);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "'.' and '..' cannot name an owner or a "
		            "repository: %s", shown);
		return FALSE;
	}

	*out_host = (gchar *)g_steal_pointer(&host);
	*out_owner = (gchar *)g_steal_pointer(&owner);
	*out_repo = (gchar *)g_steal_pointer(&repo);
	return TRUE;
}

/* ── Public API ───────────────────────────────────────────────────── */

GctlContextResolver *
gctl_context_resolver_new(GctlConfig *config)
{
	GctlContextResolver *self;

	g_return_val_if_fail(GCTL_IS_CONFIG(config), NULL);

	self = (GctlContextResolver *)g_object_new(
		GCTL_TYPE_CONTEXT_RESOLVER, NULL);
	self->config = config;

	return self;
}

void
gctl_context_resolver_set_forced_forge(
	GctlContextResolver  *self,
	GctlForgeType         forge_type
){
	g_return_if_fail(GCTL_IS_CONTEXT_RESOLVER(self));

	self->forced_forge = forge_type;
}

GctlForgeType
gctl_context_resolver_get_forced_forge(GctlContextResolver *self)
{
	g_return_val_if_fail(GCTL_IS_CONTEXT_RESOLVER(self),
	                     GCTL_FORGE_TYPE_UNKNOWN);

	return self->forced_forge;
}

void
gctl_context_resolver_set_forced_repo(
	GctlContextResolver  *self,
	const gchar          *owner,
	const gchar          *repo
){
	g_return_if_fail(GCTL_IS_CONTEXT_RESOLVER(self));

	g_free(self->forced_owner);
	g_free(self->forced_repo);
	self->forced_owner = g_strdup(owner);
	self->forced_repo  = g_strdup(repo);
}

gboolean
gctl_context_resolver_get_forced_repo(
	GctlContextResolver  *self,
	const gchar         **out_owner,
	const gchar         **out_repo
){
	gboolean forced;

	g_return_val_if_fail(GCTL_IS_CONTEXT_RESOLVER(self), FALSE);

	/* the override counts only when it names a whole repository */
	forced = self->forced_owner != NULL && self->forced_repo != NULL;
	if (out_owner != NULL)
		*out_owner = forced ? self->forced_owner : NULL;
	if (out_repo != NULL)
		*out_repo = forced ? self->forced_repo : NULL;

	return forced;
}

void
gctl_context_resolver_set_forced_host(
	GctlContextResolver  *self,
	const gchar          *host
){
	gchar *copy;

	g_return_if_fail(GCTL_IS_CONTEXT_RESOLVER(self));

	/* an empty host is no host; copy first, @host may be our own */
	copy = (host != NULL && *host != '\0') ? g_strdup(host) : NULL;
	g_free(self->forced_host);
	self->forced_host = copy;
}

const gchar *
gctl_context_resolver_get_forced_host(GctlContextResolver *self)
{
	g_return_val_if_fail(GCTL_IS_CONTEXT_RESOLVER(self), NULL);

	return self->forced_host;
}

/*
 * resolve_forced_host:
 * @self: a #GctlContextResolver with a forced host
 * @error: return location for a #GError
 *
 * Builds the context for the forced host.  The git remote is not read:
 * it names a repository on some other host, so neither its host nor
 * its owner and repository belong in this context.  The API origin is
 * the one the config gives for the host, and the HTTP client picks the
 * token by the host and that origin.
 *
 * Returns: (transfer full) (nullable): the context, or %NULL on error
 */
static GctlForgeContext *
resolve_forced_host(
	GctlContextResolver  *self,
	GError              **error
){
	GctlForgeContext *ctx;
	GctlForgeType forge_type;
	const gchar *host;
	const gchar *api_url;

	host = self->forced_host;
	forge_type = self->forced_forge;
	if (forge_type == GCTL_FORGE_TYPE_UNKNOWN)
		forge_type = gctl_config_get_forge_for_host(self->config, host);
	if (forge_type == GCTL_FORGE_TYPE_UNKNOWN) {
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(host);
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_FORGE_DETECT,
		            "Could not detect forge type for host '%s'. "
		            "Use --forge to specify explicitly.", shown);
		return NULL;
	}

	/* an ssh alias is not an HTTPS endpoint, as for a remote */
	host = gctl_config_get_server_name(self->config, forge_type, host);

	ctx = gctl_forge_context_new(
		forge_type, NULL, self->forced_owner, self->forced_repo, host);
	api_url = gctl_config_get_api_url_for_host(
		self->config, forge_type, host);
	if (api_url != NULL)
		gctl_forge_context_set_api_base(ctx, api_url);

	return ctx;
}

/*
 * name_host_with_port:
 * @self: a #GctlContextResolver
 * @url: the remote URL
 * @host: (inout) (transfer full): the host of @url
 *
 * The config can list one server of a host as HOST:PORT.  If it has the
 * port of an http or https remote, that is the name of the server; the
 * port of an ssh URL says nothing about the API.
 */
static void
name_host_with_port(
	GctlContextResolver  *self,
	const gchar          *url,
	gchar               **host
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *scheme = NULL;
	g_autofree gchar *named = NULL;

	scheme = url_scheme(url);
	if (g_strcmp0(scheme, "https") != 0 && g_strcmp0(scheme, "http") != 0)
		return;
	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_port(uri) <= 0)
		return;

	named = g_strdup_printf("%s:%d", *host, g_uri_get_port(uri));
	if (gctl_config_get_forge_for_host(self->config, named) ==
	        GCTL_FORGE_TYPE_UNKNOWN &&
	    !gctl_config_has_host(self->config, self->forced_forge, named))
		return;
	g_free(*host);
	*host = (gchar *)g_steal_pointer(&named);
}

/*
 * read_unusable_remote:
 * @self: a #GctlContextResolver with a forced forge
 * @remote_name: the name of the remote
 * @url: (inout) (transfer full) (nullable): its URL
 * @host: (out) (transfer full) (nullable): the host, if @url has one
 * @reason: why no repository can be read from @url
 *
 * The user named the forge, so a remote that names no repository of one
 * does not stop the command.  A URL with a host still says which server
 * the checkout is from.  Without one, such as a local path, there is as
 * good as no remote, and @url is set to %NULL.
 *
 * Without --repo a note says why the repository is not known.
 */
static void
read_unusable_remote(
	GctlContextResolver  *self,
	const gchar          *remote_name,
	gchar               **url,
	gchar               **host,
	const GError         *reason
){
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	g_autofree gchar *longer = NULL;

	/* one with only the owner or the name missing */
	longer = g_strconcat(*url, "/owner/repo", NULL);
	if (!parse_any_url(longer, host, &owner, &repo, NULL))
		g_clear_pointer(url, g_free);

	if (self->forced_owner == NULL || self->forced_repo == NULL) {
		g_autofree gchar *shown = NULL;

		shown = gctl_arg_for_message(remote_name);
		g_printerr("note: the remote '%s' names no repository of a "
		           "forge, so it is not used as one: %s\n",
		           shown, reason->message);
	}
}

/*
 * strip_web_prefix:
 * @self: a #GctlContextResolver
 * @forge_type: the forge of @host
 * @host: (nullable): the host of the remote
 * @url: the remote URL
 * @owner: (inout) (transfer full): the owner read from it
 *
 * Takes the path a forge is installed below off the owner, as in
 * https://HOST/gitlab/group/repo.  Over SSH there is no such path.
 */
static void
strip_web_prefix(
	GctlContextResolver  *self,
	GctlForgeType         forge_type,
	const gchar          *host,
	const gchar          *url,
	gchar               **owner
){
	g_autofree gchar *prefix = NULL;
	gchar *rest;

	if (!g_str_has_prefix(url, "https://") &&
	    !g_str_has_prefix(url, "http://"))
		return;
	prefix = gctl_config_dup_web_prefix(self->config, forge_type, host);
	rest = g_strdup(gctl_skip_path_prefix(*owner, prefix));
	g_free(*owner);
	*owner = rest;
}

GctlForgeContext *
gctl_context_resolver_resolve(
	GctlContextResolver  *self,
	const gchar          *remote_name,
	GError              **error
){
	g_autofree gchar *url = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *owner = NULL;
	g_autofree gchar *repo = NULL;
	GctlForgeType forge_type;
	GctlForgeContext *ctx;

	g_return_val_if_fail(GCTL_IS_CONTEXT_RESOLVER(self), NULL);
	g_return_val_if_fail(remote_name != NULL, NULL);

	/* A forced host replaces the remote altogether */
	if (self->forced_host != NULL)
		return resolve_forced_host(self, error);

	/* Step 1: Get the remote URL */
	url = run_git_remote_get_url(remote_name, error);

	if (url != NULL) {
		g_autoptr(GError) unusable = NULL;

		/* Step 2: Parse host, owner, repo from the URL */
		if (!gctl_parse_remote_url(url, &host, &owner, &repo,
		                           &unusable)) {
			if (self->forced_forge == GCTL_FORGE_TYPE_UNKNOWN) {
				g_propagate_error(error,
					(GError *)g_steal_pointer(&unusable));
				return NULL;
			}
			read_unusable_remote(self, remote_name, &url, &host,
			                     unusable);
		}
		if (host != NULL)
			name_host_with_port(self, url, &host);
	} else {
		g_autoptr(GError) reason = NULL;

		/* the default forge must not replace a remote unasked */
		if (!check_no_remote(remote_name,
		        self->forced_forge != GCTL_FORGE_TYPE_UNKNOWN, &reason)) {
			g_clear_error(error);
			g_propagate_error(error,
				(GError *)g_steal_pointer(&reason));
			return NULL;
		}
	}

	/* Step 3: Determine forge type */
	if (self->forced_forge != GCTL_FORGE_TYPE_UNKNOWN) {
		forge_type = self->forced_forge;

		/*
		 * When the forge is forced, the remote host is kept if
		 * the config does not tie it to something else: an
		 * unlisted host (e.g. a Forgejo instance the config does
		 * not know) or a host listed for this forge, also when
		 * another forge lists it too.  The
		 * config's default host is used when there is no remote, or
		 * when the remote host is listed for another forge
		 * (origin on GitLab but --forge forgejo).  This forge's
		 * ssh_host alias becomes the host it stands for.  If there's no URL at all,
		 * also clear any pending error.
		 */
		{
			const gchar *default_host;
			const gchar *name;
			GctlForgeType host_forge;
			gboolean keep_host;

			if (url == NULL)
				g_clear_error(error);

			keep_host = FALSE;
			if (url != NULL && host != NULL) {
				host_forge = gctl_config_get_forge_for_host(
					self->config, host);
				keep_host =
					host_forge == GCTL_FORGE_TYPE_UNKNOWN ||
					host_forge == forge_type ||
					gctl_config_has_host(self->config,
						forge_type, host);
				name = gctl_config_get_server_name(
					self->config, forge_type, host);
				if (name != host) {
					g_autofree gchar *alias = host;

					host = g_strdup(name);
					keep_host = TRUE;
				}
			}

			default_host = gctl_config_get_default_host(
				self->config, forge_type);
			if (!keep_host && default_host != NULL) {
				g_free(host);
				host = g_strdup(default_host);
			}
		}
	} else {
		if (url == NULL) {
			/*
			 * No git remote and no --forge flag.  Fall back to
			 * the config's default_forge so operations like
			 * repo create work outside a git repo.
			 */
			forge_type = gctl_config_get_default_forge(self->config);

			if (forge_type == GCTL_FORGE_TYPE_UNKNOWN) {
				/* No default forge either — can't proceed */
				return NULL;
			}

			g_clear_error(error);

			{
				const gchar *default_host;

				default_host = gctl_config_get_default_host(
					self->config, forge_type);
				if (default_host != NULL) {
					g_free(host);
					host = g_strdup(default_host);
				}
			}
		} else {
			forge_type = gctl_config_get_forge_for_host(
				self->config, host);
			if (forge_type == GCTL_FORGE_TYPE_UNKNOWN) {
				g_autofree gchar *shown = NULL;

				shown = gctl_arg_for_message(host);
				g_set_error(error, GCTL_ERROR,
				            GCTL_ERROR_FORGE_DETECT,
				            "Could not detect forge type for "
				            "host '%s'. Use --forge to specify "
				            "explicitly.", shown);
				return NULL;
			}

			/*
			 * An ssh alias is not an HTTPS endpoint.  When the
			 * remote host is this forge's ssh_host, talk to the
			 * forge's default_host instead, as the --forge path
			 * above does.  The API origin and token are then
			 * those of the default host, the config's own also if
			 * GITCTL_HOST_* names another.
			 */
			{
				g_autofree gchar *alias = host;

				host = g_strdup(gctl_config_get_server_name(
					self->config, forge_type, alias));
			}
		}
	}

	/* Step 4: The repository, which --repo names before the remote */
	if (url != NULL && owner != NULL)
		strip_web_prefix(self, forge_type, host, url, &owner);
	if (self->forced_owner != NULL)
	{
		g_free(owner);
		owner = g_strdup(self->forced_owner);
	}
	if (self->forced_repo != NULL)
	{
		g_free(repo);
		repo = g_strdup(self->forced_repo);
	}

	/* Step 5: Build the forge context boxed type */
	ctx = gctl_forge_context_new(
		forge_type,
		url,
		owner,
		repo,
		host);

	{
		const gchar *api_url;

		api_url = gctl_config_get_api_url_for_host(
			self->config, forge_type, host);
		if (api_url != NULL)
			gctl_forge_context_set_api_base(ctx, api_url);
	}

	return ctx;
}
