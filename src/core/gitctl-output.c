/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-output.c - The way of the output to stdout, and the pager */

#define GCTL_COMPILATION

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <glib.h>

#include "core/gitctl-output-private.h"

/* What the shell exits with if it cannot run a command */
#define SHELL_CANNOT_EXECUTE (126)
#define SHELL_NOT_FOUND      (127)

/* The shell adds the signal that ended a command to this */
#define SHELL_SIGNAL_BASE    (128)

/* The output kept for the pager, or NULL without one */
static GString *paged_output = NULL;

/* errno of the first write that failed, or 0 */
static gint write_errno = 0;

static gboolean finished = FALSE;

/* Whether the output is JSON, YAML or CSV now */
static gboolean output_is_data = FALSE;

/* ── Writing ──────────────────────────────────────────────────────── */

void
gctl_output_use_pager(void)
{
	if (paged_output == NULL && isatty(STDOUT_FILENO))
		paged_output = g_string_new(NULL);
}

void
gctl_output_write(
	const gchar *data,
	gsize        length
){
	if (paged_output != NULL) {
		g_string_append_len(paged_output, data, (gssize)length);
		return;
	}
	if (write_errno != 0 || length == 0)
		return;

	errno = 0;
	if (fwrite(data, 1, length, stdout) != length || fflush(stdout) != 0)
		write_errno = errno != 0 ? errno : EIO;
}

void
gctl_output_set_data(gboolean data)
{
	output_is_data = data;
}

gboolean
gctl_output_is_data(void)
{
	return output_is_data;
}

/*
 * color_length:
 * @text: a text
 *
 * Returns: the length of the escape sequence for a color or a style that
 *     @text starts with, or 0
 */
static gsize
color_length(const gchar *text)
{
	gsize n;

	if (text[0] != '\x1b' || text[1] != '[')
		return 0;
	n = 2 + strspn(text + 2, "0123456789;");
	return text[n] == 'm' ? n + 1 : 0;
}

void
gctl_output_write_answer(
	GBytes      *bytes,
	const gchar *text
){
	g_autoptr(GString) out = NULL;
	g_autofree gchar *copy = NULL;
	const gchar *data;
	const gchar *p;
	gboolean colored;
	gsize length;

	data = text != NULL ? text : "";
	length = strlen(data);
	if (bytes != NULL)
		data = (const gchar *)g_bytes_get_data(bytes, &length);
	if (data == NULL || length == 0)
		return;
	if (!isatty(STDOUT_FILENO)) {
		gctl_output_write(data, length);
		return;
	}

	/* what is between two colors is made safe on its own */
	copy = (gchar *)g_malloc(length + 1);
	memcpy(copy, data, length);
	copy[length] = '\0';
	out = g_string_new(NULL);
	colored = FALSE;
	for (p = copy; p < copy + length; ) {
		g_autofree gchar *part = NULL;
		g_autofree gchar *shown = NULL;
		const gchar *end;
		gsize n;

		if (*p == '\0') {
			g_string_append(out, "\\x00");
			p++;
			continue;
		}
		n = color_length(p);
		if (n > 0) {
			g_string_append_len(out, p, (gssize)n);
			colored = TRUE;
			p += n;
			continue;
		}
		for (end = p + 1; *end != '\0' && color_length(end) == 0; end++)
			;
		part = g_strndup(p, (gsize)(end - p));
		shown = gctl_text_for_terminal(part, TRUE);
		g_string_append(out, shown);
		p = end;
	}
	if (colored)
		g_string_append(out, "\x1b[0m");
	gctl_output_write(out->str, out->len);
}

/* ── Pager ────────────────────────────────────────────────────────── */

/*
 * feed_pager:
 * @fd: the stdin of the pager; it is closed
 * @text: the output
 *
 * An error ends the loop and is no error of gitctl: the user has left
 * the pager before the end.
 */
static void
feed_pager(
	gint           fd,
	const GString *text
){
	gsize done;

	done = 0;
	while (done < text->len) {
		gssize n;

		n = write(fd, text->str + done, text->len - done);
		if (n > 0)
			done += (gsize)n;
		else if (n < 0 && errno != EINTR)
			break;
	}
	close(fd);
}

/*
 * user_left_pager:
 * @signum: the signal that ended the pager
 *
 * Returns: %TRUE for the signals of a user who has seen enough: a closed
 *     pipe in the pager's command, or a Ctrl-C
 */
static gboolean
user_left_pager(gint signum)
{
	return signum == SIGPIPE || signum == SIGINT;
}

/*
 * run_pager:
 * @text: the output
 *
 * Runs $PAGER through the shell, as it can have arguments, and waits for
 * its end.
 *
 * Returns: %FALSE if the pager could not be started
 */
static gboolean
run_pager(const GString *text)
{
	g_autoptr(GError) error = NULL;
	const gchar *pager;
	gchar *argv[4];
	GPid pid;
	gint fd;
	gint status;
	pid_t waited;
	void (*interrupt)(int);
	void (*quit)(int);

	pager = g_getenv("PAGER");
	/* the shell runs nothing for blanks, and the output would be lost */
	if (pager == NULL || pager[strspn(pager, " \t\r\n")] == '\0')
		pager = "less -FRSX";

	argv[0] = (gchar *)"/bin/sh";
	argv[1] = (gchar *)"-c";
	argv[2] = (gchar *)pager;
	argv[3] = NULL;

	if (!g_spawn_async_with_pipes(NULL, argv, NULL,
	        G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL,
	        &pid, &fd, NULL, NULL, &error))
	{
		g_printerr("warning: cannot start the pager: %s\n",
		           error->message);
		return FALSE;
	}

	/* Ctrl-C is for the pager, which has its own use for it */
	interrupt = signal(SIGINT, SIG_IGN);
	quit = signal(SIGQUIT, SIG_IGN);
	feed_pager(fd, text);
	do {
		waited = waitpid((pid_t)pid, &status, 0);
	} while (waited < 0 && errno == EINTR);
	g_spawn_close_pid(pid);
	signal(SIGINT, interrupt);
	signal(SIGQUIT, quit);

	if (waited > 0 && WIFEXITED(status) &&
	    (WEXITSTATUS(status) == SHELL_CANNOT_EXECUTE ||
	     WEXITSTATUS(status) == SHELL_NOT_FOUND))
	{
		g_printerr("warning: cannot start the pager '%s'\n", pager);
		return FALSE;
	}
	if (waited > 0 && WIFSIGNALED(status) &&
	    !user_left_pager(WTERMSIG(status)))
		g_printerr("warning: the pager '%s' was ended by signal %d, "
		           "so the output may not have been shown\n", pager,
		           WTERMSIG(status));
	if (waited > 0 && WIFEXITED(status) && WEXITSTATUS(status) != 0 &&
	    !user_left_pager(WEXITSTATUS(status) - SHELL_SIGNAL_BASE))
		g_printerr("warning: the pager '%s' failed with status %d, so "
		           "the output may not have been shown\n", pager,
		           WEXITSTATUS(status));

	return TRUE;
}

/* ── End ──────────────────────────────────────────────────────────── */

/*
 * reader_is_gone:
 *
 * For an error whose errno is not known any more.
 *
 * Returns: %TRUE if stdout is a pipe that nobody reads
 */
static gboolean
reader_is_gone(void)
{
	struct pollfd pfd;

	pfd.fd = STDOUT_FILENO;
	pfd.events = POLLOUT;
	pfd.revents = 0;
	return poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLERR) != 0;
}

gint
gctl_output_finish(gint status)
{
	if (finished)
		return status;
	finished = TRUE;

	if (paged_output != NULL) {
		GString *text;

		text = paged_output;
		paged_output = NULL;
		if (text->len > 0 && !run_pager(text))
			gctl_output_write(text->str, text->len);
		g_string_free(text, TRUE);
	}

	/* also what was written to stdout past gctl_output_write() */
	if (write_errno == 0 && ferror(stdout))
		write_errno = reader_is_gone() ? EPIPE : EIO;

	/*
	 * Some file systems tell only here that the disk is full.  EBADF is
	 * a stdout that was closed from the start and that nothing was
	 * written to.
	 */
	errno = 0;
	if (fclose(stdout) != 0 && write_errno == 0 && errno != EBADF)
		write_errno = errno != 0 ? errno : EIO;

	if (write_errno == 0 || write_errno == EPIPE)
		return status;

	g_printerr("error: cannot write the output: %s\n",
	           g_strerror(write_errno));
	return status != 0 ? status : 1;
}

/* ── Text for a terminal ──────────────────────────────────────────── */

/*
 * changes_direction:
 * @c: a character
 *
 * Returns: %TRUE for the embeddings, overrides and isolates of the
 *     bidirectional algorithm.  They reach past the text they are in.  The
 *     marks (U+200E, U+200F, U+061C) do not and are common in Arabic and
 *     Hebrew.
 */
static gboolean
changes_direction(gunichar c)
{
	return (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069);
}

gchar *
gctl_text_for_terminal(
	const gchar *text,
	gboolean     multiline
){
	GString *out;
	const gchar *p;

	if (text == NULL)
		return g_strdup("");

	out = g_string_sized_new(strlen(text));
	p = text;
	while (*p != '\0') {
		gunichar c;

		c = g_utf8_get_char_validated(p, -1);
		if (c == (gunichar)-1 || c == (gunichar)-2) {
			g_string_append_printf(out, "\\x%02x",
			                       (guint)(guchar)*p);
			p++;
			continue;
		}

		/* CR LF is one line break */
		if (c == '\r' && p[1] == '\n') {
			p++;
			c = '\n';
		}

		if (multiline && (c == '\n' || c == '\t'))
			g_string_append_c(out, (gchar)c);
		else if (!multiline && (c == '\n' || c == '\r' || c == '\t' ||
		         c == 0x85 || c == 0x2028 || c == 0x2029))
			g_string_append_c(out, ' ');
		else if (c < 0x20 || (c >= 0x7f && c < 0xa0))
			g_string_append_printf(out, "\\x%02x", (guint)c);
		else if (changes_direction(c) || c == 0x2028 || c == 0x2029)
			g_string_append_printf(out, "\\u%04x", (guint)c);
		else
			g_string_append_unichar(out, c);
		p = g_utf8_next_char(p);
	}

	return g_string_free(out, FALSE);
}
