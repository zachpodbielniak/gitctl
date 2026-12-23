/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-redact.c - What gitctl prints of a URL */

#define GCTL_COMPILATION
#include "core/gitctl-redact-private.h"

#include <string.h>

/* how libsoup reads the address of a request */
#define REQUEST_URI_FLAGS \
	(G_URI_FLAGS_PARSE_RELAXED | G_URI_FLAGS_HAS_PASSWORD | \
	 G_URI_FLAGS_ENCODED_PATH | G_URI_FLAGS_ENCODED_QUERY | \
	 G_URI_FLAGS_ENCODED_FRAGMENT)

/* what stays readable of a part that was decoded; no control character */
#define SHOWN_CHARS "/:@!$'()*+,;= "

/*
 * find_scheme_end:
 * @url: a URL
 *
 * The "://" of the URL itself.  One behind an '@', '?' or '#' belongs to
 * something inside it.
 *
 * Returns: (nullable): the first character after "://", or %NULL
 */
static const gchar *
find_scheme_end(const gchar *url)
{
	const gchar *sep;

	sep = strstr(url, "://");
	if (sep == NULL || strcspn(url, "@?#") < (gsize)(sep - url))
		return NULL;
	return sep + strlen("://");
}

gchar *
gctl_url_for_message(const gchar *url)
{
	const gchar *scheme_end;
	const gchar *rest;
	const gchar *at;

	scheme_end = find_scheme_end(url);
	rest = (scheme_end != NULL) ? scheme_end : url;
	at = strrchr(rest, '@');
	/* the '@' of a password comes first: it may have a '?' or '#' */
	if (at != NULL)
		rest = at + 1;

	return g_strdup_printf("%.*s%.*s",
		scheme_end != NULL ? (int)(scheme_end - url) : 0, url,
		(int)strcspn(rest, "?#"), rest);
}

/*
 * has_url_scheme:
 * @arg: a word
 *
 * Returns: %TRUE if @arg has "://", or starts like a URL in which a
 *     slash was forgotten
 */
static gboolean
has_url_scheme(const gchar *arg)
{
	return strstr(arg, "://") != NULL ||
	       g_ascii_strncasecmp(arg, "http:", 5) == 0 ||
	       g_ascii_strncasecmp(arg, "https:", 6) == 0;
}

gchar *
gctl_arg_for_message(const gchar *arg)
{
	const gchar *start;
	const gchar *p;
	const gchar *at;
	const gchar *query;

	if (arg == NULL)
		return NULL;
	if (has_url_scheme(arg))
		return gctl_url_for_message(arg);

	/* a title or a sentence is no address */
	if (strpbrk(arg, " \t\r\n") != NULL)
		return g_strdup(arg);

	/* user info ends at the last '@' before the path */
	start = g_str_has_prefix(arg, "//") ? arg + 2 : arg;
	at = NULL;
	for (p = start; *p != '\0' && *p != '/'; p++) {
		if (*p == '@' && p > start && p[1] != '{')
			at = p;
	}
	/* an address has a path after the host, or a password before it */
	if (at != NULL && strpbrk(at, ":/") == NULL &&
	    memchr(start, ':', (gsize)(at - start)) == NULL)
		at = NULL;
	/* the login of every forge says nothing */
	if (at != NULL && at - start == 3 && strncmp(start, "git", 3) == 0)
		at = NULL;

	if (at != NULL)
		return gctl_url_for_message(at + 1);

	query = strchr(arg, '?');
	if (query != NULL && strchr(query, '=') != NULL)
		return g_strndup(arg, (gsize)(query - arg));
	return g_strdup(arg);
}

gchar *
gctl_text_for_message(
	const gchar *text,
	gboolean     hide_query
){
	GString *out;
	const gchar *p;

	if (text == NULL)
		return NULL;

	out = g_string_sized_new(strlen(text));
	for (p = text; *p != '\0'; ) {
		const gchar *end;
		const gchar *at;
		gsize sep;
		gsize len;

		/* JSON may have the slashes escaped */
		if (g_str_has_prefix(p, "://"))
			sep = strlen("://");
		else if (g_str_has_prefix(p, ":\\/\\/"))
			sep = strlen(":\\/\\/");
		else {
			g_string_append_c(out, *p++);
			continue;
		}
		g_string_append_len(out, p, (gssize)sep);
		p += sep;

		end = p + strcspn(p, " \t\r\n\"");
		at = g_strrstr_len(p, end - p, "@");
		if (at != NULL)
			p = at + 1;
		if (!hide_query)
			continue;

		/* what quotes a URL is not a part of it */
		len = strcspn(p, "?# \t\r\n\"");
		g_string_append_len(out, p, (gssize)len);
		p += len;
		if (*p == '?' || *p == '#')
			p += strcspn(p, " \t\r\n\"'<>");
	}

	return g_string_free(out, FALSE);
}

/*
 * replace_word:
 * @text: a text
 * @word: what to look for
 *
 * Returns: (transfer full): @text with gctl_arg_for_message() of @word
 *     for each @word
 */
static gchar *
replace_word(
	const gchar *text,
	const gchar *word
){
	g_autofree gchar *shown = NULL;
	g_auto(GStrv) parts = NULL;

	shown = gctl_arg_for_message(word);
	if (word[0] == '\0' || g_strcmp0(shown, word) == 0)
		return g_strdup(text);
	parts = g_strsplit(text, word, -1);
	return g_strjoinv(shown, parts);
}

gchar *
gctl_text_hide_arg(
	const gchar *text,
	const gchar *arg
){
	return replace_word(text, arg);
}

gchar *
gctl_option_error_for_message(
	const gchar  *message,
	gchar       **argv
){
	gchar *shown;
	guint i;

	shown = g_strdup(message);
	for (i = 0; argv != NULL && argv[i] != NULL; i++) {
		const gchar *words[3];
		guint w;

		/* "WORD", "--option=WORD" and "-oWORD" */
		words[0] = argv[i];
		words[1] = NULL;
		words[2] = NULL;
		if (argv[i][0] == '-') {
			words[1] = strchr(argv[i], '=');
			if (words[1] != NULL)
				words[1]++;
			if (argv[i][1] != '-' && argv[i][1] != '\0')
				words[2] = argv[i] + 2;
		}
		for (w = 0; w < G_N_ELEMENTS(words); w++) {
			gchar *next;

			if (words[w] == NULL)
				continue;
			next = replace_word(shown, words[w]);
			g_free(shown);
			shown = next;
		}
	}

	return shown;
}

gboolean
gctl_name_is_secret(const gchar *name)
{
	static const gchar *words[] = {
		"secret", "token", "password", "passwd", "passphrase",
		"credential", "private_key", "api_key", "apikey"
	};
	g_autofree gchar *lower = NULL;
	guint i;

	lower = g_ascii_strdown(name, -1);
	for (i = 0; i < G_N_ELEMENTS(words); i++) {
		if (strstr(lower, words[i]) != NULL)
			return TRUE;
	}
	return FALSE;
}

gchar *
gctl_words_for_message(const gchar *command)
{
	g_auto(GStrv) words = NULL;
	gboolean is_value;
	guint i;

	words = g_strsplit(command, " ", -1);
	is_value = FALSE;
	for (i = 0; words[i] != NULL; i++) {
		g_autofree gchar *word = NULL;
		const gchar *value;

		word = (gchar *)g_steal_pointer(&words[i]);
		value = strchr(word, '=');
		if (is_value) {
			words[i] = g_strdup("***");
			is_value = FALSE;
		} else if (word[0] == '-' && gctl_name_is_secret(word)) {
			/* a name in the value hides that too */
			is_value = (value == NULL);
			words[i] = (value == NULL) ? g_strdup(word)
				: g_strdup_printf("%.*s=***",
				      (int)(value - word), word);
		} else {
			words[i] = gctl_arg_for_message(word);
		}
	}
	return g_strjoinv(" ", words);
}

/*
 * decode_part:
 * @text: a part of a URL
 * @len: its length
 *
 * Returns: (transfer full): the decoded part, or a copy if there is a '%'
 *     in it that encodes nothing
 */
static gchar *
decode_part(
	const gchar *text,
	gsize        len
){
	g_autofree gchar *raw = NULL;
	gchar *decoded;

	raw = g_strndup(text, len);
	decoded = g_uri_unescape_string(raw, NULL);
	return decoded != NULL ? decoded : (gchar *)g_steal_pointer(&raw);
}

/*
 * append_query:
 * @out: the text so far
 * @query: a query, still encoded, from the '?'
 *
 * Appends @query to @out.  The value of a secret is "***", and a value
 * that is a URL is printed like any other URL.
 */
static void
append_query(
	GString     *out,
	const gchar *query
){
	const gchar *p;

	for (p = query; *p != '\0'; ) {
		g_autofree gchar *name = NULL;
		g_autofree gchar *value = NULL;
		gsize name_len;
		gsize len;

		/* the '?', '&' or ';' before the parameter */
		g_string_append_c(out, *p++);
		len = strcspn(p, "&;");
		name_len = strcspn(p, "=&;");
		name = decode_part(p, name_len);
		value = decode_part(p + name_len, len - name_len);

		if (name_len < len && gctl_name_is_secret(name)) {
			g_string_append_len(out, p, (gssize)name_len);
			g_string_append(out, "=***");
		} else if (strstr(value, "://") != NULL) {
			const gchar *at;

			g_string_append_len(out, p, (gssize)name_len);
			/* its password can have an '&' that was not encoded */
			at = strrchr(p, '@');
			if (at != NULL) {
				g_string_append(out, "=***");
				len = (gsize)(at - p) + strcspn(at, "&;");
			} else {
				g_autofree gchar *shown = NULL;

				shown = gctl_url_for_message(value);
				g_string_append_uri_escaped(
					out, shown, SHOWN_CHARS, TRUE);
			}
		} else {
			g_string_append_len(out, p, (gssize)len);
		}
		p += len;
	}
}

gchar *
gctl_request_url_for_message(const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *decoded = NULL;
	g_autofree gchar *target = NULL;
	const gchar *rest;
	const gchar *at;
	const gchar *inner;
	GString *out;
	gsize authority;

	/* one that is not sent anywhere may have its '@' in any place */
	uri = g_uri_parse(url, REQUEST_URI_FLAGS, NULL);
	rest = find_scheme_end(url);
	if (uri == NULL || rest == NULL)
		return gctl_url_for_message(url);

	out = g_string_new_len(url, (gssize)(rest - url));
	authority = strcspn(rest, "/?#");
	at = g_strrstr_len(rest, (gssize)authority, "@");
	if (at != NULL) {
		authority -= (gsize)(at + 1 - rest);
		rest = at + 1;
	}
	g_string_append_len(out, rest, (gssize)authority);
	rest += authority;

	/*
	 * An argument, such as the number of a pull request, is a part of
	 * the path, and `gitctl api` takes a path as it is typed.  If that
	 * is a URL, no more than its host and path are printed.
	 */
	decoded = decode_part(rest, strlen(rest));
	inner = strstr(decoded, "://");
	if (inner != NULL && strcspn(decoded, "?") > (gsize)(inner - decoded)) {
		g_autofree gchar *shown = NULL;

		inner += strlen("://");
		target = g_strndup(decoded, (gsize)(inner - decoded));
		shown = gctl_url_for_message(inner);
		g_string_append_uri_escaped(out, target, SHOWN_CHARS, TRUE);
		g_string_append_uri_escaped(out, shown, SHOWN_CHARS, TRUE);
		return g_string_free(out, FALSE);
	}

	/* the fragment is never sent */
	target = g_strndup(rest, strcspn(rest, "#"));
	if (inner != NULL && strrchr(rest, '@') > rest + strlen(target)) {
		/* that '#' is a part of a password */
		g_free(target);
		target = g_strdup(rest);
	}
	g_string_append_len(out, target, (gssize)strcspn(target, "?"));
	append_query(out, target + strcspn(target, "?"));
	return g_string_free(out, FALSE);
}
