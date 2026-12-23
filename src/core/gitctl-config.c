/*
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/* gitctl-config.c - Configuration loader and accessor implementation */

#define GCTL_COMPILATION
#include "gitctl.h"

#include <gio/gio.h>
#include <yaml-glib.h>

/* ── Private structure ────────────────────────────────────────────── */

struct _GctlConfig
{
	GObject parent_instance;

	gchar            *config_path;
	GctlOutputFormat  default_output_format;
	gchar            *default_remote;
	gchar            *default_branch;
	GctlForgeType     default_forge;
	GHashTable       *forge_hosts;   /* gchar* hostname -> GINT_TO_POINTER(GctlForgeType) */
	GHashTable       *default_hosts; /* gchar* forge key -> gchar* default hostname */
	GHashTable       *ssh_hosts;    /* gchar* forge key -> gchar* SSH hostname */
	GHashTable       *aliases;       /* gchar* alias -> gchar* expanded */
	GHashTable       *tokens;        /* gchar* forge key -> gchar* token */
	GHashTable       *token_files;   /* gchar* forge key -> gchar* path */
	GHashTable       *api_urls;      /* gchar* forge key -> gchar* API origin */
	GHashTable       *host_api_urls; /* gchar* hostname -> gchar* API origin */
	GHashTable       *host_tokens;   /* gchar* hostname -> gchar* token */
	GHashTable       *host_token_files; /* gchar* hostname -> gchar* path */
};

G_DEFINE_TYPE(GctlConfig, gctl_config, G_TYPE_OBJECT)

/* ── Helpers ──────────────────────────────────────────────────────── */

/*
 * forge_type_key:
 * @forge_type: a #GctlForgeType
 *
 * Returns a static string key for @forge_type suitable for use as a
 * hash-table key in the per-forge tables.
 */
static const gchar *
forge_type_key(GctlForgeType forge_type)
{
	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:  return "github";
	case GCTL_FORGE_TYPE_GITLAB:  return "gitlab";
	case GCTL_FORGE_TYPE_FORGEJO: return "forgejo";
	case GCTL_FORGE_TYPE_GITEA:   return "gitea";
	default:                      return "unknown";
	}
}

/*
 * text_is_blank:
 * @text: (nullable): a string
 *
 * Returns: %TRUE if @text is %NULL, empty or only whitespace
 */
static gboolean
text_is_blank(const gchar *text)
{
	if (text == NULL)
		return TRUE;
	while (g_ascii_isspace(*text))
		text++;
	return *text == '\0';
}

/*
 * parse_output_format:
 * @str: the output format string from the config file
 *
 * Parses a string into a #GctlOutputFormat.  Returns
 * GCTL_OUTPUT_FORMAT_TABLE if the string is unrecognised.
 */
static GctlOutputFormat
parse_output_format(const gchar *str)
{
	if (str == NULL)
		return GCTL_OUTPUT_FORMAT_TABLE;

	if (g_ascii_strcasecmp(str, "table") == 0)
		return GCTL_OUTPUT_FORMAT_TABLE;
	if (g_ascii_strcasecmp(str, "json") == 0)
		return GCTL_OUTPUT_FORMAT_JSON;
	if (g_ascii_strcasecmp(str, "yaml") == 0)
		return GCTL_OUTPUT_FORMAT_YAML;
	if (g_ascii_strcasecmp(str, "csv") == 0)
		return GCTL_OUTPUT_FORMAT_CSV;

	g_warning("gitctl: unknown output format '%s', using 'table'", str);
	return GCTL_OUTPUT_FORMAT_TABLE;
}

/*
 * populate_defaults:
 * @self: a #GctlConfig
 *
 * Fills in built-in default values for all configuration fields.
 */
static void
populate_defaults(GctlConfig *self)
{
	/* Scalar defaults */
	self->default_output_format = GCTL_OUTPUT_FORMAT_TABLE;
	self->default_remote        = g_strdup("origin");
	self->default_branch        = NULL;
	self->default_forge         = GCTL_FORGE_TYPE_GITHUB;

	/* Forge-host mapping defaults */
	g_hash_table_insert(self->forge_hosts,
	                    g_strdup("github.com"),
	                    GINT_TO_POINTER(GCTL_FORGE_TYPE_GITHUB));
	g_hash_table_insert(self->forge_hosts,
	                    g_strdup("gitlab.com"),
	                    GINT_TO_POINTER(GCTL_FORGE_TYPE_GITLAB));
	g_hash_table_insert(self->forge_hosts,
	                    g_strdup("codeberg.org"),
	                    GINT_TO_POINTER(GCTL_FORGE_TYPE_FORGEJO));

	/* Default host per forge — matches the forge_hosts entries above */
	g_hash_table_insert(self->default_hosts,
	                    g_strdup(forge_type_key(GCTL_FORGE_TYPE_GITHUB)),
	                    g_strdup("github.com"));
	g_hash_table_insert(self->default_hosts,
	                    g_strdup(forge_type_key(GCTL_FORGE_TYPE_GITLAB)),
	                    g_strdup("gitlab.com"));
	g_hash_table_insert(self->default_hosts,
	                    g_strdup(forge_type_key(GCTL_FORGE_TYPE_FORGEJO)),
	                    g_strdup("codeberg.org"));
}

/*
 * apply_scalar_overrides:
 * @self: a #GctlConfig
 * @root_map: the root #YamlMapping from the config file
 *
 * Reads optional top-level scalar keys ("output", "remote",
 * "default_forge") from @root_map and overrides the corresponding
 * fields on @self.  Missing keys are silently ignored so the
 * previously-loaded defaults remain intact.
 */
static void
apply_scalar_overrides(
	GctlConfig  *self,
	YamlMapping *root_map
){
	const gchar *val;

	/* output format */
	val = yaml_mapping_get_string_member(root_map, "output");
	if (val != NULL)
		self->default_output_format = parse_output_format(val);

	/* default remote */
	val = yaml_mapping_get_string_member(root_map, "remote");
	if (val != NULL) {
		g_free(self->default_remote);
		self->default_remote = g_strdup(val);
	}

	/* default branch for new repos */
	val = yaml_mapping_get_string_member(root_map, "default_branch");
	if (val != NULL) {
		g_free(self->default_branch);
		self->default_branch = g_strdup(val);
	}

	/* default forge */
	val = yaml_mapping_get_string_member(root_map, "default_forge");
	if (val != NULL) {
		GctlForgeType ft;

		ft = gctl_forge_type_from_string(val);
		if (ft != GCTL_FORGE_TYPE_UNKNOWN)
			self->default_forge = ft;
		else
			g_warning("gitctl: unknown forge type '%s' in "
			          "default_forge, keeping default", val);
	}
}

/*
 * drop_hosts_for_forge:
 * @self: a #GctlConfig
 * @ft: the forge whose hosts to drop
 *
 * Removes every host currently mapped to @ft, and that host's
 * per-host api_url and token.  A "hosts" list in the config replaces
 * the built-in hosts for that forge (so codeberg.org does not keep a
 * private Forgejo api_url).  Other forges are left as they are.
 */
static void
drop_hosts_for_forge(
	GctlConfig    *self,
	GctlForgeType  ft
){
	g_autoptr(GPtrArray) names = NULL;
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	names = g_ptr_array_new();
	g_hash_table_iter_init(&iter, self->forge_hosts);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if ((GctlForgeType)GPOINTER_TO_INT(value) == ft)
			g_ptr_array_add(names, key);
	}

	for (i = 0; i < names->len; i++) {
		const gchar *host;

		host = (const gchar *)g_ptr_array_index(names, i);
		g_hash_table_remove(self->host_api_urls, host);
		g_hash_table_remove(self->host_tokens, host);
		g_hash_table_remove(self->host_token_files, host);
		g_hash_table_remove(self->forge_hosts, host);
	}
}

/*
 * own_credential_member:
 * @host_map: a `hosts` entry
 * @key: "token" or "token_file"
 *
 * A key without a value (yaml-glib reads "" as null too) counts as
 * present: the entry asks for a token of its own, so using it must be
 * an error and not a reason to send the forge-level token.
 *
 * Returns: (transfer none) (nullable): the value, "" for a key without
 *     one, or %NULL without the key
 */
static const gchar *
own_credential_member(
	YamlMapping *host_map,
	const gchar *key
){
	const gchar *value;

	if (!yaml_mapping_has_member(host_map, key))
		return NULL;

	value = yaml_mapping_get_string_member(host_map, key);
	return value != NULL ? value : "";
}

/*
 * apply_forges_override:
 * @self: a #GctlConfig
 * @root_map: the root #YamlMapping from the config file
 *
 * Reads the optional "forges" mapping.  For each forge entry the
 * function:
 *   - Looks up "hosts" (a sequence of strings or mappings).  When
 *     the key is present it replaces the built-in hosts for that
 *     forge, then inserts each hostname into the forge_hosts table.
 *   - Warns about a "cli" key: forge CLI tools are no longer used.
 *
 * Unrecognised forge names are skipped with a warning.
 */
static void
apply_forges_override(
	GctlConfig  *self,
	YamlMapping *root_map
){
	YamlMapping *forges_map;
	guint        n_forges;
	guint        i;

	if (!yaml_mapping_has_member(root_map, "forges"))
		return;

	forges_map = yaml_mapping_get_mapping_member(root_map, "forges");
	if (forges_map == NULL)
		return;

	n_forges = yaml_mapping_get_size(forges_map);

	for (i = 0; i < n_forges; i++) {
		const gchar   *forge_name;
		YamlNode      *forge_node;
		YamlMapping   *forge_map;
		GctlForgeType  ft;
		YamlSequence  *hosts_seq;
		gboolean       has_default_host;
		guint          n_hosts;
		guint          j;

		forge_name = yaml_mapping_get_key(forges_map, i);
		if (forge_name == NULL)
			continue;

		ft = gctl_forge_type_from_string(forge_name);
		if (ft == GCTL_FORGE_TYPE_UNKNOWN) {
			g_warning("gitctl: unknown forge '%s' in config, "
			          "skipping", forge_name);
			continue;
		}

		forge_node = yaml_mapping_get_value(forges_map, i);
		if (forge_node == NULL)
			continue;

		forge_map = yaml_node_get_mapping(forge_node);
		if (forge_map == NULL)
			continue;

		/*
		 * "cli" named the forge's CLI tool (gh, glab, fj, tea).
		 * gitctl calls the REST API and never runs one, so an older
		 * config's key is ignored with a note to remove it.
		 */
		if (yaml_mapping_has_member(forge_map, "cli"))
			g_warning("gitctl: forges.%s.cli is no longer used (gitctl "
			          "calls the forge's REST API); remove it",
			          forge_name);

		{
			const gchar *token;
			const gchar *token_file;
			const gchar *api_url;

			token = yaml_mapping_get_string_member(forge_map, "token");
			if (token != NULL)
				g_hash_table_insert(self->tokens,
					g_strdup(forge_type_key(ft)),
					g_strdup(token));

			token_file = yaml_mapping_get_string_member(
				forge_map, "token_file");
			if (token_file != NULL)
				g_hash_table_insert(self->token_files,
					g_strdup(forge_type_key(ft)),
					g_strdup(token_file));

			api_url = yaml_mapping_get_string_member(
				forge_map, "api_url");
			if (api_url != NULL)
				g_hash_table_insert(self->api_urls,
					g_strdup(forge_type_key(ft)),
					g_strdup(api_url));
		}

		/*
		 * default_host explicit override.  A key without a value
		 * does not count: the first host is then the default, not
		 * the built-in one, because the default host is where the
		 * forge-level token goes.
		 */
		{
			const gchar *dh;

			dh = yaml_mapping_get_string_member(forge_map, "default_host");
			has_default_host = !text_is_blank(dh);
			if (has_default_host) {
				g_hash_table_insert(self->default_hosts,
				                    g_strdup(forge_type_key(ft)),
				                    g_strstrip(g_strdup(dh)));
			}
		}

		/* ssh_host override (for forges where SSH host differs) */
		{
			const gchar *sh;

			sh = yaml_mapping_get_string_member(forge_map, "ssh_host");
			if (sh != NULL) {
				g_hash_table_insert(self->ssh_hosts,
				                    g_strdup(forge_type_key(ft)),
				                    g_strdup(sh));
			}
		}

		/* hosts override */
		if (!yaml_mapping_has_member(forge_map, "hosts"))
			continue;

		hosts_seq = yaml_mapping_get_sequence_member(forge_map, "hosts");
		if (hosts_seq == NULL)
			continue;

		/* Replace built-in hosts for this forge, not append to them. */
		drop_hosts_for_forge(self, ft);

		/*
		 * Without an explicit default_host the first usable entry
		 * becomes the default below.  The built-in default goes
		 * with the built-in hosts.
		 */
		if (!has_default_host)
			g_hash_table_remove(self->default_hosts,
			                    forge_type_key(ft));

		n_hosts = yaml_sequence_get_length(hosts_seq);
		for (j = 0; j < n_hosts; j++) {
			const gchar *host;
			const gchar *host_api_url;
			const gchar *host_token;
			const gchar *host_token_file;
			YamlMapping *host_map;

			/*
			 * An entry is either a hostname or a mapping
			 * { host: NAME, api_url: ORIGIN, token: T,
			 *   token_file: PATH }.
			 */
			host_api_url = NULL;
			host_token = NULL;
			host_token_file = NULL;
			host_map = yaml_sequence_get_mapping_element(hosts_seq, j);
			if (host_map != NULL) {
				host = yaml_mapping_get_string_member(host_map, "host");
				host_api_url = yaml_mapping_get_string_member(
					host_map, "api_url");
				host_token = own_credential_member(
					host_map, "token");
				host_token_file = own_credential_member(
					host_map, "token_file");
				if (host == NULL)
					g_warning("gitctl: forges.%s.hosts entry %u "
					          "has no 'host', skipping",
					          forge_name, j);
			} else {
				host = yaml_sequence_get_string_element(hosts_seq, j);
			}

			if (!text_is_blank(host)) {
				g_autofree gchar *trimmed = g_strstrip(g_strdup(host));

				if (host_api_url != NULL && host_api_url[0] != '\0')
					g_hash_table_insert(
						self->host_api_urls,
						g_strdup(trimmed),
						g_strdup(host_api_url));
				if (host_token != NULL)
					g_hash_table_insert(
						self->host_tokens,
						g_strdup(trimmed),
						g_strdup(host_token));
				if (host_token_file != NULL)
					g_hash_table_insert(
						self->host_token_files,
						g_strdup(trimmed),
						g_strdup(host_token_file));

				g_hash_table_insert(
					self->forge_hosts,
					g_strdup(trimmed),
					GINT_TO_POINTER(ft));

				/*
				 * If no explicit default_host was set,
				 * use the first host in the list.
				 */
				if (!has_default_host)
				{
					has_default_host = TRUE;
					g_hash_table_insert(
						self->default_hosts,
						g_strdup(forge_type_key(ft)),
						g_strdup(trimmed));
				}
			}
		}
	}
}

/*
 * apply_aliases_override:
 * @self: a #GctlConfig
 * @root_map: the root #YamlMapping from the config file
 *
 * Reads the optional "aliases" mapping.  Each key-value pair is
 * inserted into the aliases hash table, overriding any existing
 * entry with the same key.
 */
static void
apply_aliases_override(
	GctlConfig  *self,
	YamlMapping *root_map
){
	YamlMapping *aliases_map;
	guint        n_aliases;
	guint        i;

	if (!yaml_mapping_has_member(root_map, "aliases"))
		return;

	aliases_map = yaml_mapping_get_mapping_member(root_map, "aliases");
	if (aliases_map == NULL)
		return;

	n_aliases = yaml_mapping_get_size(aliases_map);

	for (i = 0; i < n_aliases; i++) {
		const gchar *key;
		const gchar *val;

		key = yaml_mapping_get_key(aliases_map, i);
		if (key == NULL)
			continue;

		val = yaml_mapping_get_string_member(aliases_map, key);
		if (val != NULL) {
			g_hash_table_insert(self->aliases,
			                    g_strdup(key),
			                    g_strdup(val));
		}
	}
}

/* ── GObject vfuncs ───────────────────────────────────────────────── */

static void
gctl_config_finalize(GObject *object)
{
	GctlConfig *self;

	self = GCTL_CONFIG(object);

	g_free(self->config_path);
	g_free(self->default_remote);
	g_free(self->default_branch);
	g_clear_pointer(&self->forge_hosts, g_hash_table_unref);
	g_clear_pointer(&self->default_hosts, g_hash_table_unref);
	g_clear_pointer(&self->ssh_hosts, g_hash_table_unref);
	g_clear_pointer(&self->aliases, g_hash_table_unref);
	g_clear_pointer(&self->tokens, g_hash_table_unref);
	g_clear_pointer(&self->token_files, g_hash_table_unref);
	g_clear_pointer(&self->api_urls, g_hash_table_unref);
	g_clear_pointer(&self->host_api_urls, g_hash_table_unref);
	g_clear_pointer(&self->host_tokens, g_hash_table_unref);
	g_clear_pointer(&self->host_token_files, g_hash_table_unref);

	G_OBJECT_CLASS(gctl_config_parent_class)->finalize(object);
}

static void
gctl_config_class_init(GctlConfigClass *klass)
{
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = gctl_config_finalize;
}

static void
gctl_config_init(GctlConfig *self)
{
	self->config_path = NULL;

	self->forge_hosts   = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, NULL);
	self->default_hosts = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->ssh_hosts     = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->aliases       = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->tokens        = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->token_files   = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->api_urls      = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->host_api_urls = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->host_tokens   = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                            g_free, g_free);
	self->host_token_files = g_hash_table_new_full(g_str_hash, g_str_equal,
	                                               g_free, g_free);

	populate_defaults(self);
}

/* ── Public API ───────────────────────────────────────────────────── */

GctlConfig *
gctl_config_new(void)
{
	return (GctlConfig *)g_object_new(GCTL_TYPE_CONFIG, NULL);
}

/**
 * gctl_config_load:
 * @self: a #GctlConfig
 * @path: path to a YAML configuration file
 * @error: (nullable): return location for a #GError
 *
 * Parses the YAML file at @path using yaml-glib and overrides the
 * built-in defaults with any values found in the file.  Missing
 * keys are silently ignored so partial configuration files are
 * perfectly valid.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gctl_config_load(
	GctlConfig   *self,
	const gchar  *path,
	GError      **error
){
	g_autoptr(YamlParser) parser = NULL;
	YamlNode    *root;
	YamlMapping *root_map;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
		            "Configuration file does not exist: %s", path);
		return FALSE;
	}

	/* Parse the YAML file */
	parser = yaml_parser_new_immutable();
	if (!yaml_parser_load_from_file(parser, path, error))
		return FALSE;

	/* Retrieve the root node; must be a mapping */
	root = yaml_parser_get_root(parser);
	if (root == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
		            "Configuration file is empty: %s", path);
		return FALSE;
	}

	root_map = yaml_node_get_mapping(root);
	if (root_map == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_CONFIG_PARSE,
		            "Configuration file root is not a mapping: %s",
		            path);
		return FALSE;
	}

	/* Apply overrides from the parsed YAML -- each helper tolerates
	 * missing keys so partial configs work fine. */
	apply_scalar_overrides(self, root_map);
	apply_forges_override(self, root_map);
	apply_aliases_override(self, root_map);

	/* Record which file we loaded */
	g_free(self->config_path);
	self->config_path = g_strdup(path);

	g_debug("gitctl: loaded configuration from %s", path);

	return TRUE;
}

/**
 * gctl_config_load_default:
 * @self: a #GctlConfig
 * @error: (nullable): return location for a #GError
 *
 * Attempts to load the configuration from the default path
 * ($XDG_CONFIG_HOME/gitctl/config.yaml).  If the file does not
 * exist the built-in defaults are kept and %TRUE is returned.
 *
 * Returns: %TRUE on success, %FALSE on error
 */
gboolean
gctl_config_load_default(
	GctlConfig  *self,
	GError     **error
){
	g_autofree gchar *path = NULL;
	const gchar *xdg_config;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	/*
	 * Build the default config path from XDG_CONFIG_HOME, falling
	 * back to ~/.config if unset.
	 */
	xdg_config = g_get_user_config_dir();
	path = g_build_filename(xdg_config, "gitctl", "config.yaml", NULL);

	if (!g_file_test(path, G_FILE_TEST_EXISTS)) {
		/* No config file -- keep defaults, this is not an error */
		g_debug("gitctl: no config file at %s, using defaults", path);
		return TRUE;
	}

	return gctl_config_load(self, path, error);
}

GctlOutputFormat
gctl_config_get_default_output_format(GctlConfig *self)
{
	g_return_val_if_fail(GCTL_IS_CONFIG(self), GCTL_OUTPUT_FORMAT_TABLE);

	return self->default_output_format;
}

const gchar *
gctl_config_get_default_remote(GctlConfig *self)
{
	g_return_val_if_fail(GCTL_IS_CONFIG(self), "origin");

	return self->default_remote;
}

GctlForgeType
gctl_config_get_default_forge(GctlConfig *self)
{
	g_return_val_if_fail(GCTL_IS_CONFIG(self), GCTL_FORGE_TYPE_UNKNOWN);

	return self->default_forge;
}

const gchar *
gctl_config_get_default_branch(GctlConfig *self)
{
	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	return self->default_branch;
}

GctlForgeType
gctl_config_get_forge_for_host(
	GctlConfig   *self,
	const gchar  *hostname
){
	gpointer value;
	GctlForgeType ft;
	static const GctlForgeType forge_types[] = {
		GCTL_FORGE_TYPE_GITHUB,
		GCTL_FORGE_TYPE_GITLAB,
		GCTL_FORGE_TYPE_FORGEJO,
		GCTL_FORGE_TYPE_GITEA
	};
	guint i;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), GCTL_FORGE_TYPE_UNKNOWN);
	g_return_val_if_fail(hostname != NULL, GCTL_FORGE_TYPE_UNKNOWN);

	/* A host listed under a forge's `hosts` (or built in) wins. */
	if (g_hash_table_lookup_extended(self->forge_hosts, hostname,
	                                 NULL, &value))
	{
		return (GctlForgeType)GPOINTER_TO_INT(value);
	}

	/*
	 * Otherwise a forge's explicit `ssh_host` names it too: the
	 * ssh alias of a forge whose HTTPS name is different.  Only
	 * the explicit table is read here, not the default_host
	 * fallback of gctl_config_get_ssh_host().
	 */
	for (i = 0; i < G_N_ELEMENTS(forge_types); i++) {
		ft = forge_types[i];
		if (g_strcmp0(hostname, (const gchar *)g_hash_table_lookup(
		        self->ssh_hosts, forge_type_key(ft))) == 0)
			return ft;
	}

	return GCTL_FORGE_TYPE_UNKNOWN;
}

const gchar *
gctl_config_get_default_host(
	GctlConfig   *self,
	GctlForgeType forge_type
){
	const gchar *env_val;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	/*
	 * Environment variables take highest priority:
	 *   GITCTL_HOST_GITHUB, GITCTL_HOST_GITLAB,
	 *   GITCTL_HOST_FORGEJO, GITCTL_HOST_GITEA
	 */
	switch (forge_type) {
	case GCTL_FORGE_TYPE_GITHUB:
		env_val = g_getenv("GITCTL_HOST_GITHUB");
		break;
	case GCTL_FORGE_TYPE_GITLAB:
		env_val = g_getenv("GITCTL_HOST_GITLAB");
		break;
	case GCTL_FORGE_TYPE_FORGEJO:
		env_val = g_getenv("GITCTL_HOST_FORGEJO");
		break;
	case GCTL_FORGE_TYPE_GITEA:
		env_val = g_getenv("GITCTL_HOST_GITEA");
		break;
	default:
		env_val = NULL;
	}

	if (env_val != NULL && *env_val != '\0')
		return env_val;

	/*
	 * Fall back to the default_hosts table, populated from:
	 *   1. Explicit "default_host" key in the YAML forge config
	 *   2. First entry in the "hosts" array for that forge
	 *   3. Built-in defaults (github.com, gitlab.com, codeberg.org)
	 */
	return (const gchar *)g_hash_table_lookup(
		self->default_hosts, forge_type_key(forge_type));
}

const gchar *
gctl_config_get_ssh_host(
	GctlConfig   *self,
	GctlForgeType forge_type
){
	const gchar *ssh_host;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	/* Check for explicit ssh_host first */
	ssh_host = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(forge_type));
	if (ssh_host != NULL)
		return ssh_host;

	/* Fall back to default host (same host for HTTPS and SSH) */
	return gctl_config_get_default_host(self, forge_type);
}

/**
 * gctl_config_get_api_url:
 * @self: a #GctlConfig
 * @forge_type: forge to look up
 *
 * Returns a configured REST API origin override, or %NULL.
 *
 * Returns: (transfer none) (nullable): the API origin
 */
const gchar *
gctl_config_get_api_url(
	GctlConfig    *self,
	GctlForgeType  forge_type
){
	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	return (const gchar *)g_hash_table_lookup(
		self->api_urls, forge_type_key(forge_type));
}

/**
 * gctl_config_get_api_url_for_host:
 * @self: a #GctlConfig
 * @forge_type: forge the remote was resolved to
 * @host: (nullable): the remote host
 *
 * Returns the REST API origin to use for @host.  A host entry that
 * carries its own `api_url` wins.  The forge-level `api_url` applies
 * only to hosts this config assigns to @forge_type (its `hosts`,
 * `default_host` and `ssh_host`) or when there is no host at all.
 * Any other host gets %NULL, so its own https origin is used.
 *
 * Returns: (transfer none) (nullable): the API origin
 */
const gchar *
gctl_config_get_api_url_for_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const gchar *forge_api_url;
	gpointer     value;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	if (host != NULL && host[0] != '\0' &&
	    g_hash_table_lookup_extended(self->forge_hosts, host, NULL, &value) &&
	    (GctlForgeType)GPOINTER_TO_INT(value) == forge_type)
	{
		const gchar *host_api_url;

		host_api_url = (const gchar *)g_hash_table_lookup(
			self->host_api_urls, host);
		if (host_api_url != NULL)
			return host_api_url;
	}

	forge_api_url = gctl_config_get_api_url(self, forge_type);
	if (forge_api_url == NULL)
		return NULL;

	if (host == NULL || host[0] == '\0')
		return forge_api_url;

	if (gctl_config_get_forge_for_host(self, host) == forge_type)
		return forge_api_url;

	if (g_strcmp0(host, gctl_config_get_default_host(self, forge_type)) == 0 ||
	    g_strcmp0(host, gctl_config_get_ssh_host(self, forge_type)) == 0)
		return forge_api_url;

	return NULL;
}

/*
 * read_token_file:
 * @path: path that may start with ~
 * @error: (nullable): return location for a #GError
 *
 * The error never carries any of the file's contents.
 *
 * Returns: (transfer full) (nullable): trimmed file contents, or %NULL
 *     with @error set if the file cannot be read or holds no token
 */
static gchar *
read_token_file(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *expanded = NULL;
	g_autofree gchar *contents = NULL;
	gsize len;

	if (text_is_blank(path)) {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"no path is given");
		return NULL;
	}

	/*
	 * "~/path" is home-relative.  path+1 of "~/" is "/path", which
	 * g_build_filename treats as absolute and the home is dropped,
	 * so skip the "~/" and join the rest as a relative component.
	 * A bare "~" is the home directory.  "~user" is left as written.
	 */
	if (path[0] == '~' && (path[1] == '\0' || path[1] == '/')) {
		if (path[1] == '\0')
			expanded = g_strdup(g_get_home_dir());
		else
			expanded = g_build_filename(g_get_home_dir(),
			                            path + 2, NULL);
	} else {
		expanded = g_strdup(path);
	}

	if (!g_file_get_contents(expanded, &contents, &len, error))
		return NULL;

	g_strstrip(contents);
	if (contents[0] == '\0') {
		g_set_error_literal(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"the file is empty");
		return NULL;
	}

	return (gchar *)g_steal_pointer(&contents);
}

/**
 * gctl_config_get_token:
 * @self: a #GctlConfig
 * @forge_type: forge to look up
 *
 * Returns a token from the config file or from token_file.  Environment
 * variables are resolved by #GctlHttpClient, not here.
 *
 * Returns: (transfer none) (nullable): the token
 */
const gchar *
gctl_config_get_token(
	GctlConfig    *self,
	GctlForgeType  forge_type
){
	const gchar *token;
	const gchar *path;
	const gchar *key;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	key = forge_type_key(forge_type);
	token = (const gchar *)g_hash_table_lookup(self->tokens, key);
	if (token != NULL && token[0] != '\0')
		return token;

	path = (const gchar *)g_hash_table_lookup(self->token_files, key);
	if (path != NULL) {
		gchar *loaded;

		loaded = read_token_file(path, NULL);
		if (loaded != NULL) {
			g_hash_table_insert(self->tokens, g_strdup(key), loaded);
			return (const gchar *)g_hash_table_lookup(self->tokens, key);
		}
	}

	return NULL;
}

/*
 * url_origin:
 * @url: (nullable): an absolute URL
 *
 * Returns the origin of @url as "scheme://host:port" with scheme and
 * host lower-cased and the port made explicit, so origins compare
 * with strcmp.
 *
 * Returns: (transfer full) (nullable): the origin, or %NULL
 */
static gchar *
url_origin(const gchar *url)
{
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *scheme = NULL;
	g_autofree gchar *host = NULL;
	gint port;

	if (url == NULL || url[0] == '\0')
		return NULL;

	uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL)
		return NULL;

	scheme = g_ascii_strdown(g_uri_get_scheme(uri), -1);
	host = g_ascii_strdown(g_uri_get_host(uri), -1);
	port = g_uri_get_port(uri);
	if (port < 0)
		port = (g_strcmp0(scheme, "http") == 0) ? 80 : 443;

	return g_strdup_printf("%s://%s:%d", scheme, host, port);
}

/*
 * host_api_origin:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: a configured hostname
 *
 * Returns: (transfer full) (nullable): the origin requests for @host
 *     go to: its own api_url, else the origin derived from @host
 */
static gchar *
host_api_origin(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const gchar *own;
	g_autofree gchar *derived = NULL;

	own = (const gchar *)g_hash_table_lookup(self->host_api_urls, host);
	if (own != NULL)
		return url_origin(own);

	derived = gctl_api_default_base(forge_type, host);
	return url_origin(derived);
}

/*
 * entry_has_token:
 * @self: a #GctlConfig
 * @entry: (nullable): a name from the forge_hosts table
 *
 * Returns: %TRUE if the entry has a `token` or `token_file` of its own,
 *     usable or not
 */
static gboolean
entry_has_token(
	GctlConfig  *self,
	const gchar *entry
){
	return entry != NULL &&
	       (g_hash_table_contains(self->host_tokens, entry) ||
	        g_hash_table_contains(self->host_token_files, entry));
}

/*
 * find_host_entry:
 * @self: a #GctlConfig
 * @forge_type: a forge
 * @host: (nullable): a hostname
 *
 * Finds the `hosts` entry of @forge_type for @host.  Hostnames compare
 * without regard to case, so that a different spelling does not hide
 * an entry's own token.  Of two spellings the one with a token wins.
 *
 * Returns: (transfer none) (nullable): the entry's name as the per-host
 *     tables hold it, or %NULL
 */
static const gchar *
find_host_entry(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	GHashTableIter iter;
	const gchar *found;
	gpointer key;
	gpointer value;

	if (text_is_blank(host))
		return NULL;

	found = NULL;
	g_hash_table_iter_init(&iter, self->forge_hosts);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		if ((GctlForgeType)GPOINTER_TO_INT(value) != forge_type ||
		    g_ascii_strcasecmp((const gchar *)key, host) != 0)
			continue;
		found = (const gchar *)key;
		if (entry_has_token(self, found))
			break;
	}

	return found;
}

/*
 * credential_host:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: (nullable): a hostname, possibly the forge's ssh_host
 *
 * Which host's credential @host uses.  An explicit ssh_host is another
 * name for the configured default_host, unless its own `hosts` entry
 * has a token.  A GITCTL_HOST_* override names another server, so the
 * alias keeps standing for the configured one.
 *
 * Returns: (transfer none) (nullable): the host
 */
static const gchar *
credential_host(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const gchar *alias;
	const gchar *default_host;

	if (text_is_blank(host))
		return NULL;

	alias = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(forge_type));
	if (alias == NULL || g_ascii_strcasecmp(alias, host) != 0 ||
	    entry_has_token(self, find_host_entry(self, forge_type, host)))
		return host;

	default_host = (const gchar *)g_hash_table_lookup(
		self->default_hosts, forge_type_key(forge_type));
	if (default_host == NULL)
		default_host = gctl_config_get_default_host(self, forge_type);
	return default_host != NULL ? default_host : host;
}

/*
 * entry_token:
 * @self: a #GctlConfig
 * @forge_type: forge of @entry
 * @entry: a name for which entry_has_token() is %TRUE
 * @error: (nullable): return location for a #GError
 *
 * Returns: (transfer none) (nullable): the entry's `token`, else the
 *     contents of its `token_file`, or %NULL with @error set
 */
static const gchar *
entry_token(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	const gchar    *entry,
	GError        **error
){
	g_autoptr(GError) read_error = NULL;
	const gchar *token;
	const gchar *path;
	gchar *loaded;

	token = (const gchar *)g_hash_table_lookup(self->host_tokens, entry);
	if (!text_is_blank(token))
		return token;

	path = (const gchar *)g_hash_table_lookup(
		self->host_token_files, entry);
	if (path == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"the token of host '%s' (forges.%s.hosts) is empty",
			entry, forge_type_key(forge_type));
		return NULL;
	}

	loaded = read_token_file(path, &read_error);
	if (loaded == NULL) {
		g_set_error(error, GCTL_ERROR, GCTL_ERROR_AUTH,
			"cannot use the token_file '%s' of host '%s' "
			"(forges.%s.hosts): %s",
			path, entry, forge_type_key(forge_type),
			read_error->message);
		return NULL;
	}

	/* read once per process */
	g_hash_table_insert(self->host_tokens, g_strdup(entry), loaded);
	return loaded;
}

/*
 * host_has_derived_origin:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: a hostname
 * @want: an origin from url_origin()
 *
 * Returns: %TRUE if @want is the origin derived from the name @host and
 *     @host has no `api_url` of its own
 */
static gboolean
host_has_derived_origin(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *want
){
	g_autofree gchar *base = NULL;
	g_autofree gchar *have = NULL;
	const gchar *entry;

	entry = find_host_entry(self, forge_type, host);
	if (entry != NULL && g_hash_table_contains(self->host_api_urls, entry))
		return FALSE;

	base = gctl_api_default_base(forge_type, host);
	have = url_origin(base);
	return g_strcmp0(have, want) == 0;
}

/*
 * entry_serves_origin:
 * @self: a #GctlConfig
 * @forge_type: forge of @entry
 * @entry: a name find_host_entry() returned
 * @want: an origin from url_origin()
 *
 * Whether requests for @entry may go to @want: its own `api_url`, or
 * without one the forge-level `api_url`, the origin of its name, or
 * that of its ssh_host alias.
 *
 * Returns: %TRUE if so
 */
static gboolean
entry_serves_origin(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *entry,
	const gchar   *want
){
	g_autofree gchar *forge_origin = NULL;
	const gchar *alias;

	if (g_hash_table_contains(self->host_api_urls, entry)) {
		g_autofree gchar *own = NULL;

		own = host_api_origin(self, forge_type, entry);
		return g_strcmp0(own, want) == 0;
	}

	if (host_has_derived_origin(self, forge_type, entry, want))
		return TRUE;

	forge_origin = url_origin(gctl_config_get_api_url(self, forge_type));
	if (g_strcmp0(forge_origin, want) == 0)
		return TRUE;

	alias = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(forge_type));
	return !text_is_blank(alias) &&
	       g_ascii_strcasecmp(entry,
	           credential_host(self, forge_type, alias)) == 0 &&
	       host_has_derived_origin(self, forge_type, alias, want);
}

/**
 * gctl_config_get_host_token:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 * @error: (nullable): return location for a #GError
 *
 * Returns the `token` (or the contents of `token_file`) of the
 * `forges.<forge>.hosts` entry for @host.  An `ssh_host` uses the entry
 * of the configured `default_host`.
 *
 * %NULL without @error means that the host has no token of its own.
 * %NULL with @error means that it has one which cannot be used; no
 * other credential may be sent in its place.
 *
 * Returns: (transfer none) (nullable): the token, or %NULL
 */
const gchar *
gctl_config_get_host_token(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	const gchar    *host,
	GError        **error
){
	const gchar *entry;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	entry = find_host_entry(self, forge_type,
		credential_host(self, forge_type, host));
	if (!entry_has_token(self, entry))
		return NULL;

	return entry_token(self, forge_type, entry, error);
}

/**
 * gctl_config_get_host_token_for_url:
 * @self: a #GctlConfig
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the request is for, or %NULL for
 *     the default host
 * @url: the request URL
 * @error: (nullable): return location for a #GError
 *
 * Returns the `token` (or the contents of `token_file`) of the
 * `forges.<forge>.hosts` entry that a request to @url uses.  The entry
 * for @host wins if its requests go to the origin of @url, which may be
 * the forge-level `api_url`.  Otherwise it is the entry whose own API
 * origin (its `api_url`, or the origin derived from its `host`) is the
 * origin of @url.
 *
 * %NULL without @error means that no entry with a token matches.
 * %NULL with @error means that the entry's token cannot be used; the
 * request must not be sent.
 *
 * Returns: (transfer none) (nullable): the token, or %NULL
 */
const gchar *
gctl_config_get_host_token_for_url(
	GctlConfig     *self,
	GctlForgeType   forge_type,
	const gchar    *host,
	const gchar    *url,
	GError        **error
){
	g_autofree gchar *want = NULL;
	GHashTableIter iter;
	const gchar *entry;
	gpointer key;
	gpointer value;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	want = url_origin(url);
	if (want == NULL)
		return NULL;

	/* The host the request is for */
	if (text_is_blank(host))
		host = gctl_config_get_default_host(self, forge_type);
	entry = find_host_entry(self, forge_type,
		credential_host(self, forge_type, host));
	if (entry_has_token(self, entry) &&
	    entry_serves_origin(self, forge_type, entry, want))
		return entry_token(self, forge_type, entry, error);

	/* Any entry that is this origin */
	g_hash_table_iter_init(&iter, self->forge_hosts);
	while (g_hash_table_iter_next(&iter, &key, &value)) {
		g_autofree gchar *have = NULL;

		entry = (const gchar *)key;
		if ((GctlForgeType)GPOINTER_TO_INT(value) != forge_type ||
		    !entry_has_token(self, entry))
			continue;

		have = host_api_origin(self, forge_type, entry);
		if (g_strcmp0(have, want) == 0)
			return entry_token(self, forge_type, entry, error);
	}

	return NULL;
}

/**
 * gctl_config_host_takes_forge_token:
 * @self: a #GctlConfig
 * @forge_type: forge of @host
 * @host: (nullable): a hostname, possibly the forge's `ssh_host`
 *
 * Says whether a forge-level credential (`forges.<forge>.token`,
 * `token_file`, or the forge's token environment variables) may be used
 * for @host.  Only the default host (see gctl_config_get_default_host())
 * and its explicit `ssh_host` alias take it, and only while the host has
 * no `token` or `token_file` of its own.
 *
 * Returns: %TRUE if the forge-level credential may be used for @host
 */
gboolean
gctl_config_host_takes_forge_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host
){
	const gchar *default_host;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	default_host = gctl_config_get_default_host(self, forge_type);
	host = credential_host(self, forge_type, host);
	if (text_is_blank(default_host) || host == NULL ||
	    g_ascii_strcasecmp(host, default_host) != 0)
		return FALSE;

	return !entry_has_token(self,
		find_host_entry(self, forge_type, host));
}

/**
 * gctl_config_url_takes_forge_token:
 * @self: a #GctlConfig
 * @forge_type: forge that owns the request
 * @host: (nullable): the forge host the request is for, if known
 * @url: the request URL
 *
 * Says whether a forge-level credential (`forges.<forge>.token`,
 * `token_file`, or the forge's token environment variables) may be
 * sent to @url.  It belongs to one server, so the origin of @url must
 * be one of:
 *
 * - the forge-level `api_url`
 * - the origin derived from the default host, see
 *   gctl_config_get_default_host()
 * - the origin derived from an explicit `ssh_host` alias of it
 *
 * Any other origin does not get it, listed under `hosts` or built in.
 * Neither does a host with an `api_url` of its own at that address, nor
 * a request for a @host with a `token` or `token_file` of its own.
 *
 * Returns: %TRUE if the forge-level credential may go to @url
 */
gboolean
gctl_config_url_takes_forge_token(
	GctlConfig    *self,
	GctlForgeType  forge_type,
	const gchar   *host,
	const gchar   *url
){
	g_autofree gchar *want = NULL;
	g_autofree gchar *forge_origin = NULL;
	const gchar *named[2];
	guint i;

	g_return_val_if_fail(GCTL_IS_CONFIG(self), FALSE);

	want = url_origin(url);
	if (want == NULL)
		return FALSE;

	if (entry_has_token(self, find_host_entry(self, forge_type,
	        credential_host(self, forge_type, host))))
		return FALSE;

	forge_origin = url_origin(gctl_config_get_api_url(self, forge_type));
	if (g_strcmp0(forge_origin, want) == 0)
		return TRUE;

	named[0] = gctl_config_get_default_host(self, forge_type);
	named[1] = (const gchar *)g_hash_table_lookup(
		self->ssh_hosts, forge_type_key(forge_type));
	for (i = 0; i < G_N_ELEMENTS(named); i++) {
		if (gctl_config_host_takes_forge_token(self, forge_type,
		                                       named[i]) &&
		    host_has_derived_origin(self, forge_type, named[i], want))
			return TRUE;
	}

	return FALSE;
}

/**
 * gctl_config_set_default_remote:
 * @self: a #GctlConfig
 * @remote: the new default remote name
 *
 * Overrides the default git remote name.  The previous value is freed
 * and replaced with a copy of @remote.
 */
void
gctl_config_set_default_remote(
	GctlConfig  *self,
	const gchar *remote
){
	g_return_if_fail(GCTL_IS_CONFIG(self));
	g_return_if_fail(remote != NULL);

	g_free(self->default_remote);
	self->default_remote = g_strdup(remote);
}

/**
 * gctl_config_set_default_output_format:
 * @self: a #GctlConfig
 * @format: the new default output format
 *
 * Overrides the default output format.
 */
void
gctl_config_set_default_output_format(
	GctlConfig       *self,
	GctlOutputFormat  format
){
	g_return_if_fail(GCTL_IS_CONFIG(self));

	self->default_output_format = format;
}

/**
 * gctl_config_set_default_forge:
 * @self: a #GctlConfig
 * @forge_type: the new default forge type
 *
 * Overrides the default forge type.
 */
void
gctl_config_set_default_forge(
	GctlConfig    *self,
	GctlForgeType  forge_type
){
	g_return_if_fail(GCTL_IS_CONFIG(self));

	self->default_forge = forge_type;
}

/**
 * gctl_config_get_config_path:
 * @self: a #GctlConfig
 *
 * Returns the path to the configuration file that was loaded, or
 * %NULL if no file has been loaded yet.
 *
 * Returns: (transfer none) (nullable): the config file path
 */
const gchar *
gctl_config_get_config_path(GctlConfig *self)
{
	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);

	return self->config_path;
}

const gchar *
gctl_config_get_alias(
	GctlConfig   *self,
	const gchar  *alias
){
	g_return_val_if_fail(GCTL_IS_CONFIG(self), NULL);
	g_return_val_if_fail(alias != NULL, NULL);

	return (const gchar *)g_hash_table_lookup(self->aliases, alias);
}
