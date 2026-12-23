/*
 * test-executor.c - Tests for GctlExecutor
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#define GCTL_COMPILATION
#include <gitctl.h>
#include <string.h>

/* test_executor_new: create executor, verify type */
static void
test_executor_new(void)
{
	g_autoptr(GctlExecutor) exec = NULL;

	exec = gctl_executor_new();
	g_assert_nonnull(exec);
	g_assert_true(GCTL_IS_EXECUTOR(exec));
}

/* test_executor_dry_run_default: verify defaults to FALSE */
static void
test_executor_dry_run_default(void)
{
	g_autoptr(GctlExecutor) exec = NULL;

	exec = gctl_executor_new();
	g_assert_false(gctl_executor_get_dry_run(exec));
}

/* test_executor_set_dry_run: set to TRUE, verify */
static void
test_executor_set_dry_run(void)
{
	g_autoptr(GctlExecutor) exec = NULL;

	exec = gctl_executor_new();

	gctl_executor_set_dry_run(exec, TRUE);
	g_assert_true(gctl_executor_get_dry_run(exec));

	gctl_executor_set_dry_run(exec, FALSE);
	g_assert_false(gctl_executor_get_dry_run(exec));
}

/* test_executor_timeout_default: verify defaults to 30 */
static void
test_executor_timeout_default(void)
{
	g_autoptr(GctlExecutor) exec = NULL;

	exec = gctl_executor_new();
	g_assert_cmpint(gctl_executor_get_timeout(exec), ==, 30);
}

/* test_executor_run_simple_echo: run `echo hello`, verify stdout contains "hello" */
static void
test_executor_run_simple_echo(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "echo", "hello", NULL };
	const gchar *stdout_text;

	exec = gctl_executor_new();
	result = gctl_executor_run(exec, argv, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(gctl_command_result_get_exit_code(result), ==, 0);

	stdout_text = gctl_command_result_get_stdout(result);
	g_assert_nonnull(stdout_text);

	/* echo outputs "hello\n" -- verify it contains "hello" */
	g_assert_true(g_str_has_prefix(stdout_text, "hello"));
}

/* test_executor_run_exit_code: run `false`, verify exit_code is non-zero */
static void
test_executor_run_exit_code(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "false", NULL };

	exec = gctl_executor_new();
	result = gctl_executor_run(exec, argv, &error);

	/*
	 * gctl_executor_run returns a result even on non-zero exit,
	 * so we should have a result with a non-zero exit code.
	 */
	g_assert_nonnull(result);
	g_assert_cmpint(gctl_command_result_get_exit_code(result), !=, 0);
}

/*
 * test_executor_dry_run_mode: set dry-run, run a command, verify result
 * has exit_code 0 and no actual execution.
 */
static void
test_executor_dry_run_mode(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;

	/*
	 * Use a command that would fail if actually executed; in dry-run
	 * mode it should not be spawned.
	 */
	const gchar *argv[] = { "false", NULL };

	exec = gctl_executor_new();
	gctl_executor_set_dry_run(exec, TRUE);

	result = gctl_executor_run(exec, argv, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);

	/* Dry-run always returns exit_code 0 */
	g_assert_cmpint(gctl_command_result_get_exit_code(result), ==, 0);
}

/* test_executor_verbose_default: verify defaults to FALSE */
static void
test_executor_verbose_default(void)
{
	g_autoptr(GctlExecutor) exec = NULL;

	exec = gctl_executor_new();
	g_assert_false(gctl_executor_get_verbose(exec));
}

/* test_executor_set_verbose: set to TRUE, verify */
static void
test_executor_set_verbose(void)
{
	g_autoptr(GctlExecutor) exec = NULL;

	exec = gctl_executor_new();

	gctl_executor_set_verbose(exec, TRUE);
	g_assert_true(gctl_executor_get_verbose(exec));

	gctl_executor_set_verbose(exec, FALSE);
	g_assert_false(gctl_executor_get_verbose(exec));
}

/*
 * test_executor_run_captures_stderr: run a command that writes to
 * stderr, verify captured
 */
static void
test_executor_run_captures_stderr(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "sh", "-c", "echo errmsg >&2", NULL };
	const gchar *stderr_text;

	exec = gctl_executor_new();
	result = gctl_executor_run(exec, argv, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);

	stderr_text = gctl_command_result_get_stderr(result);
	g_assert_nonnull(stderr_text);
	g_assert_true(g_str_has_prefix(stderr_text, "errmsg"));
}

/*
 * test_executor_run_hides_user_info: git repeats its arguments and names
 * URLs of its own; stderr is there to be printed, and stdout is not.
 */
static void
test_executor_run_hides_user_info(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = {
		"sh", "-c", "echo \"$1\"; echo \"bad $1 at $2/x?t=pw2\" >&2",
		"sh", "bob:pw1@a.test/o", "https://bob:pw3@b.test", NULL
	};

	exec = gctl_executor_new();
	result = gctl_executor_run(exec, argv, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(gctl_command_result_get_stderr(result), ==,
		"bad a.test/o at https://b.test/x\n");
	g_assert_cmpstr(gctl_command_result_get_stdout(result), ==,
		"bob:pw1@a.test/o\n");
}

/*
 * test_executor_run_nonexistent_command: run a command that doesn't
 * exist, verify error
 */
static void
test_executor_run_nonexistent_command(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = {
		"__gitctl_nonexistent_command_12345__", NULL
	};

	exec = gctl_executor_new();
	result = gctl_executor_run(exec, argv, &error);

	/*
	 * When the binary does not exist, g_subprocess_newv fails
	 * and gctl_executor_run returns NULL with an error set.
	 */
	g_assert_null(result);
	g_assert_nonnull(error);
}

/*
 * test_executor_dry_run_preserves_argv: in dry-run, verify the
 * result argv matches what was passed in
 */
static void
test_executor_dry_run_preserves_argv(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "gh", "pr", "list", "--json", NULL };
	const gchar * const *result_argv;

	exec = gctl_executor_new();
	gctl_executor_set_dry_run(exec, TRUE);

	result = gctl_executor_run(exec, argv, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);

	result_argv = gctl_command_result_get_argv(result);
	g_assert_nonnull(result_argv);
	g_assert_cmpstr(result_argv[0], ==, "gh");
	g_assert_cmpstr(result_argv[1], ==, "pr");
	g_assert_cmpstr(result_argv[2], ==, "list");
	g_assert_cmpstr(result_argv[3], ==, "--json");
	g_assert_null(result_argv[4]);
}

/* test_executor_set_timeout: set custom timeout, verify */
static void
test_executor_set_timeout(void)
{
	g_autoptr(GctlExecutor) exec = NULL;

	exec = gctl_executor_new();

	gctl_executor_set_timeout(exec, 60);
	g_assert_cmpint(gctl_executor_get_timeout(exec), ==, 60);

	gctl_executor_set_timeout(exec, 0);
	g_assert_cmpint(gctl_executor_get_timeout(exec), ==, 0);

	gctl_executor_set_timeout(exec, 30);
	g_assert_cmpint(gctl_executor_get_timeout(exec), ==, 30);
}

/*
 * test_executor_run_timeout: a sleep longer than the timeout must
 * fail with GCTL_ERROR_EXECUTOR_TIMEOUT rather than blocking.
 */
static void
test_executor_run_timeout(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "sleep", "5", NULL };

	{
		g_autofree gchar *sleep_path = NULL;

		sleep_path = g_find_program_in_path("sleep");
		if (sleep_path == NULL) {
			g_test_skip("sleep not in PATH");
			return;
		}
	}

	exec = gctl_executor_new();
	gctl_executor_set_timeout(exec, 1);
	result = gctl_executor_run(exec, argv, &error);

	g_assert_null(result);
	g_assert_nonnull(error);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_EXECUTOR_TIMEOUT);
}

/*
 * test_executor_run_timeout_grandchild: a grandchild that keeps the
 * output pipes open after the child is killed must not block the run:
 * communicate() is cancelled after the kill grace period.  Slow (about
 * three seconds), so it runs only with -m slow.
 */
static void
test_executor_run_timeout_grandchild(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	gint64 start;
	const gchar *argv[] = { "sh", "-c", "sleep 30 & sleep 30", NULL };

	if (!g_test_slow()) {
		g_test_skip("slow; run with -m slow");
		return;
	}

	exec = gctl_executor_new();
	gctl_executor_set_timeout(exec, 1);
	start = g_get_monotonic_time();
	result = gctl_executor_run(exec, argv, &error);

	g_assert_null(result);
	g_assert_error(error, GCTL_ERROR, GCTL_ERROR_EXECUTOR_TIMEOUT);
	/* one second of timeout plus two of grace, with room to spare */
	g_assert_cmpint(g_get_monotonic_time() - start, <,
		10 * G_USEC_PER_SEC);
}

/*
 * test_executor_run_timeout_disabled: timeout 0 must not kill a
 * short-lived process.
 */
static void
test_executor_run_timeout_disabled(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "true", NULL };

	exec = gctl_executor_new();
	gctl_executor_set_timeout(exec, 0);
	result = gctl_executor_run(exec, argv, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(gctl_command_result_get_exit_code(result), ==, 0);
}

/*
 * test_executor_run_invalid_utf8: non-UTF-8 stdout must not fail
 * communicate(); invalid bytes are replaced.
 */
static void
test_executor_run_invalid_utf8(void)
{
	g_autoptr(GctlExecutor) exec = NULL;
	g_autoptr(GctlCommandResult) result = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *argv[] = { "printf", "\xffhello", NULL };
	const gchar *stdout_text;

	{
		g_autofree gchar *printf_path = NULL;

		printf_path = g_find_program_in_path("printf");
		if (printf_path == NULL) {
			g_test_skip("printf not in PATH");
			return;
		}
	}

	exec = gctl_executor_new();
	result = gctl_executor_run(exec, argv, &error);

	g_assert_no_error(error);
	g_assert_nonnull(result);
	g_assert_cmpint(gctl_command_result_get_exit_code(result), ==, 0);

	stdout_text = gctl_command_result_get_stdout(result);
	g_assert_nonnull(stdout_text);
	g_assert_true(strstr(stdout_text, "hello") != NULL);
}

int
main(
	int     argc,
	char  **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/executor/new", test_executor_new);
	g_test_add_func("/executor/dry-run-default", test_executor_dry_run_default);
	g_test_add_func("/executor/set-dry-run", test_executor_set_dry_run);
	g_test_add_func("/executor/timeout-default", test_executor_timeout_default);
	g_test_add_func("/executor/run-simple-echo", test_executor_run_simple_echo);
	g_test_add_func("/executor/run-exit-code", test_executor_run_exit_code);
	g_test_add_func("/executor/dry-run-mode", test_executor_dry_run_mode);
	g_test_add_func("/executor/verbose-default", test_executor_verbose_default);
	g_test_add_func("/executor/set-verbose", test_executor_set_verbose);
	g_test_add_func("/executor/run-captures-stderr", test_executor_run_captures_stderr);
	g_test_add_func("/executor/run-hides-user-info",
		test_executor_run_hides_user_info);
	g_test_add_func("/executor/run-nonexistent-command", test_executor_run_nonexistent_command);
	g_test_add_func("/executor/dry-run-preserves-argv", test_executor_dry_run_preserves_argv);
	g_test_add_func("/executor/set-timeout", test_executor_set_timeout);
	g_test_add_func("/executor/run-timeout", test_executor_run_timeout);
	g_test_add_func("/executor/run-timeout-disabled", test_executor_run_timeout_disabled);
	g_test_add_func("/executor/run-timeout-grandchild",
		test_executor_run_timeout_grandchild);
	g_test_add_func("/executor/run-invalid-utf8", test_executor_run_invalid_utf8);

	return g_test_run();
}
