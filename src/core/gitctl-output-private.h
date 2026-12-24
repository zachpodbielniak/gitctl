/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * gitctl-output-private.h - The way of the output to stdout
 *
 * main() sends everything that g_print() is given through
 * gctl_output_write(), and calls gctl_output_finish() last.  So there is
 * one place that knows whether the output was written, and one that runs
 * the pager.
 *
 * This header is NOT part of the public API.
 */

#ifndef GCTL_OUTPUT_PRIVATE_H
#define GCTL_OUTPUT_PRIVATE_H

#include <glib.h>

/*
 * gctl_output_use_pager:
 *
 * From now on the output is kept, and gctl_output_finish() gives it to
 * $PAGER (default "less -FRSX").  Does nothing if stdout is no terminal.
 */
void
gctl_output_use_pager(void);

/*
 * gctl_output_write:
 * @data: (array length=length) (element-type guint8): bytes to write
 * @length: the number of bytes in @data
 *
 * Writes @data to stdout as it is, or keeps it for the pager.  An error
 * is noted for gctl_output_finish(); after one nothing more is written.
 */
void
gctl_output_write(
	const gchar *data,
	gsize        length
);

/*
 * gctl_output_set_data:
 * @data: whether what g_print() is given from now on is JSON, YAML or CSV
 *
 * Those are UTF-8 in every locale, for the program that reads them.  Other
 * text is converted to the character set of the console, which can lose
 * characters.
 */
void
gctl_output_set_data(gboolean data);

/*
 * gctl_output_is_data:
 *
 * Returns: what gctl_output_set_data() was given last, or %FALSE
 */
gboolean
gctl_output_is_data(void);

/*
 * gctl_output_write_answer:
 * @bytes: (nullable): what a forge sent
 * @text: (nullable): the same as valid UTF-8, for when @bytes is %NULL
 *
 * Writes a log, a diff or a raw answer.  A file or a pipe gets every byte
 * as it came.  On a terminal, control characters are written out as in
 * gctl_text_for_terminal(), except for colors.
 */
void
gctl_output_write_answer(
	GBytes      *bytes,
	const gchar *text
);

/*
 * gctl_output_finish:
 * @status: the exit status of the command
 *
 * Shows what was kept for the pager and waits until the user leaves it.
 * If the pager cannot be started, the output goes to stdout.  Then closes
 * stdout.  Output that could not be written is an error on stderr; a
 * reader that has gone away (`gitctl ... | head`) is not.  Further calls
 * do nothing.
 *
 * Returns: @status, or 1 if that is 0 and the output was not written
 */
gint
gctl_output_finish(gint status);

/*
 * gctl_text_for_terminal:
 * @text: (nullable): a text of a forge or of git
 * @multiline: whether newlines and tabs stay as they are.  Otherwise each
 *     line break or tab becomes one space
 *
 * Makes a text safe to print between others on a terminal.  Control
 * characters (C0, DEL, C1), bytes that are not UTF-8 and the characters
 * that change the direction of what follows are written out, as \x1b or
 * \u202e.
 *
 * Returns: (transfer full): the text to print, "" for %NULL
 */
gchar *
gctl_text_for_terminal(
	const gchar *text,
	gboolean     multiline
);

/*
 * gctl_yaml_scalar:
 * @value: (nullable): a string
 *
 * Returns: (transfer full): @value as a YAML scalar on one line that
 *     every reader takes for this string
 */
gchar *
gctl_yaml_scalar(const gchar *value);

/*
 * gctl_csv_quote:
 * @value: (nullable): a string
 *
 * Returns: (transfer full): @value as one CSV field
 */
gchar *
gctl_csv_quote(const gchar *value);

#endif /* GCTL_OUTPUT_PRIVATE_H */
