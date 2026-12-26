/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-redact-private.h - What gitctl prints of a URL
 *
 * A URL can hold a password in its user info, and a token in its query
 * or fragment.  Everything gitctl prints that has a URL in it, or an
 * argument that can be one, goes through one of these functions.  None
 * of them is for a text that is sent or stored.
 *
 * This header is NOT part of the public API.
 */

#ifndef GCTL_REDACT_PRIVATE_H
#define GCTL_REDACT_PRIVATE_H

#include <glib.h>

/*
 * gctl_url_for_message:
 * @url: a URL, or the scp form of one
 *
 * Whatever is before the last '@' is left out, and so is a query or
 * fragment.  A URL that does not parse is treated the same, so the '@'
 * is not looked for in the host part only.  With a '?' or '#' before the
 * last '@' nothing but the scheme is printed, and "***": the '@' can be
 * that of a password with such a character, or a part of a query.
 *
 * Returns: (transfer full): the URL to print
 */
gchar *
gctl_url_for_message(const gchar *url);

/*
 * gctl_arg_for_message:
 * @arg: (nullable): a word from the command line, the environment or the
 *     config
 *
 * For a word that need not be a URL.  One with "://" in it is printed as
 * gctl_url_for_message() does, also behind "--option=".  So is one
 * without a scheme that still has the form of a URL with user info
 * (TOKEN@HOST/PATH, USER:PASSWORD@HOST) or with a query (HOST/PATH?a=b),
 * and one with a single slash behind the scheme (http:/USER@HOST).
 * Any other is printed as it is: "@scope/name", "v1@{2}" and
 * "me@example.test" are no URLs, and the "git" of git@HOST:PATH is no
 * secret.
 *
 * Returns: (transfer full) (nullable): the word to print
 */
gchar *
gctl_arg_for_message(const gchar *arg);

/*
 * gctl_repo_for_message:
 * @owner: the owner of a repository
 * @repo: its name
 *
 * For a repository whose owner or name is from the command line or a
 * remote, where it can be any word, also a URL.
 *
 * Returns: (transfer full): OWNER/REPO, as gctl_arg_for_message() prints
 *     it
 */
gchar *
gctl_repo_for_message(
	const gchar *owner,
	const gchar *repo
);

/*
 * gctl_text_for_message:
 * @text: (nullable): a text of another program, such as an error of git
 *     or a forge
 * @hide_query: whether to leave out query and fragment as well
 *
 * Leaves the user info out of every URL in @text, also of an http or
 * https URL with one slash only.  A URL ends at whitespace, or at a '"'
 * that closes a string; any other '"' can be a part of a password.  With
 * a '?' or '#' before the last '@' of a URL, the rest of its word is "***",
 * also if @hide_query is %FALSE.  The time is linear in the length of
 * @text, whatever is in it.
 *
 * Returns: (transfer full) (nullable): the text to print
 */
gchar *
gctl_text_for_message(
	const gchar *text,
	gboolean     hide_query
);

/*
 * gctl_text_hide_arg:
 * @text: a message
 * @arg: a word that may be in @text
 *
 * Replaces @arg in @text by gctl_arg_for_message() of it.  Unlike
 * gctl_text_for_message() it knows where the word ends.
 *
 * Returns: (transfer full): the message to print
 */
gchar *
gctl_text_hide_arg(
	const gchar *text,
	const gchar *arg
);

/*
 * gctl_option_error_for_message:
 * @message: the message of a failed g_option_context_parse()
 * @argv: (array zero-terminated=1): what was parsed
 *
 * GOption repeats the argument, or the value in it, that it did not
 * take.
 *
 * Returns: (transfer full): the message to print
 */
gchar *
gctl_option_error_for_message(
	const gchar  *message,
	gchar       **argv
);

/*
 * gctl_request_url_for_message:
 * @url: the URL of an API request
 *
 * The query of a request says what was asked for and is kept.  The user
 * info and the fragment are left out, and the value of a parameter that
 * is a secret by its name (gctl_name_is_secret()) is "***".  If an
 * argument became a part of the request and is itself a URL with user
 * info, that is left out too, with or without "://" in it.  An '@' that
 * starts a component of the path is printed as "%40".
 *
 * Returns: (transfer full): the URL to print
 */
gchar *
gctl_request_url_for_message(const gchar *url);

/*
 * gctl_words_for_message:
 * @command: a command line whose words are separated by spaces
 *
 * Each word is printed as gctl_arg_for_message() has it.  The value of an
 * option that is a secret by its name (gctl_name_is_secret()) is "***",
 * whether it follows a '=' or is the next word.
 *
 * Returns: (transfer full): the command line to print
 */
gchar *
gctl_words_for_message(const gchar *command);

/*
 * gctl_name_is_secret:
 * @name: the name of a JSON member or query parameter
 *
 * Whether @name is that of a credential whose value must not be printed:
 * any name with "secret", "token", "password" or the like in it, such as
 * remote_password, however its words are joined (api_key, api-key, apiKey).
 * "auth" and "pass" count as whole words only: "author" is none.  A name like token_expires_at matches too; a log that
 * hides too much is the better mistake.
 *
 * Returns: %TRUE if it is
 */
gboolean
gctl_name_is_secret(const gchar *name);

#endif /* GCTL_REDACT_PRIVATE_H */
