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
	/*
	 * A '?' or '#' before the last '@' is either a part of a password,
	 * or it starts a query or fragment that has an '@' in it.  Nobody
	 * can tell which part is the secret then.
	 */
	if (at != NULL && strcspn(rest, "?#") < (gsize)(at - rest))
		return g_strdup_printf("%.*s***",
			scheme_end != NULL ? (int)(scheme_end - url) : 0, url);
	if (at != NULL)
		rest = at + 1;

	return g_strdup_printf("%.*s%.*s",
		scheme_end != NULL ? (int)(scheme_end - url) : 0, url,
		(int)strcspn(rest, "?#"), rest);
}

/*
 * has_http_scheme:
 * @word: a word
 *
 * Returns: %TRUE if @word starts like a web address, also like one in
 *     which slashes were forgotten
 */
static gboolean
has_http_scheme(const gchar *word)
{
	return g_ascii_strncasecmp(word, "http:", 5) == 0 ||
	       g_ascii_strncasecmp(word, "https:", 6) == 0;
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
	return strstr(arg, "://") != NULL || has_http_scheme(arg);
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

	/* any scheme with a slash forgotten, also inside of a refspec */
	p = strstr(arg, ":/");
	if (p != NULL && strchr(p, '@') != NULL)
		return gctl_url_for_message(arg);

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

	/* all of it: a '?' before the '@' must be seen */
	if (at != NULL)
		return gctl_url_for_message(arg);

	query = strchr(arg, '?');
	if (query != NULL && strchr(query, '=') != NULL)
		return g_strndup(arg, (gsize)(query - arg));
	return g_strdup(arg);
}

gchar *
gctl_repo_for_message(
	const gchar *owner,
	const gchar *repo
){
	g_autofree gchar *slug = NULL;

	/* TOKEN@HOST is an address only with the path behind it */
	slug = g_strconcat(owner, "/", repo, NULL);
	return gctl_arg_for_message(slug);
}

/*
 * separator_length:
 * @text: the start of the whole text
 * @colon: a ':' in it
 *
 * What stands between the scheme and the rest of a URL: "://", or ":/"
 * after http or https, where a slash was forgotten.  JSON may have the
 * slashes escaped.
 *
 * Do not use g_str_has_prefix() here: with a literal it measures all of
 * the text behind @colon, once for each ':'.
 *
 * Returns: the length of the separator, or 0 if @colon starts none
 */
static gsize
separator_length(
	const gchar *text,
	const gchar *colon
){
	static const gchar *whole[] = { "://", ":\\/\\/" };
	static const gchar *half[] = { ":/", ":\\/" };
	gsize before;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(whole); i++) {
		if (strncmp(colon, whole[i], strlen(whole[i])) == 0)
			return strlen(whole[i]);
	}

	before = (gsize)(colon - text);
	if ((before < 4 || g_ascii_strncasecmp(colon - 4, "http", 4) != 0) &&
	    (before < 5 || g_ascii_strncasecmp(colon - 5, "https", 5) != 0))
		return 0;
	for (i = 0; i < G_N_ELEMENTS(half); i++) {
		if (strncmp(colon, half[i], strlen(half[i])) == 0)
			return strlen(half[i]);
	}
	return 0;
}

/*
 * is_word_end:
 * @p: a place in a text
 *
 * A URL ends at whitespace.  A '"' ends it only where it closes a string:
 * nothing but punctuation is between it and whitespace, the next string,
 * object or array, or the end.  Any other '"' can be a character of a
 * password that was not encoded.
 *
 * The time stays linear: the punctuation behind one '"' has no other in
 * it, so no character is looked at for two of them.
 *
 * Returns: %TRUE if the word before @p ends there
 */
static gboolean
is_word_end(const gchar *p)
{
	if (*p != '"')
		return *p == '\0' || strchr(" \t\r\n", *p) != NULL;

	p++;
	/* "" is no end by itself, a password can have it */
	if (*p == '"')
		return FALSE;
	p += strspn(p, ",:;.)]}>/'\\");
	return *p == '\0' || strchr(" \t\r\n\"{[<", *p) != NULL;
}

/*
 * The text can be an answer of any size and with any content, so the
 * time must not grow faster than its length: @p only moves forward, and
 * the end of a word and its last '@' are looked for once per word, not
 * once per URL in it.
 */
gchar *
gctl_text_for_message(
	const gchar *text,
	gboolean     hide_query
){
	GString *out;
	const gchar *word_end;
	const gchar *last_at;
	const gchar *mark;
	const gchar *p;

	if (text == NULL)
		return NULL;

	out = g_string_sized_new(strlen(text));
	word_end = NULL;
	last_at = NULL;
	mark = NULL;
	for (p = text; *p != '\0'; ) {
		const gchar *colon;
		gsize sep;
		gsize len;

		/* what is before the next separator stays */
		colon = strchr(p, ':');
		if (colon == NULL) {
			g_string_append(out, p);
			break;
		}
		sep = separator_length(text, colon);
		len = (gsize)(colon - p) + MAX(sep, 1);
		g_string_append_len(out, p, (gssize)len);
		p += len;
		if (sep == 0)
			continue;

		/* the word that @p is in, if it is not the one before */
		if (word_end == NULL || p > word_end) {
			const gchar *seen;

			/* @mark: the last '?' or '#' before @last_at */
			last_at = NULL;
			mark = NULL;
			seen = NULL;
			for (word_end = p; !is_word_end(word_end); word_end++) {
				if (*word_end == '@') {
					last_at = word_end;
					mark = seen;
				} else if (*word_end == '?' || *word_end == '#') {
					seen = word_end;
				}
			}
		}
		if (last_at != NULL && last_at >= p) {
			/* as in gctl_url_for_message(): all of it goes */
			if (mark != NULL && mark >= p) {
				g_string_append(out, "***");
				p = word_end;
				continue;
			}
			p = last_at + 1;
		}
		if (!hide_query)
			continue;

		/* what quotes a URL is not a part of it */
		for (len = 0; p[len] != '?' && p[len] != '#' &&
		     !is_word_end(p + len); )
			len++;
		g_string_append_len(out, p, (gssize)len);
		p += len;
		if (*p == '?' || *p == '#') {
			while (!is_word_end(p) && strchr("'<>", *p) == NULL)
				p++;
		}
	}

	return g_string_free(out, FALSE);
}

/*
 * replace_word:
 * @text: a text
 * @word: what to look for
 *
 * Returns: (transfer full) (nullable): @text with gctl_arg_for_message()
 *     of @word for each @word, or %NULL if @text stays as it is
 */
static gchar *
replace_word(
	const gchar *text,
	const gchar *word
){
	g_autofree gchar *shown = NULL;
	g_auto(GStrv) parts = NULL;

	shown = gctl_arg_for_message(word);
	if (word[0] == '\0' || g_strcmp0(shown, word) == 0 ||
	    strstr(text, word) == NULL)
		return NULL;
	parts = g_strsplit(text, word, -1);
	return g_strjoinv(shown, parts);
}

gchar *
gctl_text_hide_arg(
	const gchar *text,
	const gchar *arg
){
	gchar *shown;

	shown = replace_word(text, arg);
	return shown != NULL ? shown : g_strdup(text);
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
			if (next == NULL)
				continue;
			g_free(shown);
			shown = next;
		}
	}

	return shown;
}

/*
 * has_whole_word:
 * @text: a text in lower case
 * @word: what to look for
 *
 * Returns: %TRUE if @word is in @text with no letter or digit next to it
 */
static gboolean
has_whole_word(
	const gchar *text,
	const gchar *word
){
	const gchar *p;
	gsize len;

	len = strlen(word);
	for (p = strstr(text, word); p != NULL; p = strstr(p + len, word)) {
		if ((p == text || !g_ascii_isalnum(p[-1])) &&
		    !g_ascii_isalnum(p[len]))
			return TRUE;
	}
	return FALSE;
}

gboolean
gctl_name_is_secret(const gchar *name)
{
	/* anywhere in the name, without the '_' and '-' of it */
	static const gchar *parts[] = {
		"secret", "token", "password", "passwd", "pwd", "passphrase",
		"credential", "privatekey", "apikey", "accesskey",
		"clientkey", "authorization", "signature",
		/* where a token is often given instead of a password */
		"authusername"
	};
	/* also a part of harmless names, such as "author" and "bypass" */
	static const gchar *words[] = { "auth", "pass" };
	g_autofree gchar *lower = NULL;
	g_autofree gchar *joined = NULL;
	const gchar *from;
	gchar *to;
	guint i;

	lower = g_ascii_strdown(name, -1);
	for (i = 0; i < G_N_ELEMENTS(words); i++) {
		if (has_whole_word(lower, words[i]))
			return TRUE;
	}

	/* "api_key", "api-key" and "apiKey" are the same name */
	joined = g_strdup(lower);
	to = joined;
	for (from = lower; *from != '\0'; from++) {
		if (*from != '_' && *from != '-')
			*to++ = *from;
	}
	*to = '\0';
	for (i = 0; i < G_N_ELEMENTS(parts); i++) {
		if (strstr(joined, parts[i]) != NULL)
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

	words = g_strsplit_set(command, " ", -1);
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
 * that is a URL, or has the form of one by the rules of
 * gctl_arg_for_message(), is printed as that does.
 */
static void
append_query(
	GString     *out,
	const gchar *query
){
	const gchar *last_at;
	const gchar *p;

	/* looked for once, and not for each parameter */
	last_at = strrchr(query, '@');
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
		} else if (name_len < len &&
		           has_url_scheme(value + strlen("="))) {
			g_string_append_len(out, p, (gssize)name_len);
			/* its password can have an '&' that was not encoded */
			if (last_at != NULL && last_at >= p) {
				g_string_append(out, "=***");
				len = (gsize)(last_at - p) +
					strcspn(last_at, "&;");
			} else {
				g_autofree gchar *shown = NULL;

				g_string_append_c(out, '=');
				shown = gctl_url_for_message(
					value + strlen("="));
				g_string_append_uri_escaped(
					out, shown, SHOWN_CHARS, TRUE);
			}
		} else if (name_len < len) {
			g_autofree gchar *shown = NULL;

			/* USER:PASSWORD@HOST/PATH has no scheme */
			shown = gctl_arg_for_message(value + strlen("="));
			if (g_strcmp0(shown, value + strlen("=")) == 0) {
				g_string_append_len(out, p, (gssize)len);
			} else {
				g_string_append_len(out, p, (gssize)name_len);
				g_string_append_c(out, '=');
				g_string_append_uri_escaped(
					out, shown, SHOWN_CHARS, TRUE);
			}
		} else {
			g_string_append_len(out, p, (gssize)len);
		}
		p += len;
	}
}

/*
 * find_path_user_info:
 * @decoded: the decoded path and query of a request
 *
 * An argument that is a URL without "//", such as
 * http:/USER:PASSWORD@HOST/PATH or the same without a scheme, is a part of
 * the path as well.  A user name with a password has a ':' before the
 * '@'.
 *
 * Returns: (nullable): the '@' that ends the user info, or %NULL
 */
static const gchar *
find_path_user_info(const gchar *decoded)
{
	const gchar *colon;
	const gchar *start;
	const gchar *at;
	gsize path_len;

	path_len = strcspn(decoded, "?#");
	colon = (const gchar *)memchr(decoded, ':', path_len);
	if (colon == NULL)
		return NULL;

	/* the part of the path that the ':' is in */
	for (start = colon; start > decoded && start[-1] != '/'; )
		start--;
	/* the password of a URL may have a '?' or '#' */
	at = has_http_scheme(start) ? strrchr(decoded, '@')
		: g_strrstr_len(decoded, (gssize)path_len, "@");

	/* "BRANCH@{1}" is a revision */
	return (at != NULL && at > colon && at[1] != '{') ? at : NULL;
}

/*
 * has_http_value:
 * @decoded: the decoded path and query of a request
 *
 * Returns: %TRUE if a parameter in @decoded is a web address
 */
static gboolean
has_http_value(const gchar *decoded)
{
	const gchar *p;

	for (p = strchr(decoded, '='); p != NULL; p = strchr(p, '=')) {
		if (has_http_scheme(++p))
			return TRUE;
	}
	return FALSE;
}

/*
 * append_path:
 * @out: the text so far
 * @path: a path, still encoded
 * @len: its length
 *
 * Appends @path to @out.  A part of it that is an address by the rules of
 * gctl_arg_for_message() is printed as that does.
 *
 * An '@' that starts a part, as in contents/@types/node, ends no user info.
 * It is printed as "%40", which is the same address: the filter of stderr
 * (gctl_text_for_message()) cannot tell it from the '@' of a password with
 * a '/' in it, and would take all before it for that.
 */
static void
append_path(
	GString     *out,
	const gchar *path,
	gsize        len
){
	const gchar *end;
	const gchar *p;

	end = path + len;
	for (p = path; p < end; ) {
		g_autofree gchar *part = NULL;
		g_autofree gchar *shown = NULL;
		gsize part_len;

		if (*p == '/') {
			g_string_append_c(out, *p++);
			continue;
		}
		part_len = MIN(strcspn(p, "/"), (gsize)(end - p));
		part = decode_part(p, part_len);
		shown = gctl_arg_for_message(part);
		if (g_strcmp0(shown, part) == 0 && *p == '@')
			g_string_append_printf(out, "%%40%.*s",
				(int)(part_len - 1), p + 1);
		else if (g_strcmp0(shown, part) == 0)
			g_string_append_len(out, p, (gssize)part_len);
		else
			g_string_append_uri_escaped(
				out, shown, SHOWN_CHARS, TRUE);
		p += part_len;
	}
}

/*
 * find_colon:
 * @text: a part of a URL, still encoded
 * @len: its length
 *
 * One before a '/' is that of a scheme, and does not count.
 *
 * Returns: (nullable): the first ':' in @text, encoded or not
 */
static const gchar *
find_colon(
	const gchar *text,
	gsize        len
){
	gsize i;

	for (i = 0; i < len; i++) {
		if (text[i] == ':' && (i + 1 == len || text[i + 1] != '/'))
			return text + i;
		if (i + 2 < len && g_ascii_strncasecmp(text + i, "%3a", 3) == 0)
			return text + i;
	}
	return NULL;
}

gchar *
gctl_request_url_for_message(const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *decoded = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *sent = NULL;
	const gchar *rest;
	const gchar *at;
	const gchar *inner;
	const gchar *fragment;
	const gchar *start;
	const gchar *ends;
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

	at = find_path_user_info(decoded);
	if (at != NULL) {
		g_autofree gchar *shown = NULL;

		/* up to the part of the path that has the first ':' */
		start = strchr(decoded, ':');
		while (start > decoded && start[-1] != '/')
			start--;
		target = g_strndup(decoded, (gsize)(start - decoded));
		/* from @start: a '?' before the '@' must be seen */
		shown = gctl_url_for_message(start);
		g_string_append_uri_escaped(out, target, SHOWN_CHARS, TRUE);
		g_string_append_uri_escaped(out, shown, SHOWN_CHARS, TRUE);
		return g_string_free(out, FALSE);
	}

	/*
	 * The '#' may be a part of a password: the '@' of the user info is
	 * behind it then, and a ':' before it (VENTURE #987).  Only the text
	 * before the part with that ':' is certain to be none of it.
	 */
	fragment = strchr(rest, '#');
	if (fragment != NULL) {
		g_autofree gchar *hidden = NULL;

		hidden = decode_part(fragment, strlen(fragment));
		at = strchr(hidden, '@');
		start = find_colon(rest, (gsize)(fragment - rest));
		if (at != NULL && start != NULL) {
			/* a query value goes as a whole: it may be a URL */
			ends = memchr(rest, '?', (gsize)(start - rest)) != NULL
				? "?&;=" : "/";
			while (start > rest && strchr(ends, start[-1]) == NULL)
				start--;
			target = g_strndup(rest, (gsize)(start - rest));
			append_path(out, target, strcspn(target, "?"));
			append_query(out, target + strcspn(target, "?"));
			g_string_append(out, "***");
			return g_string_free(out, FALSE);
		}
	}

	/* the fragment is never sent */
	target = g_strndup(rest, strcspn(rest, "#"));
	sent = decode_part(target, strlen(target));
	if ((strstr(sent, "://") != NULL || has_http_value(sent)) &&
	    strrchr(rest, '@') > rest + strlen(target)) {
		/* that '#' is a part of the password of a URL before it */
		g_free(target);
		target = g_strdup(rest);
	}
	append_path(out, target, strcspn(target, "?"));
	append_query(out, target + strcspn(target, "?"));
	return g_string_free(out, FALSE);
}
