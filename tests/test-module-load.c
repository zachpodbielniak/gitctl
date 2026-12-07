/*
 * test-module-load.c - Load every built forge module through gitctl
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Runs the real gitctl binary (which links libgitctl statically) with
 * LD_BIND_NOW=1, so each module's libgitctl symbols must resolve at
 * load time, and checks that every module in the build's module
 * directory loaded without an unresolved symbol.
 */

#define GCTL_COMPILATION
#include <gitctl.h>

#include <glib/gstdio.h>
#include <string.h>

static gchar *gitctl_path = NULL;

/*
 * run_gitctl_config_list: run `gitctl config list` with an empty
 * HOME and LD_BIND_NOW=1, store its wait status in @wait_status and
 * return its stdout and stderr together.
 */
static gchar *
run_gitctl_config_list(gint *wait_status)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *err = NULL;
	gchar **envp;
	gchar *argv[4];
	gboolean ok;

	home = g_dir_make_tmp("gitctl-test-module-load-XXXXXX", &error);
	g_assert_no_error(error);

	envp = g_get_environ();
	envp = g_environ_setenv(envp, "HOME", home, TRUE);
	envp = g_environ_setenv(envp, "XDG_CONFIG_HOME", home, TRUE);
	envp = g_environ_setenv(envp, "LD_BIND_NOW", "1", TRUE);
	envp = g_environ_setenv(envp, "G_MESSAGES_DEBUG", "Gctl", TRUE);
	envp = g_environ_unsetenv(envp, "GITCTL_CONFIG");

	argv[0] = gitctl_path;
	argv[1] = (gchar *)"config";
	argv[2] = (gchar *)"list";
	argv[3] = NULL;

	ok = g_spawn_sync(home, argv, envp, G_SPAWN_DEFAULT, NULL, NULL,
	                  &out, &err, wait_status, &error);
	g_strfreev(envp);
	g_rmdir(home);
	g_assert_no_error(error);
	g_assert_true(ok);

	return g_strconcat(out, err, NULL);
}

/*
 * test_module_load_all: every .so in the dev module directory, and
 * at least github, gitlab, forgejo and gitea, loads in gitctl.
 */
static void
test_module_load_all(void)
{
	static const gchar *required[] = {
		"github.so", "gitlab.so", "forgejo.so", "gitea.so", NULL
	};
	g_autoptr(GError) error = NULL;
	g_autofree gchar *log = NULL;
	const gchar *entry;
	GDir *dir;
	guint i;
	guint n_modules;
	gint wait_status;

	g_assert_true(g_file_test(gitctl_path, G_FILE_TEST_IS_EXECUTABLE));

	for (i = 0; required[i] != NULL; i++) {
		g_autofree gchar *path = NULL;

		path = g_build_filename(GCTL_DEV_MODULE_DIR, required[i], NULL);
		if (!g_file_test(path, G_FILE_TEST_EXISTS))
			g_error("module not built: %s", path);
	}

	log = run_gitctl_config_list(&wait_status);

	if (strstr(log, "failed to load module") != NULL ||
	    strstr(log, "undefined symbol") != NULL)
		g_error("gitctl could not load a module:\n%s", log);

	if (!g_spawn_check_wait_status(wait_status, &error))
		g_error("gitctl config list failed: %s\n%s", error->message, log);

	dir = g_dir_open(GCTL_DEV_MODULE_DIR, 0, &error);
	g_assert_no_error(error);

	n_modules = 0;
	while ((entry = g_dir_read_name(dir)) != NULL) {
		g_autofree gchar *loaded = NULL;

		if (!g_str_has_suffix(entry, ".so"))
			continue;
		n_modules++;

		loaded = g_strdup_printf("' from %s", entry);
		if (strstr(log, loaded) == NULL)
			g_error("module %s did not load:\n%s", entry, log);
	}
	g_dir_close(dir);

	g_assert_cmpuint(n_modules, >=, 4);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *dir = NULL;
	g_autofree gchar *cwd = NULL;
	int ret;

	g_test_init(&argc, &argv, NULL);

	cwd = g_get_current_dir();
	dir = g_path_get_dirname(argv[0]);
	gitctl_path = g_path_is_absolute(dir)
		? g_build_filename(dir, "gitctl", NULL)
		: g_build_filename(cwd, dir, "gitctl", NULL);

	g_test_add_func("/module-load/all", test_module_load_all);

	ret = g_test_run();
	g_free(gitctl_path);
	return ret;
}
