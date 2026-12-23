/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-executor.c - Subprocess execution with dry-run and timeout support */

#define GCTL_COMPILATION
#include "gitctl.h"
#include "core/gitctl-redact-private.h"

#include <gio/gio.h>
#include <signal.h>

/* ── Private structure ─────────────────────────────────────────────── */

struct _GctlExecutor
{
	GObject   parent_instance;

	gboolean  dry_run;
	gint      timeout_seconds;
	gboolean  verbose;
};

G_DEFINE_FINAL_TYPE(GctlExecutor, gctl_executor, G_TYPE_OBJECT)

/* ── GObject property IDs ──────────────────────────────────────────── */

enum
{
	PROP_0,
	PROP_DRY_RUN,
	PROP_TIMEOUT,
	PROP_VERBOSE,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

/* ── Helpers ───────────────────────────────────────────────────────── */

/**
 * format_argv:
 * @argv: (array zero-terminated=1): the argument vector
 *
 * Joins @argv into a single space-separated string with shell-style
 * quoting applied to each element so the result is safe to display.
 * An element that is a URL is shown without user info and query.
 *
 * Returns: (transfer full): the formatted command string
 */
static gchar *
format_argv(const gchar * const *argv)
{
	GString *buf;
	gint     i;

	buf = g_string_new(NULL);

	for (i = 0; argv[i] != NULL; i++) {
		g_autofree gchar *shown = NULL;
		g_autofree gchar *quoted = NULL;

		if (i > 0)
			g_string_append_c(buf, ' ');

		shown = gctl_arg_for_message(argv[i]);
		quoted = g_shell_quote(shown);
		g_string_append(buf, quoted);
	}

	return g_string_free(buf, FALSE);
}

/**
 * TimeoutKill:
 * @cancellable: cancellable passed to g_subprocess_communicate()
 * @proc: the running subprocess
 * @deadline_us: monotonic deadline in microseconds
 * @done: set when communicate() has returned (stop the watcher)
 * @fired: %TRUE if the watcher cancelled the child
 *
 * g_subprocess_communicate() iterates a private GMainContext, so a
 * timeout source on the default context never fires.  A watcher
 * thread polls until the deadline or @done.
 */
/*
 * GCTL_EXECUTOR_KILL_GRACE_US:
 *
 * How long communicate() may take to see EOF after the child was
 * killed before it is cancelled.
 */
#define GCTL_EXECUTOR_KILL_GRACE_US (2 * G_USEC_PER_SEC)

typedef struct
{
	GCancellable *cancellable;
	GSubprocess  *proc;
	gint64        deadline_us;
	gint          done;
	gint          fired;
} TimeoutKill;

/**
 * timeout_watch_thread:
 * @user_data: a #TimeoutKill
 *
 * Polls until the deadline.  If communicate() has not finished,
 * force-exits the child; its pipes close and communicate() returns on
 * its own.  Only if it still has not returned after
 * GCTL_EXECUTOR_KILL_GRACE_US (a grandchild holding the pipes open)
 * is it cancelled.  Cancelling first made the synchronous
 * communicate() return with its pipe reads still pending, and their
 * buffers leaked.
 *
 * Returns: %NULL
 */
static gpointer
timeout_watch_thread(gpointer user_data)
{
	TimeoutKill *data = (TimeoutKill *)user_data;
	gint64 cancel_at;

	/* wait for the deadline */
	while (!g_atomic_int_get(&data->done)) {
		if (g_get_monotonic_time() >= data->deadline_us)
			break;
		g_usleep(20 * 1000);
	}
	if (g_atomic_int_get(&data->done))
		return NULL;

	/* deadline passed: kill the child */
	g_atomic_int_set(&data->fired, TRUE);
	if (data->proc != NULL)
		g_subprocess_force_exit(data->proc);

	/* give communicate() time to read EOF, then cancel it */
	cancel_at = g_get_monotonic_time() + GCTL_EXECUTOR_KILL_GRACE_US;
	while (!g_atomic_int_get(&data->done)) {
		if (g_get_monotonic_time() >= cancel_at) {
			g_cancellable_cancel(data->cancellable);
			break;
		}
		g_usleep(20 * 1000);
	}

	return NULL;
}

/**
 * bytes_to_text:
 * @bytes: (nullable): captured subprocess output
 *
 * Converts @bytes to a NUL-terminated string, replacing any invalid
 * UTF-8 so callers never see a communicate() failure for binary noise
 * in CLI output.
 *
 * Returns: (transfer full): text, never %NULL
 */
static gchar *
bytes_to_text(GBytes *bytes)
{
	gconstpointer data;
	gsize len;

	if (bytes == NULL)
		return g_strdup("");

	data = g_bytes_get_data(bytes, &len);
	if (data == NULL || len == 0)
		return g_strdup("");

	return g_utf8_make_valid((const gchar *)data, (gssize)len);
}

/*
 * error_text:
 * @bytes: (nullable): what the subprocess wrote to stderr
 * @argv: (array zero-terminated=1): its arguments
 *
 * Returns: (transfer full): valid UTF-8 without the user info, query and
 *     fragment of a URL, since it is there to be printed
 */
static gchar *
error_text(
	GBytes               *bytes,
	const gchar * const  *argv
){
	g_autofree gchar *text = NULL;
	gint i;

	text = bytes_to_text(bytes);
	for (i = 0; argv[i] != NULL; i++) {
		gchar *next;

		next = gctl_text_hide_arg(text, argv[i]);
		g_free(text);
		text = next;
	}
	return gctl_text_for_message(text, TRUE);
}

/* ── GObject vfuncs ────────────────────────────────────────────────── */

static void
gctl_executor_get_property(
	GObject     *object,
	guint        prop_id,
	GValue      *value,
	GParamSpec  *pspec
){
	GctlExecutor *self = GCTL_EXECUTOR(object);

	switch (prop_id) {
	case PROP_DRY_RUN:
		g_value_set_boolean(value, self->dry_run);
		break;
	case PROP_TIMEOUT:
		g_value_set_int(value, self->timeout_seconds);
		break;
	case PROP_VERBOSE:
		g_value_set_boolean(value, self->verbose);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
gctl_executor_set_property(
	GObject       *object,
	guint          prop_id,
	const GValue  *value,
	GParamSpec    *pspec
){
	GctlExecutor *self = GCTL_EXECUTOR(object);

	switch (prop_id) {
	case PROP_DRY_RUN:
		self->dry_run = g_value_get_boolean(value);
		break;
	case PROP_TIMEOUT:
		self->timeout_seconds = g_value_get_int(value);
		break;
	case PROP_VERBOSE:
		self->verbose = g_value_get_boolean(value);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
gctl_executor_class_init(GctlExecutorClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = gctl_executor_get_property;
	object_class->set_property = gctl_executor_set_property;

	/**
	 * GctlExecutor:dry-run:
	 *
	 * Whether the executor operates in dry-run mode.  When %TRUE,
	 * commands are printed but never spawned.
	 */
	properties[PROP_DRY_RUN] =
		g_param_spec_boolean(
			"dry-run",
			"Dry run",
			"Print commands instead of executing them",
			FALSE,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS
		);

	/**
	 * GctlExecutor:timeout:
	 *
	 * Subprocess timeout in seconds.  A value of 0 means no timeout.
	 */
	properties[PROP_TIMEOUT] =
		g_param_spec_int(
			"timeout",
			"Timeout",
			"Subprocess timeout in seconds",
			0, G_MAXINT, 30,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS
		);

	/**
	 * GctlExecutor:verbose:
	 *
	 * Whether to print each command to stderr before execution.
	 */
	properties[PROP_VERBOSE] =
		g_param_spec_boolean(
			"verbose",
			"Verbose",
			"Print commands to stderr before execution",
			FALSE,
			G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS
		);

	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
gctl_executor_init(GctlExecutor *self)
{
	self->dry_run         = FALSE;
	self->timeout_seconds = 30;
	self->verbose         = FALSE;
}

/* ── Public API ────────────────────────────────────────────────────── */

/**
 * gctl_executor_new:
 *
 * Creates a new #GctlExecutor with default settings (dry_run=%FALSE,
 * timeout=30 seconds, verbose=%FALSE).
 *
 * Returns: (transfer full): a newly created #GctlExecutor
 */
GctlExecutor *
gctl_executor_new(void)
{
	return g_object_new(GCTL_TYPE_EXECUTOR, NULL);
}

/**
 * gctl_executor_run:
 * @self: a #GctlExecutor
 * @argv: (array zero-terminated=1): the argument vector for the subprocess
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Runs a subprocess described by @argv and captures its stdout and stderr.
 *
 * When dry_run is enabled the command is printed to stdout and a synthetic
 * #GctlCommandResult with exit_code=0 is returned without spawning a
 * process.
 *
 * On spawn failure @error is set to %GCTL_ERROR_EXECUTOR_SPAWN and
 * %NULL is returned.  If the process exceeds the configured timeout,
 * it is killed and @error is set to %GCTL_ERROR_EXECUTOR_TIMEOUT.
 * On non-zero exit the result is still returned so the caller can
 * inspect it.
 *
 * Captured stdout and stderr are coerced to valid UTF-8.  A URL in the
 * printed command or in stderr is without its user info, query and
 * fragment.
 *
 * Returns: (transfer full) (nullable): a #GctlCommandResult, or %NULL on
 *     spawn or timeout failure
 */
GctlCommandResult *
gctl_executor_run(
	GctlExecutor         *self,
	const gchar * const  *argv,
	GError              **error
){
	g_autofree gchar *cmd_str = NULL;
	g_autoptr(GSubprocess) proc = NULL;
	g_autoptr(GCancellable) cancellable = NULL;
	g_autoptr(GBytes) out_bytes = NULL;
	g_autoptr(GBytes) err_bytes = NULL;
	g_autofree gchar *out_text = NULL;
	g_autofree gchar *err_text = NULL;
	GSubprocessFlags flags;
	GTimer *timer = NULL;
	TimeoutKill kill_data;
	GThread *timeout_thread;
	gdouble elapsed;
	gint exit_code;

	g_return_val_if_fail(GCTL_IS_EXECUTOR(self), NULL);
	g_return_val_if_fail(argv != NULL && argv[0] != NULL, NULL);

	cmd_str = format_argv(argv);

	/* Dry-run mode: print the command and return a synthetic result */
	if (self->dry_run) {
		g_print("[dry-run] %s\n", cmd_str);
		return gctl_command_result_new(0, "", "", argv, 0.0);
	}

	/* Verbose mode: echo the command to stderr */
	if (self->verbose)
		g_printerr("[exec] %s\n", cmd_str);

	/* Spawn the subprocess with stdout and stderr pipes */
	flags = G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE;

	proc = g_subprocess_newv(argv, flags, error);
	if (proc == NULL) {
		/* Wrap the GError in our domain if not already set */
		if (error != NULL && *error != NULL) {
			g_autofree gchar *orig_msg = g_strdup((*error)->message);
			g_clear_error(error);
			g_set_error(
				error,
				GCTL_ERROR,
				GCTL_ERROR_EXECUTOR_SPAWN,
				"Failed to spawn '%s': %s",
				argv[0], orig_msg
			);
		}
		return NULL;
	}

	/*
	 * Enforce timeout_seconds.  0 means no timeout.  communicate()
	 * uses a private main context, so a GSource on the default
	 * context would never run — watch from a helper thread.
	 */
	timeout_thread = NULL;
	kill_data.cancellable = NULL;
	kill_data.proc = proc;
	kill_data.deadline_us = 0;
	kill_data.done = FALSE;
	kill_data.fired = FALSE;
	if (self->timeout_seconds > 0) {
		cancellable = g_cancellable_new();
		kill_data.cancellable = cancellable;
		kill_data.deadline_us = g_get_monotonic_time() +
			((gint64)self->timeout_seconds * G_USEC_PER_SEC);
		timeout_thread = g_thread_new(
			"gctl-exec-timeout",
			timeout_watch_thread,
			&kill_data);
	}

	/* Communicate: capture stdout and stderr as raw bytes */
	timer = g_timer_new();

	{
		gboolean communicated;

		communicated = g_subprocess_communicate(
			proc, NULL, cancellable,
			&out_bytes, &err_bytes, error);

		g_atomic_int_set(&kill_data.done, TRUE);
		if (timeout_thread != NULL)
			g_thread_join(timeout_thread);

		/*
		 * force_exit() can make communicate() succeed with EOF
		 * instead of G_IO_ERROR_CANCELLED.  Either way the
		 * watcher fired, so report TIMEOUT.
		 */
		if (g_atomic_int_get(&kill_data.fired)) {
			g_timer_destroy(timer);
			g_clear_error(error);
			g_set_error(
				error,
				GCTL_ERROR,
				GCTL_ERROR_EXECUTOR_TIMEOUT,
				"Command '%s' timed out after %d seconds",
				argv[0],
				self->timeout_seconds
			);
			return NULL;
		}

		if (!communicated) {
			g_timer_destroy(timer);
			return NULL;
		}
	}

	elapsed = g_timer_elapsed(timer, NULL);
	g_timer_destroy(timer);

	out_text = bytes_to_text(out_bytes);
	err_text = error_text(err_bytes, argv);

	/* Check for user interruption.
	 * g_interrupted is defined in main.c and exported via --export-dynamic.
	 * We use a weak reference so the library links cleanly on its own;
	 * the symbol is resolved at load time when linked into the gitctl
	 * executable. */
	{
		extern volatile sig_atomic_t g_interrupted __attribute__((weak));
		if (&g_interrupted != NULL && g_interrupted) {
			g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_GENERAL,
			                    "Interrupted");
			/* result may be partially valid -- return NULL to signal error */
			return NULL;
		}
	}

	if (g_subprocess_get_if_signaled(proc))
		exit_code = 128 + g_subprocess_get_term_sig(proc);
	else if (g_subprocess_get_if_exited(proc))
		exit_code = g_subprocess_get_exit_status(proc);
	else
		exit_code = -1;

	/*
	 * Build the result.  Even on non-zero exit we return the result
	 * so the caller can decide how to handle it.
	 */
	return gctl_command_result_new(
		exit_code,
		out_text != NULL ? out_text : "",
		err_text != NULL ? err_text : "",
		argv,
		elapsed
	);
}

/**
 * gctl_executor_run_simple:
 * @self: a #GctlExecutor
 * @argv: (array zero-terminated=1): the argument vector for the subprocess
 * @error: (nullable): return location for a #GError, or %NULL
 *
 * Convenience wrapper around gctl_executor_run() that returns only the
 * captured stdout text.  If the subprocess exits with a non-zero status,
 * @error is set to %GCTL_ERROR_EXECUTOR_FAILED containing the stderr
 * output and %NULL is returned.
 *
 * Returns: (transfer full) (nullable): the stdout output, or %NULL on error
 */
gchar *
gctl_executor_run_simple(
	GctlExecutor         *self,
	const gchar * const  *argv,
	GError              **error
){
	GctlCommandResult *result = NULL;
	gchar *stdout_copy = NULL;

	g_return_val_if_fail(GCTL_IS_EXECUTOR(self), NULL);
	g_return_val_if_fail(argv != NULL && argv[0] != NULL, NULL);

	result = gctl_executor_run(self, argv, error);
	if (result == NULL)
		return NULL;

	/*
	 * Access the result fields directly.  The struct definition lives
	 * in boxed/gitctl-command-result.h but we have it via the umbrella
	 * header.  We duplicate the stdout text so we can free the result.
	 */
	if (result->exit_code != 0) {
		g_autofree gchar *cmd_str = format_argv(argv);

		g_set_error(
			error,
			GCTL_ERROR,
			GCTL_ERROR_EXECUTOR_FAILED,
			"Command '%s' exited with status %d: %s",
			cmd_str,
			result->exit_code,
			result->stderr_text != NULL ? result->stderr_text : ""
		);

		gctl_command_result_free(result);
		return NULL;
	}

	stdout_copy = g_strdup(result->stdout_text);
	gctl_command_result_free(result);

	return stdout_copy;
}

/* ── Property accessors ────────────────────────────────────────────── */

/**
 * gctl_executor_set_dry_run:
 * @self: a #GctlExecutor
 * @dry_run: %TRUE to enable dry-run mode
 *
 * Sets whether the executor operates in dry-run mode.
 */
void
gctl_executor_set_dry_run(
	GctlExecutor  *self,
	gboolean       dry_run
){
	g_return_if_fail(GCTL_IS_EXECUTOR(self));

	if (self->dry_run != dry_run) {
		self->dry_run = dry_run;
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_DRY_RUN]);
	}
}

/**
 * gctl_executor_get_dry_run:
 * @self: a #GctlExecutor
 *
 * Returns whether dry-run mode is enabled.
 *
 * Returns: %TRUE if dry-run mode is active
 */
gboolean
gctl_executor_get_dry_run(GctlExecutor *self)
{
	g_return_val_if_fail(GCTL_IS_EXECUTOR(self), FALSE);

	return self->dry_run;
}

/**
 * gctl_executor_set_timeout:
 * @self: a #GctlExecutor
 * @seconds: timeout in seconds (must be >= 0)
 *
 * Sets the subprocess timeout in seconds.
 */
void
gctl_executor_set_timeout(
	GctlExecutor  *self,
	gint           seconds
){
	g_return_if_fail(GCTL_IS_EXECUTOR(self));
	g_return_if_fail(seconds >= 0);

	if (self->timeout_seconds != seconds) {
		self->timeout_seconds = seconds;
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TIMEOUT]);
	}
}

/**
 * gctl_executor_get_timeout:
 * @self: a #GctlExecutor
 *
 * Returns the current subprocess timeout in seconds.
 *
 * Returns: the timeout value
 */
gint
gctl_executor_get_timeout(GctlExecutor *self)
{
	g_return_val_if_fail(GCTL_IS_EXECUTOR(self), 30);

	return self->timeout_seconds;
}

/**
 * gctl_executor_set_verbose:
 * @self: a #GctlExecutor
 * @verbose: %TRUE to enable verbose output
 *
 * Sets whether the executor prints each command to stderr before
 * executing it.
 */
void
gctl_executor_set_verbose(
	GctlExecutor  *self,
	gboolean       verbose
){
	g_return_if_fail(GCTL_IS_EXECUTOR(self));

	if (self->verbose != verbose) {
		self->verbose = verbose;
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_VERBOSE]);
	}
}

/**
 * gctl_executor_get_verbose:
 * @self: a #GctlExecutor
 *
 * Returns whether verbose mode is enabled.
 *
 * Returns: %TRUE if verbose mode is active
 */
gboolean
gctl_executor_get_verbose(GctlExecutor *self)
{
	g_return_val_if_fail(GCTL_IS_EXECUTOR(self), FALSE);

	return self->verbose;
}
